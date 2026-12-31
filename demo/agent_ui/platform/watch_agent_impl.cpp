/*
 * system.watch_agent: ask() forwards one query to the on-device agent
 * (agent_main) over its WebSocket (CONFIG_AGENT_MAIN_WS_PORT) and resolves
 * with the final reply text.
 *
 * A turn on that socket is a run of {"type":"response"} frames: zero or more
 * working phrases ("正在思考中..." ...) followed by one frame that carries the
 * complete reply; nothing marks the last frame. ask() therefore ignores the
 * known working phrases, keeps the latest other frame as the reply and
 * finishes when the socket stays quiet for a short while after it. The exchange
 * runs on its own thread (libuv's thread pool has a single worker in this
 * configuration) and the result is handed back to the feature loop through a
 * uv_async, which is where the JavaScript callbacks must run.
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <string>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <nuttx/config.h>

#include "cJSON.h"
#include "mbedtls/base64.h"
#include "mbedtls/sha1.h"
#include "feature_exports.h"
#include "feature_log.h"
#include "uv.h"
#include "watch_agent.h"

namespace {

#ifndef CONFIG_AGENT_MAIN_WS_PORT
#define CONFIG_AGENT_MAIN_WS_PORT 28789
#endif

constexpr int kPort = CONFIG_AGENT_MAIN_WS_PORT;
constexpr int kConnectTimeoutMs = 3000;
constexpr int kReplyQuietMs = 1200; /* silence after a reply that ends the turn */
constexpr int kWaitQuietMs = 1000;  /* poll slice while waiting for the reply */
/* The page shows "处理超时" after AGENT_TIMEOUT_DURATION (5 min); give up a
 * minute earlier so a slow turn still reports through fail(204). A single TLS
 * handshake alone takes ~45 s in the emulated board. */
constexpr int kTurnTimeoutMs = 240000;
constexpr int kTimeoutCode = 204;   /* the demo maps code 204 to PROCESS_TIMEOUT */
constexpr size_t kWorkerStack = 16384;
constexpr size_t kFrameMax = 16384;
constexpr const char* kChatId = "quickapp-ui";

/* Keep in sync with s_working_phrases in agent_main/src/core/agent_loop.c. */
const char* const kWorkingPhrases[] = {
    "正在思考中...",
    "稍等，处理中...",
    "让我查一下...",
    "正在分析...",
    "马上好...",
};

bool isWorkingPhrase(const char* text)
{
    for (const char* phrase : kWorkingPhrases) {
        if (strcmp(text, phrase) == 0) {
            return true;
        }
    }
    return false;
}

int64_t nowMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

bool waitFd(int fd, short events, int timeoutMs)
{
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = events;
    pfd.revents = 0;
    int rc;
    do {
        rc = poll(&pfd, 1, timeoutMs);
    } while (rc < 0 && errno == EINTR);
    return rc > 0 && (pfd.revents & events);
}

bool sendAll(int fd, const void* data, size_t len)
{
    const uint8_t* p = (const uint8_t*)data;
    while (len > 0) {
        ssize_t n = send(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

/* Client frames are masked with a random key (RFC 6455). */
bool sendFrame(int fd, uint8_t opcode, const void* payload, size_t len)
{
    uint8_t hdr[14];
    size_t hdrLen = 0;
    hdr[hdrLen++] = (uint8_t)(0x80 | opcode);
    uint8_t maskBit = 0x80;
    if (len < 126) {
        hdr[hdrLen++] = (uint8_t)(maskBit | len);
    } else if (len < 65536) {
        hdr[hdrLen++] = (uint8_t)(maskBit | 126);
        hdr[hdrLen++] = (uint8_t)(len >> 8);
        hdr[hdrLen++] = (uint8_t)len;
    } else {
        return false;
    }
    uint8_t mask[4];
    for (int i = 0; i < 4; i++) {
        mask[i] = (uint8_t)(rand() & 0xff);
    }
    memcpy(hdr + hdrLen, mask, 4);
    hdrLen += 4;
    if (!sendAll(fd, hdr, hdrLen)) {
        return false;
    }
    uint8_t chunk[512];
    const uint8_t* p = (const uint8_t*)payload;
    size_t offset = 0;
    while (offset < len) {
        size_t n = len - offset;
        if (n > sizeof(chunk)) {
            n = sizeof(chunk);
        }
        for (size_t i = 0; i < n; i++) {
            chunk[i] = p[offset + i] ^ mask[(offset + i) & 3];
        }
        if (!sendAll(fd, chunk, n)) {
            return false;
        }
        offset += n;
    }
    return true;
}

/* Read one server frame. Returns the payload length, 0 on close, -1 on error,
 * -2 when nothing arrived within timeoutMs, -3 when the frame was too large
 * (its payload is drained). */
ssize_t recvFrame(int fd, uint8_t* buf, size_t bufSize, int timeoutMs)
{
    uint8_t hdr[2];
    for (int i = 0; i < 2; i++) {
        if (!waitFd(fd, POLLIN, timeoutMs)) {
            return -2;
        }
        ssize_t n = recv(fd, hdr + i, 1, 0);
        if (n <= 0) {
            return -1;
        }
    }
    uint8_t opcode = hdr[0] & 0x0f;
    bool masked = (hdr[1] & 0x80) != 0;
    size_t len = hdr[1] & 0x7f;
    if (len == 126) {
        uint8_t ext[2];
        for (int i = 0; i < 2; i++) {
            if (recv(fd, ext + i, 1, 0) <= 0) {
                return -1;
            }
        }
        len = ((size_t)ext[0] << 8) | ext[1];
    } else if (len == 127) {
        return -1;
    }
    uint8_t mask[4] = { 0 };
    if (masked && recv(fd, mask, 4, MSG_WAITALL) != 4) {
        return -1;
    }
    if (opcode == 0x8) {
        return 0;
    }
    if (opcode == 0x9) {
        /* ping -> pong with the same (small) payload */
        uint8_t pong[125];
        size_t n = len < sizeof(pong) ? len : sizeof(pong);
        if (recv(fd, pong, n, MSG_WAITALL) != (ssize_t)n) {
            return -1;
        }
        if (masked) {
            for (size_t i = 0; i < n; i++) {
                pong[i] ^= mask[i & 3];
            }
        }
        return sendFrame(fd, 0xA, pong, n) ? -2 : -1;
    }
    if (opcode != 0x1 && opcode != 0x2) {
        /* drain and ignore */
        while (len > 0) {
            uint8_t sink[256];
            size_t n = len < sizeof(sink) ? len : sizeof(sink);
            if (recv(fd, sink, n, MSG_WAITALL) != (ssize_t)n) {
                return -1;
            }
            len -= n;
        }
        return -2;
    }
    bool oversized = len >= bufSize;
    size_t toRead = oversized ? bufSize - 1 : len;
    size_t got = 0;
    while (got < toRead) {
        ssize_t n = recv(fd, buf + got, toRead - got, 0);
        if (n <= 0) {
            return -1;
        }
        got += (size_t)n;
    }
    while (oversized && len > toRead) {
        uint8_t sink[256];
        size_t n = (len - toRead) < sizeof(sink) ? (len - toRead) : sizeof(sink);
        if (recv(fd, sink, n, MSG_WAITALL) != (ssize_t)n) {
            return -1;
        }
        len -= n;
    }
    if (masked) {
        for (size_t i = 0; i < got; i++) {
            buf[i] ^= mask[i & 3];
        }
    }
    buf[got] = 0;
    return oversized ? -3 : (ssize_t)got;
}

bool tcpConnect(int& fd)
{
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kPort);
    addr.sin_addr.s_addr = htonl(0x7f000001); /* 127.0.0.1 */
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = connect(fd, (struct sockaddr*)&addr, sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        return false;
    }
    if (rc < 0 && !waitFd(fd, POLLOUT, kConnectTimeoutMs)) {
        close(fd);
        return false;
    }
    int err = 0;
    socklen_t errLen = sizeof(err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &errLen) < 0 || err != 0) {
        close(fd);
        return false;
    }
    fcntl(fd, F_SETFL, flags);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return true;
}

bool handshake(int fd)
{
    uint8_t nonce[16];
    for (int i = 0; i < 16; i++) {
        nonce[i] = (uint8_t)(rand() & 0xff);
    }
    unsigned char key[64];
    size_t keyLen = 0;
    if (mbedtls_base64_encode(key, sizeof(key), &keyLen, nonce, sizeof(nonce)) != 0) {
        return false;
    }
    std::string request = "GET / HTTP/1.1\r\nHost: 127.0.0.1:"
        + std::to_string(kPort)
        + "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: "
        + std::string((const char*)key, keyLen)
        + "\r\nSec-WebSocket-Version: 13\r\n\r\n";
    if (!sendAll(fd, request.data(), request.size())) {
        return false;
    }
    std::string response;
    char chunk[256];
    int64_t deadline = nowMs() + kConnectTimeoutMs;
    while (response.find("\r\n\r\n") == std::string::npos) {
        if (nowMs() > deadline || !waitFd(fd, POLLIN, kConnectTimeoutMs)) {
            return false;
        }
        ssize_t n = recv(fd, chunk, sizeof(chunk), 0);
        if (n <= 0) {
            return false;
        }
        response.append(chunk, (size_t)n);
        if (response.size() > 4096) {
            return false;
        }
    }
    return response.compare(0, 12, "HTTP/1.1 101") == 0;
}

/* Blocking exchange run on the worker thread. Fills req->reply or req->error. */
void askOverSocket(const std::string& query, std::string& reply, std::string& error,
    int& code)
{
    int fd;
    if (!tcpConnect(fd)) {
        error = "agent unreachable";
        code = 200;
        return;
    }
    if (!handshake(fd)) {
        close(fd);
        error = "websocket handshake failed";
        code = 200;
        return;
    }
    cJSON* msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "type", "message");
    cJSON_AddStringToObject(msg, "chat_id", kChatId);
    cJSON_AddStringToObject(msg, "content", query.c_str());
    char* json = cJSON_PrintUnformatted(msg);
    cJSON_Delete(msg);
    if (!json || !sendFrame(fd, 0x1, json, strlen(json))) {
        free(json);
        close(fd);
        error = "send failed";
        code = 200;
        return;
    }
    free(json);

    uint8_t* buf = (uint8_t*)malloc(kFrameMax);
    if (!buf) {
        close(fd);
        error = "out of memory";
        code = 201;
        return;
    }
    const int64_t deadline = nowMs() + kTurnTimeoutMs;
    bool done = false;
    while (!done) {
        int wait = reply.empty() ? kWaitQuietMs : kReplyQuietMs;
        ssize_t n = recvFrame(fd, buf, kFrameMax, wait);
        if (n == -2) {
            if (!reply.empty() || nowMs() > deadline) {
                done = true;
            }
            continue;
        }
        if (n <= 0) {
            /* closed (-1/0): accept what we have, otherwise report */
            if (reply.empty()) {
                error = n == 0 ? "agent closed the connection" : "receive failed";
                code = 200;
            }
            done = true;
            continue;
        }
        if (n == -3) {
            continue; /* frame too large for us, already drained */
        }
        cJSON* frame = cJSON_Parse((const char*)buf);
        cJSON* type = cJSON_GetObjectItem(frame, "type");
        cJSON* content = cJSON_GetObjectItem(frame, "content");
        if (cJSON_IsString(type) && strcmp(type->valuestring, "response") == 0
            && cJSON_IsString(content) && !isWorkingPhrase(content->valuestring)) {
            reply = content->valuestring;
        }
        cJSON_Delete(frame);
        if (nowMs() > deadline) {
            if (reply.empty()) {
                error = "timeout";
                code = kTimeoutCode;
            }
            done = true;
        }
    }
    free(buf);
    sendFrame(fd, 0x8, nullptr, 0); /* close */
    close(fd);
}

struct AskRequest {
    uv_async_t async;
    FeatureInstanceHandle handle; /* dup'ed, released in ask_done() */
    FtCallbackId success;
    FtCallbackId fail;
    std::string query;
    std::string reply;
    std::string error;
    int code = 0;
};

void ask_done(uv_async_t* async)
{
    AskRequest* req = static_cast<AskRequest*>(async->data);
    if (req->error.empty()) {
        FEATURE_LOG_INFO("[watch_agent] reply (%u bytes): %.64s", (unsigned)req->reply.size(),
            req->reply.c_str());
    } else {
        FEATURE_LOG_ERROR("[watch_agent] failed, code=%d: %s", req->code, req->error.c_str());
    }
    if (!FeatureInstanceIsDetached(req->handle)) {
        if (req->error.empty()) {
            system_watch_agent_AskResult* result = system_watch_agentMallocAskResult();
            if (result) {
                result->reply = FeatureStrCopy(req->handle, req->reply.c_str());
                if (req->success && FeatureCheckCallbackId(req->handle, req->success)) {
                    system_watch_agent_ask_succ_cb_invoke(req->handle, req->success, result);
                }
                FeatureFreeValue(result);
            }
        } else if (req->fail && FeatureCheckCallbackId(req->handle, req->fail)) {
            system_watch_agent_ask_fail_cb_invoke(req->handle, req->fail, req->error.c_str(),
                req->code);
        }
        if (req->success) {
            FeatureRemoveCallback(req->handle, req->success);
        }
        if (req->fail) {
            FeatureRemoveCallback(req->handle, req->fail);
        }
    }
    FeatureFreeInstanceHandle(req->handle);
    uv_close((uv_handle_t*)async, [](uv_handle_t* handle) {
        delete static_cast<AskRequest*>(handle->data);
    });
}

void* ask_thread(void* arg)
{
    AskRequest* req = static_cast<AskRequest*>(arg);
    askOverSocket(req->query, req->reply, req->error, req->code);
    uv_async_send(&req->async);
    return nullptr;
}

} // namespace

void system_watch_agent_wrap_ask(FeatureInstanceHandle feature, AppendData adata,
    system_watch_agent_AskParam* param)
{
    if (!param || !param->query || !param->query[0]) {
        if (param && param->fail && FeatureCheckCallbackId(feature, param->fail)) {
            system_watch_agent_ask_fail_cb_invoke(feature, param->fail, "empty query", 200);
            FeatureRemoveCallback(feature, param->fail);
        }
        return;
    }
    uv_loop_t* loop = FeatureGetUVLoop(FeatureGetManagerHandleFromInstance(feature));
    AskRequest* req = new AskRequest();
    req->handle = FeatureDupInstanceHandle(feature);
    req->success = param->success;
    req->fail = param->fail;
    req->query = param->query;
    uv_async_init(loop, &req->async, ask_done);
    req->async.data = req;

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, kWorkerStack);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    if (pthread_create(&thread, &attr, ask_thread, req) != 0) {
        pthread_attr_destroy(&attr);
        req->error = "cannot start worker";
        req->code = 201;
        uv_async_send(&req->async);
        return;
    }
    pthread_attr_destroy(&attr);
    FEATURE_LOG_INFO("[watch_agent] ask: %.64s", req->query.c_str());
}

void system_watch_agent_onRegister(const char* feature_name)
{
    (void)feature_name;
    srand((unsigned)nowMs());
}

void system_watch_agent_onCreate(FeatureRuntimeContext ctx, FeatureProtoHandle handle)
{
    (void)ctx;
    (void)handle;
}

void system_watch_agent_onRequired(FeatureRuntimeContext ctx, FeatureInstanceHandle handle)
{
    (void)ctx;
    (void)handle;
}

void system_watch_agent_onDetached(FeatureRuntimeContext ctx, FeatureInstanceHandle handle)
{
    (void)ctx;
    (void)handle;
}

void system_watch_agent_onDestroy(FeatureRuntimeContext ctx, FeatureProtoHandle handle)
{
    (void)ctx;
    (void)handle;
}

void system_watch_agent_onUnregister(const char* feature_name)
{
    (void)feature_name;
}
