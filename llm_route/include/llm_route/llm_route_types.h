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

#ifndef __LLM_ROUTE_TYPES_H__
#define __LLM_ROUTE_TYPES_H__

/* Public value types for the llm_route component.
 *
 * This component is self-contained: it depends only on cJSON and libc.
 * The HTTP transport and backend configuration are injected by the host,
 * so no host-internal headers (config_store / agent_config / vela_tls)
 * leak into this interface. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Maximum number of LLM backends the router tracks. */
#ifdef CONFIG_LLM_ROUTE_MAX_BACKENDS
#define LLM_ROUTE_MAX_BACKENDS CONFIG_LLM_ROUTE_MAX_BACKENDS
#else
#define LLM_ROUTE_MAX_BACKENDS 4
#endif

/* Routing quality profile. */
typedef enum {
    LLM_ROUTE_AUTO = 0, /* Balance quality vs cost */
    LLM_ROUTE_ECO,      /* Cheapest backend */
    LLM_ROUTE_PREMIUM,  /* Best-quality backend */
} llm_route_profile_t;

/* Task complexity levels (derived from the prompt). */
typedef enum {
    LLM_COMPLEXITY_SIMPLE = 0,
    LLM_COMPLEXITY_MEDIUM,
    LLM_COMPLEXITY_COMPLEX,
} llm_complexity_t;

/* Which request field carries the output-token limit. Newer OpenAI-style
 * APIs reject max_tokens and require max_completion_tokens. */
typedef enum {
    LLM_MAXTOK_AUTO = 0,               /* by host, see llm_route.c */
    LLM_MAXTOK_MAX_TOKENS,
    LLM_MAXTOK_MAX_COMPLETION_TOKENS,
} llm_maxtok_field_t;

/* Backend descriptor. Host fills these in and injects via config.
 *
 * model may be "provider/name". The request then sends only "name"
 * (except for openrouter.ai, which wants the full id) and adds an
 * X-Model-Provider-Id: provider header, as gateways like Mify require. */
typedef struct {
    char host[128];
    char path[128];
    char port[8];
    char api_key[128];
    char model[64];
    int  priority;   /* Lower = higher priority */
    int  cost_tier;  /* 0=free, 1=cheap, 2=mid, 3=premium */
    bool enabled;
    bool vision;     /* Accepts image input; image requests only go here */

    /* Capability tier: higher is stronger. llm_route_decide() treats the
     * lowest tier among usable backends as "efficient" and the highest as
     * "capable"; with a single tier it routes as select() does. */
    int  tier;
    /* Appended to the system prompt when this backend serves, so each tier
     * can be steered differently. Empty = none. */
    char tier_prompt[160];

    uint32_t           max_tokens;       /* 0 = omit unless budget sets it */
    llm_maxtok_field_t max_tokens_field;

    /* Runtime metrics (managed by the router; host leaves them zeroed). */
    int      fail_count;
    uint32_t last_fail_ts;
    uint32_t backoff_until;
    uint32_t total_calls;
    uint32_t total_failures;
    uint32_t avg_latency_ms;
    uint32_t total_prompt_tokens;
    uint32_t total_completion_tokens;
} llm_backend_t;

/* Inference budget: makes quality profile + explicit ceilings first-class. */
typedef struct {
    llm_route_profile_t quality;
    uint32_t max_latency_ms;    /* 0 = unlimited */
    uint32_t max_cost_tier;     /* 0 = unlimited; else cap backend cost_tier */
    uint32_t max_output_tokens; /* 0 = backend default */
    bool     allow_failover;    /* Retry another backend on failure */
} llm_budget_t;

#ifdef CONFIG_LLM_ROUTE_MAX_TOOL_CALLS
#define LLM_ROUTE_MAX_TOOL_CALLS CONFIG_LLM_ROUTE_MAX_TOOL_CALLS
#else
#define LLM_ROUTE_MAX_TOOL_CALLS 4
#endif

/* Inference request. Mirrors the host's existing chat input shape.
 *
 * tools_json accepts either the agent format
 *   [{"name","description","input_schema"}]
 * or OpenAI function entries ({"type":"function","function":{...}}).
 * Agent-format names are sanitized to [A-Za-z0-9_-] for the API, and tool
 * calls in the response are reported under the original names.
 *
 * Image input: the component appends one user message whose content is
 * [text(prompt), image_url(data URI)] after any messages_json history.
 * The image buffer is borrowed, not copied (it can be large); it must stay
 * valid until llm_route_join() returns. */
typedef struct {
    const char* system_prompt; /* NULL = no system message */
    const char* messages_json; /* OpenAI-style messages array JSON */
    const char* tools_json;    /* Optional; NULL if none */

    const unsigned char* image;
    size_t               image_len;
    const char*          image_mime; /* NULL = "image/jpeg" */
    const char*          prompt;     /* text part of the image message */
} llm_request_t;

/* A tool call returned by the model. arguments is a JSON object string. */
typedef struct {
    char        id[64];
    char        name[128];
    const char* arguments;
} llm_route_tool_call_t;

/* One streamed chunk delivered to the host callback.
 * The final chunk has done=true and carries the result metadata.
 * All pointers are valid only for the duration of the callback. */
typedef struct {
    const char* text_delta;  /* Incremental text; may be NULL/empty */
    bool        is_tool_call; /* This chunk belongs to a tool-call accumulation */
    bool        done;         /* Stream finished */

    /* Valid only when done=true. */
    int prompt_tokens;
    int completion_tokens;
    int total_tokens;
    int stop_reason; /* 0=normal,1=tool_use,2=length,<0=error */

    const llm_route_tool_call_t* tool_calls;
    int                          tool_call_count;

    /* Thinking models (Kimi, MiMo) require this to be echoed back in the
     * assistant message of the next turn. NULL if absent. */
    const char* reasoning_content;

    int         backend;      /* index that served the request, -1 if none */
    int         failovers;    /* backends tried before `backend` */
    int         http_status;  /* 0 if the transport failed */
    const char* error_detail; /* start of the error body, or a reason */
} llm_chunk_t;

/* Host callback invoked per chunk. Runs on the worker thread context. */
typedef void (*llm_on_chunk_fn)(const llm_chunk_t* chunk, void* user);

/* Callback the transport invokes for each received response-body fragment. */
typedef void (*llm_body_chunk_fn)(const char* data, size_t len, void* ctx);

/* Injected HTTP(S) transport. The component never links vela_tls directly;
 * the host owns TLS/socket and feeds body fragments back for SSE parsing.
 *
 * request():
 *   - headers: full extra header block (may be NULL)
 *   - on_body_chunk/ctx: called (possibly many times) with response body
 *   - returns the HTTP status code, or <0 on transport failure */
typedef struct {
    int (*request)(const char* host, const char* port, const char* path,
                   const char* headers, const char* body, size_t body_len,
                   llm_body_chunk_fn on_body_chunk, void* ctx,
                   void* transport_user);
    void* transport_user;
} llm_transport_t;

/* ── Per-turn routing (llm_route_decide) ─────────────────────── */

/* What the host saw since its last LLM call in one agent run. The host
 * decides what counts as an error; only failures a stronger model could
 * fix (bad arguments, unknown tool) should be counted, not environment
 * failures such as a missing sensor or no network. */
typedef struct {
    const char* session;   /* stable per conversation; NULL = no state */
    uint32_t user_turn;    /* changes with each new user message */
    int iteration;         /* 0 = first LLM call for this user message */
    int results;           /* tool results in the host's recent window */
    int successes;
    int errors;
    int repeated_failures; /* consecutive failures of the same tool */
    bool critical;         /* e.g. a call to a tool that does not exist */
    const char* task_text; /* user request, used only by the judge */
} llm_route_turn_t;

typedef enum {
    LLM_DECIDE_DEFAULT = 0, /* no signal: picker default or single tier */
    LLM_DECIDE_PROFILE,     /* eco / premium profile forced the tier */
    LLM_DECIDE_HOLD,        /* still holding capable after an escalation */
    LLM_DECIDE_OVERRIDE,    /* repeated or critical failure */
    LLM_DECIDE_SIGNALS,     /* tool-result score was confident */
    LLM_DECIDE_JUDGE,       /* ambiguous; the judge model decided */
    LLM_DECIDE_COUNT,
} llm_decide_source_t;

typedef struct {
    int backend;            /* index to serve the next call, -1 if none */
    bool capable;           /* tier chosen (false = efficient) */
    llm_decide_source_t source;
    int confidence_pct;     /* |signal score| in percent; 100 for rules */
} llm_route_decision_t;

typedef struct {
    int confidence_pct;      /* signals decide alone above this (0..100) */
    int capable_hold_turns;  /* calls kept on capable after escalating;
                              * 0 disables, -1 pins for the session */
    int judge_backend;       /* -1 = no judge */
    int judge_threshold_pct; /* judged p_solve below this -> capable */
    uint32_t judge_timeout_ms;
} llm_route_policy_t;

/* Component configuration injected at init time. */
typedef struct {
    llm_backend_t       backends[LLM_ROUTE_MAX_BACKENDS];
    int                 backend_count;
    llm_route_profile_t default_profile;
    llm_transport_t     transport;
} llm_route_config_t;

#ifdef __cplusplus
}
#endif

#endif /* __LLM_ROUTE_TYPES_H__ */
