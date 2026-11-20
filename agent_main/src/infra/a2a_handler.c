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

/* A2A / MCP server and A2A client with the watch_agent API, on proto_adapter.
 *
 * The component parses requests and writes responses; this file supplies
 * the handler: A2A requests go to the agent loop through message_bus (as
 * in watch_agent), MCP tools/call runs tool_registry directly, and the
 * capability list is the tool registry. */

#include "infra/a2a_handler.h"
#include "core/message_bus.h"
#include "core/message_bus_tap.h"
#include "infra/agent_transport.h"
#include "tools/tool_registry.h"
#include "agent_compat.h"
#include "agent_config.h"

#include "cJSON.h"
#include "proto_adapter/proto_adapter.h"
#include "proto_adapter/proto_server.h"

#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>

static const char* TAG = "a2a";

#define A2A_DRAIN_TIMEOUT_SEC  120
#define A2A_DRAIN_MAX          4
#define A2A_TOOL_OUTPUT_SIZE   8192
#define A2A_CLIENT_OUTPUT_SIZE 8192

/* ── Agent invoke through message_bus ────────────────────────── */

typedef struct {
    sem_t sem;
    pthread_mutex_t lock;
    char channel[16];
    char* response;
    bool completed;
    bool timed_out;
} a2a_invoke_ctx_t;

static atomic_uint s_tap_counter;
static atomic_int s_drain_count;

static void a2a_tap_cb(const agent_msg_t* msg, void* cookie)
{
    a2a_invoke_ctx_t* ctx = (a2a_invoke_ctx_t*)cookie;
    if (!ctx) {
        return;
    }

    pthread_mutex_lock(&ctx->lock);
    if (ctx->completed) {
        pthread_mutex_unlock(&ctx->lock);
        return;
    }
    if (ctx->timed_out) {
        /* Late responses are drained, not returned. */
        ctx->completed = true;
    } else if (msg && msg->content) {
        free(ctx->response);
        ctx->response = strdup(msg->content);
    }
    pthread_mutex_unlock(&ctx->lock);
    sem_post(&ctx->sem);
}

static void free_invoke_ctx(a2a_invoke_ctx_t* ctx)
{
    free(ctx->response);
    sem_destroy(&ctx->sem);
    pthread_mutex_destroy(&ctx->lock);
    free(ctx);
}

static int timed_wait(sem_t* sem, int timeout_sec)
{
    struct timespec ts;
    timespec_deadline_sec(&ts, timeout_sec);
    int rc;
    do {
        rc = sem_timedwait(sem, &ts);
    } while (rc != 0 && errno == EINTR);
    return rc;
}

/* After a timeout the agent loop still holds the tap and will answer
 * later; this worker owns ctx until then so the callback never touches
 * freed memory. */
static void* a2a_drain_worker(void* arg)
{
    a2a_invoke_ctx_t* ctx = (a2a_invoke_ctx_t*)arg;
    int rc = timed_wait(&ctx->sem, A2A_DRAIN_TIMEOUT_SEC);

    mbus_tap_unregister(ctx->channel);
    pthread_mutex_lock(&ctx->lock);
    ctx->completed = true;
    pthread_mutex_unlock(&ctx->lock);

    syslog(rc == 0 ? LOG_INFO : LOG_WARNING, "[%s] %s for %s\n", TAG,
           rc == 0 ? "drained late response" : "drain timeout",
           ctx->channel);
    free_invoke_ctx(ctx);
    atomic_fetch_sub(&s_drain_count, 1);
    return NULL;
}

static int start_drain_worker(a2a_invoke_ctx_t* ctx)
{
    if (atomic_fetch_add(&s_drain_count, 1) >= A2A_DRAIN_MAX) {
        atomic_fetch_sub(&s_drain_count, 1);
        return -EAGAIN;
    }

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 16 * 1024);
    int rc = pthread_create(&tid, &attr, a2a_drain_worker, ctx);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        atomic_fetch_sub(&s_drain_count, 1);
    }
    return rc;
}

static char* invoke_agent_sync(const char* text, int timeout_sec)
{
    a2a_invoke_ctx_t* ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        return NULL;
    }
    sem_init(&ctx->sem, 0, 0);
    pthread_mutex_init(&ctx->lock, NULL);

    unsigned int id = atomic_fetch_add(&s_tap_counter, 1);
    snprintf(ctx->channel, sizeof(ctx->channel), "a2a_%06x", id & 0xffffff);

    if (mbus_tap_register(ctx->channel, a2a_tap_cb, ctx) != OK) {
        free_invoke_ctx(ctx);
        return NULL;
    }

    agent_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    strncpy(msg.channel, ctx->channel, sizeof(msg.channel) - 1);
    snprintf(msg.chat_id, sizeof(msg.chat_id), "%s", ctx->channel);
    msg.content = strdup(text);
    if (!msg.content || message_bus_push_inbound(&msg) != OK) {
        free(msg.content);
        mbus_tap_unregister(ctx->channel);
        free_invoke_ctx(ctx);
        return NULL;
    }

    char* result = NULL;
    if (timed_wait(&ctx->sem, timeout_sec) == 0) {
        pthread_mutex_lock(&ctx->lock);
        ctx->completed = true;
        result = ctx->response;
        ctx->response = NULL;
        pthread_mutex_unlock(&ctx->lock);
        mbus_tap_unregister(ctx->channel);
        free_invoke_ctx(ctx);
    } else {
        pthread_mutex_lock(&ctx->lock);
        ctx->timed_out = true;
        pthread_mutex_unlock(&ctx->lock);
        if (start_drain_worker(ctx) != 0) {
            syslog(LOG_WARNING, "[%s] no drain worker for %s\n", TAG,
                   ctx->channel);
            mbus_tap_unregister(ctx->channel);
            free_invoke_ctx(ctx);
        }
    }
    return result;
}

/* ── proto_server handler ────────────────────────────────────── */

static char* on_invoke(const char* skill_or_tool, const char* args_json,
                       int timeout_sec, void* user)
{
    (void)user;
    if (!skill_or_tool) {
        return NULL;
    }
    if (!args_json) {
        return invoke_agent_sync(skill_or_tool, timeout_sec);
    }

    /* Skill calls go through the agent, worded as watch_agent did. */
    size_t len = strlen(skill_or_tool) + strlen(args_json) + 32;
    char* text = malloc(len);
    if (!text) {
        return NULL;
    }
    if (strcmp(args_json, "{}") != 0) {
        snprintf(text, len, "Call tool %s with %s", skill_or_tool, args_json);
    } else {
        snprintf(text, len, "Call tool %s", skill_or_tool);
    }
    char* result = invoke_agent_sync(text, timeout_sec);
    free(text);
    return result;
}

static char* on_tool_call(const char* tool, const char* args_json,
                          bool* is_error, void* user)
{
    (void)user;
    char* out = calloc(1, A2A_TOOL_OUTPUT_SIZE);
    if (!out) {
        *is_error = true;
        return NULL;
    }
    int rc = tool_registry_execute(tool, args_json, out, A2A_TOOL_OUTPUT_SIZE);
    *is_error = rc != OK;
    return out;
}

static char* get_capabilities(void* user)
{
    (void)user;
    return tool_registry_get_tools_json();
}

static const proto_server_handler_t s_handler = {
    .on_invoke = on_invoke,
    .on_tool_call = on_tool_call,
    .get_capabilities = get_capabilities,
    .agent_name = AGENT_MAIN_PROGNAME,
    .description = "灵玑IoT设备上的 AI Agent",
    .device_id = AGENT_NODE_ID,
};

static pthread_once_t s_server_once = PTHREAD_ONCE_INIT;
static bool s_server_ok;

static void server_init_once(void)
{
    s_server_ok = proto_server_init(&s_handler) == 0;
    if (!s_server_ok) {
        syslog(LOG_ERR, "[%s] proto_server init failed\n", TAG);
    }
}

static bool server_ready(void)
{
    pthread_once(&s_server_once, server_init_once);
    return s_server_ok;
}

/* "POST /mcp " or "POST /mcp?..." — the MCP route. */
static bool is_mcp_request(const char* buf, int len)
{
    return len >= 10 && strncmp(buf, "POST /mcp", 9) == 0
           && (buf[9] == ' ' || buf[9] == '?');
}

bool a2a_try_handle(int fd, const char* buf, int buf_len)
{
    if (!buf || is_mcp_request(buf, buf_len) || !server_ready()) {
        return false;
    }
    return proto_server_try_handle(fd, buf, buf_len);
}

bool mcp_server_try_handle_http(int fd, const char* buf, int buf_len)
{
    if (!buf || !is_mcp_request(buf, buf_len) || !server_ready()) {
        return false;
    }
    return proto_server_try_handle(fd, buf, buf_len);
}

char* a2a_handle_invoke_json(const char* request_json, int timeout_sec)
{
    if (!server_ready()) {
        return NULL;
    }
    return proto_server_a2a_invoke_json(request_json, timeout_sec);
}

char* a2a_get_agent_card_json(void)
{
    if (!server_ready()) {
        return NULL;
    }
    return proto_server_agent_card_json();
}

/* ── Client ──────────────────────────────────────────────────── */

/* Each call registers a short-lived endpoint so host:port need no prior
 * setup, matching the old stateless API. */
static int add_temp_endpoint(const char* host, const char* port, char* name,
                             size_t name_size)
{
    if (agent_proto_client_init() != 0) {
        return -1;
    }
    unsigned int id = atomic_fetch_add(&s_tap_counter, 1);
    snprintf(name, name_size, "a2a_cli_%u", id);

    proto_endpoint_t ep;
    memset(&ep, 0, sizeof(ep));
    ep.kind = PROTO_A2A;
    snprintf(ep.name, sizeof(ep.name), "%s", name);
    snprintf(ep.endpoint, sizeof(ep.endpoint), "%s:%s", host, port);
    return proto_adapter_add(&ep);
}

char* a2a_client_discover(const char* host, const char* port)
{
    if (!host || !port) {
        return NULL;
    }
    char name[32];
    if (add_temp_endpoint(host, port, name, sizeof(name)) != 0) {
        return NULL;
    }

    /* discover_tools covers every endpoint; keep this one's skills. */
    char* all = proto_adapter_discover_tools();
    proto_adapter_remove(name);

    cJSON* arr = all ? cJSON_Parse(all) : NULL;
    free(all);
    if (!cJSON_IsArray(arr)) {
        cJSON_Delete(arr);
        syslog(LOG_ERR, "[%s] discover %s:%s failed\n", TAG, host, port);
        return NULL;
    }

    size_t plen = strlen(name);
    for (int i = cJSON_GetArraySize(arr) - 1; i >= 0; i--) {
        cJSON* nm = cJSON_GetObjectItem(cJSON_GetArrayItem(arr, i), "name");
        if (!cJSON_IsString(nm) || strncmp(nm->valuestring, name, plen) != 0
            || nm->valuestring[plen] != '.') {
            cJSON_DeleteItemFromArray(arr, i);
        } else {
            char bare[128];
            snprintf(bare, sizeof(bare), "%s", nm->valuestring + plen + 1);
            cJSON_SetValuestring(nm, bare);
        }
    }

    cJSON* card = cJSON_CreateObject();
    if (card) {
        cJSON_AddItemToObject(card, "skills", arr);
        arr = NULL;
    }
    cJSON_Delete(arr);
    char* json = card ? cJSON_PrintUnformatted(card) : NULL;
    cJSON_Delete(card);
    return json;
}

char* a2a_client_invoke(const char* host, const char* port,
                        const char* skill_id, const char* args_json)
{
    if (!host || !port || !skill_id) {
        return NULL;
    }
    char name[32];
    if (add_temp_endpoint(host, port, name, sizeof(name)) != 0) {
        return NULL;
    }

    char full[160];
    snprintf(full, sizeof(full), "%s.%s", name, skill_id);
    char* out = malloc(A2A_CLIENT_OUTPUT_SIZE);
    int rc = out ? proto_adapter_invoke(full, args_json ? args_json : "{}",
                                        out, A2A_CLIENT_OUTPUT_SIZE)
                 : -1;
    proto_adapter_remove(name);

    if (rc != 0) {
        syslog(LOG_ERR, "[%s] invoke %s:%s/%s failed\n", TAG, host, port,
               skill_id);
        free(out);
        return NULL;
    }
    return out;
}

int a2a_client_health(const char* host, const char* port)
{
    if (!host || !port) {
        return -EINVAL;
    }
    char name[32];
    if (add_temp_endpoint(host, port, name, sizeof(name)) != 0) {
        return -EIO;
    }
    int rc = proto_adapter_health(name);
    proto_adapter_remove(name);
    return rc == 0 ? 0 : -EIO;
}
