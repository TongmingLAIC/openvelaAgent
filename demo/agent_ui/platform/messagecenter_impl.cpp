/*
 * system.internal.messagecenter: in-process stand-in for the platform message
 * center (天琴 PubSub) that demo/agent_ui's Lyra stream uses
 * (src/common/scripts/lyra_stream.js).
 *
 * publish/subscribe/unsubscribe form a topic bus inside the quick app. On top
 * of that the bus plays the phone side of the Lyra protocol, so a watch that
 * runs alone still gets past "正在校验使用资格":
 *
 *   watch publishes phone_agent_device_query               -> phone_agent_device_found
 *       base 0x11, JSON {"type":"device_found","deviceId":"emulated-phone"}
 *   watch publishes CONNECT (0x01) on phone_agent_lyra_emulated-phone
 *                                                            -> CONNECT_ACK (0x02) on the watch topic
 *   HEARTBEAT (0x05)                                         -> HEARTBEAT_ACK (0x06)
 *   CLOSE (0x07)                                             -> CLOSE_ACK (0x08)
 *   DATA (0x04) carries the PhoneAgentProtocol audio the phone would
 *       transcribe; it is fed to agent_main's streaming ASR instead and the
 *       final text goes back as an ASR_FINAL DATA frame (ASR_ERROR when no
 *       ASR backend is configured).
 *
 * Replies are sent from a one-shot uv timer or a uv_async so that a listener
 * never runs inside the publish() call that triggered it.
 */

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <deque>
#include <string>
#include <vector>

#include "feature_context.h"
#include "feature_exports.h"
#include "feature_log.h"
#include "uv.h"
#include "voice/voice_asr.h"
#include "messagecenter.h"

namespace {

constexpr uint8_t kCodeConnect = 0x01;
constexpr uint8_t kCodeConnectAck = 0x02;
constexpr uint8_t kCodeData = 0x04;
constexpr uint8_t kCodeHeartbeat = 0x05;
constexpr uint8_t kCodeHeartbeatAck = 0x06;
constexpr uint8_t kCodeClose = 0x07;
constexpr uint8_t kCodeCloseAck = 0x08;
constexpr uint8_t kCodeDeviceQuery = 0x10;
constexpr uint8_t kCodeDeviceFound = 0x11;

/* PhoneAgentProtocol message types carried inside DATA frames. */
constexpr uint8_t kMsgAudioChunk = 0x01;
constexpr uint8_t kMsgAudioEnd = 0x02;
constexpr uint8_t kMsgCancel = 0x03;
constexpr uint8_t kMsgAudioStart = 0x05;
constexpr uint8_t kMsgAsrFinal = 0x12;
constexpr uint8_t kMsgAsrError = 0x13;

const char* const kTopicDeviceQuery = "phone_agent_device_query";
const char* const kTopicDeviceFound = "phone_agent_device_found";
const char* const kTopicStreamPrefix = "phone_agent_lyra_";
const char* const kServerDeviceId = "emulated-phone";

constexpr size_t kAsrStack = 24 * 1024;

struct Subscription {
    std::string topic;
    FeatureInstanceHandle owner;  /* handle seen in subscribe(), used for matching */
    FeatureInstanceHandle handle; /* dup'ed copy that keeps the callbacks alive */
    FtCallbackId listener;
};

struct Connection {
    std::string connId;
    std::string localTopic;
};

struct PendingFrame {
    uv_timer_t timer;
    std::string topic;
    std::vector<uint8_t> base;
    std::vector<uint8_t> ext;
};

/* One streaming ASR session per Lyra connection; the worker thread talks to
 * the ASR backend, the uv_async brings the result back to the feature loop. */
struct AsrSession {
    uv_async_t async;
    FeatureInstanceHandle feature; /* dup'ed, used to schedule the reply */
    std::string connBytes;         /* 4 raw bytes, echoed in the reply frame */
    std::string connId;            /* hex form, used to look the session up */
    std::string localTopic;
    pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
    std::deque<std::vector<uint8_t>> chunks;
    bool end = false;
    bool cancel = false;
    std::string text;
    int status = 0; /* 0 running, 1 final text, -1 error */
};

std::vector<Subscription> s_subs;
std::vector<Connection> s_conns;
std::vector<AsrSession*> s_asr;

bool valid(FeatureInstanceHandle feature, FtCallbackId cid)
{
    return cid && FeatureCheckCallbackId(feature, cid);
}

std::string hexBytes(const std::vector<uint8_t>& bytes, size_t off, size_t len)
{
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (size_t i = 0; i < len && off + i < bytes.size(); i++) {
        out += digits[bytes[off + i] >> 4];
        out += digits[bytes[off + i] & 0xf];
    }
    return out;
}

/* Wrap bytes as a Uint8Array value the listener receives; the caller frees the
 * value with ft_free_value() after the callback and the struct with
 * FeatureFreeValue(), the same order file_impl.cpp uses for readArrayBuffer. */
ft_value_t* toArrayBuffer(ft_context_ref ctx, const uint8_t* data, size_t len)
{
    static const uint8_t empty = 0;
    ft_value_t value = ft_from_typed_buffer(ctx, const_cast<uint8_t*>(len ? data : &empty),
        (uint32_t)len, FT_Uint8Array);
    ft_value_t* slot = (ft_value_t*)FeatureMalloc(sizeof(ft_value_t), FT_ANY_REF);
    if (!slot) {
        ft_free_value(ctx, value);
        return nullptr;
    }
    *slot = value;
    return slot;
}

void deliver(const std::string& topic, const uint8_t* base, size_t baseLen,
    const uint8_t* ext, size_t extLen, const char* deviceid)
{
    /* Listeners may (un)subscribe while we iterate. */
    std::vector<Subscription> snapshot(s_subs);
    for (const Subscription& sub : snapshot) {
        if (sub.topic != topic || FeatureInstanceIsDetached(sub.handle)) {
            continue;
        }
        ft_context_ref ctx = FeatureGetContext(sub.handle);
        system_internal_messagecenter_MessageData* msg = system_internal_messagecenterMallocMessageData();
        if (!msg || !ctx) {
            if (msg) {
                FeatureFreeValue(msg);
            }
            continue;
        }
        msg->basedata = toArrayBuffer(ctx, base, baseLen);
        msg->extenddata = toArrayBuffer(ctx, ext, extLen);
        system_internal_messagecenter_listener_cb_invoke(sub.handle, sub.listener, deviceid,
            topic.c_str(), msg);
        if (msg->basedata) {
            ft_free_value(ctx, *msg->basedata);
        }
        if (msg->extenddata) {
            ft_free_value(ctx, *msg->extenddata);
        }
        FeatureFreeValue(msg);
    }
}

void on_timer_closed(uv_handle_t* handle)
{
    delete static_cast<PendingFrame*>(handle->data);
}

void on_timer_fired(uv_timer_t* timer)
{
    PendingFrame* frame = static_cast<PendingFrame*>(timer->data);
    deliver(frame->topic, frame->base.data(), frame->base.size(), frame->ext.data(),
        frame->ext.size(), kServerDeviceId);
    uv_close((uv_handle_t*)timer, on_timer_closed);
}

/* Send base/ext to the subscribers of topic from the next loop iteration. */
void schedule(FeatureInstanceHandle feature, const std::string& topic,
    const std::vector<uint8_t>& base, const std::vector<uint8_t>& ext)
{
    uv_loop_t* loop = FeatureGetUVLoop(FeatureGetManagerHandleFromInstance(feature));
    PendingFrame* frame = new PendingFrame();
    frame->topic = topic;
    frame->base = base;
    frame->ext = ext;
    uv_timer_init(loop, &frame->timer);
    frame->timer.data = frame;
    uv_timer_start(&frame->timer, on_timer_fired, 1, 0);
}

std::string serverTopic()
{
    return std::string(kTopicStreamPrefix) + kServerDeviceId;
}

/* Find the watch-side topic of a connection by the connId carried in the frame. */
std::string localTopicFor(const std::vector<uint8_t>& ext)
{
    if (ext.size() < 4) {
        return std::string();
    }
    std::string connId = hexBytes(ext, 0, 4);
    for (const Connection& conn : s_conns) {
        if (conn.connId == connId) {
            return conn.localTopic;
        }
    }
    return std::string();
}

/* ── ASR: the phone side's transcription, done by agent_main ─────────────── */

void close_asr(uv_handle_t* handle)
{
    AsrSession* session = static_cast<AsrSession*>(handle->data);
    pthread_mutex_destroy(&session->mtx);
    pthread_cond_destroy(&session->cond);
    delete session;
}

void removeAsr(AsrSession* session)
{
    for (auto it = s_asr.begin(); it != s_asr.end(); ++it) {
        if (*it == session) {
            s_asr.erase(it);
            return;
        }
    }
}

/* Runs on the feature loop once the worker has a final text or an error. */
void asr_result(uv_async_t* async)
{
    AsrSession* session = static_cast<AsrSession*>(async->data);
    removeAsr(session);

    const bool ok = session->status == 1;
    const std::string& text = session->text;
    std::vector<uint8_t> payload;
    payload.push_back(ok ? kMsgAsrFinal : kMsgAsrError);
    const size_t len = text.size() > 0xffff ? 0xffff : text.size();
    payload.push_back((uint8_t)(len >> 8));
    payload.push_back((uint8_t)len);
    payload.insert(payload.end(), text.begin(), text.begin() + len);

    /* DATA frame: connId(4) seq(4) len(2) payload; the demo expects seq to start at 1. */
    std::vector<uint8_t> ext(session->connBytes.begin(), session->connBytes.end());
    ext.push_back(0);
    ext.push_back(0);
    ext.push_back(0);
    ext.push_back(1);
    ext.push_back((uint8_t)(payload.size() >> 8));
    ext.push_back((uint8_t)payload.size());
    ext.insert(ext.end(), payload.begin(), payload.end());

    FEATURE_LOG_INFO("[messagecenter] asr %s: %.64s", ok ? "final" : "error", text.c_str());
    if (!FeatureInstanceIsDetached(session->feature)) {
        schedule(session->feature, session->localTopic, { kCodeData }, ext);
    }
    FeatureFreeInstanceHandle(session->feature);
    uv_close((uv_handle_t*)async, close_asr);
}

void* asr_thread(void* arg)
{
    AsrSession* session = static_cast<AsrSession*>(arg);
    voice_asr_stream_t* asr = voice_asr_stream_open();
    if (!asr) {
        session->status = -1;
        session->text = "no ASR backend";
        uv_async_send(&session->async);
        return nullptr;
    }
    for (;;) {
        std::vector<uint8_t> pcm;
        bool end = false;
        bool cancel = false;
        pthread_mutex_lock(&session->mtx);
        while (session->chunks.empty() && !session->end && !session->cancel) {
            pthread_cond_wait(&session->cond, &session->mtx);
        }
        if (!session->chunks.empty()) {
            pcm.swap(session->chunks.front());
            session->chunks.pop_front();
        }
        end = session->end;
        cancel = session->cancel;
        pthread_mutex_unlock(&session->mtx);

        if (cancel) {
            voice_asr_stream_abort(asr);
            session->status = -1;
            session->text = "cancelled";
            break;
        }
        if (!pcm.empty() && voice_asr_stream_send(asr, pcm.data(), pcm.size()) != 0) {
            voice_asr_stream_abort(asr);
            session->status = -1;
            session->text = "ASR send failed";
            break;
        }
        if (end) {
            char text[512] = { 0 };
            if (voice_asr_stream_finish(asr, text, sizeof(text)) == 0) {
                session->status = 1;
                session->text = text;
            } else {
                session->status = -1;
                session->text = "ASR failed";
            }
            break;
        }
    }
    uv_async_send(&session->async);
    return nullptr;
}

AsrSession* asrFor(const std::vector<uint8_t>& ext, bool create, FeatureInstanceHandle feature)
{
    const std::string id = hexBytes(ext, 0, 4);
    for (AsrSession* session : s_asr) {
        if (session->connId == id) {
            return session;
        }
    }
    if (!create) {
        return nullptr;
    }
    std::string localTopic = localTopicFor(ext);
    if (localTopic.empty()) {
        return nullptr;
    }
    uv_loop_t* loop = FeatureGetUVLoop(FeatureGetManagerHandleFromInstance(feature));
    AsrSession* session = new AsrSession();
    session->feature = FeatureDupInstanceHandle(feature);
    session->connBytes.assign(ext.begin(), ext.begin() + 4);
    session->connId = id;
    session->localTopic = localTopic;
    uv_async_init(loop, &session->async, asr_result);
    session->async.data = session;

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, kAsrStack);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    if (pthread_create(&thread, &attr, asr_thread, session) != 0) {
        pthread_attr_destroy(&attr);
        FeatureFreeInstanceHandle(session->feature);
        uv_close((uv_handle_t*)&session->async, close_asr);
        return nullptr;
    }
    pthread_attr_destroy(&attr);
    s_asr.push_back(session);
    FEATURE_LOG_INFO("[messagecenter] asr session %s opened", id.c_str());
    return session;
}

/* PhoneAgentProtocol audio from the watch: START/CHUNK/END/CANCEL. */
void handleAudioFrame(FeatureInstanceHandle feature, const std::vector<uint8_t>& ext)
{
    if (ext.size() < 10) {
        return;
    }
    const size_t len = ((size_t)ext[8] << 8) | ext[9];
    if (ext.size() < 10 + len || len == 0) {
        return;
    }
    const uint8_t type = ext[10];
    const uint8_t* payload = ext.data() + 10;
    const size_t payloadLen = len;

    switch (type) {
    case kMsgAudioStart:
        asrFor(ext, true, feature);
        break;
    case kMsgAudioChunk: {
        AsrSession* session = asrFor(ext, true, feature);
        if (!session || payloadLen < 3) {
            return;
        }
        size_t audioLen = ((size_t)payload[1] << 8) | payload[2];
        if (payloadLen < 3 + audioLen) {
            audioLen = payloadLen - 3;
        }
        pthread_mutex_lock(&session->mtx);
        session->chunks.emplace_back(payload + 3, payload + 3 + audioLen);
        pthread_cond_signal(&session->cond);
        pthread_mutex_unlock(&session->mtx);
        break;
    }
    case kMsgAudioEnd: {
        AsrSession* session = asrFor(ext, false, feature);
        if (session) {
            pthread_mutex_lock(&session->mtx);
            session->end = true;
            pthread_cond_signal(&session->cond);
            pthread_mutex_unlock(&session->mtx);
        }
        break;
    }
    case kMsgCancel: {
        AsrSession* session = asrFor(ext, false, feature);
        if (session) {
            pthread_mutex_lock(&session->mtx);
            session->cancel = true;
            pthread_cond_signal(&session->cond);
            pthread_mutex_unlock(&session->mtx);
        }
        break;
    }
    default:
        break;
    }
}

/* Emulate the phone for one frame published on the server topic. */
void handleServerFrame(FeatureInstanceHandle feature, const std::vector<uint8_t>& base,
    const std::vector<uint8_t>& ext)
{
    if (base.empty() || ext.size() < 4) {
        return;
    }
    std::vector<uint8_t> connBytes(ext.begin(), ext.begin() + 4);
    switch (base[0]) {
    case kCodeConnect: {
        /* connId(4) seq(4) str8(deviceId) */
        if (ext.size() < 9) {
            return;
        }
        size_t len = ext[8];
        if (ext.size() < 9 + len) {
            return;
        }
        std::string deviceId(ext.begin() + 9, ext.begin() + 9 + len);
        Connection conn;
        conn.connId = hexBytes(ext, 0, 4);
        conn.localTopic = std::string(kTopicStreamPrefix) + deviceId;
        for (const Connection& existing : s_conns) {
            if (existing.connId == conn.connId) {
                return;
            }
        }
        s_conns.push_back(conn);
        FEATURE_LOG_INFO("[messagecenter] lyra connect from %s, connId=%s", deviceId.c_str(),
            conn.connId.c_str());
        std::vector<uint8_t> body = connBytes;
        body.insert(body.end(), ext.begin() + 4, ext.begin() + 8);
        schedule(feature, conn.localTopic, { kCodeConnectAck }, body);
        break;
    }
    case kCodeHeartbeat: {
        /* connId(4) ts(8) */
        if (ext.size() < 12) {
            return;
        }
        std::vector<uint8_t> body = connBytes;
        body.insert(body.end(), ext.begin() + 4, ext.begin() + 12);
        schedule(feature, localTopicFor(ext), { kCodeHeartbeatAck }, body);
        break;
    }
    case kCodeClose: {
        std::string topic = localTopicFor(ext);
        for (auto it = s_conns.begin(); it != s_conns.end(); ++it) {
            if (it->connId == hexBytes(ext, 0, 4)) {
                s_conns.erase(it);
                break;
            }
        }
        schedule(feature, topic, { kCodeCloseAck }, connBytes);
        break;
    }
    case kCodeData:
        handleAudioFrame(feature, ext);
        break;
    default:
        FEATURE_LOG_INFO("[messagecenter] unhandled lyra frame 0x%02x", base[0]);
        break;
    }
}

void removeSubscriptions(FeatureInstanceHandle owner, const char* topic)
{
    for (auto it = s_subs.begin(); it != s_subs.end();) {
        if (it->owner == owner && (!topic || it->topic == topic)) {
            FeatureRemoveCallback(it->handle, it->listener);
            FeatureFreeInstanceHandle(it->handle);
            it = s_subs.erase(it);
        } else {
            ++it;
        }
    }
}

} // namespace

void system_internal_messagecenter_wrap_publish(FeatureInstanceHandle feature, AppendData adata,
    system_internal_messagecenter_PublishParam* param)
{
    const std::string topic = param->topic ? param->topic : "";
    std::vector<uint8_t> base;
    std::vector<uint8_t> ext;
    if (param->data) {
        ft_context_ref ctx = FeatureGetContext(feature);
        if (ctx && param->data->basedata) {
            size_t len = 0;
            uint8_t* bytes = ft_to_buffer(ctx, &len, *param->data->basedata);
            if (bytes && len) {
                base.assign(bytes, bytes + len);
            }
        }
        if (ctx && param->data->extenddata) {
            size_t len = 0;
            uint8_t* bytes = ft_to_buffer(ctx, &len, *param->data->extenddata);
            if (bytes && len) {
                ext.assign(bytes, bytes + len);
            }
        }
    }

    /* Plain bus: hand the frame to every subscriber of the topic. */
    deliver(topic, base.data(), base.size(), ext.data(), ext.size(), "");

    /* Phone emulation for the Lyra handshake and the audio stream. */
    if (topic == kTopicDeviceQuery) {
        std::string json = std::string("{\"type\":\"device_found\",\"deviceId\":\"")
            + kServerDeviceId + "\"}";
        schedule(feature, kTopicDeviceFound, { kCodeDeviceFound },
            std::vector<uint8_t>(json.begin(), json.end()));
    } else if (topic == serverTopic()) {
        handleServerFrame(feature, base, ext);
    }

    if (valid(feature, param->success)) {
        system_internal_messagecenter_succ_cb_invoke(feature, param->success);
    }
    if (param->success) {
        FeatureRemoveCallback(feature, param->success);
    }
    if (param->fail) {
        FeatureRemoveCallback(feature, param->fail);
    }
}

void system_internal_messagecenter_wrap_subscribe(FeatureInstanceHandle feature, AppendData adata,
    system_internal_messagecenter_SubscribeParam* param)
{
    Subscription sub;
    sub.topic = param->topic ? param->topic : "";
    sub.owner = feature;
    sub.handle = FeatureDupInstanceHandle(feature);
    sub.listener = param->listener;
    s_subs.push_back(sub);
    FEATURE_LOG_INFO("[messagecenter] subscribe %s", sub.topic.c_str());

    if (valid(feature, param->success)) {
        system_internal_messagecenter_succ_cb_invoke(feature, param->success);
    }
    if (param->success) {
        FeatureRemoveCallback(feature, param->success);
    }
    if (param->fail) {
        FeatureRemoveCallback(feature, param->fail);
    }
}

void system_internal_messagecenter_wrap_unsubscribe(FeatureInstanceHandle feature, AppendData adata,
    system_internal_messagecenter_UnsubscribeParam* param)
{
    removeSubscriptions(feature, param->topic ? param->topic : "");

    if (valid(feature, param->success)) {
        system_internal_messagecenter_succ_cb_invoke(feature, param->success);
    }
    if (param->success) {
        FeatureRemoveCallback(feature, param->success);
    }
    if (param->fail) {
        FeatureRemoveCallback(feature, param->fail);
    }
}

void system_internal_messagecenter_onRegister(const char* feature_name)
{
    (void)feature_name;
}

void system_internal_messagecenter_onCreate(FeatureRuntimeContext ctx, FeatureProtoHandle handle)
{
    (void)ctx;
    (void)handle;
}

void system_internal_messagecenter_onRequired(FeatureRuntimeContext ctx, FeatureInstanceHandle handle)
{
    (void)ctx;
    (void)handle;
}

void system_internal_messagecenter_onDetached(FeatureRuntimeContext ctx, FeatureInstanceHandle handle)
{
    (void)ctx;
    removeSubscriptions(handle, nullptr);
}

void system_internal_messagecenter_onDestroy(FeatureRuntimeContext ctx, FeatureProtoHandle handle)
{
    (void)ctx;
    (void)handle;
}

void system_internal_messagecenter_onUnregister(const char* feature_name)
{
    (void)feature_name;
}
