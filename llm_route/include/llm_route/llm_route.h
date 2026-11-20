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

#ifndef __LLM_ROUTE_H__
#define __LLM_ROUTE_H__

/* llm_route — LLM routing + inference facade.
 *
 * Facade: infer(request, budget) -> stream, delivered as a handle-based
 * async flow. llm_route_infer() returns immediately; a worker thread runs
 * the (injected) blocking HTTP transport and delivers incremental chunks
 * via the on_chunk callback.
 *
 * The component is host-agnostic: backends and the HTTP transport are
 * injected through llm_route_config_t (see llm_route_types.h). */

#include "llm_route/llm_route_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque inference handle. */
typedef struct llm_infer_handle_s llm_infer_handle_t;

/* ── Lifecycle ────────────────────────────────────────────── */

/* Initialize the component with injected backends + transport.
 * Returns 0 on success, <0 on error. */
int llm_route_init(const llm_route_config_t* cfg);

/* Release all component resources. Any in-flight handles must be joined
 * first (this does not force-cancel them). */
void llm_route_deinit(void);

/* ── Inference (facade) ───────────────────────────────────── */

/* infer(request, budget) -> stream.
 * Returns immediately with a handle; the worker thread drives the request
 * and invokes on_chunk per fragment (on the worker thread context), ending
 * with one chunk where done=true.
 *
 * @return non-NULL handle on acceptance; NULL on failure to start
 *         (e.g. no available backend, or inflight limit reached). */
llm_infer_handle_t* llm_route_infer(const llm_request_t* req,
                                    const llm_budget_t* budget,
                                    llm_on_chunk_fn on_chunk, void* user);

/* Same as llm_route_infer(), but skips selection and uses backend index
 * `backend` (backoff and the vision flag are not checked). For hosts that
 * run their own routing or failover policy. An unconfigured index finishes
 * with a done chunk carrying stop_reason<0. */
llm_infer_handle_t* llm_route_infer_on(int backend,
                                       const llm_request_t* req,
                                       const llm_budget_t* budget,
                                       llm_on_chunk_fn on_chunk, void* user);

/* Same as llm_route_infer(), but against a backend the caller supplies
 * (copied; need not be in the router table). Router metrics are not
 * updated and the done chunk reports backend=-1. */
llm_infer_handle_t* llm_route_infer_with(const llm_backend_t* backend,
                                         const llm_request_t* req,
                                         const llm_budget_t* budget,
                                         llm_on_chunk_fn on_chunk,
                                         void* user);

/* ── Host-driven routing ─────────────────────────────────────── *
 * For hosts that pick backends themselves and only use the router for
 * scoring and health tracking. infer() reports metrics on its own; use
 * these only around infer_on()/infer_with(). */

/* Best backend index for the inputs (same rules infer() uses), or -1. */
int  llm_route_select(llm_complexity_t complexity,
                      llm_route_profile_t profile, uint32_t max_cost_tier,
                      bool need_vision);

void llm_route_report_success(int backend);
void llm_route_report_failure(int backend);
void llm_route_report_latency(int backend, uint32_t latency_ms);
void llm_route_report_tokens(int backend, int prompt_tokens,
                             int completion_tokens);

/* ── Per-turn routing ──────────────────────────────────────── *
 * Call before each LLM call of an agent run with what the last tool round
 * produced; serve the call with llm_route_infer_on(decision.backend).
 * Order: profile, capable hold, hard override (repeated or critical
 * failure), confident tool signals, judge (ambiguous turns only, once per
 * user turn, fail-open), then the default (efficient, or capable for a
 * complex first call). Returns 0, or -1 when no backend is usable. May
 * block up to policy.judge_timeout_ms when the judge runs. */
int  llm_route_decide(const llm_route_turn_t* turn,
                      llm_complexity_t complexity, bool need_vision,
                      llm_route_decision_t* out);

/* Drop the routing state (holds, judge verdict) kept for a session;
 * NULL drops all sessions. */
void llm_route_session_end(const char* session);

void llm_route_set_policy(const llm_route_policy_t* policy);
void llm_route_get_policy(llm_route_policy_t* policy);

/* Failover: with budget.allow_failover, infer() and infer_on() retry on
 * the next usable backend when a call fails in a way another backend may
 * not: transport failure, 408/429 after retries, 5xx, an unparsable body,
 * or a context-window error. The done chunk reports the backend that
 * served and how many were tried before it. */

/* Cooperatively cancel an in-flight inference (idempotent).
 * The callback will still receive a final done chunk with stop_reason<0. */
int llm_route_cancel(llm_infer_handle_t* h);

/* Wait for the inference to finish and free the handle (blocking).
 * MUST be called for every handle returned by llm_route_infer() to avoid
 * leaks; safe to call after receiving the done chunk. */
int llm_route_join(llm_infer_handle_t* h);

/* ── Routing controls (optional; infer() uses these internally) ── */

/* Set / get the persistent default routing profile. */
void                llm_route_set_profile(llm_route_profile_t profile);
llm_route_profile_t llm_route_get_profile(void);

/* Estimate task complexity from prompt text (heuristic). */
llm_complexity_t llm_route_estimate_complexity(const char* prompt,
                                               size_t prompt_len);

/* Add/update or read a backend at an index. */
int llm_route_set_backend(int index, const llm_backend_t* backend);
int llm_route_get_backend(int index, llm_backend_t* backend);

/* Router status as a JSON string (caller frees). NULL on error. */
char* llm_route_status_json(void);

#ifdef __cplusplus
}
#endif

#endif /* __LLM_ROUTE_H__ */
