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

/* watch_agent llm_proxy.h / llm_router.h on top of the llm_route component.
 *
 * The watch_agent flow is kept: callers pick a backend with llm_router_select,
 * llm_router_apply copies it into the "current" endpoint, and llm_chat*
 * sends to the current endpoint. Each llm_chat* call runs one
 * llm_route_infer_with() on that endpoint and waits for it, so request
 * building, response parsing, tool calls, vision and 429 retry all come
 * from the component. Router scoring and health metrics are the
 * component's too; backends and the profile persist in config_store under
 * watch_agent's keys. */

#include "llm/llm_cache.h"
#include "llm/llm_proxy.h"
#include "llm/llm_router.h"
#include "infra/agent_transport.h"
#include "infra/config_store.h"
#include "agent_compat.h"
#include "agent_config.h"

#include "cJSON.h"
#include "mbedtls/base64.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

static const char* TAG = "llm";

#define CFG_KEY_ROUTER_PROFILE "llm_router_profile"
#define CFG_KEY_BACKEND_PREFIX "llm_backend_"
#define CFG_KEY_ROUTER_POLICY  "llm_router_policy"

/* Current endpoint, as in watch_agent llm_proxy.c. */
static char s_api_key[128];
static char s_model[64] = AGENT_LLM_DEFAULT_MODEL;
static char s_llm_host[128] = AGENT_LLM_API_HOST;
static char s_llm_path[128] = AGENT_LLM_API_PATH;
static char s_llm_port[8] = "443";

/* Vision overrides; empty fields fall back to the current endpoint. */
static char s_vision_model[64];
static char s_vision_host[128];
static char s_vision_api_key[128];

static pthread_mutex_t s_llm_lock = PTHREAD_MUTEX_INITIALIZER;
static bool s_route_inited;

/* Router slot the current endpoint came from (llm_router_apply), so calls
 * go through llm_route_infer_on and get metrics and failover; -1 after a
 * manual llm_set_all. s_last_backend is the slot that actually served. */
static int s_applied_idx = -1;
static int s_last_backend = -1;

static void copy_str(char* dst, size_t size, const char* src)
{
    strncpy(dst, src, size - 1);
    dst[size - 1] = '\0';
}

static void cfg_load(const char* key, char* dst, size_t size)
{
    char tmp[128] = { 0 };
    if (claw_config_get(key, tmp, sizeof(tmp)) == OK && tmp[0]) {
        copy_str(dst, size, tmp);
    }
}

static bool openai_compat_host(const char* host)
{
    return strstr(host, "openai.com") || strstr(host, "openrouter.ai")
           || strstr(host, "xiaomimimo.com");
}

/* ── Router: config persistence ──────────────────────────────── */

static void load_backend(int index, llm_backend_t* b)
{
    memset(b, 0, sizeof(*b));

    char key[64];
    char json[1024] = { 0 };
    snprintf(key, sizeof(key), "%s%d", CFG_KEY_BACKEND_PREFIX, index);
    if (claw_config_get(key, json, sizeof(json)) != 0 || json[0] == '\0') {
        return;
    }
    cJSON* obj = cJSON_Parse(json);
    if (!obj) {
        return;
    }

    cJSON* item;
    if ((item = cJSON_GetObjectItem(obj, "host")) && cJSON_IsString(item)) {
        copy_str(b->host, sizeof(b->host), item->valuestring);
    }
    if ((item = cJSON_GetObjectItem(obj, "path")) && cJSON_IsString(item)) {
        copy_str(b->path, sizeof(b->path), item->valuestring);
    }
    if ((item = cJSON_GetObjectItem(obj, "port")) && cJSON_IsString(item)) {
        copy_str(b->port, sizeof(b->port), item->valuestring);
    }
    if ((item = cJSON_GetObjectItem(obj, "api_key")) && cJSON_IsString(item)) {
        copy_str(b->api_key, sizeof(b->api_key), item->valuestring);
    }
    if ((item = cJSON_GetObjectItem(obj, "model")) && cJSON_IsString(item)) {
        copy_str(b->model, sizeof(b->model), item->valuestring);
    }
    if ((item = cJSON_GetObjectItem(obj, "priority")) && cJSON_IsNumber(item)) {
        b->priority = item->valueint;
    }
    if ((item = cJSON_GetObjectItem(obj, "cost_tier")) && cJSON_IsNumber(item)) {
        b->cost_tier = item->valueint;
    }
    if ((item = cJSON_GetObjectItem(obj, "tier")) && cJSON_IsNumber(item)) {
        b->tier = item->valueint;
    }
    if ((item = cJSON_GetObjectItem(obj, "tier_prompt"))
        && cJSON_IsString(item)) {
        copy_str(b->tier_prompt, sizeof(b->tier_prompt), item->valuestring);
    }
    b->max_tokens = openai_compat_host(b->host) ? AGENT_LLM_MAX_TOKENS_OPENAI
                                                : AGENT_LLM_MAX_TOKENS;
    b->enabled = b->host[0] != '\0';
    cJSON_Delete(obj);
}

/* Stored as {"conf":..,"hold":..,"judge":..,"judge_pct":..,"judge_ms":..};
 * missing keys keep the component defaults. */
static void load_policy(void)
{
    char json[256] = { 0 };
    if (claw_config_get(CFG_KEY_ROUTER_POLICY, json, sizeof(json)) != 0
        || json[0] == '\0') {
        return;
    }
    cJSON* obj = cJSON_Parse(json);
    if (!obj) {
        return;
    }
    llm_route_policy_t p;
    llm_route_get_policy(&p);
    cJSON* it;
    if ((it = cJSON_GetObjectItem(obj, "conf")) && cJSON_IsNumber(it)) {
        p.confidence_pct = it->valueint;
    }
    if ((it = cJSON_GetObjectItem(obj, "hold")) && cJSON_IsNumber(it)) {
        p.capable_hold_turns = it->valueint;
    }
    if ((it = cJSON_GetObjectItem(obj, "judge")) && cJSON_IsNumber(it)) {
        p.judge_backend = it->valueint;
    }
    if ((it = cJSON_GetObjectItem(obj, "judge_pct")) && cJSON_IsNumber(it)) {
        p.judge_threshold_pct = it->valueint;
    }
    if ((it = cJSON_GetObjectItem(obj, "judge_ms")) && cJSON_IsNumber(it)) {
        p.judge_timeout_ms = (uint32_t)it->valueint;
    }
    cJSON_Delete(obj);
    llm_route_set_policy(&p);
}

int llm_router_set_policy(const llm_route_policy_t* p)
{
    llm_route_set_policy(p);
    llm_route_policy_t cur;
    llm_route_get_policy(&cur);
    char json[160];
    snprintf(json, sizeof(json),
             "{\"conf\":%d,\"hold\":%d,\"judge\":%d,\"judge_pct\":%d,"
             "\"judge_ms\":%u}",
             cur.confidence_pct, cur.capable_hold_turns, cur.judge_backend,
             cur.judge_threshold_pct, (unsigned)cur.judge_timeout_ms);
    return claw_config_set(CFG_KEY_ROUTER_POLICY, json);
}

int llm_router_decide(const llm_route_turn_t* turn,
                      llm_complexity_t complexity,
                      llm_route_decision_t* out)
{
    if (llm_route_decide(turn, complexity, false, out) != 0) {
        return -1;
    }
    return llm_router_apply(out->backend);
}

int llm_router_last_backend(void)
{
    return s_last_backend;
}

static llm_route_profile_t load_profile(void)
{
    char tmp[32] = { 0 };
    if (claw_config_get(CFG_KEY_ROUTER_PROFILE, tmp, sizeof(tmp)) == 0) {
        if (strcmp(tmp, "eco") == 0) {
            return LLM_ROUTE_ECO;
        }
        if (strcmp(tmp, "premium") == 0) {
            return LLM_ROUTE_PREMIUM;
        }
    }
    return LLM_ROUTE_AUTO;
}

int llm_router_init(void)
{
    llm_backend_t backends[LLM_ROUTE_MAX_BACKENDS];
    int count = 0;
    for (int i = 0; i < LLM_ROUTE_MAX_BACKENDS; i++) {
        load_backend(i, &backends[i]);
        if (backends[i].enabled) {
            count++;
            syslog(LOG_INFO, "[%s] Loaded backend %d: %s (model: %s, tier: %d)\n",
                   TAG, i, backends[i].host, backends[i].model,
                   backends[i].cost_tier);
        }
    }
    llm_route_profile_t profile = load_profile();

    pthread_mutex_lock(&s_llm_lock);
    if (!s_route_inited) {
        llm_route_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        memcpy(cfg.backends, backends, sizeof(backends));
        cfg.backend_count = LLM_ROUTE_MAX_BACKENDS;
        cfg.default_profile = profile;
        cfg.transport = *agent_llm_transport();
        s_route_inited = llm_route_init(&cfg) == 0;
        pthread_mutex_unlock(&s_llm_lock);
        load_policy();
    } else {
        /* Reload without re-initializing: inference may be in flight. */
        pthread_mutex_unlock(&s_llm_lock);
        for (int i = 0; i < LLM_ROUTE_MAX_BACKENDS; i++) {
            llm_route_set_backend(i, &backends[i]);
        }
        llm_route_set_profile(profile);
    }

    syslog(LOG_INFO, "[%s] Router initialized: %d backends, profile=%d\n",
           TAG, count, (int)profile);
    return s_route_inited ? 0 : -1;
}

int llm_router_set_backend(int index, const llm_backend_t* backend)
{
    if (index < 0 || index >= LLM_ROUTE_MAX_BACKENDS || !backend) {
        return -1;
    }
    llm_backend_t copy = *backend;
    copy.max_tokens = openai_compat_host(copy.host)
        ? AGENT_LLM_MAX_TOKENS_OPENAI : AGENT_LLM_MAX_TOKENS;
    if (llm_route_set_backend(index, &copy) != 0) {
        return -1;
    }

    char key[64];
    snprintf(key, sizeof(key), "%s%d", CFG_KEY_BACKEND_PREFIX, index);
    if (backend->host[0] == '\0') {
        claw_config_set(key, "");
        return 0;
    }

    cJSON* obj = cJSON_CreateObject();
    if (!obj) {
        return -1;
    }
    cJSON_AddStringToObject(obj, "host", backend->host);
    cJSON_AddStringToObject(obj, "path", backend->path);
    cJSON_AddStringToObject(obj, "port", backend->port);
    cJSON_AddStringToObject(obj, "api_key", backend->api_key);
    cJSON_AddStringToObject(obj, "model", backend->model);
    cJSON_AddNumberToObject(obj, "priority", backend->priority);
    cJSON_AddNumberToObject(obj, "cost_tier", backend->cost_tier);
    cJSON_AddNumberToObject(obj, "tier", backend->tier);
    if (backend->tier_prompt[0]) {
        cJSON_AddStringToObject(obj, "tier_prompt", backend->tier_prompt);
    }
    char* json = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (json) {
        claw_config_set(key, json);
        free(json);
    }
    syslog(LOG_INFO, "[%s] Backend %d configured: %s\n", TAG, index,
           backend->host);
    return 0;
}

int llm_router_get_backend(int index, llm_backend_t* backend)
{
    if (llm_route_get_backend(index, backend) != 0 || !backend->enabled
        || backend->host[0] == '\0') {
        return -1;
    }
    return 0;
}

void llm_router_set_profile(llm_route_profile_t profile)
{
    llm_route_set_profile(profile);
    const char* name = profile == LLM_ROUTE_ECO       ? "eco"
                       : profile == LLM_ROUTE_PREMIUM ? "premium"
                                                      : "auto";
    claw_config_set(CFG_KEY_ROUTER_PROFILE, name);
    syslog(LOG_INFO, "[%s] Profile set to: %s\n", TAG, name);
}

llm_route_profile_t llm_router_get_profile(void)
{
    return llm_route_get_profile();
}

llm_complexity_t llm_router_estimate_complexity(const char* prompt,
                                                size_t prompt_len)
{
    return llm_route_estimate_complexity(prompt, prompt_len);
}

int llm_router_select_with_profile(llm_complexity_t complexity,
                                   llm_route_profile_t profile)
{
    return llm_route_select(complexity, profile, 0, false);
}

int llm_router_select(llm_complexity_t complexity)
{
    return llm_route_select(complexity, llm_route_get_profile(), 0, false);
}

void llm_router_report_failure(int index)
{
    llm_route_report_failure(index);
}

void llm_router_report_success(int index)
{
    llm_route_report_success(index);
}

void llm_router_report_latency(int index, uint32_t latency_ms)
{
    llm_route_report_latency(index, latency_ms);
}

void llm_router_report_tokens(int index, int prompt_tokens,
                              int completion_tokens)
{
    llm_route_report_tokens(index, prompt_tokens, completion_tokens);
}

int llm_router_apply(int index)
{
    llm_backend_t b;
    if (llm_route_get_backend(index, &b) != 0 || b.host[0] == '\0') {
        return -1;
    }
    llm_set_all(b.host, b.path, b.port, b.api_key, b.model);
    pthread_mutex_lock(&s_llm_lock);
    s_applied_idx = b.api_key[0] ? index : -1;
    pthread_mutex_unlock(&s_llm_lock);
    return 0;
}

char* llm_router_status_json(void)
{
    char* base = llm_route_status_json();
    cJSON* root = base ? cJSON_Parse(base) : NULL;
    free(base);
    if (!root) {
        return NULL;
    }
    cJSON* cache = cJSON_AddObjectToObject(root, "cache");
    if (cache) {
        cJSON_AddNumberToObject(cache, "hits", llm_cache_hit_count());
        cJSON_AddNumberToObject(cache, "tokens_saved",
                                llm_cache_tokens_saved());
    }
    char* json = cJSON_Print(root);
    cJSON_Delete(root);
    return json;
}

/* ── Proxy: endpoint configuration ───────────────────────────── */

int llm_proxy_init(void)
{
    if (AGENT_SECRET_API_KEY[0]) {
        copy_str(s_api_key, sizeof(s_api_key), AGENT_SECRET_API_KEY);
    }
    if (AGENT_SECRET_MODEL[0]) {
        copy_str(s_model, sizeof(s_model), AGENT_SECRET_MODEL);
    }

    cfg_load(AGENT_CFG_KEY_API_KEY, s_api_key, sizeof(s_api_key));
    cfg_load(AGENT_CFG_KEY_MODEL, s_model, sizeof(s_model));
    cfg_load(AGENT_CFG_KEY_LLM_HOST, s_llm_host, sizeof(s_llm_host));
    cfg_load(AGENT_CFG_KEY_LLM_PATH, s_llm_path, sizeof(s_llm_path));
    cfg_load("llm_port", s_llm_port, sizeof(s_llm_port));
    cfg_load(AGENT_CFG_KEY_VISION_MODEL, s_vision_model,
             sizeof(s_vision_model));
    cfg_load(AGENT_CFG_KEY_VISION_HOST, s_vision_host, sizeof(s_vision_host));
    cfg_load(AGENT_CFG_KEY_VISION_API_KEY, s_vision_api_key,
             sizeof(s_vision_api_key));

    if (s_api_key[0]) {
        syslog(LOG_INFO, "[%s] LLM proxy initialized (model: %s, host: %s)\n",
               TAG, s_model, s_llm_host);
    } else {
        syslog(LOG_WARNING,
               "[%s] No API key. Use CLI: set_llm <preset> <key>\n", TAG);
    }
    return OK;
}

/* At boot llm_proxy_init() can run before /data is mounted, leaving the
 * key empty; calls that find it empty reload once /data is there. */
static void llm_reload_config(void)
{
    pthread_mutex_lock(&s_llm_lock);
    cfg_load(AGENT_CFG_KEY_API_KEY, s_api_key, sizeof(s_api_key));
    cfg_load(AGENT_CFG_KEY_MODEL, s_model, sizeof(s_model));
    cfg_load(AGENT_CFG_KEY_LLM_HOST, s_llm_host, sizeof(s_llm_host));
    cfg_load(AGENT_CFG_KEY_LLM_PATH, s_llm_path, sizeof(s_llm_path));
    cfg_load("llm_port", s_llm_port, sizeof(s_llm_port));
    pthread_mutex_unlock(&s_llm_lock);
    syslog(LOG_INFO, "[%s] Config reloaded (model: %s, host: %s, key: %s)\n",
           TAG, s_model, s_llm_host, s_api_key[0] ? "set" : "empty");
}

int llm_set_backend(const char* host, const char* path)
{
    return llm_set_all(host, path, NULL, NULL, NULL);
}

int llm_set_port(const char* port)
{
    return llm_set_all(NULL, NULL, port, NULL, NULL);
}

int llm_set_all(const char* host, const char* path, const char* port,
                const char* api_key, const char* model)
{
    pthread_mutex_lock(&s_llm_lock);
    s_applied_idx = -1;
    if (host && host[0]) {
        claw_config_set(AGENT_CFG_KEY_LLM_HOST, host);
        copy_str(s_llm_host, sizeof(s_llm_host), host);
    }
    if (path && path[0]) {
        claw_config_set(AGENT_CFG_KEY_LLM_PATH, path);
        copy_str(s_llm_path, sizeof(s_llm_path), path);
    }
    if (port && port[0]) {
        claw_config_set("llm_port", port);
        copy_str(s_llm_port, sizeof(s_llm_port), port);
    }
    if (api_key && api_key[0]) {
        claw_config_set(AGENT_CFG_KEY_API_KEY, api_key);
        copy_str(s_api_key, sizeof(s_api_key), api_key);
    }
    if (model && model[0]) {
        claw_config_set(AGENT_CFG_KEY_MODEL, model);
        copy_str(s_model, sizeof(s_model), model);
    }
    pthread_mutex_unlock(&s_llm_lock);

    syslog(LOG_INFO, "[%s] LLM config updated: %s%s (model: %s)\n", TAG,
           s_llm_host, s_llm_path, s_model);
    return OK;
}

void llm_snapshot_vision_config(char* model, size_t model_sz,
                                char* api_key, size_t key_sz,
                                char* host, size_t host_sz)
{
    pthread_mutex_lock(&s_llm_lock);
    copy_str(model, model_sz, s_vision_model[0] ? s_vision_model : s_model);
    copy_str(api_key, key_sz,
             s_vision_api_key[0] ? s_vision_api_key : s_api_key);
    copy_str(host, host_sz, s_vision_host[0] ? s_vision_host : s_llm_host);
    pthread_mutex_unlock(&s_llm_lock);
}

int llm_set_vision_model(const char* host, const char* model,
                         const char* api_key)
{
    pthread_mutex_lock(&s_llm_lock);
    const char* h = (host && host[0]) ? host : "";
    const char* m = (model && model[0]) ? model : "";
    const char* k = (api_key && api_key[0]) ? api_key : "";
    claw_config_set(AGENT_CFG_KEY_VISION_HOST, h);
    claw_config_set(AGENT_CFG_KEY_VISION_MODEL, m);
    claw_config_set(AGENT_CFG_KEY_VISION_API_KEY, k);
    copy_str(s_vision_host, sizeof(s_vision_host), h);
    copy_str(s_vision_model, sizeof(s_vision_model), m);
    copy_str(s_vision_api_key, sizeof(s_vision_api_key), k);
    syslog(LOG_INFO, "[%s] Vision LLM config updated: model=%s host=%s\n",
           TAG, s_vision_model[0] ? s_vision_model : "(inherit)",
           s_vision_host[0] ? s_vision_host : "(inherit)");
    pthread_mutex_unlock(&s_llm_lock);
    return OK;
}

/* ── One synchronous inference ───────────────────────────────── */

typedef struct {
    char*  text;
    size_t text_len;
    size_t text_cap;
    bool   done;
    int    stop_reason;
    int    http_status;
    int    backend;
    char   error[320];
    char*  reasoning;
    int    prompt_tokens;
    int    completion_tokens;
    int    total_tokens;
    int    call_count;
    llm_tool_call_t calls[AGENT_MAX_TOOL_CALLS];
} sync_result_t;

static void sync_result_free(sync_result_t* r)
{
    free(r->text);
    free(r->reasoning);
    for (int i = 0; i < r->call_count; i++) {
        free(r->calls[i].input);
    }
}

static void on_chunk(const llm_chunk_t* chunk, void* user)
{
    sync_result_t* r = (sync_result_t*)user;

    if (!chunk->done) {
        size_t n = chunk->text_delta ? strlen(chunk->text_delta) : 0;
        if (n == 0) {
            return;
        }
        if (r->text_len + n + 1 > r->text_cap) {
            size_t cap = r->text_len + n + 1;
            char* p = realloc(r->text, cap);
            if (!p) {
                return;
            }
            r->text = p;
            r->text_cap = cap;
        }
        memcpy(r->text + r->text_len, chunk->text_delta, n);
        r->text_len += n;
        r->text[r->text_len] = '\0';
        return;
    }

    r->done = true;
    r->stop_reason = chunk->stop_reason;
    r->http_status = chunk->http_status;
    r->backend = chunk->backend;
    if (chunk->failovers > 0) {
        syslog(LOG_WARNING, "[%s] served by backend %d after %d failover(s)\n",
               TAG, chunk->backend, chunk->failovers);
    }
    snprintf(r->error, sizeof(r->error), "%s",
             chunk->error_detail ? chunk->error_detail : "");
    r->prompt_tokens = chunk->prompt_tokens;
    r->completion_tokens = chunk->completion_tokens;
    r->total_tokens = chunk->total_tokens;
    if (chunk->reasoning_content && chunk->reasoning_content[0]) {
        r->reasoning = strdup(chunk->reasoning_content);
    }
    for (int i = 0; i < chunk->tool_call_count
                    && r->call_count < AGENT_MAX_TOOL_CALLS; i++) {
        const llm_route_tool_call_t* src = &chunk->tool_calls[i];
        llm_tool_call_t* dst = &r->calls[r->call_count++];
        copy_str(dst->id, sizeof(dst->id), src->id);
        copy_str(dst->name, sizeof(dst->name), src->name);
        dst->input = strdup(src->arguments ? src->arguments : "{}");
        dst->input_len = dst->input ? strlen(dst->input) : 0;
    }
}

/* Snapshot the current endpoint (or its vision variant). Returns false
 * when no API key is configured. */
static bool current_backend(llm_backend_t* b, bool vision)
{
    if (s_api_key[0] == '\0') {
        llm_reload_config();
    }

    memset(b, 0, sizeof(*b));
    pthread_mutex_lock(&s_llm_lock);
    copy_str(b->path, sizeof(b->path), s_llm_path);
    copy_str(b->port, sizeof(b->port), s_llm_port);
    pthread_mutex_unlock(&s_llm_lock);

    if (vision) {
        llm_snapshot_vision_config(b->model, sizeof(b->model), b->api_key,
                                   sizeof(b->api_key), b->host,
                                   sizeof(b->host));
        /* MiMo-V2-Pro is text-only; images need the omni model. */
        if (strstr(b->host, "xiaomimimo.com")) {
            copy_str(b->model, sizeof(b->model), AGENT_LLM_MIMO_VISION_MODEL);
        }
        b->max_tokens = AGENT_VISION_MAX_TOKENS;
        b->vision = true;
    } else {
        pthread_mutex_lock(&s_llm_lock);
        copy_str(b->host, sizeof(b->host), s_llm_host);
        copy_str(b->api_key, sizeof(b->api_key), s_api_key);
        copy_str(b->model, sizeof(b->model), s_model);
        pthread_mutex_unlock(&s_llm_lock);
        b->max_tokens = openai_compat_host(b->host)
            ? AGENT_LLM_MAX_TOKENS_OPENAI : AGENT_LLM_MAX_TOKENS;
    }
    b->enabled = true;
    return b->api_key[0] != '\0';
}

static int run_sync(const llm_backend_t* b, const llm_request_t* req,
                    sync_result_t* r)
{
    memset(r, 0, sizeof(*r));
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };

    pthread_mutex_lock(&s_llm_lock);
    int idx = b->vision ? -1 : s_applied_idx;
    pthread_mutex_unlock(&s_llm_lock);

    llm_infer_handle_t* h;
    if (idx >= 0) {
        budget.allow_failover = true;
        h = llm_route_infer_on(idx, req, &budget, on_chunk, r);
    } else {
        h = llm_route_infer_with(b, req, &budget, on_chunk, r);
    }
    if (!h) {
        snprintf(r->error, sizeof(r->error), "inference not started");
        return ERROR;
    }
    llm_route_join(h);
    if (r->backend >= 0) {
        s_last_backend = r->backend;
    }
    return (r->done && r->stop_reason >= 0) ? OK : ERROR;
}

static void format_error(const sync_result_t* r, char* buf, size_t size)
{
    if (r->http_status == 0) {
        snprintf(buf, size, "Error: HTTP request failed");
    } else if (r->http_status != 200) {
        snprintf(buf, size, "API error (HTTP %d): %.200s", r->http_status,
                 r->error);
    } else {
        snprintf(buf, size, "Error: Failed to parse response");
    }
}

/* ── Public: chat ────────────────────────────────────────────── */

int llm_chat(const char* system_prompt, const char* messages_json,
             char* response_buf, size_t buf_size)
{
    llm_backend_t b;
    if (!current_backend(&b, false)) {
        snprintf(response_buf, buf_size, "Error: No API key configured");
        return ERROR;
    }

    llm_request_t req;
    memset(&req, 0, sizeof(req));
    req.system_prompt = system_prompt;
    req.messages_json = messages_json;

    syslog(LOG_INFO, "[%s] Calling LLM API (model: %s, host: %s)\n", TAG,
           b.model, b.host);

    sync_result_t r;
    if (run_sync(&b, &req, &r) != OK) {
        format_error(&r, response_buf, buf_size);
        sync_result_free(&r);
        return ERROR;
    }

    if (r.text && r.text[0]) {
        copy_str(response_buf, buf_size, r.text);
        syslog(LOG_INFO, "[%s] LLM response: %d bytes\n", TAG,
               (int)r.text_len);
    } else {
        snprintf(response_buf, buf_size, "No response from LLM API");
    }
    sync_result_free(&r);
    return OK;
}

int llm_chat_tools(const char* system_prompt, cJSON* messages,
                   const char* tools_json, llm_response_t* resp)
{
    memset(resp, 0, sizeof(*resp));

    llm_backend_t b;
    if (!current_backend(&b, false)) {
        syslog(LOG_ERR, "[%s] api_key empty after reload — set via config\n",
               TAG);
        return ERROR;
    }

    char* messages_json = messages ? cJSON_PrintUnformatted(messages) : NULL;
    llm_request_t req;
    memset(&req, 0, sizeof(req));
    req.system_prompt = system_prompt;
    req.messages_json = messages_json ? messages_json : "[]";
    req.tools_json = tools_json;

    syslog(LOG_INFO, "[%s] OpenAI API with tools (model: %s)\n", TAG,
           b.model);

    sync_result_t r;
    int rc = run_sync(&b, &req, &r);
    free(messages_json);

    if (rc != OK) {
        syslog(LOG_ERR, "[%s] API error %d: %.500s\n", TAG, r.http_status,
               r.error);
        sync_result_free(&r);
        return ERROR;
    }

    resp->text = r.text;
    resp->text_len = r.text_len;
    resp->reasoning_content = r.reasoning;
    resp->call_count = r.call_count;
    memcpy(resp->calls, r.calls, sizeof(resp->calls));
    resp->tool_use = r.stop_reason == 1;
    resp->prompt_tokens = r.prompt_tokens;
    resp->completion_tokens = r.completion_tokens;
    resp->total_tokens = r.total_tokens;

    syslog(LOG_INFO, "[%s] Response: %d bytes text, %d tool calls, finish=%s\n",
           TAG, (int)resp->text_len, resp->call_count,
           resp->tool_use ? "tool_calls" : "end_turn");
    return OK;
}

void llm_response_free(llm_response_t* resp)
{
    free(resp->text);
    resp->text = NULL;
    resp->text_len = 0;
    free(resp->reasoning_content);
    resp->reasoning_content = NULL;
    for (int i = 0; i < resp->call_count; i++) {
        free(resp->calls[i].input);
        resp->calls[i].input = NULL;
    }
    resp->call_count = 0;
    resp->tool_use = false;
}

/* ── Public: vision ──────────────────────────────────────────── */

int llm_chat_vision_raw(const char* prompt, const unsigned char* raw_image,
                        size_t raw_len, const char* mime_type,
                        char* response_buf, size_t buf_size)
{
    llm_backend_t b;
    if (!current_backend(&b, true)) {
        snprintf(response_buf, buf_size, "Error: No API key configured");
        return ERROR;
    }
    if (!raw_image || raw_len == 0) {
        snprintf(response_buf, buf_size, "Error: empty image");
        return ERROR;
    }

    llm_request_t req;
    memset(&req, 0, sizeof(req));
    req.image = raw_image;
    req.image_len = raw_len;
    req.image_mime = (mime_type && mime_type[0]) ? mime_type : "image/jpeg";
    req.prompt = (prompt && prompt[0]) ? prompt : AGENT_VISION_DEFAULT_PROMPT;

    syslog(LOG_INFO, "[%s] Vision API call (model: %s, image=%zu bytes)\n",
           TAG, b.model, raw_len);

    sync_result_t r;
    if (run_sync(&b, &req, &r) != OK) {
        format_error(&r, response_buf, buf_size);
        if (r.http_status == 0) {
            snprintf(response_buf, buf_size,
                     "Error: Vision HTTP request failed");
        } else if (r.http_status != 200) {
            snprintf(response_buf, buf_size,
                     "Vision API error (HTTP %d): %.200s", r.http_status,
                     r.error);
        }
        sync_result_free(&r);
        return ERROR;
    }

    if (r.text && r.text[0]) {
        copy_str(response_buf, buf_size, r.text);
    } else {
        snprintf(response_buf, buf_size, "No response from Vision API");
    }
    sync_result_free(&r);
    return OK;
}

int llm_chat_vision(const char* prompt, const char* image_b64,
                    const char* mime_type, char* response_buf,
                    size_t buf_size)
{
    if (!image_b64 || !image_b64[0]) {
        snprintf(response_buf, buf_size, "Error: empty image");
        return ERROR;
    }

    size_t b64_len = strlen(image_b64);
    size_t raw_cap = b64_len / 4 * 3 + 3;
    unsigned char* raw = malloc(raw_cap);
    if (!raw) {
        snprintf(response_buf, buf_size, "Error: OOM decoding image");
        return ERROR;
    }

    size_t raw_len = 0;
    int rc = mbedtls_base64_decode(raw, raw_cap, &raw_len,
                                   (const unsigned char*)image_b64, b64_len);
    if (rc != 0) {
        free(raw);
        snprintf(response_buf, buf_size, "Error: invalid base64 image (%d)",
                 rc);
        return ERROR;
    }

    rc = llm_chat_vision_raw(prompt, raw, raw_len, mime_type, response_buf,
                             buf_size);
    free(raw);
    return rc;
}
