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

/*
 * This file contains code derived from MimiClaw (https://github.com/memovai/mimiclaw)
 * Copyright (c) 2026 Ziboyan Wang, licensed under the MIT License.
 * See NOTICE file for the original MIT License terms.
 */

/* llm_route facade: handle-based async infer() over an injected transport.
 *
 * Threading model (spec §2.3): llm_route_infer() reserves a handle from a
 * static pool and starts a worker thread. The worker selects a backend,
 * builds the request body, drives the injected blocking HTTP transport
 * (accumulating the response body via the transport's on_body_chunk), then
 * parses the result and delivers it through on_chunk, ending with done=true.
 * cancel() is cooperative; join() waits for the worker and frees the handle. */


#include "llm_route/llm_route.h"
#include "llm_route_internal.h"

#include "cJSON.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TAG "llm_route"

#define MAX_INFLIGHT LLM_ROUTE_MAX_INFLIGHT

#ifdef CONFIG_LLM_ROUTE_WORKER_STACKSIZE
#define WORKER_STACKSIZE CONFIG_LLM_ROUTE_WORKER_STACKSIZE
#else
#define WORKER_STACKSIZE 8192
#endif

#define MAX_RESP_SIZE LLM_ROUTE_MAX_RESP_SIZE

#ifdef CONFIG_LLM_ROUTE_RATE_LIMIT_RETRIES
#define RATE_LIMIT_RETRIES CONFIG_LLM_ROUTE_RATE_LIMIT_RETRIES
#else
#define RATE_LIMIT_RETRIES 3
#endif

#ifdef CONFIG_LLM_ROUTE_RETRY_BASE_MS
#define RETRY_BASE_MS CONFIG_LLM_ROUTE_RETRY_BASE_MS
#else
#define RETRY_BASE_MS 2000
#endif

#define ERROR_DETAIL_MAX 300

/* Stands in for the data URI while the body is built with cJSON, so the
 * base64 image is written once, straight into the final buffer. */
#define IMAGE_PLACEHOLDER "@@LLM_ROUTE_IMAGE@@"

/* ── Handle ──────────────────────────────────────────────────── */

struct llm_infer_handle_s {
    bool            in_use;
    agent_os_thread_t worker;
    bool            worker_started;
    atomic_bool     cancel;

    /* Request snapshot owned by the handle while the worker runs. */
    char*           system_prompt;
    char*           messages_json;
    char*           tools_json;
    char*           prompt;
    char*           image_mime;
    const unsigned char* image; /* borrowed, see llm_request_t */
    size_t          image_len;
    llm_budget_t    budget;
    int             forced_backend; /* -1 = select */
    bool            has_inline;     /* use inline_backend, no metrics */
    llm_backend_t   inline_backend;

    llm_on_chunk_fn on_chunk;
    void*           user;

    int             failovers;
    bool            finished;  /* worker done; guarded by g_pool_lock */
    bool            detached;  /* worker frees the handle; same lock */
};

static struct llm_infer_handle_s g_handles[MAX_INFLIGHT];
static agent_os_mutex_t g_pool_lock = AGENT_OS_MUTEX_INITIALIZER;

#ifdef CONFIG_LLM_ROUTE_WORKER_POOL
/* One resident worker per handle slot: slot i is always served by worker
 * i, so no task is created per inference. The semaphores live outside
 * the handles because handle_release() wipes them. */
static agent_os_thread_t g_workers[MAX_INFLIGHT];
static agent_os_sem_t    g_go[MAX_INFLIGHT];
static agent_os_sem_t    g_done[MAX_INFLIGHT];
static bool              g_pool_up;
static volatile bool     g_pool_stop;

static void* pool_worker(void* arg);
#endif

/* ── Init / deinit ───────────────────────────────────────────── */

int llm_route_init(const llm_route_config_t* cfg)
{
    if (!cfg || !cfg->transport.request) {
        /* A transport is mandatory: the component never links TLS itself. */
        return -1;
    }
    memset(g_handles, 0, sizeof(g_handles));
    llm_route_policy_reset();
#ifdef CONFIG_LLM_ROUTE_WORKER_POOL
    if (!g_pool_up) {
        g_pool_stop = false;
        for (int i = 0; i < MAX_INFLIGHT; i++) {
            agent_os_sem_init(&g_go[i], 0);
            agent_os_sem_init(&g_done[i], 0);
            if (agent_os_thread_create(&g_workers[i], "llm_route",
                                       WORKER_STACKSIZE, pool_worker,
                                       (void*)(intptr_t)i) != 0) {
                syslog(LOG_ERR, "[%s] pool worker %d create failed\n", TAG,
                       i);
                return -1;
            }
        }
        g_pool_up = true;
    }
#endif
    return llm_router_core_init(cfg);
}

void llm_route_deinit(void)
{
#ifdef CONFIG_LLM_ROUTE_WORKER_POOL
    if (g_pool_up) {
        g_pool_stop = true;
        for (int i = 0; i < MAX_INFLIGHT; i++) {
            agent_os_sem_post(&g_go[i]);
        }
        for (int i = 0; i < MAX_INFLIGHT; i++) {
            agent_os_thread_join(g_workers[i]);
            agent_os_sem_destroy(&g_go[i]);
            agent_os_sem_destroy(&g_done[i]);
        }
        g_pool_up = false;
    }
#endif
    llm_router_core_deinit();
}

/* ── Helpers ─────────────────────────────────────────────────── */

static char* dup_or_null(const char* s)
{
    if (!s) {
        return NULL;
    }
    size_t n = strlen(s) + 1;
    char* p = malloc(n);
    if (p) {
        memcpy(p, s, n);
    }
    return p;
}

static void handle_release(struct llm_infer_handle_s* h)
{
    free(h->system_prompt);
    free(h->messages_json);
    free(h->tools_json);
    free(h->prompt);
    free(h->image_mime);
    agent_os_mutex_lock(&g_pool_lock);
    memset(h, 0, sizeof(*h));
    agent_os_mutex_unlock(&g_pool_lock);
}

static uint32_t now_ms(void)
{
    return agent_os_ms();
}

static bool sleep_cancellable(struct llm_infer_handle_s* h, uint32_t ms)
{
    while (ms > 0 && !atomic_load(&h->cancel)) {
        uint32_t step = ms < 50 ? ms : 50;
        agent_os_sleep_ms(step);
        ms -= step;
    }
    return !atomic_load(&h->cancel);
}

static void deliver(struct llm_infer_handle_s* h, llm_chunk_t* chunk)
{
    if (h->on_chunk) {
        h->on_chunk(chunk, h->user);
    }
}

static void finish_error(struct llm_infer_handle_s* h, int backend,
                         int http_status, const char* detail)
{
    llm_chunk_t chunk;
    memset(&chunk, 0, sizeof(chunk));
    chunk.done = true;
    chunk.stop_reason = -1;
    chunk.backend = backend;
    chunk.failovers = h->failovers;
    chunk.http_status = http_status;
    chunk.error_detail = detail;
    deliver(h, &chunk);
}

/* ── Request building ────────────────────────────────────────── */

/* Newer OpenAI-compatible endpoints reject max_tokens. */
static bool host_wants_max_completion(const char* host)
{
    return strstr(host, "openai.com") || strstr(host, "openrouter.ai")
           || strstr(host, "xiaomimimo.com");
}

/* Multi-provider gateways (OpenRouter) need the full "provider/model" id;
 * single-vendor APIs want only the part after the slash. */
static const char* model_for_api(const char* model, const char* host)
{
    if (strstr(host, "openrouter.ai")) {
        return model;
    }
    const char* slash = strchr(model, '/');
    return slash ? slash + 1 : model;
}

static const char* safe_mime(const char* mime)
{
    if (!mime || !mime[0] || strlen(mime) > 40) {
        return "image/jpeg";
    }
    for (const char* p = mime; *p; p++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
              || (c >= '0' && c <= '9') || c == '/' || c == '+'
              || c == '.' || c == '-')) {
            return "image/jpeg";
        }
    }
    return mime;
}

/* Replace the image placeholder with the data URI, encoding base64
 * directly into the final body. Frees json. */
static char* splice_image(char* json, const struct llm_infer_handle_s* h,
                          size_t* out_len)
{
    static const char needle[] = "\"url\":\"" IMAGE_PLACEHOLDER "\"";
    char* at = strstr(json, needle);
    if (!at) {
        free(json);
        return NULL;
    }

    char prefix[64];
    int plen = snprintf(prefix, sizeof(prefix), "data:%s;base64,",
                        safe_mime(h->image_mime));
    size_t head = (size_t)(at - json) + strlen("\"url\":\"");
    const char* tail = at + strlen(needle) - 1; /* closing quote onward */
    size_t tail_len = strlen(tail);
    size_t b64_len = llm_route_b64_encode(h->image, h->image_len, NULL);
    size_t total = head + (size_t)plen + b64_len + tail_len;

    char* body = malloc(total + 1);
    if (!body) {
        free(json);
        return NULL;
    }
    memcpy(body, json, head);
    memcpy(body + head, prefix, (size_t)plen);
    llm_route_b64_encode(h->image, h->image_len, body + head + plen);
    memcpy(body + head + plen + b64_len, tail, tail_len + 1);
    free(json);

    *out_len = total;
    return body;
}

static char* build_request_body(const struct llm_infer_handle_s* h,
                                const llm_backend_t* b, cJSON** name_map,
                                bool* tools_sent, size_t* out_len)
{
    cJSON* root = cJSON_CreateObject();
    if (!root) {
        return NULL;
    }
    cJSON_AddStringToObject(root, "model", model_for_api(b->model, b->host));

    uint32_t limit = h->budget.max_output_tokens
        ? h->budget.max_output_tokens : b->max_tokens;
    if (limit > 0) {
        bool completion = b->max_tokens_field == LLM_MAXTOK_MAX_COMPLETION_TOKENS
            || (b->max_tokens_field == LLM_MAXTOK_AUTO
                && host_wants_max_completion(b->host));
        cJSON_AddNumberToObject(root, completion ? "max_completion_tokens"
                                                 : "max_tokens",
                                (double)limit);
    }

    cJSON* messages = cJSON_AddArrayToObject(root, "messages");
    bool has_sys = h->system_prompt && h->system_prompt[0];
    bool has_tier = b->tier_prompt[0] != '\0';
    if (has_sys || has_tier) {
        char* content = NULL;
        if (has_sys && has_tier) {
            size_t n = strlen(h->system_prompt) + strlen(b->tier_prompt) + 3;
            content = malloc(n);
            if (content) {
                snprintf(content, n, "%s\n\n%s", h->system_prompt,
                         b->tier_prompt);
            }
        }
        cJSON* sys = cJSON_CreateObject();
        cJSON_AddStringToObject(sys, "role", "system");
        cJSON_AddStringToObject(sys, "content",
                                content ? content
                                        : has_sys ? h->system_prompt
                                                  : b->tier_prompt);
        cJSON_AddItemToArray(messages, sys);
        free(content);
    }

    if (h->messages_json && h->messages_json[0]) {
        cJSON* history = cJSON_Parse(h->messages_json);
        cJSON* it = NULL;
        cJSON_ArrayForEach(it, history) {
            cJSON_AddItemToArray(messages, cJSON_Duplicate(it, true));
        }
        cJSON_Delete(history);
    }

    if (h->image) {
        cJSON* user = cJSON_CreateObject();
        cJSON_AddStringToObject(user, "role", "user");
        cJSON* content = cJSON_AddArrayToObject(user, "content");
        cJSON* text = cJSON_CreateObject();
        cJSON_AddStringToObject(text, "type", "text");
        cJSON_AddStringToObject(text, "text", h->prompt ? h->prompt : "");
        cJSON_AddItemToArray(content, text);
        cJSON* img = cJSON_CreateObject();
        cJSON_AddStringToObject(img, "type", "image_url");
        cJSON* url = cJSON_AddObjectToObject(img, "image_url");
        cJSON_AddStringToObject(url, "url", IMAGE_PLACEHOLDER);
        cJSON_AddItemToArray(content, img);
        cJSON_AddItemToArray(messages, user);
    }

    cJSON* tools = llm_parse_build_tools(h->tools_json, name_map);
    *tools_sent = tools != NULL;
    if (tools) {
        cJSON_AddItemToObject(root, "tools", tools);
    }

    char* json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) {
        return NULL;
    }
    if (!h->image) {
        *out_len = strlen(json);
        return json;
    }
    return splice_image(json, h, out_len);
}

static void build_headers(const llm_backend_t* b, char* buf, size_t size)
{
    int n = snprintf(buf, size,
                     "Content-Type: application/json\r\n"
                     "Authorization: Bearer %s\r\n", b->api_key);
    const char* slash = strchr(b->model, '/');
    if (slash && n > 0 && (size_t)n < size) {
        snprintf(buf + n, size - (size_t)n, "X-Model-Provider-Id: %.*s\r\n",
                 (int)(slash - b->model), b->model);
    }
}

/* ── Transport body sink ─────────────────────────────────────── */

typedef struct {
    resp_buf_t rb;
    bool       overflow;
} sink_t;

static void body_sink(const char* data, size_t len, void* ctx)
{
    sink_t* s = (sink_t*)ctx;
    if (s->overflow) {
        return;
    }
    if (s->rb.len + len > MAX_RESP_SIZE
        || llm_route_resp_buf_append(&s->rb, data, len) != 0) {
        s->overflow = true;
    }
}

/* ── Worker ──────────────────────────────────────────────────── */

/* Failures another backend may not share. Response-too-large and client
 * errors other than a context-window overflow would repeat anywhere. */
static bool failover_eligible(int status, const char* reason)
{
    if (status == 0) {
        return true;
    }
    if (status == 408 || status == 429 || status >= 500) {
        return true;
    }
    if (status >= 200 && status < 300) {
        return strcmp(reason, "invalid response") == 0;
    }
    if (status == 400 || status == 413) {
        return (agent_os_strcasestr(reason, "context")
                && (agent_os_strcasestr(reason, "length") || agent_os_strcasestr(reason, "window")
                    || agent_os_strcasestr(reason, "exceed")
                    || agent_os_strcasestr(reason, "maximum")
                    || agent_os_strcasestr(reason, "too long")))
               || agent_os_strcasestr(reason, "too many tokens")
               || agent_os_strcasestr(reason, "prompt is too long");
    }
    return false;
}

static void* worker_run(struct llm_infer_handle_s* h)
{
    llm_router_state_t* st = llm_router_state();

    if (atomic_load(&h->cancel)) {
        finish_error(h, -1, 0, "cancelled");
        return NULL;
    }

    const char* basis = h->messages_json ? h->messages_json : h->prompt;
    llm_complexity_t cx = basis
        ? llm_route_estimate_complexity(basis, strlen(basis))
        : LLM_COMPLEXITY_MEDIUM;
    int idx = h->forced_backend;
    if (!h->has_inline && idx < 0) {
        idx = llm_router_core_select(cx, h->budget.quality,
                                     h->budget.max_cost_tier,
                                     h->image != NULL);
    }
    uint32_t tried = 0;

attempt:;
    llm_backend_t b;
    if (h->has_inline) {
        b = h->inline_backend;
        idx = -1;
    } else if (idx < 0) {
        syslog(LOG_WARNING, "[%s] no backend available\n", TAG);
        finish_error(h, -1, 0, "no backend available");
        return NULL;
    } else if (llm_router_core_snapshot(idx, &b) != 0) {
        finish_error(h, idx, 0, "backend not configured");
        return NULL;
    }

    cJSON* name_map = NULL;
    bool tools_sent = false;
    size_t body_len = 0;
    char* body = build_request_body(h, &b, &name_map, &tools_sent,
                                    &body_len);
    if (!body) {
        cJSON_Delete(name_map);
        finish_error(h, idx, 0, "request build failed");
        return NULL;
    }

    char headers[512];
    build_headers(&b, headers, sizeof(headers));

    sink_t sink;
    memset(&sink, 0, sizeof(sink));
    if (llm_route_resp_buf_init(&sink.rb, 4096) != 0) {
        free(body);
        cJSON_Delete(name_map);
        finish_error(h, idx, 0, "out of memory");
        return NULL;
    }

    int status = 0;
    uint32_t latency = 0;
    for (int attempt = 0; !atomic_load(&h->cancel); attempt++) {
        sink.rb.len = 0;
        sink.rb.data[0] = '\0';
        sink.overflow = false;

        uint32_t t0 = now_ms();
        status = st->transport.request(b.host, b.port, b.path, headers,
                                       body, body_len, body_sink, &sink,
                                       st->transport.transport_user);
        latency = now_ms() - t0;

        if (status != 429 || attempt >= RATE_LIMIT_RETRIES) {
            break;
        }
        syslog(LOG_WARNING, "[%s] backend %d rate limited, retry %d/%d\n",
               TAG, idx, attempt + 1, RATE_LIMIT_RETRIES);
        if (!sleep_cancellable(h, (uint32_t)RETRY_BASE_MS << attempt)) {
            break;
        }
    }
    free(body);

    char detail[ERROR_DETAIL_MAX + 1];
    const char* reason = NULL;
    if (atomic_load(&h->cancel)) {
        reason = "cancelled";
    } else if (status < 0) {
        reason = "transport failed";
        status = 0;
    } else if (sink.overflow) {
        reason = "response too large";
    } else if (status < 200 || status >= 300) {
        snprintf(detail, sizeof(detail), "%s", sink.rb.data);
        reason = detail;
    }

    llm_parsed_t parsed;
    memset(&parsed, 0, sizeof(parsed));
    if (!reason && llm_parse_response(sink.rb.data, name_map, tools_sent,
                                      &parsed) != 0) {
        reason = "invalid response";
    }
    llm_route_resp_buf_free(&sink.rb);
    cJSON_Delete(name_map);

    if (reason) {
        if (!atomic_load(&h->cancel)) {
            if (idx >= 0) {
                llm_router_core_report_failure(idx);
            }
            syslog(LOG_ERR, "[%s] backend %d failed: HTTP %d %.120s\n",
                   TAG, idx, status, reason);
        }
        if (!atomic_load(&h->cancel) && !h->has_inline && idx >= 0
            && h->budget.allow_failover && failover_eligible(status, reason)) {
            tried |= 1u << idx;
            int next = llm_router_core_select_ex(cx, h->budget.quality,
                                                 h->budget.max_cost_tier,
                                                 h->image != NULL, tried, -1);
            if (next >= 0) {
                syslog(LOG_WARNING, "[%s] failover %d -> %d\n", TAG, idx,
                       next);
                llm_route_stats_failover();
                llm_parsed_free(&parsed);
                h->failovers++;
                idx = next;
                goto attempt;
            }
        }
        llm_parsed_free(&parsed);
        finish_error(h, idx, status, reason);
        return NULL;
    }

    if (idx >= 0) {
        llm_router_core_report_success(idx);
        llm_router_core_report_latency(idx, latency);
        llm_router_core_report_tokens(idx, parsed.prompt_tokens,
                                      parsed.completion_tokens);
    }

    if (parsed.text && parsed.text[0] && !atomic_load(&h->cancel)) {
        llm_chunk_t chunk;
        memset(&chunk, 0, sizeof(chunk));
        chunk.text_delta = parsed.text;
        deliver(h, &chunk);
    }

    if (atomic_load(&h->cancel)) {
        llm_parsed_free(&parsed);
        finish_error(h, idx, status, "cancelled");
        return NULL;
    }

    llm_chunk_t done;
    memset(&done, 0, sizeof(done));
    done.done = true;
    done.stop_reason = parsed.stop_reason;
    done.prompt_tokens = parsed.prompt_tokens;
    done.completion_tokens = parsed.completion_tokens;
    done.total_tokens = parsed.total_tokens;
    done.tool_calls = parsed.calls;
    done.tool_call_count = parsed.call_count;
    done.reasoning_content = parsed.reasoning;
    done.backend = idx;
    done.failovers = h->failovers;
    done.http_status = status;
    deliver(h, &done);

    llm_parsed_free(&parsed);
    return NULL;
}

/* Returns true when the caller has detached and the handle was freed. */
static bool worker_finish(struct llm_infer_handle_s* h)
{
    agent_os_mutex_lock(&g_pool_lock);
    bool detached = h->detached;
    h->finished = true;
    agent_os_mutex_unlock(&g_pool_lock);
    if (detached) {
        handle_release(h);
    }
    return detached;
}

#ifdef CONFIG_LLM_ROUTE_WORKER_POOL
static void* pool_worker(void* arg)
{
    int i = (int)(intptr_t)arg;
    for (;;) {
        agent_os_sem_wait(&g_go[i]);
        if (g_pool_stop) {
            break;
        }
        worker_run(&g_handles[i]);
        if (!worker_finish(&g_handles[i])) {
            agent_os_sem_post(&g_done[i]);
        }
    }
    return NULL;
}
#else
static void* worker_main(void* arg)
{
    struct llm_infer_handle_s* h = (struct llm_infer_handle_s*)arg;
    worker_run(h);
    worker_finish(h);
    return NULL;
}
#endif

/* ── Facade ──────────────────────────────────────────────────── */

static llm_infer_handle_t* start_infer(int forced,
                                       const llm_backend_t* inline_backend,
                                       const llm_request_t* req,
                                       const llm_budget_t* budget,
                                       llm_on_chunk_fn on_chunk, void* user)
{
    if (!req || !budget || (req->image && req->image_len == 0)) {
        return NULL;
    }

    agent_os_mutex_lock(&g_pool_lock);
    struct llm_infer_handle_s* h = NULL;
    for (int i = 0; i < MAX_INFLIGHT; i++) {
        if (!g_handles[i].in_use) {
            h = &g_handles[i];
            memset(h, 0, sizeof(*h));
            h->in_use = true;
            break;
        }
    }
    agent_os_mutex_unlock(&g_pool_lock);

    if (!h) {
        syslog(LOG_WARNING, "[%s] inflight limit (%d) reached\n",
               TAG, MAX_INFLIGHT);
        return NULL;
    }

    atomic_init(&h->cancel, false);
    h->system_prompt = dup_or_null(req->system_prompt);
    h->messages_json = dup_or_null(req->messages_json);
    h->tools_json = dup_or_null(req->tools_json);
    h->prompt = dup_or_null(req->prompt);
    h->image_mime = dup_or_null(req->image_mime);
    h->image = req->image;
    h->image_len = req->image_len;
    h->budget = *budget;
    h->forced_backend = forced;
    if (inline_backend) {
        h->has_inline = true;
        h->inline_backend = *inline_backend;
    }
    h->on_chunk = on_chunk;
    h->user = user;

#ifdef CONFIG_LLM_ROUTE_WORKER_POOL
    if (!g_pool_up) {
        handle_release(h);
        return NULL;
    }
    /* Set before waking the worker, which may finish at once. */
    h->worker_started = true;
    agent_os_sem_post(&g_go[h - g_handles]);
#else
    int rc = agent_os_thread_create(&h->worker, "llm_route",
                                    WORKER_STACKSIZE, worker_main, h);

    if (rc != 0) {
        syslog(LOG_ERR, "[%s] worker create failed: %d\n", TAG, rc);
        handle_release(h);
        return NULL;
    }
    h->worker_started = true;
#endif
    return h;
}

llm_infer_handle_t* llm_route_infer(const llm_request_t* req,
                                    const llm_budget_t* budget,
                                    llm_on_chunk_fn on_chunk, void* user)
{
    return start_infer(-1, NULL, req, budget, on_chunk, user);
}

llm_infer_handle_t* llm_route_infer_on(int backend,
                                       const llm_request_t* req,
                                       const llm_budget_t* budget,
                                       llm_on_chunk_fn on_chunk, void* user)
{
    if (backend < 0 || backend >= LLM_ROUTE_MAX_BACKENDS) {
        return NULL;
    }
    return start_infer(backend, NULL, req, budget, on_chunk, user);
}

llm_infer_handle_t* llm_route_infer_with(const llm_backend_t* backend,
                                         const llm_request_t* req,
                                         const llm_budget_t* budget,
                                         llm_on_chunk_fn on_chunk,
                                         void* user)
{
    if (!backend || backend->host[0] == '\0') {
        return NULL;
    }
    return start_infer(-1, backend, req, budget, on_chunk, user);
}

/* ── Host-driven routing ─────────────────────────────────────── */

int llm_route_select(llm_complexity_t complexity,
                     llm_route_profile_t profile, uint32_t max_cost_tier,
                     bool need_vision)
{
    return llm_router_core_select(complexity, profile, max_cost_tier,
                                  need_vision);
}

void llm_route_report_success(int backend)
{
    llm_router_core_report_success(backend);
}

void llm_route_report_failure(int backend)
{
    llm_router_core_report_failure(backend);
}

void llm_route_report_latency(int backend, uint32_t latency_ms)
{
    llm_router_core_report_latency(backend, latency_ms);
}

void llm_route_report_tokens(int backend, int prompt_tokens,
                             int completion_tokens)
{
    llm_router_core_report_tokens(backend, prompt_tokens, completion_tokens);
}

int llm_route_cancel(llm_infer_handle_t* h)
{
    if (!h || !h->in_use) {
        return -1;
    }
    atomic_store(&h->cancel, true);
    return 0;
}

void llm_route_detach(llm_infer_handle_t* h)
{
    if (!h || !h->in_use) {
        return;
    }
    agent_os_mutex_lock(&g_pool_lock);
    bool finished = h->finished || !h->worker_started;
    if (!finished) {
        h->detached = true;
#ifndef CONFIG_LLM_ROUTE_WORKER_POOL
        agent_os_thread_detach(h->worker);
#endif
    }
    agent_os_mutex_unlock(&g_pool_lock);
    if (finished) {
        llm_route_join(h);
    }
}

int llm_route_join(llm_infer_handle_t* h)
{
    if (!h || !h->in_use) {
        return -1;
    }
    if (h->worker_started) {
#ifdef CONFIG_LLM_ROUTE_WORKER_POOL
        agent_os_sem_wait(&g_done[h - g_handles]);
#else
        agent_os_thread_join(h->worker);
#endif
        h->worker_started = false;
    }
    handle_release(h);
    return 0;
}
