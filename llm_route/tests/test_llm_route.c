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

/* cmocka unit tests for llm_route. The HTTP transport is a mock, so no
 * network is involved and results are deterministic. Selection is checked
 * white-box through the internal router API. */


#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <cmocka.h>

#include "llm_route/llm_route.h"
#include "llm_route_internal.h"

/* ── Mock transport ──────────────────────────────────────────── */

typedef struct {
    int         status;
    const char* response;
    /* Optional per-call script; the last entry repeats. */
    int         script_status[4];
    const char* script_resp[4];
    int         script_len;
    bool        block;     /* wait on gate before answering */
    agent_os_sem_t       gate;
    int         calls;
    int         returned;  /* completed calls, under g_mock_lock */
    char        last_host[128];
    char        last_path[128];
    char        last_headers[512];
    char*       last_body; /* heap copy of the whole request body */
    size_t      last_body_len;
} mock_tr_t;

static mock_tr_t g_mock;

/* Concurrent workers (inflight test) call the mock at the same time. */
static agent_os_mutex_t g_mock_lock = AGENT_OS_MUTEX_INITIALIZER;

static int mock_request(const char* host, const char* port, const char* path,
                        const char* headers, const char* body,
                        size_t body_len, llm_body_chunk_fn on_body_chunk,
                        void* ctx, void* user)
{
    mock_tr_t* m = (mock_tr_t*)user;
    (void)port;

    agent_os_mutex_lock(&g_mock_lock);
    int k = m->calls++;
    snprintf(m->last_host, sizeof(m->last_host), "%s", host ? host : "");
    snprintf(m->last_path, sizeof(m->last_path), "%s", path ? path : "");
    snprintf(m->last_headers, sizeof(m->last_headers), "%s",
             headers ? headers : "");
    free(m->last_body);
    m->last_body = malloc(body_len + 1);
    memcpy(m->last_body, body, body_len);
    m->last_body[body_len] = '\0';
    m->last_body_len = body_len;
    agent_os_mutex_unlock(&g_mock_lock);

    if (m->block) {
        agent_os_sem_wait(&m->gate);
    }

    int status = m->status;
    const char* response = m->response;
    if (m->script_len > 0) {
        int i = k < m->script_len ? k : m->script_len - 1;
        status = m->script_status[i];
        response = m->script_resp[i];
    }

    if (response) {
        /* Deliver in two fragments to exercise body accumulation. */
        size_t n = strlen(response);
        size_t half = n / 2;
        on_body_chunk(response, half, ctx);
        on_body_chunk(response + half, n - half, ctx);
    }
    agent_os_mutex_lock(&g_mock_lock);
    m->returned++;
    agent_os_mutex_unlock(&g_mock_lock);
    return status;
}

static const char* OK_RESPONSE =
    "{\"choices\":[{\"message\":{\"content\":\"hi there\"},"
    "\"finish_reason\":\"stop\"}],"
    "\"usage\":{\"prompt_tokens\":3,\"completion_tokens\":2,"
    "\"total_tokens\":5}}";

/* ── Chunk collector ─────────────────────────────────────────── */

typedef struct {
    agent_os_mutex_t lock;
    char   text[256];
    size_t text_len;
    int    text_chunks;
    int    done_count;
    int    stop_reason;
    int    prompt_tokens;
    int    completion_tokens;
    int    total_tokens;
    int    ncalls;
    char   call_id[4][64];
    char   call_name[4][128];
    char   call_args[4][256];
    char   reasoning[256];
    int    backend;
    int    http_status;
    char   error[320];
} collect_t;

static void collect_init(collect_t* c)
{
    memset(c, 0, sizeof(*c));
    agent_os_mutex_init(&c->lock);
}

static void on_chunk(const llm_chunk_t* chunk, void* user)
{
    collect_t* c = (collect_t*)user;
    agent_os_mutex_lock(&c->lock);
    if (chunk->done) {
        c->done_count++;
        c->stop_reason = chunk->stop_reason;
        c->prompt_tokens = chunk->prompt_tokens;
        c->completion_tokens = chunk->completion_tokens;
        c->total_tokens = chunk->total_tokens;
        c->ncalls = chunk->tool_call_count;
        for (int i = 0; i < chunk->tool_call_count && i < 4; i++) {
            snprintf(c->call_id[i], sizeof(c->call_id[i]), "%s",
                     chunk->tool_calls[i].id);
            snprintf(c->call_name[i], sizeof(c->call_name[i]), "%s",
                     chunk->tool_calls[i].name);
            snprintf(c->call_args[i], sizeof(c->call_args[i]), "%s",
                     chunk->tool_calls[i].arguments);
        }
        snprintf(c->reasoning, sizeof(c->reasoning), "%s",
                 chunk->reasoning_content ? chunk->reasoning_content : "");
        c->backend = chunk->backend;
        c->http_status = chunk->http_status;
        snprintf(c->error, sizeof(c->error), "%s",
                 chunk->error_detail ? chunk->error_detail : "");
    } else if (chunk->text_delta) {
        c->text_chunks++;
        c->text_len += strlen(chunk->text_delta);
        strncat(c->text, chunk->text_delta,
                sizeof(c->text) - strlen(c->text) - 1);
    }
    agent_os_mutex_unlock(&c->lock);
}

/* ── Fixtures ────────────────────────────────────────────────── */

static void make_backend(llm_backend_t* b, const char* host, int tier,
                         int priority, const char* model)
{
    memset(b, 0, sizeof(*b));
    strncpy(b->host, host, sizeof(b->host) - 1);
    strncpy(b->port, "443", sizeof(b->port) - 1);
    strncpy(b->path, "/v1/chat/completions", sizeof(b->path) - 1);
    strncpy(b->api_key, "sk-test", sizeof(b->api_key) - 1);
    strncpy(b->model, model, sizeof(b->model) - 1);
    b->cost_tier = tier;
    b->priority = priority;
}

static int init_with_backends(int count)
{
    llm_route_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (count > 0) {
        make_backend(&cfg.backends[0], "cheap.example", 0, 0, "m0");
    }
    if (count > 1) {
        make_backend(&cfg.backends[1], "prem.example", 3, 0, "m1");
    }
    cfg.backend_count = count;
    cfg.default_profile = LLM_ROUTE_AUTO;
    cfg.transport.request = mock_request;
    cfg.transport.transport_user = &g_mock;
    return llm_route_init(&cfg);
}

static int setup(void** state)
{
    (void)state;
    memset(&g_mock, 0, sizeof(g_mock));
    agent_os_sem_init(&g_mock.gate, 0);
    g_mock.status = 200;
    g_mock.response = OK_RESPONSE;
    return init_with_backends(2);
}

static int teardown(void** state)
{
    (void)state;
    llm_route_deinit();
    agent_os_sem_destroy(&g_mock.gate);
    agent_os_mutex_lock(&g_mock_lock);
    free(g_mock.last_body);
    g_mock.last_body = NULL;
    agent_os_mutex_unlock(&g_mock_lock);
    return 0;
}

static llm_request_t simple_request(void)
{
    llm_request_t req;
    memset(&req, 0, sizeof(req));
    req.system_prompt = "be brief";
    req.messages_json = "[{\"role\":\"user\",\"content\":\"hello\"}]";
    return req;
}

/* ── Tests: init ─────────────────────────────────────────────── */

static void test_init_rejects_missing_transport(void** state)
{
    (void)state;
    llm_route_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    assert_int_not_equal(llm_route_init(&cfg), 0);
    assert_int_not_equal(llm_route_init(NULL), 0);
}

/* ── Tests: complexity ───────────────────────────────────────── */

static void test_complexity_simple(void** state)
{
    (void)state;
    const char* p = "hello";
    assert_int_equal(llm_route_estimate_complexity(p, strlen(p)),
                     LLM_COMPLEXITY_SIMPLE);
    assert_int_equal(llm_route_estimate_complexity(NULL, 0),
                     LLM_COMPLEXITY_SIMPLE);
}

static void test_complexity_complex(void** state)
{
    (void)state;
    const char* p = "please analyze this code ```int main(){}``` why?";
    assert_int_equal(llm_route_estimate_complexity(p, strlen(p)),
                     LLM_COMPLEXITY_COMPLEX);
}

/* ── Tests: budget-aware selection ───────────────────────────── */

static void test_select_premium_prefers_expensive(void** state)
{
    (void)state;
    assert_int_equal(llm_router_core_select(LLM_COMPLEXITY_MEDIUM,
                                            LLM_ROUTE_PREMIUM, 0, false), 1);
}

static void test_select_eco_prefers_cheap(void** state)
{
    (void)state;
    assert_int_equal(llm_router_core_select(LLM_COMPLEXITY_MEDIUM,
                                            LLM_ROUTE_ECO, 0, false), 0);
}

static void test_select_cost_cap_excludes_expensive(void** state)
{
    (void)state;
    /* PREMIUM would pick tier 3, but the budget caps cost at tier 1. */
    assert_int_equal(llm_router_core_select(LLM_COMPLEXITY_MEDIUM,
                                            LLM_ROUTE_PREMIUM, 1, false), 0);
}

static void test_select_no_backend(void** state)
{
    (void)state;
    llm_route_deinit();
    assert_int_equal(init_with_backends(0), 0);
    assert_int_equal(llm_router_core_select(LLM_COMPLEXITY_SIMPLE,
                                            LLM_ROUTE_AUTO, 0, false), -1);
}

/* ── Tests: async infer lifecycle ────────────────────────────── */

static void test_infer_success_streams_text_and_done(void** state)
{
    (void)state;
    collect_t c;
    collect_init(&c);
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_PREMIUM,
                            .max_output_tokens = 64 };

    llm_infer_handle_t* h = llm_route_infer(&req, &budget, on_chunk, &c);
    assert_non_null(h);
    assert_int_equal(llm_route_join(h), 0);

    assert_int_equal(g_mock.calls, 1);
    assert_string_equal(c.text, "hi there");
    assert_int_equal(c.done_count, 1);
    assert_int_equal(c.stop_reason, 0);
    assert_int_equal(c.prompt_tokens, 3);
    assert_int_equal(c.completion_tokens, 2);
    assert_int_equal(c.total_tokens, 5);

    /* Request was routed to the premium backend and built correctly. */
    assert_non_null(strstr(g_mock.last_body, "\"model\":\"m1\""));
    assert_non_null(strstr(g_mock.last_body, "\"max_tokens\":64"));
    assert_non_null(strstr(g_mock.last_body, "be brief"));
    assert_non_null(strstr(g_mock.last_headers, "Bearer sk-test"));
    assert_string_equal(g_mock.last_path, "/v1/chat/completions");
}

static void test_infer_transport_error_reports_failure(void** state)
{
    (void)state;
    collect_t c;
    collect_init(&c);
    g_mock.status = 500;
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_PREMIUM };

    llm_infer_handle_t* h = llm_route_infer(&req, &budget, on_chunk, &c);
    assert_non_null(h);
    assert_int_equal(llm_route_join(h), 0);

    assert_int_equal(c.done_count, 1);
    assert_true(c.stop_reason < 0);
    assert_int_equal(c.text_chunks, 0);

    llm_backend_t b;
    assert_int_equal(llm_route_get_backend(1, &b), 0);
    assert_int_equal(b.fail_count, 1);
    assert_int_equal(b.total_failures, 1);
}

static void test_infer_bad_json_is_error(void** state)
{
    (void)state;
    collect_t c;
    collect_init(&c);
    g_mock.response = "not json";
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };

    llm_infer_handle_t* h = llm_route_infer(&req, &budget, on_chunk, &c);
    assert_non_null(h);
    llm_route_join(h);
    assert_int_equal(c.done_count, 1);
    assert_true(c.stop_reason < 0);
}

static void test_infer_without_backend_finishes_with_error(void** state)
{
    (void)state;
    llm_route_deinit();
    assert_int_equal(init_with_backends(0), 0);

    collect_t c;
    collect_init(&c);
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };

    llm_infer_handle_t* h = llm_route_infer(&req, &budget, on_chunk, &c);
    assert_non_null(h);
    llm_route_join(h);
    assert_int_equal(c.done_count, 1);
    assert_true(c.stop_reason < 0);
    assert_int_equal(g_mock.calls, 0);
}

static void test_infer_cancel(void** state)
{
    (void)state;
    collect_t c;
    collect_init(&c);
    g_mock.block = true;
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };

    llm_infer_handle_t* h = llm_route_infer(&req, &budget, on_chunk, &c);
    assert_non_null(h);
    assert_int_equal(llm_route_cancel(h), 0);
    assert_int_equal(llm_route_cancel(h), 0); /* idempotent */
    agent_os_sem_post(&g_mock.gate);
    llm_route_join(h);

    assert_int_equal(c.done_count, 1);
    assert_true(c.stop_reason < 0);
    assert_int_equal(c.text_chunks, 0);
}

static void test_infer_inflight_limit(void** state)
{
    (void)state;
    enum { N = LLM_ROUTE_MAX_INFLIGHT };
    collect_t c[N + 1];
    llm_infer_handle_t* h[N + 1];
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };

    /* Handles stay reserved until join, so the (N+1)th call must be refused
     * regardless of worker timing. */
    for (int i = 0; i <= N; i++) {
        collect_init(&c[i]);
        h[i] = llm_route_infer(&req, &budget, on_chunk, &c[i]);
    }
    for (int i = 0; i < N; i++) {
        assert_non_null(h[i]);
    }
    assert_null(h[N]);

    for (int i = 0; i < N; i++) {
        llm_route_join(h[i]);
    }

    /* A slot is free again after join. */
    collect_init(&c[N]);
    h[N] = llm_route_infer(&req, &budget, on_chunk, &c[N]);
    assert_non_null(h[N]);
    llm_route_join(h[N]);
}

static void test_infer_invalid_args(void** state)
{
    (void)state;
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    assert_null(llm_route_infer(NULL, &budget, on_chunk, NULL));
    assert_null(llm_route_infer(&req, NULL, on_chunk, NULL));
    assert_int_not_equal(llm_route_cancel(NULL), 0);
    assert_int_not_equal(llm_route_join(NULL), 0);
}

/* ── Tests: status JSON ──────────────────────────────────────── */

static void test_status_json(void** state)
{
    (void)state;
    char* json = llm_route_status_json();
    assert_non_null(json);
    assert_non_null(strstr(json, "\"backend_count\":2"));
    assert_non_null(strstr(json, "prem.example"));
    free(json);
}

/* ── Helpers for request/response tests ──────────────────────── */

static int init_custom(const llm_backend_t* list, int n)
{
    llm_route_deinit();
    llm_route_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    for (int i = 0; i < n; i++) {
        cfg.backends[i] = list[i];
    }
    cfg.backend_count = n;
    cfg.transport.request = mock_request;
    cfg.transport.transport_user = &g_mock;
    return llm_route_init(&cfg);
}

static void run_infer(int forced, const llm_request_t* req,
                      const llm_budget_t* budget, collect_t* c)
{
    collect_init(c);
    llm_infer_handle_t* h = forced < 0
        ? llm_route_infer(req, budget, on_chunk, c)
        : llm_route_infer_on(forced, req, budget, on_chunk, c);
    assert_non_null(h);
    assert_int_equal(llm_route_join(h), 0);
    assert_int_equal(c->done_count, 1);
}

/* ── Tests: request rules ────────────────────────────────────── */

static void test_request_provider_model_and_header(void** state)
{
    (void)state;
    llm_backend_t b;
    make_backend(&b, "api.xiaomimimo.com", 1, 0, "xiaomi/mimo-v2-flash");
    b.max_tokens = 16384;
    assert_int_equal(init_custom(&b, 1), 0);

    collect_t c;
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(-1, &req, &budget, &c);

    assert_non_null(strstr(g_mock.last_body, "\"model\":\"mimo-v2-flash\""));
    assert_non_null(strstr(g_mock.last_body, "\"max_completion_tokens\":16384"));
    assert_null(strstr(g_mock.last_body, "\"max_tokens\""));
    assert_non_null(strstr(g_mock.last_headers, "X-Model-Provider-Id: xiaomi\r\n"));
    assert_non_null(strstr(g_mock.last_headers, "Bearer sk-test"));
    /* system message first */
    const char* sys = strstr(g_mock.last_body, "\"role\":\"system\"");
    const char* usr = strstr(g_mock.last_body, "\"role\":\"user\"");
    assert_non_null(sys);
    assert_true(sys < usr);
}

static void test_request_openrouter_keeps_full_model(void** state)
{
    (void)state;
    llm_backend_t b;
    make_backend(&b, "openrouter.ai", 1, 0, "qwen/qwen3-coder:free");
    b.max_tokens = 100;
    b.max_tokens_field = LLM_MAXTOK_MAX_TOKENS; /* explicit override */
    assert_int_equal(init_custom(&b, 1), 0);

    collect_t c;
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(-1, &req, &budget, &c);

    assert_non_null(strstr(g_mock.last_body,
                           "\"model\":\"qwen/qwen3-coder:free\""));
    assert_non_null(strstr(g_mock.last_body, "\"max_tokens\":100"));
    assert_non_null(strstr(g_mock.last_headers, "X-Model-Provider-Id: qwen\r\n"));
}

static void test_request_no_token_limit_by_default(void** state)
{
    (void)state;
    collect_t c;
    llm_request_t req = simple_request();
    req.system_prompt = NULL;
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(-1, &req, &budget, &c);
    assert_null(strstr(g_mock.last_body, "max_tokens"));
    assert_null(strstr(g_mock.last_body, "max_completion_tokens"));
    assert_null(strstr(g_mock.last_body, "\"role\":\"system\""));
    assert_null(strstr(g_mock.last_headers, "X-Model-Provider-Id"));
}

static void test_request_tools_conversion(void** state)
{
    (void)state;
    collect_t c;
    llm_request_t req = simple_request();
    req.tools_json =
        "[{\"name\":\"amap.weather\",\"description\":\"w\","
        "\"input_schema\":{\"type\":\"object\",\"properties\":"
        "{\"city\":{\"type\":\"string\"}}}},"
        "{\"name\":\"get_time\"},"
        "{\"type\":\"function\",\"function\":{\"name\":\"raw_fn\","
        "\"parameters\":{\"type\":\"object\"}}}]";
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(-1, &req, &budget, &c);

    cJSON* body = cJSON_Parse(g_mock.last_body);
    assert_non_null(body);
    cJSON* tools = cJSON_GetObjectItem(body, "tools");
    assert_int_equal(cJSON_GetArraySize(tools), 3);

    cJSON* t0 = cJSON_GetArrayItem(tools, 0);
    assert_string_equal(cJSON_GetObjectItem(t0, "type")->valuestring,
                        "function");
    cJSON* f0 = cJSON_GetObjectItem(t0, "function");
    assert_string_equal(cJSON_GetObjectItem(f0, "name")->valuestring,
                        "amap_weather");
    assert_non_null(cJSON_GetObjectItem(cJSON_GetObjectItem(
        cJSON_GetObjectItem(f0, "parameters"), "properties"), "city"));

    cJSON* f1 = cJSON_GetObjectItem(cJSON_GetArrayItem(tools, 1), "function");
    cJSON* p1 = cJSON_GetObjectItem(f1, "parameters");
    assert_string_equal(cJSON_GetObjectItem(p1, "type")->valuestring,
                        "object");
    assert_true(cJSON_IsObject(cJSON_GetObjectItem(p1, "properties")));

    cJSON* f2 = cJSON_GetObjectItem(cJSON_GetArrayItem(tools, 2), "function");
    assert_string_equal(cJSON_GetObjectItem(f2, "name")->valuestring,
                        "raw_fn");
    cJSON_Delete(body);
}

static void test_request_empty_tools_omitted(void** state)
{
    (void)state;
    collect_t c;
    llm_request_t req = simple_request();
    req.tools_json = "[]";
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(-1, &req, &budget, &c);
    assert_null(strstr(g_mock.last_body, "\"tools\""));
}

/* ── Tests: response handling ────────────────────────────────── */

static void test_response_tool_calls(void** state)
{
    (void)state;
    g_mock.response =
        "{\"choices\":[{\"finish_reason\":\"tool_calls\",\"message\":{"
        "\"content\":null,\"reasoning_content\":\"think first\","
        "\"tool_calls\":["
        "{\"id\":\"call_1\",\"type\":\"function\",\"function\":"
        "{\"name\":\"amap_weather\",\"arguments\":\"{\\\"city\\\":\\\"bj\\\"}\"}},"
        "{\"id\":\"call_2\",\"type\":\"function\",\"function\":"
        "{\"name\":\"get_time\",\"arguments\":{\"tz\":\"UTC\"}}},"
        "{\"id\":\"call_3\",\"type\":\"function\",\"function\":"
        "{\"name\":\"no_args\"}}]}}],"
        "\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":4,"
        "\"total_tokens\":14}}";
    collect_t c;
    llm_request_t req = simple_request();
    req.tools_json = "[{\"name\":\"amap.weather\"},{\"name\":\"get_time\"}]";
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(-1, &req, &budget, &c);

    assert_int_equal(c.stop_reason, 1);
    assert_int_equal(c.text_chunks, 0);
    assert_int_equal(c.ncalls, 3);
    assert_string_equal(c.call_id[0], "call_1");
    assert_string_equal(c.call_name[0], "amap.weather"); /* restored */
    assert_string_equal(c.call_args[0], "{\"city\":\"bj\"}");
    assert_string_equal(c.call_name[1], "get_time");
    assert_string_equal(c.call_args[1], "{\"tz\":\"UTC\"}");
    assert_string_equal(c.call_args[2], "{}");
    assert_string_equal(c.reasoning, "think first");
    assert_int_equal(c.total_tokens, 14);
    assert_int_equal(c.http_status, 200);
}

static void test_response_tool_calls_with_stop_reason(void** state)
{
    (void)state;
    g_mock.response =
        "{\"choices\":[{\"finish_reason\":\"stop\",\"message\":{"
        "\"content\":\"\",\"tool_calls\":[{\"id\":\"a\",\"function\":"
        "{\"name\":\"get_time\",\"arguments\":\"{}\"}}]}}]}";
    collect_t c;
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(-1, &req, &budget, &c);
    assert_int_equal(c.stop_reason, 1);
    assert_int_equal(c.ncalls, 1);
}

static void test_response_tool_call_cap(void** state)
{
    (void)state;
    static char resp[4096];
    int n = snprintf(resp, sizeof(resp),
                     "{\"choices\":[{\"message\":{\"tool_calls\":[");
    for (int i = 0; i < LLM_ROUTE_MAX_TOOL_CALLS + 2; i++) {
        n += snprintf(resp + n, sizeof(resp) - n,
                      "%s{\"id\":\"c%d\",\"function\":{\"name\":\"t%d\","
                      "\"arguments\":\"{}\"}}", i ? "," : "", i, i);
    }
    snprintf(resp + n, sizeof(resp) - n, "]}}]}");
    g_mock.response = resp;

    collect_t c;
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(-1, &req, &budget, &c);
    assert_int_equal(c.ncalls, LLM_ROUTE_MAX_TOOL_CALLS);
    assert_string_equal(c.call_name[0], "t0");
}

static void test_response_full_text(void** state)
{
    (void)state;
    enum { LEN = 20000 };
    char* text = malloc(LEN + 1);
    memset(text, 'a', LEN);
    text[LEN] = '\0';
    char* resp = malloc(LEN + 128);
    snprintf(resp, LEN + 128,
             "{\"choices\":[{\"message\":{\"content\":\"%s\"}}]}", text);
    g_mock.response = resp;

    collect_t c;
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(-1, &req, &budget, &c);
    assert_int_equal(c.text_len, LEN);
    assert_int_equal(c.stop_reason, 0);
    free(text);
    free(resp);
}

static void test_response_xml_fallback(void** state)
{
    (void)state;
    g_mock.response =
        "{\"choices\":[{\"message\":{\"content\":"
        "\"<tool_call><function=get_time><parameter=tz>UTC</parameter>"
        "</function></tool_call>\"}}]}";
    collect_t c;
    llm_request_t req = simple_request();
    req.tools_json = "[{\"name\":\"get_time\"}]";
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(-1, &req, &budget, &c);
    assert_int_equal(c.ncalls, 1);
    assert_string_equal(c.call_name[0], "get_time");
    assert_string_equal(c.call_args[0], "{\"tz\":\"UTC\"}");
    assert_string_equal(c.call_id[0], "xml_0");
    assert_int_equal(c.stop_reason, 1);
    assert_int_equal(c.text_chunks, 0); /* markup is not shown as text */
}

/* A plain chat cannot run tool calls, so markup stays as the reply. */
static void test_response_xml_kept_without_tools(void** state)
{
    (void)state;
    g_mock.response =
        "{\"choices\":[{\"message\":{\"content\":"
        "\"<tool_call><function=get_time></function></tool_call>\"},"
        "\"finish_reason\":\"stop\"}]}";
    collect_t c;
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(-1, &req, &budget, &c);
    assert_int_equal(c.ncalls, 0);
    assert_int_equal(c.stop_reason, 0);
    assert_string_equal(c.text,
                        "<tool_call><function=get_time></function></tool_call>");
}

static void test_response_ns_xml_fallback(void** state)
{
    (void)state;
    g_mock.response =
        "{\"choices\":[{\"message\":{\"content\":"
        "\"<mm:tool_call><invoke name=\\\"amap_weather\\\">"
        "<parameter name=\\\"city\\\">sh</parameter></invoke>"
        "</mm:tool_call>\"}}]}";
    collect_t c;
    llm_request_t req = simple_request();
    req.tools_json = "[{\"name\":\"amap.weather\"}]";
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(-1, &req, &budget, &c);
    assert_int_equal(c.ncalls, 1);
    assert_string_equal(c.call_name[0], "amap.weather");
    assert_string_equal(c.call_args[0], "{\"city\":\"sh\"}");
    assert_string_equal(c.call_id[0], "nsxml_0");
}

static void test_response_xml_ignored_with_standard_calls(void** state)
{
    (void)state;
    g_mock.response =
        "{\"choices\":[{\"message\":{\"content\":"
        "\"<tool_call><function=x></function></tool_call>\","
        "\"tool_calls\":[{\"id\":\"s\",\"function\":{\"name\":\"get_time\","
        "\"arguments\":\"{}\"}}]}}]}";
    collect_t c;
    llm_request_t req = simple_request();
    req.tools_json = "[{\"name\":\"get_time\"}]";
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(-1, &req, &budget, &c);
    assert_int_equal(c.ncalls, 1);
    assert_string_equal(c.call_name[0], "get_time");
    assert_int_equal(c.text_chunks, 1);
}

static void test_response_too_large(void** state)
{
    (void)state;
    size_t len = LLM_ROUTE_MAX_RESP_SIZE + 1;
    char* resp = malloc(len + 1);
    memset(resp, ' ', len);
    resp[len] = '\0';
    g_mock.response = resp;

    collect_t c;
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(-1, &req, &budget, &c);
    assert_true(c.stop_reason < 0);
    assert_string_equal(c.error, "response too large");
    free(resp);
}

static void test_response_http_error_detail(void** state)
{
    (void)state;
    g_mock.status = 400;
    g_mock.response = "{\"error\":{\"message\":\"bad model\"}}";
    collect_t c;
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_PREMIUM };
    run_infer(-1, &req, &budget, &c);
    assert_true(c.stop_reason < 0);
    assert_int_equal(c.http_status, 400);
    assert_int_equal(c.backend, 1);
    assert_non_null(strstr(c.error, "bad model"));
}

/* ── Tests: 429 retry ────────────────────────────────────────── */

static void test_rate_limit_retry_then_success(void** state)
{
    (void)state;
    g_mock.script_len = 2;
    g_mock.script_status[0] = 429;
    g_mock.script_resp[0] = "{\"error\":\"slow down\"}";
    g_mock.script_status[1] = 200;
    g_mock.script_resp[1] = OK_RESPONSE;

    collect_t c;
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(-1, &req, &budget, &c);
    assert_int_equal(g_mock.calls, 2);
    assert_string_equal(c.text, "hi there");
    assert_int_equal(c.stop_reason, 0);
}

static void test_rate_limit_retry_cancellable(void** state)
{
    (void)state;
    g_mock.status = 429;
    g_mock.response = "{}";

    collect_t c;
    collect_init(&c);
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    llm_infer_handle_t* h = llm_route_infer(&req, &budget, on_chunk, &c);
    assert_non_null(h);
    agent_os_sleep_ms(200);
    llm_route_cancel(h);
    llm_route_join(h);
    assert_int_equal(c.done_count, 1);
    assert_true(c.stop_reason < 0);
    assert_string_equal(c.error, "cancelled");
    assert_int_equal(g_mock.calls, 1); /* no retry after cancel */
}

/* ── Tests: forced backend ───────────────────────────────────── */

static void test_infer_on_forces_backend(void** state)
{
    (void)state;
    collect_t c;
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_PREMIUM };
    run_infer(0, &req, &budget, &c);
    assert_int_equal(c.backend, 0);
    assert_string_equal(g_mock.last_host, "cheap.example");

    run_infer(3, &req, &budget, &c);
    assert_true(c.stop_reason < 0);
    assert_string_equal(c.error, "backend not configured");

    assert_null(llm_route_infer_on(-1, &req, &budget, on_chunk, &c));
    assert_null(llm_route_infer_on(LLM_ROUTE_MAX_BACKENDS, &req, &budget,
                                   on_chunk, &c));
}

/* ── Tests: vision ───────────────────────────────────────────── */

/* ── Tests: per-turn routing ─────────────────────────────────── */

/* Backend 0 efficient (tier 0), backend 1 capable (tier 1). */
static int setup_tiers(void** state)
{
    int rc = setup(state);
    llm_backend_t b;
    llm_route_get_backend(1, &b);
    b.tier = 1;
    llm_route_set_backend(1, &b);
    return rc;
}

static llm_route_turn_t turn_of(int iteration, int results, int ok, int err)
{
    llm_route_turn_t t;
    memset(&t, 0, sizeof(t));
    t.session = "cli:console";
    t.user_turn = 1;
    t.iteration = iteration;
    t.results = results;
    t.successes = ok;
    t.errors = err;
    t.task_text = "check the weather";
    return t;
}

static llm_route_decision_t decide(const llm_route_turn_t* t,
                                   llm_complexity_t cx)
{
    llm_route_decision_t d;
    assert_int_equal(llm_route_decide(t, cx, false, &d), 0);
    return d;
}

static void test_decide_single_tier_is_default(void** state)
{
    (void)state;
    llm_route_turn_t t = turn_of(2, 1, 0, 1);
    t.repeated_failures = 5;
    llm_route_decision_t d = decide(&t, LLM_COMPLEXITY_SIMPLE);
    assert_int_equal(d.source, LLM_DECIDE_DEFAULT);
    assert_true(d.backend >= 0);
}

static void test_decide_first_call_by_complexity(void** state)
{
    (void)state;
    llm_route_turn_t t = turn_of(0, 0, 0, 0);
    llm_route_decision_t d = decide(&t, LLM_COMPLEXITY_SIMPLE);
    assert_int_equal(d.backend, 0);
    assert_false(d.capable);
    assert_int_equal(d.source, LLM_DECIDE_DEFAULT);

    t.session = "other";
    d = decide(&t, LLM_COMPLEXITY_COMPLEX);
    assert_int_equal(d.backend, 1);
    assert_true(d.capable);
    assert_int_equal(d.source, LLM_DECIDE_DEFAULT);
}

static void test_decide_signals(void** state)
{
    (void)state;
    /* Clean progress is confident toward efficient. */
    llm_route_turn_t t = turn_of(1, 2, 2, 0);
    llm_route_decision_t d = decide(&t, LLM_COMPLEXITY_SIMPLE);
    assert_int_equal(d.source, LLM_DECIDE_SIGNALS);
    assert_false(d.capable);
    assert_true(d.confidence_pct > 50);

    /* One failing call alone stays in the ambiguous band. */
    t = turn_of(1, 1, 0, 1);
    d = decide(&t, LLM_COMPLEXITY_SIMPLE);
    assert_int_equal(d.source, LLM_DECIDE_DEFAULT);
    assert_false(d.capable);

    /* Failing and stuck for several rounds escalates. */
    t = turn_of(3, 1, 0, 1);
    d = decide(&t, LLM_COMPLEXITY_SIMPLE);
    assert_int_equal(d.source, LLM_DECIDE_SIGNALS);
    assert_true(d.capable);
    assert_int_equal(d.backend, 1);
}

static void test_decide_hold_after_escalation(void** state)
{
    (void)state;
    llm_route_turn_t t = turn_of(1, 1, 0, 1);
    t.repeated_failures = 2;
    llm_route_decision_t d = decide(&t, LLM_COMPLEXITY_SIMPLE);
    assert_int_equal(d.source, LLM_DECIDE_OVERRIDE);
    assert_true(d.capable);

    /* Default hold is two calls, even with clean signals. */
    llm_route_turn_t clean = turn_of(2, 2, 2, 0);
    for (int i = 0; i < 2; i++) {
        d = decide(&clean, LLM_COMPLEXITY_SIMPLE);
        assert_int_equal(d.source, LLM_DECIDE_HOLD);
        assert_true(d.capable);
    }
    d = decide(&clean, LLM_COMPLEXITY_SIMPLE);
    assert_int_equal(d.source, LLM_DECIDE_SIGNALS);
    assert_false(d.capable);

    /* Other sessions are not affected; ending one drops its hold. */
    t.session = "s2";
    decide(&t, LLM_COMPLEXITY_SIMPLE);
    llm_route_session_end("s2");
    clean.session = "s2";
    d = decide(&clean, LLM_COMPLEXITY_SIMPLE);
    assert_int_equal(d.source, LLM_DECIDE_SIGNALS);

    /* NULL ends every session. */
    decide(&t, LLM_COMPLEXITY_SIMPLE);
    llm_route_session_end(NULL);
    d = decide(&clean, LLM_COMPLEXITY_SIMPLE);
    assert_int_equal(d.source, LLM_DECIDE_SIGNALS);
}

static void test_decide_pin_and_critical(void** state)
{
    (void)state;
    llm_route_policy_t p;
    llm_route_get_policy(&p);
    p.capable_hold_turns = -1;
    llm_route_set_policy(&p);

    llm_route_turn_t t = turn_of(1, 1, 0, 1);
    t.critical = true;
    llm_route_decision_t d = decide(&t, LLM_COMPLEXITY_SIMPLE);
    assert_int_equal(d.source, LLM_DECIDE_OVERRIDE);
    llm_route_turn_t clean = turn_of(2, 2, 2, 0);
    for (int i = 0; i < 5; i++) {
        d = decide(&clean, LLM_COMPLEXITY_SIMPLE);
        assert_int_equal(d.source, LLM_DECIDE_HOLD);
    }
}

static void test_decide_profiles(void** state)
{
    (void)state;
    llm_route_turn_t t = turn_of(1, 2, 2, 0);
    llm_route_set_profile(LLM_ROUTE_PREMIUM);
    llm_route_decision_t d = decide(&t, LLM_COMPLEXITY_SIMPLE);
    assert_true(d.capable);
    assert_int_equal(d.source, LLM_DECIDE_PROFILE);

    llm_route_set_profile(LLM_ROUTE_ECO);
    t = turn_of(4, 1, 0, 1);
    d = decide(&t, LLM_COMPLEXITY_COMPLEX);
    assert_false(d.capable);
    assert_int_equal(d.source, LLM_DECIDE_PROFILE);
    t.critical = true;
    d = decide(&t, LLM_COMPLEXITY_SIMPLE);
    assert_true(d.capable);
    assert_int_equal(d.source, LLM_DECIDE_OVERRIDE);
}

static void set_judge(int backend, uint32_t timeout_ms)
{
    llm_route_policy_t p;
    llm_route_get_policy(&p);
    p.judge_backend = backend;
    p.judge_timeout_ms = timeout_ms;
    llm_route_set_policy(&p);
}

static void test_judge_once_per_user_turn(void** state)
{
    (void)state;
    set_judge(0, 2000);
    g_mock.response =
        "{\"choices\":[{\"message\":{\"content\":"
        "\"{\\\"p_solve\\\": 0.2}\"},\"finish_reason\":\"stop\"}]}";

    llm_route_turn_t t = turn_of(1, 1, 0, 1); /* ambiguous */
    llm_route_decision_t d = decide(&t, LLM_COMPLEXITY_SIMPLE);
    assert_int_equal(d.source, LLM_DECIDE_JUDGE);
    assert_true(d.capable);
    assert_int_equal(g_mock.calls, 1);
    assert_non_null(strstr(g_mock.last_body, "check the weather"));

    /* Same user turn, after the hold: verdict reused, no new call. */
    decide(&t, LLM_COMPLEXITY_SIMPLE);
    decide(&t, LLM_COMPLEXITY_SIMPLE);
    d = decide(&t, LLM_COMPLEXITY_SIMPLE);
    assert_int_equal(d.source, LLM_DECIDE_JUDGE);
    assert_int_equal(g_mock.calls, 1);

    /* A new user turn asks again. */
    llm_route_session_end("cli:console");
    t.user_turn = 2;
    g_mock.response =
        "{\"choices\":[{\"message\":{\"content\":\"0.9\"}}]}";
    d = decide(&t, LLM_COMPLEXITY_SIMPLE);
    assert_int_equal(d.source, LLM_DECIDE_JUDGE);
    assert_false(d.capable);
    assert_int_equal(g_mock.calls, 2);
}

static void test_judge_fail_open(void** state)
{
    (void)state;
    set_judge(0, 2000);
    g_mock.response =
        "{\"choices\":[{\"message\":{\"content\":\"not sure\"}}]}";
    llm_route_turn_t t = turn_of(1, 1, 0, 1);
    llm_route_decision_t d = decide(&t, LLM_COMPLEXITY_SIMPLE);
    assert_int_equal(d.source, LLM_DECIDE_DEFAULT);
    assert_false(d.capable);
    /* The failed attempt still uses up this turn's judge. */
    decide(&t, LLM_COMPLEXITY_SIMPLE);
    assert_int_equal(g_mock.calls, 1);

    char* js = llm_route_status_json();
    assert_non_null(strstr(js, "\"failures\":1"));
    free(js);
}

static void test_judge_timeout(void** state)
{
    (void)state;
    set_judge(0, 150);
    g_mock.block = true;
    llm_route_turn_t t = turn_of(1, 1, 0, 1);
    uint32_t t0 = agent_os_sec();
    llm_route_decision_t d = decide(&t, LLM_COMPLEXITY_SIMPLE);
    assert_true(agent_os_sec() - t0 <= 2);
    assert_int_equal(d.source, LLM_DECIDE_DEFAULT);

    /* Let the detached judge finish; after the transport returns it no
     * longer touches the mock. The pause lets it free its handle. */
    agent_os_sem_post(&g_mock.gate);
    for (;;) {
        agent_os_mutex_lock(&g_mock_lock);
        int done = g_mock.returned;
        agent_os_mutex_unlock(&g_mock_lock);
        if (done) {
            break;
        }
        agent_os_sleep_ms(10);
    }
    agent_os_sleep_ms(100);

    char* js = llm_route_status_json();
    assert_non_null(strstr(js, "\"timeouts\":1"));
    free(js);
}

/* ── Tests: failover and tier prompt ─────────────────────────── */

static void run_failover(int status, const char* resp, bool allow,
                         collect_t* c)
{
    g_mock.script_status[0] = status;
    g_mock.script_resp[0] = resp;
    g_mock.script_status[1] = 200;
    g_mock.script_resp[1] = OK_RESPONSE;
    g_mock.script_len = 2;
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO,
                            .allow_failover = allow };
    run_infer(0, &req, &budget, c);
}

static void test_failover_eligible(void** state)
{
    (void)state;
    collect_t c;
    run_failover(503, "busy", true, &c);
    assert_int_equal(c.stop_reason, 0);
    assert_int_equal(c.backend, 1);
    assert_int_equal(g_mock.calls, 2);
    assert_string_equal(c.text, "hi there");
}

static void test_failover_context_window(void** state)
{
    (void)state;
    collect_t c;
    run_failover(400, "{\"error\":{\"message\":\"This model's maximum "
                 "context length is 8192 tokens\"}}", true, &c);
    assert_int_equal(c.backend, 1);
    assert_int_equal(g_mock.calls, 2);
}

static void test_failover_not_for_plain_400(void** state)
{
    (void)state;
    collect_t c;
    run_failover(400, "bad request", true, &c);
    assert_true(c.stop_reason < 0);
    assert_int_equal(g_mock.calls, 1);
}

static void test_failover_needs_budget_flag(void** state)
{
    (void)state;
    collect_t c;
    run_failover(503, "busy", false, &c);
    assert_true(c.stop_reason < 0);
    assert_int_equal(g_mock.calls, 1);
}

static void test_tier_prompt_appended(void** state)
{
    (void)state;
    llm_backend_t b;
    llm_route_get_backend(1, &b);
    snprintf(b.tier_prompt, sizeof(b.tier_prompt), "Think step by step.");
    llm_route_set_backend(1, &b);

    collect_t c;
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(1, &req, &budget, &c);
    assert_non_null(strstr(g_mock.last_body,
                           "\"be brief\\n\\nThink step by step.\""));

    run_infer(0, &req, &budget, &c);
    assert_null(strstr(g_mock.last_body, "Think step"));
}

static void test_status_reports_routing(void** state)
{
    (void)state;
    llm_route_turn_t t = turn_of(0, 0, 0, 0);
    decide(&t, LLM_COMPLEXITY_SIMPLE);
    char* js = llm_route_status_json();
    assert_non_null(js);
    assert_non_null(strstr(js, "\"routing\""));
    assert_non_null(strstr(js, "\"default\":1"));
    assert_non_null(strstr(js, "\"efficient\":1"));
    assert_non_null(strstr(js, "\"tier\":1"));
    free(js);
}

/* Slots must be reusable many times over: with the worker pool this is
 * the same two workers serving every call. */
static void test_many_sequential_infers(void** state)
{
    (void)state;
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    for (int i = 0; i < 3 * LLM_ROUTE_MAX_INFLIGHT + 5; i++) {
        collect_t c;
        run_infer(i % 2, &req, &budget, &c);
        assert_string_equal(c.text, "hi there");
    }
    assert_int_equal(g_mock.calls, 3 * LLM_ROUTE_MAX_INFLIGHT + 5);
}

static void test_b64_vectors(void** state)
{
    (void)state;
    static const struct { const char* in; const char* out; } v[] = {
        { "", "" }, { "f", "Zg==" }, { "fo", "Zm8=" }, { "foo", "Zm9v" },
        { "foob", "Zm9vYg==" }, { "fooba", "Zm9vYmE=" },
        { "foobar", "Zm9vYmFy" },
    };
    char buf[16];
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        size_t n = llm_route_b64_encode((const unsigned char*)v[i].in,
                                        strlen(v[i].in), NULL);
        assert_int_equal(n, strlen(v[i].out));
        llm_route_b64_encode((const unsigned char*)v[i].in, strlen(v[i].in),
                             buf);
        buf[n] = '\0';
        assert_string_equal(buf, v[i].out);
    }
}

static void init_text_and_vision(void)
{
    llm_backend_t b[2];
    make_backend(&b[0], "text.example", 0, 0, "text-model");
    make_backend(&b[1], "api.xiaomimimo.com", 3, 5, "xiaomi/mimo-v2-omni");
    b[1].vision = true;
    b[1].max_tokens = 4096;
    assert_int_equal(init_custom(b, 2), 0);
}

static void test_vision_request_body(void** state)
{
    (void)state;
    init_text_and_vision();

    collect_t c;
    llm_request_t req;
    memset(&req, 0, sizeof(req));
    req.image = (const unsigned char*)"abc";
    req.image_len = 3;
    req.image_mime = "image/png";
    req.prompt = "describe \"it\"";
    llm_budget_t budget = { .quality = LLM_ROUTE_ECO }; /* would pick 0 */
    run_infer(-1, &req, &budget, &c);

    assert_int_equal(c.backend, 1);
    assert_string_equal(g_mock.last_host, "api.xiaomimimo.com");
    cJSON* body = cJSON_Parse(g_mock.last_body);
    assert_non_null(body);
    assert_string_equal(cJSON_GetObjectItem(body, "model")->valuestring,
                        "mimo-v2-omni");
    assert_int_equal(
        (int)cJSON_GetObjectItem(body, "max_completion_tokens")->valuedouble,
        4096);
    cJSON* msgs = cJSON_GetObjectItem(body, "messages");
    assert_int_equal(cJSON_GetArraySize(msgs), 1);
    cJSON* content = cJSON_GetObjectItem(cJSON_GetArrayItem(msgs, 0),
                                         "content");
    cJSON* text = cJSON_GetArrayItem(content, 0);
    assert_string_equal(cJSON_GetObjectItem(text, "text")->valuestring,
                        "describe \"it\"");
    cJSON* img = cJSON_GetArrayItem(content, 1);
    assert_string_equal(cJSON_GetObjectItem(img, "type")->valuestring,
                        "image_url");
    assert_string_equal(cJSON_GetObjectItem(cJSON_GetObjectItem(img,
                            "image_url"), "url")->valuestring,
                        "data:image/png;base64,YWJj");
    cJSON_Delete(body);
}

static void test_vision_large_image(void** state)
{
    (void)state;
    init_text_and_vision();

    enum { N = 96 * 1024 };
    unsigned char* img = malloc(N);
    for (int i = 0; i < N; i++) {
        img[i] = (unsigned char)(i * 131 + 7);
    }

    collect_t c;
    llm_request_t req;
    memset(&req, 0, sizeof(req));
    req.messages_json = "[{\"role\":\"user\",\"content\":\"earlier\"}]";
    req.image = img;
    req.image_len = N;
    req.prompt = "what is this";
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(-1, &req, &budget, &c);

    cJSON* body = cJSON_Parse(g_mock.last_body);
    assert_non_null(body);
    cJSON* msgs = cJSON_GetObjectItem(body, "messages");
    assert_int_equal(cJSON_GetArraySize(msgs), 2); /* history + image */
    cJSON* content = cJSON_GetObjectItem(cJSON_GetArrayItem(msgs, 1),
                                         "content");
    const char* url = cJSON_GetObjectItem(cJSON_GetObjectItem(
        cJSON_GetArrayItem(content, 1), "image_url"), "url")->valuestring;
    const char* prefix = "data:image/jpeg;base64,";
    assert_int_equal(strncmp(url, prefix, strlen(prefix)), 0);

    char* expect = malloc(llm_route_b64_encode(img, N, NULL) + 1);
    size_t elen = llm_route_b64_encode(img, N, expect);
    expect[elen] = '\0';
    assert_string_equal(url + strlen(prefix), expect);
    free(expect);
    cJSON_Delete(body);
    free(img);
}

static void test_vision_bad_mime_defaults_to_jpeg(void** state)
{
    (void)state;
    init_text_and_vision();
    collect_t c;
    llm_request_t req;
    memset(&req, 0, sizeof(req));
    req.image = (const unsigned char*)"x";
    req.image_len = 1;
    req.image_mime = "image/png\",\"x\":\"";
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(-1, &req, &budget, &c);
    assert_non_null(strstr(g_mock.last_body, "data:image/jpeg;base64,eA=="));
    cJSON* body = cJSON_Parse(g_mock.last_body);
    assert_non_null(body);
    cJSON_Delete(body);
}

static void test_vision_without_vision_backend(void** state)
{
    (void)state;
    collect_t c;
    llm_request_t req;
    memset(&req, 0, sizeof(req));
    req.image = (const unsigned char*)"x";
    req.image_len = 1;
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    run_infer(-1, &req, &budget, &c);
    assert_true(c.stop_reason < 0);
    assert_string_equal(c.error, "no backend available");
    assert_int_equal(g_mock.calls, 0);
}

static void test_vision_zero_length_image_rejected(void** state)
{
    (void)state;
    llm_request_t req;
    memset(&req, 0, sizeof(req));
    req.image = (const unsigned char*)"x";
    req.image_len = 0;
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    assert_null(llm_route_infer(&req, &budget, on_chunk, NULL));
}

static void test_infer_with_inline_backend(void** state)
{
    (void)state;
    llm_backend_t b;
    make_backend(&b, "inline.example", 0, 0, "acme/inline-model");
    b.max_tokens = 77;

    collect_t c;
    llm_request_t req = simple_request();
    llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
    collect_init(&c);
    llm_infer_handle_t* h = llm_route_infer_with(&b, &req, &budget,
                                                 on_chunk, &c);
    assert_non_null(h);
    llm_route_join(h);
    assert_string_equal(g_mock.last_host, "inline.example");
    assert_non_null(strstr(g_mock.last_body, "\"model\":\"inline-model\""));
    assert_non_null(strstr(g_mock.last_body, "\"max_tokens\":77"));
    assert_string_equal(c.text, "hi there");
    assert_int_equal(c.backend, -1);

    /* Router metrics untouched by inline calls. */
    llm_backend_t t;
    assert_int_equal(llm_route_get_backend(0, &t), 0);
    assert_int_equal(t.total_calls, 0);
    assert_int_equal(llm_route_get_backend(1, &t), 0);
    assert_int_equal(t.total_calls, 0);

    llm_backend_t empty;
    memset(&empty, 0, sizeof(empty));
    assert_null(llm_route_infer_with(&empty, &req, &budget, on_chunk, &c));
    assert_null(llm_route_infer_with(NULL, &req, &budget, on_chunk, &c));
}

static void test_public_select_and_report(void** state)
{
    (void)state;
    assert_int_equal(llm_route_select(LLM_COMPLEXITY_MEDIUM,
                                      LLM_ROUTE_PREMIUM, 0, false), 1);
    assert_int_equal(llm_route_select(LLM_COMPLEXITY_MEDIUM,
                                      LLM_ROUTE_ECO, 0, false), 0);
    assert_int_equal(llm_route_select(LLM_COMPLEXITY_MEDIUM,
                                      LLM_ROUTE_AUTO, 0, true), -1);

    llm_route_report_success(1);
    llm_route_report_latency(1, 1200);
    llm_route_report_tokens(1, 5, 7);
    llm_backend_t t;
    assert_int_equal(llm_route_get_backend(1, &t), 0);
    assert_int_equal(t.total_calls, 1);
    assert_int_equal(t.avg_latency_ms, 1200);
    assert_int_equal(t.total_prompt_tokens, 5);
    assert_int_equal(t.total_completion_tokens, 7);

    llm_route_report_failure(1);
    assert_int_equal(llm_route_get_backend(1, &t), 0);
    assert_int_equal(t.fail_count, 1);
    assert_int_equal(t.total_failures, 1);
}

int main(int argc, char* argv[])
{
    (void)argc;
    (void)argv;

    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_init_rejects_missing_transport),
        cmocka_unit_test(test_complexity_simple),
        cmocka_unit_test(test_complexity_complex),
        cmocka_unit_test_setup_teardown(test_select_premium_prefers_expensive,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_select_eco_prefers_cheap,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_select_cost_cap_excludes_expensive,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_select_no_backend,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_infer_success_streams_text_and_done,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_infer_transport_error_reports_failure,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_infer_bad_json_is_error,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_infer_without_backend_finishes_with_error,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_infer_cancel,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_infer_inflight_limit,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_infer_invalid_args,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_status_json,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_request_provider_model_and_header,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_request_openrouter_keeps_full_model,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_request_no_token_limit_by_default,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_request_tools_conversion,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_request_empty_tools_omitted,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_response_tool_calls,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_response_tool_calls_with_stop_reason,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_response_tool_call_cap,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_response_full_text,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_response_xml_fallback,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_response_ns_xml_fallback,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_response_xml_kept_without_tools,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_response_xml_ignored_with_standard_calls,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_response_too_large,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_response_http_error_detail,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_rate_limit_retry_then_success,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_rate_limit_retry_cancellable,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_infer_on_forces_backend,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_vision_request_body,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_vision_large_image,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_vision_bad_mime_defaults_to_jpeg,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_vision_without_vision_backend,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_vision_zero_length_image_rejected,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_many_sequential_infers,
                                        setup, teardown),
        cmocka_unit_test(test_b64_vectors),
        cmocka_unit_test_setup_teardown(test_decide_single_tier_is_default,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_decide_first_call_by_complexity,
                                        setup_tiers, teardown),
        cmocka_unit_test_setup_teardown(test_decide_signals,
                                        setup_tiers, teardown),
        cmocka_unit_test_setup_teardown(test_decide_hold_after_escalation,
                                        setup_tiers, teardown),
        cmocka_unit_test_setup_teardown(test_decide_pin_and_critical,
                                        setup_tiers, teardown),
        cmocka_unit_test_setup_teardown(test_decide_profiles,
                                        setup_tiers, teardown),
        cmocka_unit_test_setup_teardown(test_judge_once_per_user_turn,
                                        setup_tiers, teardown),
        cmocka_unit_test_setup_teardown(test_judge_fail_open,
                                        setup_tiers, teardown),
        cmocka_unit_test_setup_teardown(test_judge_timeout,
                                        setup_tiers, teardown),
        cmocka_unit_test_setup_teardown(test_failover_eligible,
                                        setup_tiers, teardown),
        cmocka_unit_test_setup_teardown(test_failover_context_window,
                                        setup_tiers, teardown),
        cmocka_unit_test_setup_teardown(test_failover_not_for_plain_400,
                                        setup_tiers, teardown),
        cmocka_unit_test_setup_teardown(test_failover_needs_budget_flag,
                                        setup_tiers, teardown),
        cmocka_unit_test_setup_teardown(test_tier_prompt_appended,
                                        setup_tiers, teardown),
        cmocka_unit_test_setup_teardown(test_status_reports_routing,
                                        setup_tiers, teardown),
        cmocka_unit_test_setup_teardown(test_infer_with_inline_backend,
                                        setup, teardown),
        cmocka_unit_test_setup_teardown(test_public_select_and_report,
                                        setup, teardown),
    };

    return cmocka_run_group_tests(tests, NULL, NULL);
}
