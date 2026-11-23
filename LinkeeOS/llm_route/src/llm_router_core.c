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

/* Routing strategy for the llm_route component.
 *
 * Scoring, complexity estimation, failover and backoff are ported from the
 * original watch_agent llm_router.c. The persistence (config_store) and cache
 * couplings are removed: backends arrive via injected config, so this unit
 * depends only on libc + pthread. */


#include "llm_route_internal.h"

#include "cJSON.h"

#include <inttypes.h>
#include <string.h>
#include <time.h>

#define TAG "llm_route"

/* Failover knobs (unchanged from the original router). */
#define MAX_CONSECUTIVE_FAILURES 3
#define RECOVERY_INTERVAL_SEC    300
#define BACKOFF_DEBOUNCE_SEC     5

static llm_router_state_t g_state = {
    .lock = AGENT_OS_MUTEX_INITIALIZER,
};

llm_router_state_t* llm_router_state(void)
{
    return &g_state;
}

/* Complexity keywords (ported verbatim). */
static const char* s_complex_keywords[] = {
    "analyze", "explain", "implement", "debug", "refactor",
    "design", "architect", "optimize", "review", "compare",
    "分析", "解释", "实现", "调试", "重构", "设计", "优化",
    NULL
};

static const char* s_simple_keywords[] = {
    "hello", "hi", "thanks", "yes", "no", "ok", "help",
    "你好", "谢谢", "好的", "是", "否",
    NULL
};

static bool contains_keyword(const char* text, const char** keywords)
{
    if (!text || !keywords) {
        return false;
    }
    for (int i = 0; keywords[i] != NULL; i++) {
        if (agent_os_strcasestr(text, keywords[i]) != NULL) {
            return true;
        }
    }
    return false;
}

/* ── Init / deinit ───────────────────────────────────────────── */

int llm_router_core_init(const llm_route_config_t* cfg)
{
    if (!cfg) {
        return -1;
    }

    agent_os_mutex_lock(&g_state.lock);

    memset(g_state.backends, 0, sizeof(g_state.backends));
    g_state.backend_count = 0;

    int n = cfg->backend_count;
    if (n > LLM_ROUTE_MAX_BACKENDS) {
        n = LLM_ROUTE_MAX_BACKENDS;
    }
    for (int i = 0; i < n; i++) {
        g_state.backends[i] = cfg->backends[i];
        /* Host-provided metrics are ignored; start clean. */
        g_state.backends[i].fail_count = 0;
        g_state.backends[i].backoff_until = 0;
        if (g_state.backends[i].host[0] != '\0') {
            g_state.backends[i].enabled = true;
            g_state.backend_count++;
        }
    }

    g_state.profile = cfg->default_profile;
    g_state.transport = cfg->transport;
    g_state.inited = true;

    agent_os_mutex_unlock(&g_state.lock);

    syslog(LOG_INFO, "[%s] core init: %d backends, profile=%d\n",
           TAG, g_state.backend_count, (int)g_state.profile);
    return 0;
}

void llm_router_core_deinit(void)
{
    agent_os_mutex_lock(&g_state.lock);
    memset(g_state.backends, 0, sizeof(g_state.backends));
    g_state.backend_count = 0;
    g_state.inited = false;
    agent_os_mutex_unlock(&g_state.lock);
}

/* ── Complexity estimation (ported verbatim) ─────────────────── */

llm_complexity_t llm_route_estimate_complexity(const char* prompt,
                                               size_t prompt_len)
{
    if (!prompt || prompt_len == 0) {
        return LLM_COMPLEXITY_SIMPLE;
    }

    int score = 0;

    size_t est_tokens = prompt_len / 4;
    if (est_tokens > 200) {
        score += 3;
    } else if (est_tokens > 50) {
        score += 1;
    }

    int qmarks = 0;
    for (size_t i = 0; i < prompt_len; i++) {
        if (prompt[i] == '?'
            || (i + 2 < prompt_len && (unsigned char)prompt[i] == 0xEF
                && (unsigned char)prompt[i + 1] == 0xBC
                && (unsigned char)prompt[i + 2] == 0x9F)) {
            qmarks++;
        }
    }
    if (qmarks >= 3) {
        score += 2;
    } else if (qmarks >= 1) {
        score += 1;
    }

    if (strstr(prompt, "```") != NULL) {
        score += 3;
    }

    if (contains_keyword(prompt, s_complex_keywords)) {
        score += 2;
    }

    if (score == 0 && prompt_len < 50
        && contains_keyword(prompt, s_simple_keywords)) {
        return LLM_COMPLEXITY_SIMPLE;
    }

    if (score >= 4) {
        return LLM_COMPLEXITY_COMPLEX;
    } else if (score >= 2) {
        return LLM_COMPLEXITY_MEDIUM;
    }
    return LLM_COMPLEXITY_SIMPLE;
}

/* ── Selection (ported; adds budget max_cost_tier cap) ───────── */

static int select_internal(llm_complexity_t complexity,
                           llm_route_profile_t profile,
                           uint32_t max_cost_tier, bool need_vision,
                           uint32_t exclude_mask, int tier)
{
    int best_idx = -1;
    int best_score = -1;
    int fallback_idx = -1;
    uint32_t fallback_until = UINT32_MAX;
    uint32_t now = agent_os_sec();

    for (int i = 0; i < LLM_ROUTE_MAX_BACKENDS; i++) {
        llm_backend_t* b = &g_state.backends[i];

        if (!b->enabled || b->host[0] == '\0') {
            continue;
        }

        if (need_vision && !b->vision) {
            continue;
        }

        if ((exclude_mask & (1u << i)) || (tier >= 0 && b->tier != tier)) {
            continue;
        }

        /* Budget cap: skip backends more expensive than allowed. */
        if (max_cost_tier > 0 && (uint32_t)b->cost_tier > max_cost_tier) {
            continue;
        }

        if (b->backoff_until > now) {
            if (b->backoff_until < fallback_until) {
                fallback_until = b->backoff_until;
                fallback_idx = i;
            }
            continue;
        }

        if (b->fail_count >= MAX_CONSECUTIVE_FAILURES) {
            if (now - b->last_fail_ts >= RECOVERY_INTERVAL_SEC) {
                b->fail_count = 0;
            } else {
                continue;
            }
        }

        int score = 100 - b->priority * 10;

        switch (profile) {
        case LLM_ROUTE_ECO:
            score += (3 - b->cost_tier) * 30;
            break;
        case LLM_ROUTE_PREMIUM:
            score += b->cost_tier * 30;
            break;
        case LLM_ROUTE_AUTO:
        default:
            if (complexity == LLM_COMPLEXITY_SIMPLE && b->cost_tier <= 1) {
                score += 20;
            } else if (complexity == LLM_COMPLEXITY_MEDIUM && b->cost_tier == 1) {
                score += 20;
            } else if (complexity == LLM_COMPLEXITY_COMPLEX && b->cost_tier >= 2) {
                score += 20;
            }
            break;
        }

        score -= b->fail_count * 15;

        if (b->avg_latency_ms > 0 && b->avg_latency_ms < 5000) {
            score += (5000 - (int)b->avg_latency_ms) / 500;
        }

        if (score > best_score) {
            best_score = score;
            best_idx = i;
        }
    }

    if (best_idx < 0) {
        best_idx = fallback_idx;
    }
    return best_idx;
}

int llm_router_core_select(llm_complexity_t complexity,
                           llm_route_profile_t profile,
                           uint32_t max_cost_tier, bool need_vision)
{
    agent_os_mutex_lock(&g_state.lock);
    int idx = select_internal(complexity, profile, max_cost_tier,
                              need_vision, 0, -1);
    agent_os_mutex_unlock(&g_state.lock);
    return idx;
}

int llm_router_core_select_ex(llm_complexity_t complexity,
                              llm_route_profile_t profile,
                              uint32_t max_cost_tier, bool need_vision,
                              uint32_t exclude_mask, int tier)
{
    agent_os_mutex_lock(&g_state.lock);
    int idx = select_internal(complexity, profile, max_cost_tier,
                              need_vision, exclude_mask, tier);
    agent_os_mutex_unlock(&g_state.lock);
    return idx;
}

bool llm_router_core_tier_range(bool need_vision, int* min_tier,
                                int* max_tier)
{
    bool any = false;
    uint32_t now = agent_os_sec();

    agent_os_mutex_lock(&g_state.lock);
    for (int i = 0; i < LLM_ROUTE_MAX_BACKENDS; i++) {
        const llm_backend_t* b = &g_state.backends[i];
        if (!b->enabled || b->host[0] == '\0'
            || (need_vision && !b->vision)) {
            continue;
        }
        /* A disabled tier must not count, or decide() would pick a tier
         * select() can only serve through the backoff fallback. */
        if (b->fail_count >= MAX_CONSECUTIVE_FAILURES
            && now - b->last_fail_ts < RECOVERY_INTERVAL_SEC) {
            continue;
        }
        if (!any || b->tier < *min_tier) {
            *min_tier = b->tier;
        }
        if (!any || b->tier > *max_tier) {
            *max_tier = b->tier;
        }
        any = true;
    }
    agent_os_mutex_unlock(&g_state.lock);
    return any;
}

/* ── Metrics (ported verbatim) ───────────────────────────────── */

void llm_router_core_report_failure(int index)
{
    if (index < 0 || index >= LLM_ROUTE_MAX_BACKENDS) {
        return;
    }

    agent_os_mutex_lock(&g_state.lock);
    llm_backend_t* b = &g_state.backends[index];
    uint32_t now = agent_os_sec();

    /* Debounce bursts only; the clock is monotonic and may start at 0,
     * so a first failure must not be compared with last_fail_ts = 0. */
    if (b->fail_count == 0 || now - b->last_fail_ts >= BACKOFF_DEBOUNCE_SEC) {
        b->fail_count++;
    }
    b->last_fail_ts = now;
    b->total_failures++;

    uint32_t backoff = 0;
    if (b->fail_count >= 2) {
        uint32_t shift = b->fail_count - 2;
        if (shift > 5) {
            shift = 5;
        }
        backoff = (1u << shift) * 2;
        if (backoff > 60) {
            backoff = 60;
        }
    }
    b->backoff_until = backoff > 0 ? now + backoff : 0;
    agent_os_mutex_unlock(&g_state.lock);
}

void llm_router_core_report_success(int index)
{
    if (index < 0 || index >= LLM_ROUTE_MAX_BACKENDS) {
        return;
    }
    agent_os_mutex_lock(&g_state.lock);
    g_state.backends[index].fail_count = 0;
    g_state.backends[index].backoff_until = 0;
    g_state.backends[index].total_calls++;
    agent_os_mutex_unlock(&g_state.lock);
}

void llm_router_core_report_latency(int index, uint32_t latency_ms)
{
    if (index < 0 || index >= LLM_ROUTE_MAX_BACKENDS) {
        return;
    }
    agent_os_mutex_lock(&g_state.lock);
    llm_backend_t* b = &g_state.backends[index];
    if (b->avg_latency_ms == 0) {
        b->avg_latency_ms = latency_ms;
    } else {
        b->avg_latency_ms = (b->avg_latency_ms * 7 + latency_ms * 3) / 10;
    }
    agent_os_mutex_unlock(&g_state.lock);
}

void llm_router_core_report_tokens(int index, int prompt_tokens,
                                   int completion_tokens)
{
    if (index < 0 || index >= LLM_ROUTE_MAX_BACKENDS) {
        return;
    }
    agent_os_mutex_lock(&g_state.lock);
    llm_backend_t* b = &g_state.backends[index];
    if (prompt_tokens > 0) {
        b->total_prompt_tokens += (uint32_t)prompt_tokens;
    }
    if (completion_tokens > 0) {
        b->total_completion_tokens += (uint32_t)completion_tokens;
    }
    agent_os_mutex_unlock(&g_state.lock);
}

int llm_router_core_snapshot(int index, llm_backend_t* out)
{
    if (index < 0 || index >= LLM_ROUTE_MAX_BACKENDS || !out) {
        return -1;
    }
    agent_os_mutex_lock(&g_state.lock);
    if (g_state.backends[index].host[0] == '\0') {
        agent_os_mutex_unlock(&g_state.lock);
        return -1;
    }
    *out = g_state.backends[index];
    agent_os_mutex_unlock(&g_state.lock);
    return 0;
}

/* ── Public profile / backend accessors ──────────────────────── */

void llm_route_set_profile(llm_route_profile_t profile)
{
    agent_os_mutex_lock(&g_state.lock);
    g_state.profile = profile;
    agent_os_mutex_unlock(&g_state.lock);
}

llm_route_profile_t llm_route_get_profile(void)
{
    agent_os_mutex_lock(&g_state.lock);
    llm_route_profile_t p = g_state.profile;
    agent_os_mutex_unlock(&g_state.lock);
    return p;
}

int llm_route_set_backend(int index, const llm_backend_t* backend)
{
    if (index < 0 || index >= LLM_ROUTE_MAX_BACKENDS || !backend) {
        return -1;
    }
    agent_os_mutex_lock(&g_state.lock);
    g_state.backends[index] = *backend;
    g_state.backends[index].fail_count = 0;
    g_state.backends[index].backoff_until = 0;
    g_state.backends[index].enabled =
        (g_state.backends[index].host[0] != '\0');
    if (index >= g_state.backend_count) {
        g_state.backend_count = index + 1;
    }
    agent_os_mutex_unlock(&g_state.lock);
    return 0;
}

int llm_route_get_backend(int index, llm_backend_t* backend)
{
    return llm_router_core_snapshot(index, backend);
}

/* ── Status JSON ─────────────────────────────────────────────── */

char* llm_route_status_json(void)
{
    agent_os_mutex_lock(&g_state.lock);
    uint32_t now = agent_os_sec();

    cJSON* root = cJSON_CreateObject();
    if (!root) {
        agent_os_mutex_unlock(&g_state.lock);
        return NULL;
    }

    const char* profile_name = "auto";
    if (g_state.profile == LLM_ROUTE_ECO) {
        profile_name = "eco";
    } else if (g_state.profile == LLM_ROUTE_PREMIUM) {
        profile_name = "premium";
    }
    cJSON_AddStringToObject(root, "profile", profile_name);
    cJSON_AddNumberToObject(root, "backend_count", g_state.backend_count);

    cJSON* backends = cJSON_CreateArray();
    if (backends) {
        for (int i = 0; i < LLM_ROUTE_MAX_BACKENDS; i++) {
            llm_backend_t* b = &g_state.backends[i];
            if (b->host[0] == '\0') {
                continue;
            }
            cJSON* item = cJSON_CreateObject();
            if (!item) {
                continue;
            }
            cJSON_AddNumberToObject(item, "index", i);
            cJSON_AddStringToObject(item, "host", b->host);
            cJSON_AddStringToObject(item, "model", b->model);
            cJSON_AddNumberToObject(item, "cost_tier", b->cost_tier);
            cJSON_AddNumberToObject(item, "tier", b->tier);
            cJSON_AddBoolToObject(item, "vision", b->vision);
            cJSON_AddNumberToObject(item, "fail_count", b->fail_count);
            cJSON_AddNumberToObject(item, "total_calls", b->total_calls);
            cJSON_AddNumberToObject(item, "total_failures", b->total_failures);
            cJSON_AddNumberToObject(item, "avg_latency_ms", b->avg_latency_ms);

            const char* status = "ok";
            if (b->fail_count >= MAX_CONSECUTIVE_FAILURES) {
                status = (now - b->last_fail_ts >= RECOVERY_INTERVAL_SEC)
                    ? "recovering" : "disabled";
            } else if (b->backoff_until > now) {
                status = "backoff";
            } else if (b->fail_count > 0) {
                status = "degraded";
            }
            cJSON_AddStringToObject(item, "status", status);
            cJSON_AddItemToArray(backends, item);
        }
        cJSON_AddItemToObject(root, "backends", backends);
    }

    agent_os_mutex_unlock(&g_state.lock);

    llm_route_policy_status(root);

    char* json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}
