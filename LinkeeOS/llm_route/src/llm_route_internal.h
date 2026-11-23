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

#ifndef __LLM_ROUTE_INTERNAL_H__
#define __LLM_ROUTE_INTERNAL_H__

/* Internal to frameworks/agent/llm_route/src. Not part of the public API. */

#include "llm_route/llm_route.h"

#include "cJSON.h"

#include "agent_os/agent_os.h"

/* Shared by the facade's handle pool and the unit tests. */
#ifdef CONFIG_LLM_ROUTE_MAX_INFLIGHT
#define LLM_ROUTE_MAX_INFLIGHT CONFIG_LLM_ROUTE_MAX_INFLIGHT
#else
#define LLM_ROUTE_MAX_INFLIGHT 2
#endif

#ifdef CONFIG_LLM_ROUTE_MAX_RESP_SIZE
#define LLM_ROUTE_MAX_RESP_SIZE CONFIG_LLM_ROUTE_MAX_RESP_SIZE
#else
#define LLM_ROUTE_MAX_RESP_SIZE (128 * 1024)
#endif

/* ── Router shared state (defined in llm_router_core.c) ──────── */

typedef struct {
    llm_backend_t       backends[LLM_ROUTE_MAX_BACKENDS];
    int                 backend_count;
    llm_route_profile_t profile;
    llm_transport_t     transport;
    agent_os_mutex_t     lock;
    bool                inited;
} llm_router_state_t;

/* The single process-wide router state. */
llm_router_state_t* llm_router_state(void);

/* Load injected config into the router state (replaces config_store read). */
int  llm_router_core_init(const llm_route_config_t* cfg);
void llm_router_core_deinit(void);

/* Select the best backend index for a complexity under a profile.
 * need_vision restricts the choice to backends with the vision flag.
 * Returns index, or -1 when none available. Takes the router lock. */
int  llm_router_core_select(llm_complexity_t complexity,
                            llm_route_profile_t profile,
                            uint32_t max_cost_tier, bool need_vision);

/* select() with two extra filters: backends whose bit is set in
 * exclude_mask are skipped, and tier >= 0 keeps only that tier. */
int  llm_router_core_select_ex(llm_complexity_t complexity,
                               llm_route_profile_t profile,
                               uint32_t max_cost_tier, bool need_vision,
                               uint32_t exclude_mask, int tier);

/* Lowest and highest tier among usable backends. Returns false if none. */
bool llm_router_core_tier_range(bool need_vision, int* min_tier,
                                int* max_tier);

/* Metrics reporting (take the router lock internally). */
void llm_router_core_report_failure(int index);
void llm_router_core_report_success(int index);
void llm_router_core_report_latency(int index, uint32_t latency_ms);
void llm_router_core_report_tokens(int index, int prompt_tokens,
                                   int completion_tokens);

/* Snapshot a backend by index (returns 0 on success, copies under lock). */
int  llm_router_core_snapshot(int index, llm_backend_t* out);

/* ── Policy, sessions and statistics (llm_route_policy.c) ─────── */

void llm_route_policy_reset(void);
void llm_route_stats_failover(void);
/* Adds the "routing" object (policy, decision counts) to a status root. */
void llm_route_policy_status(cJSON* root);

/* Release a handle without waiting: the worker frees it when it ends.
 * The callback may still run until then, so `user` must outlive it. */
void llm_route_detach(llm_infer_handle_t* h);

/* ── Growable response buffer (defined in llm_parse.c) ───────── */

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} resp_buf_t;

int  llm_route_resp_buf_init(resp_buf_t* rb, size_t initial_cap);
int  llm_route_resp_buf_append(resp_buf_t* rb, const char* data, size_t len);
void llm_route_resp_buf_free(resp_buf_t* rb);

/* ── Request / response helpers (defined in llm_parse.c) ─────── */

/* Convert tools_json (agent or OpenAI format) to an OpenAI "tools" array.
 * When names are sanitized, *name_map receives a {sanitized: original}
 * object (caller deletes); otherwise it stays NULL. NULL if no tools. */
cJSON* llm_parse_build_tools(const char* tools_json, cJSON** name_map);

/* Parsed OpenAI chat-completions response. Heap fields are owned. */
typedef struct {
    char*                 text;
    char*                 reasoning;
    int                   stop_reason;
    int                   prompt_tokens;
    int                   completion_tokens;
    int                   total_tokens;
    llm_route_tool_call_t calls[LLM_ROUTE_MAX_TOOL_CALLS];
    int                   call_count;
} llm_parsed_t;

/* Parse a response body. Standard tool_calls first; XML tool-call markup
 * in the text is only parsed when there are none and the request offered
 * tools (tools_sent). name_map (may be NULL) restores original tool names.
 * Returns 0, or -1 if the body is not a chat-completions object. */
int  llm_parse_response(const char* json, const cJSON* name_map,
                        bool tools_sent, llm_parsed_t* out);
void llm_parsed_free(llm_parsed_t* p);

/* Standard base64 with padding. Returns the encoded length;
 * out may be NULL to only compute it. out is not NUL-terminated. */
size_t llm_route_b64_encode(const unsigned char* in, size_t len, char* out);

#endif /* __LLM_ROUTE_INTERNAL_H__ */
