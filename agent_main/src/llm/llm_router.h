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

#pragma once

/* The watch_agent router API, implemented on the llm_route component
 * (src/llm/llm_compat.c). Types come from llm_route so callers see the
 * same names and fields as before; backends persist under the same
 * config keys (llm_backend_<n>, llm_router_profile). */

#include "llm_route/llm_route.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LLM_ROUTER_MAX_BACKENDS LLM_ROUTE_MAX_BACKENDS

int  llm_router_init(void);
int  llm_router_set_backend(int index, const llm_backend_t* backend);
int  llm_router_get_backend(int index, llm_backend_t* backend);
void llm_router_set_profile(llm_route_profile_t profile);
llm_route_profile_t llm_router_get_profile(void);
llm_complexity_t llm_router_estimate_complexity(const char* prompt,
                                                size_t prompt_len);
int  llm_router_select_with_profile(llm_complexity_t complexity,
                                    llm_route_profile_t profile);
int  llm_router_select(llm_complexity_t complexity);
void llm_router_report_failure(int index);
void llm_router_report_success(int index);
void llm_router_report_latency(int index, uint32_t latency_ms);
void llm_router_report_tokens(int index, int prompt_tokens,
                              int completion_tokens);

/* Make backend `index` the target of the next llm_chat* call. */
int  llm_router_apply(int index);

/* Per-turn routing: llm_route_decide() plus llm_router_apply() of the
 * chosen backend. Returns 0, or -1 when no backend is usable. */
int  llm_router_decide(const llm_route_turn_t* turn,
                       llm_complexity_t complexity,
                       llm_route_decision_t* out);

/* Slot that served the last llm_chat* call (after failover), or -1. */
int  llm_router_last_backend(void);

/* Apply and persist the routing policy (llm_router_policy). */
int  llm_router_set_policy(const llm_route_policy_t* policy);

/* Router status as JSON (caller frees), including cache statistics. */
char* llm_router_status_json(void);

#ifdef __cplusplus
}
#endif
