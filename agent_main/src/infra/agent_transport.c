/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* Transports for the llm_route and proto_adapter components.
 *
 * Path selection follows watch_agent llm_proxy.c: LLM endpoints on port 443
 * use TLS, through the HTTP proxy when one is configured; other ports use
 * plain HTTP. vela_tls returns the whole body in one buffer, which is then
 * handed to the component as a single body chunk. */

#include "infra/agent_transport.h"
#include "core/message_bus.h"
#include "infra/http_proxy.h"
#include "infra/vela_tls.h"
#include "agent_compat.h"
#include "agent_config.h"

#ifdef CONFIG_AGENT_MAIN_NET_RPMSG
#include "network/network_manager.h"
#endif

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <syslog.h>
#include <unistd.h>

static const char* TAG = "agent_transport";

#define MAX_HEADERS        8
#define PROTO_RESP_BUF_SIZE (64 * 1024)

/* ── Header block → vela_header_t[] ──────────────────────────── */

typedef struct {
    char          storage[768];
    vela_header_t list[MAX_HEADERS + 1];
} header_set_t;

/* Splits "Name: value\r\n..." into a NULL-terminated vela_header_t array.
 * skip_content_type drops Content-Type for vela_http_post_json, which adds
 * its own. */
static void parse_headers(const char* block, header_set_t* hs,
                          bool skip_content_type)
{
    int n = 0;
    hs->storage[0] = '\0';
    if (block) {
        snprintf(hs->storage, sizeof(hs->storage), "%s", block);
    }

    char* line = hs->storage;
    while (line && *line && n < MAX_HEADERS) {
        char* end = strstr(line, "\r\n");
        if (end) {
            *end = '\0';
        }
        char* colon = strchr(line, ':');
        if (colon) {
            *colon = '\0';
            char* value = colon + 1;
            while (*value == ' ') {
                value++;
            }
            if (!(skip_content_type && strcasecmp(line, "Content-Type") == 0)) {
                hs->list[n].name = line;
                hs->list[n].value = value;
                n++;
            }
        }
        line = end ? end + 2 : NULL;
    }
    hs->list[n].name = NULL;
    hs->list[n].value = NULL;
}

/* ── Direct and proxied requests ─────────────────────────────── */

typedef void (*body_fn)(const char* data, size_t len, void* ctx);

static int direct_request(const char* host, const char* port, bool use_tls,
                          const char* method, const char* path,
                          const char* headers, const char* body,
                          size_t body_len, size_t cap, body_fn on_body,
                          void* ctx, vela_header_cb on_header,
                          void* header_ctx)
{
    char* buf = malloc(cap);
    if (!buf) {
        return VELA_TLS_ERR_OVERFLOW;
    }
    buf[0] = '\0';

    header_set_t hs;
    int status;
    size_t got = 0;

    if (use_tls) {
        parse_headers(headers, &hs, false);
        status = vela_https_request_ex(host, port, method, path, hs.list,
                                       body, body_len, buf, cap, &got,
                                       on_header, header_ctx);
    } else if (strcmp(method, "POST") == 0) {
        parse_headers(headers, &hs, true);
        status = vela_http_post_json_ex(host, port, path, hs.list,
                                        body ? body : "", buf, cap,
                                        on_header, header_ctx);
        got = strlen(buf);
    } else {
        syslog(LOG_ERR, "[%s] plain HTTP %s not supported (%s%s)\n",
               TAG, method, host, path);
        status = VELA_TLS_ERR_CONNECT;
    }

    if (status >= 0) {
        if (got + 1 >= cap) {
            syslog(LOG_WARNING, "[%s] response from %s filled %zu bytes, "
                   "likely truncated\n", TAG, host, cap);
        }
        if (got > 0) {
            on_body(buf, got, ctx);
        }
    }
    free(buf);
    return status;
}

static int proxy_request(const char* host, const char* port,
                         const char* path, const char* headers,
                         const char* body, size_t body_len, size_t cap,
                         body_fn on_body, void* ctx)
{
    int nport = atoi(port);
    proxy_conn_t* conn = proxy_conn_open(host, nport > 0 ? nport : 443,
                                         30000);
    if (!conn) {
        return VELA_TLS_ERR_CONNECT;
    }

    char head[1024];
    int hlen = snprintf(head, sizeof(head),
                        "POST %s HTTP/1.1\r\n"
                        "Host: %s\r\n"
                        "%s"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n\r\n",
                        path, host, headers ? headers : "", body_len);
    if (hlen <= 0 || hlen >= (int)sizeof(head)
        || proxy_conn_write(conn, head, hlen) < 0
        || proxy_conn_write(conn, body, (int)body_len) < 0) {
        proxy_conn_close(conn);
        return VELA_TLS_ERR_WRITE;
    }

    char* raw = malloc(cap);
    if (!raw) {
        proxy_conn_close(conn);
        return VELA_TLS_ERR_OVERFLOW;
    }
    size_t len = 0;
    while (len + 1 < cap) {
        int n = proxy_conn_read(conn, raw + len, (int)(cap - 1 - len),
                                120000);
        if (n <= 0) {
            break;
        }
        len += (size_t)n;
    }
    raw[len] = '\0';
    proxy_conn_close(conn);

    int status = 0;
    if (len > 5 && strncmp(raw, "HTTP/", 5) == 0) {
        const char* sp = strchr(raw, ' ');
        if (sp) {
            status = atoi(sp + 1);
        }
    }
    char* bstart = strstr(raw, "\r\n\r\n");
    if (bstart) {
        bstart += 4;
        size_t blen = len - (size_t)(bstart - raw);
        if (blen > 0) {
            on_body(bstart, blen, ctx);
        }
    }
    free(raw);
    return status > 0 ? status : VELA_TLS_ERR_READ;
}

/* ── LLM transport ───────────────────────────────────────────── */

static int llm_once(const char* host, const char* port, const char* path,
                    const char* headers, const char* body, size_t body_len,
                    llm_body_chunk_fn on_body, void* ctx)
{
    bool use_tls = strcmp(port, "443") == 0;

    /* The proxy CONNECTs and then speaks TLS, so it cannot carry plain
     * HTTP endpoints; those are reachable directly anyway. */
    if (use_tls && http_proxy_is_enabled()) {
        return proxy_request(host, port, path, headers, body, body_len,
                             AGENT_LLM_STREAM_BUF_SIZE, on_body, ctx);
    }
    return direct_request(host, port, use_tls, "POST", path, headers, body,
                          body_len, AGENT_LLM_STREAM_BUF_SIZE, on_body, ctx,
                          NULL, NULL);
}

static int llm_request(const char* host, const char* port, const char* path,
                       const char* headers, const char* body, size_t body_len,
                       llm_body_chunk_fn on_body, void* ctx, void* user)
{
    (void)user;
#ifdef CONFIG_AGENT_MAIN_NET_RPMSG
    int retry_max = network_get_retry_max();
    int retry_base = network_get_retry_base_sec();

    for (int attempt = 0; attempt <= retry_max; attempt++) {
        if (attempt > 0) {
            if (network_get_state() != NET_STATE_CONNECTED) {
                syslog(LOG_WARNING, "[%s] Network down, skip retry %d\n",
                       TAG, attempt);
                break;
            }
            int delay = retry_base * (1 << (attempt - 1));
            syslog(LOG_INFO, "[%s] Retry %d/%d after %ds\n", TAG, attempt,
                   retry_max, delay);
            sleep(delay);
        }

        int status = llm_once(host, port, path, headers, body, body_len,
                              on_body, ctx);
        if (status >= 0) {
            return status;
        }
        syslog(LOG_WARNING, "[%s] HTTP call failed (attempt %d/%d)\n", TAG,
               attempt + 1, retry_max + 1);
    }

    syslog(LOG_ERR, "[%s] All %d retries failed\n", TAG, retry_max + 1);
    agent_msg_t notify;
    memset(&notify, 0, sizeof(notify));
    strncpy(notify.channel, "cli", sizeof(notify.channel) - 1);
    notify.content = strdup("网络请求失败，请检查蓝牙连接");
    if (notify.content && message_bus_push_outbound(&notify) != OK) {
        free(notify.content);
    }
    return VELA_TLS_ERR_CONNECT;
#else
    return llm_once(host, port, path, headers, body, body_len, on_body, ctx);
#endif
}

static const llm_transport_t s_llm_transport = {
    .request = llm_request,
};

const llm_transport_t* agent_llm_transport(void)
{
    return &s_llm_transport;
}

/* ── Protocol transport (MCP / A2A) ──────────────────────────── */

static int proto_request_ex(const char* host, const char* port, bool use_tls,
                            const char* path, const char* method,
                            const char* headers, const char* body,
                            size_t body_len, proto_body_chunk_fn on_body,
                            void* ctx, proto_header_fn on_header,
                            void* header_ctx, void* user)
{
    (void)user;
    return direct_request(host, port, use_tls, method, path, headers, body,
                          body_len, PROTO_RESP_BUF_SIZE, on_body, ctx,
                          on_header, header_ctx);
}

static int proto_request(const char* host, const char* port, bool use_tls,
                         const char* path, const char* method,
                         const char* headers, const char* body,
                         size_t body_len, proto_body_chunk_fn on_body,
                         void* ctx, void* user)
{
    return proto_request_ex(host, port, use_tls, path, method, headers, body,
                            body_len, on_body, ctx, NULL, NULL, user);
}

static const proto_transport_t s_proto_transport = {
    .request = proto_request,
    .request_ex = proto_request_ex,
};

const proto_transport_t* agent_proto_transport(void)
{
    return &s_proto_transport;
}

static pthread_once_t s_proto_once = PTHREAD_ONCE_INIT;
static int s_proto_rc = -1;

static void proto_init_once(void)
{
    s_proto_rc = proto_adapter_init(&s_proto_transport);
}

int agent_proto_client_init(void)
{
    pthread_once(&s_proto_once, proto_init_once);
    return s_proto_rc;
}
