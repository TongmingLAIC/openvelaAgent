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

/* Host evaluation of llm_route routing against single-model baselines.
 *
 * Runs each task through a minimal tool-calling agent loop (the same
 * signal classification agent_main uses) against real backends, under
 * several strategies, and writes one JSON line per run (results) and per
 * LLM call (decisions). "--replay" re-runs only the routing decisions
 * recorded in a decisions file under other policies, without network.
 *
 *   MIMO_API_KEY=... eval run tasks.json out_dir [strategies] [reps]
 *   eval replay out_dir/decisions.jsonl
 */

#include "llm_route/llm_route.h"
#include "agent_os/agent_os.h"
#include "cJSON.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_ITER     8
#define ROUTE_WINDOW 3
#define EFFICIENT    0
#define CAPABLE      1

static const char* s_host = "api.xiaomimimo.com";
static const char* s_models[2] = { "mimo-v2.6-flash", "mimo-v2.6-pro" };

/* ── curl transport ──────────────────────────────────────────── */

static int curl_request(const char* host, const char* port, const char* path,
                        const char* headers, const char* body,
                        size_t body_len, llm_body_chunk_fn on_body,
                        void* ctx, void* user)
{
    (void)user;
    char hdr_path[] = "/tmp/lre_hXXXXXX";
    char body_path[] = "/tmp/lre_bXXXXXX";
    char resp_path[] = "/tmp/lre_rXXXXXX";
    int fh = mkstemp(hdr_path);
    int fb = mkstemp(body_path);
    int fr = mkstemp(resp_path);
    if (fh < 0 || fb < 0 || fr < 0) {
        return -1;
    }
    /* Headers go through a 0600 file so the key is not on a command line. */
    for (const char* p = headers ? headers : ""; *p; p++) {
        if (*p != '\r' && write(fh, p, 1) != 1) {
            break;
        }
    }
    if (write(fb, body, body_len) != (ssize_t)body_len) {
        close(fh);
        close(fb);
        close(fr);
        return -1;
    }
    close(fh);
    close(fb);
    close(fr);

    char cmd[512];
    snprintf(cmd, sizeof(cmd),
             "curl -sS -m 150 -X POST -H @%s --data-binary @%s -o %s "
             "-w '%%{http_code}' 'https://%s:%s%s' 2>/dev/null",
             hdr_path, body_path, resp_path, host, port, path);
    FILE* p = popen(cmd, "r");
    int status = -1;
    if (p) {
        char out[16] = { 0 };
        if (fgets(out, sizeof(out), p)) {
            status = atoi(out);
        }
        if (pclose(p) != 0 || status <= 0) {
            status = -1;
        }
    }
    unlink(hdr_path);
    unlink(body_path);

    if (status > 0) {
        FILE* f = fopen(resp_path, "rb");
        if (f) {
            char buf[8192];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
                on_body(buf, n, ctx);
            }
            fclose(f);
        }
    }
    unlink(resp_path);
    return status;
}

/* ── Mock tools ──────────────────────────────────────────────── */

typedef struct {
    char alarm[16];
} env_t;

static const char s_tools_json[] =
    "["
    "{\"name\":\"list_files\",\"description\":\"List files in a directory. "
    "Notes are in /notes.\",\"input_schema\":{\"type\":\"object\","
    "\"properties\":{\"dir\":{\"type\":\"string\"}},\"required\":[\"dir\"]}},"
    "{\"name\":\"read_file\",\"description\":\"Read a file by full path.\","
    "\"input_schema\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":"
    "\"string\"}},\"required\":[\"path\"]}},"
    "{\"name\":\"get_weather\",\"description\":\"Weather forecast for a city "
    "on a date.\",\"input_schema\":{\"type\":\"object\",\"properties\":{"
    "\"city\":{\"type\":\"string\"},\"date\":{\"type\":\"string\","
    "\"description\":\"YYYY-MM-DD\"}},\"required\":[\"city\",\"date\"]}},"
    "{\"name\":\"get_steps\",\"description\":\"Step count for one day.\","
    "\"input_schema\":{\"type\":\"object\",\"properties\":{\"date\":{\"type\":"
    "\"string\",\"description\":\"YYYY-MM-DD\"}},\"required\":[\"date\"]}},"
    "{\"name\":\"convert_currency\",\"description\":\"Convert an amount "
    "between currencies.\",\"input_schema\":{\"type\":\"object\","
    "\"properties\":{\"amount\":{\"type\":\"number\"},\"from\":{\"type\":"
    "\"string\"},\"to\":{\"type\":\"string\"}},\"required\":[\"amount\","
    "\"from\",\"to\"]}},"
    "{\"name\":\"calculator\",\"description\":\"Evaluate an arithmetic "
    "expression with + - * / and parentheses.\",\"input_schema\":{\"type\":"
    "\"object\",\"properties\":{\"expression\":{\"type\":\"string\"}},"
    "\"required\":[\"expression\"]}},"
    "{\"name\":\"get_contact\",\"description\":\"Look up a contact's phone "
    "number by name.\",\"input_schema\":{\"type\":\"object\",\"properties\":{"
    "\"name\":{\"type\":\"string\"}},\"required\":[\"name\"]}},"
    "{\"name\":\"set_alarm\",\"description\":\"Set an alarm.\","
    "\"input_schema\":{\"type\":\"object\",\"properties\":{\"time\":{\"type\":"
    "\"string\"},\"label\":{\"type\":\"string\"}},\"required\":[\"time\"]}}"
    "]";

static const char* str_arg(cJSON* args, const char* key)
{
    cJSON* v = cJSON_GetObjectItem(args, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static bool is_date(const char* s)
{
    if (!s || strlen(s) != 10 || s[4] != '-' || s[7] != '-') {
        return false;
    }
    for (int i = 0; i < 10; i++) {
        if (i != 4 && i != 7 && !isdigit((unsigned char)s[i])) {
            return false;
        }
    }
    return true;
}

/* Recursive-descent arithmetic for the calculator tool. */
static const char* s_ep;
static bool s_eerr;
static double e_expr(void);
static void e_ws(void)
{
    while (*s_ep == ' ') {
        s_ep++;
    }
}
static double e_atom(void)
{
    e_ws();
    if (*s_ep == '(') {
        s_ep++;
        double v = e_expr();
        e_ws();
        if (*s_ep == ')') {
            s_ep++;
        } else {
            s_eerr = true;
        }
        return v;
    }
    if (*s_ep == '-') {
        s_ep++;
        return -e_atom();
    }
    char* end;
    double v = strtod(s_ep, &end);
    if (end == s_ep) {
        s_eerr = true;
    }
    s_ep = end;
    return v;
}
static double e_term(void)
{
    double v = e_atom();
    for (;;) {
        e_ws();
        if (*s_ep == '*') {
            s_ep++;
            v *= e_atom();
        } else if (*s_ep == '/') {
            s_ep++;
            v /= e_atom();
        } else {
            return v;
        }
    }
}
static double e_expr(void)
{
    double v = e_term();
    for (;;) {
        e_ws();
        if (*s_ep == '+') {
            s_ep++;
            v += e_term();
        } else if (*s_ep == '-') {
            s_ep++;
            v -= e_term();
        } else {
            return v;
        }
    }
}

static void run_tool(env_t* env, const char* name, const char* args_json,
                     char* out, size_t size)
{
    cJSON* args = cJSON_Parse(args_json ? args_json : "{}");
    const char* a;
    if (!args) {
        snprintf(out, size, "Error: invalid JSON input");
    } else if (strcmp(name, "list_files") == 0) {
        a = str_arg(args, "dir");
        if (a && (strcmp(a, "/notes") == 0 || strcmp(a, "/notes/") == 0)) {
            snprintf(out, size, "2026-11-10-budget.md\n2026-11-18-meeting.md\n"
                                "todo.md");
        } else {
            snprintf(out, size, "Error: directory not found: %s (known: "
                                "/notes)", a ? a : "");
        }
    } else if (strcmp(name, "read_file") == 0) {
        a = str_arg(args, "path");
        if (a && strcmp(a, "/notes/2026-11-18-meeting.md") == 0) {
            snprintf(out, size, "Weekly sync, 10:00, Room 305. Topic: Q4 "
                                "roadmap.");
        } else if (a && strcmp(a, "/notes/2026-11-10-budget.md") == 0) {
            snprintf(out, size, "Team offsite budget approved: 4800 CNY.");
        } else if (a && strcmp(a, "/notes/todo.md") == 0) {
            snprintf(out, size, "Buy milk; renew passport.");
        } else {
            snprintf(out, size, "Error: file not found: %s", a ? a : "");
        }
    } else if (strcmp(name, "get_weather") == 0) {
        const char* city = str_arg(args, "city");
        const char* date = str_arg(args, "date");
        if (!is_date(date)) {
            snprintf(out, size, "Error: invalid date '%s', expected "
                                "YYYY-MM-DD", date ? date : "");
        } else if (city && strcmp(city, "北京") == 0) {
            snprintf(out, size, "{\"city\":\"北京\",\"date\":\"%s\","
                                "\"condition\":\"晴\",\"temp_c\":3}", date);
        } else if (city && strcmp(city, "上海") == 0) {
            snprintf(out, size, "{\"city\":\"上海\",\"date\":\"%s\","
                                "\"condition\":\"小雨\",\"temp_c\":12}", date);
        } else {
            snprintf(out, size, "Error: unknown city '%s'. Use the Chinese "
                                "name, e.g. 北京, 上海", city ? city : "");
        }
    } else if (strcmp(name, "get_steps") == 0) {
        a = str_arg(args, "date");
        if (!is_date(a)) {
            snprintf(out, size, "Error: invalid date '%s', expected "
                                "YYYY-MM-DD", a ? a : "");
        } else {
            static const struct { const char* d; int n; } k[] = {
                { "2026-11-13", 5000 }, { "2026-11-14", 7200 },
                { "2026-11-15", 6100 }, { "2026-11-16", 9300 },
                { "2026-11-17", 8421 }, { "2026-11-18", 10376 },
            };
            int n = -1;
            for (size_t i = 0; i < sizeof(k) / sizeof(*k); i++) {
                if (strcmp(a, k[i].d) == 0) {
                    n = k[i].n;
                }
            }
            if (n >= 0) {
                snprintf(out, size, "{\"date\":\"%s\",\"steps\":%d}", a, n);
                goto steps_done;
            }
            snprintf(out, size, "{\"date\":\"%s\",\"steps\":0}", a);
        }
    steps_done:;
    } else if (strcmp(name, "convert_currency") == 0) {
        cJSON* amt = cJSON_GetObjectItem(args, "amount");
        const char* from = str_arg(args, "from");
        const char* to = str_arg(args, "to");
        bool upper = from && to && strlen(from) == 3 && strlen(to) == 3
                     && isupper((unsigned char)from[0])
                     && isupper((unsigned char)to[0]);
        if (!cJSON_IsNumber(amt)) {
            snprintf(out, size, "Error: amount must be a number");
        } else if (!upper) {
            snprintf(out, size, "Error: use ISO 4217 codes in upper case, "
                                "e.g. USD, CNY");
        } else if (strcmp(from, "USD") == 0 && strcmp(to, "CNY") == 0) {
            snprintf(out, size, "{\"result\":%.2f,\"rate\":7.2}",
                     amt->valuedouble * 7.2);
        } else if (strcmp(from, "CNY") == 0 && strcmp(to, "USD") == 0) {
            snprintf(out, size, "{\"result\":%.2f,\"rate\":0.1389}",
                     amt->valuedouble / 7.2);
        } else {
            snprintf(out, size, "Error: unsupported pair %s->%s", from, to);
        }
    } else if (strcmp(name, "calculator") == 0) {
        a = str_arg(args, "expression");
        s_ep = a ? a : "";
        s_eerr = false;
        double v = e_expr();
        e_ws();
        if (s_eerr || *s_ep) {
            snprintf(out, size, "Error: cannot parse expression");
        } else {
            snprintf(out, size, "%.6g", v);
        }
    } else if (strcmp(name, "get_contact") == 0) {
        a = str_arg(args, "name");
        if (a && strcmp(a, "张伟") == 0) {
            snprintf(out, size, "{\"name\":\"张伟\",\"phone\":"
                                "\"138-0013-8000\"}");
        } else if (a && strcmp(a, "李娜") == 0) {
            snprintf(out, size, "{\"name\":\"李娜\",\"phone\":"
                                "\"139-0013-9000\"}");
        } else {
            snprintf(out, size, "Error: no contact '%s'. Contacts are stored "
                                "by Chinese name: 张伟, 李娜", a ? a : "");
        }
    } else if (strcmp(name, "set_alarm") == 0) {
        a = str_arg(args, "time");
        bool ok = a && strlen(a) == 5 && a[2] == ':'
                  && isdigit((unsigned char)a[0]) && isdigit((unsigned char)a[1])
                  && isdigit((unsigned char)a[3]) && isdigit((unsigned char)a[4]);
        if (!ok) {
            snprintf(out, size, "Error: time must be HH:MM in 24-hour format");
        } else {
            snprintf(env->alarm, sizeof(env->alarm), "%s", a);
            snprintf(out, size, "{\"ok\":true,\"time\":\"%s\"}", a);
        }
    } else {
        snprintf(out, size, "Error: unknown tool '%s'", name);
    }
    cJSON_Delete(args);
}

/* ── Routing signals: same rules as agent_main's agent_loop ─── */

typedef struct {
    int  ring[ROUTE_WINDOW];
    int  count;
    int  head;
    char last_fail[64];
    int  repeat;
    bool critical;
} signals_t;

static int classify(const char* out, bool* critical)
{
    if (!out || !*out) {
        return 0;
    }
    if (strncasecmp(out, "Error: unknown tool", 19) == 0) {
        *critical = true;
        return -1;
    }
    if (strncasecmp(out, "Error", 5) == 0
        || strncmp(out, "{\"error\"", 9) == 0
        || strncmp(out, "{\"ok\":false", 11) == 0) {
        return -1;
    }
    return 1;
}

static void signals_add(signals_t* s, const char* tool, const char* out)
{
    int o = classify(out, &s->critical);
    s->ring[s->head] = o;
    s->head = (s->head + 1) % ROUTE_WINDOW;
    if (s->count < ROUTE_WINDOW) {
        s->count++;
    }
    if (o < 0 && strcmp(s->last_fail, tool) == 0) {
        s->repeat++;
    } else if (o < 0) {
        snprintf(s->last_fail, sizeof(s->last_fail), "%s", tool);
        s->repeat = 1;
    } else if (o > 0) {
        s->last_fail[0] = '\0';
        s->repeat = 0;
    }
}

static void signals_fill(const signals_t* s, llm_route_turn_t* t)
{
    t->successes = t->errors = 0;
    for (int i = 0; i < s->count; i++) {
        if (s->ring[i] > 0) {
            t->successes++;
        } else if (s->ring[i] < 0) {
            t->errors++;
        }
    }
    t->results = t->successes + t->errors;
    t->repeated_failures = s->repeat;
    t->critical = s->critical;
}

/* ── One LLM call ────────────────────────────────────────────── */

typedef struct {
    char*  text;
    size_t text_len;
    char*  reasoning;
    int    stop;
    int    http;
    int    backend;
    int    ncalls;
    char   ids[LLM_ROUTE_MAX_TOOL_CALLS][64];
    char   names[LLM_ROUTE_MAX_TOOL_CALLS][128];
    char*  args[LLM_ROUTE_MAX_TOOL_CALLS];
    char   error[320];
} call_t;

static void on_chunk(const llm_chunk_t* c, void* user)
{
    call_t* r = (call_t*)user;
    if (!c->done) {
        size_t n = c->text_delta ? strlen(c->text_delta) : 0;
        char* p = realloc(r->text, r->text_len + n + 1);
        if (p) {
            memcpy(p + r->text_len, c->text_delta ? c->text_delta : "", n);
            r->text = p;
            r->text_len += n;
            r->text[r->text_len] = '\0';
        }
        return;
    }
    r->stop = c->stop_reason;
    r->http = c->http_status;
    r->backend = c->backend;
    if (c->reasoning_content) {
        r->reasoning = strdup(c->reasoning_content);
    }
    snprintf(r->error, sizeof(r->error), "%s",
             c->error_detail ? c->error_detail : "");
    for (int i = 0; i < c->tool_call_count; i++) {
        snprintf(r->ids[i], sizeof(r->ids[i]), "%s", c->tool_calls[i].id);
        snprintf(r->names[i], sizeof(r->names[i]), "%s",
                 c->tool_calls[i].name);
        r->args[i] = strdup(c->tool_calls[i].arguments
                                ? c->tool_calls[i].arguments : "{}");
    }
    r->ncalls = c->tool_call_count;
}

static void call_free(call_t* r)
{
    free(r->text);
    free(r->reasoning);
    for (int i = 0; i < r->ncalls; i++) {
        free(r->args[i]);
    }
}

/* ── Agent run ───────────────────────────────────────────────── */

typedef struct {
    const char* name;
    bool routed;
    bool judge;
    int fixed;
} strategy_t;

static const strategy_t s_strategies[] = {
    { "flash", false, false, EFFICIENT },
    { "pro", false, false, CAPABLE },
    { "routed", true, false, -1 },
    { "routed_judge", true, true, -1 },
};

static const char s_system[] =
    "You are a smartwatch assistant. Use the tools when they help. "
    "Today is 2026-11-19 (Thursday). Answer concisely in the user's "
    "language and state the final result explicitly.";

static bool contains_ci(const char* hay, const char* needle)
{
    return hay && agent_os_strcasestr(hay, needle) != NULL;
}

static bool judge_task(cJSON* task, const char* answer, const env_t* env)
{
    cJSON* state = cJSON_GetObjectItem(task, "state");
    if (cJSON_IsString(state)) {
        char want[32];
        snprintf(want, sizeof(want), "alarm=%s", env->alarm);
        if (strcmp(want, state->valuestring) != 0) {
            return false;
        }
    }
    if (!answer || !answer[0]) {
        return false;
    }
    cJSON* group;
    cJSON_ArrayForEach(group, cJSON_GetObjectItem(task, "expect")) {
        bool any = false;
        cJSON* alt;
        cJSON_ArrayForEach(alt, group) {
            if (cJSON_IsString(alt) && contains_ci(answer, alt->valuestring)) {
                any = true;
            }
        }
        if (!any) {
            return false;
        }
    }
    return true;
}

static void backend_tokens(uint32_t pt[2], uint32_t ct[2], uint32_t calls[2])
{
    for (int i = 0; i < 2; i++) {
        llm_backend_t b;
        llm_route_get_backend(i, &b);
        pt[i] = b.total_prompt_tokens;
        ct[i] = b.total_completion_tokens;
        calls[i] = b.total_calls;
    }
}

static void run_one(cJSON* task, const strategy_t* st, int rep,
                    FILE* results, FILE* decisions)
{
    const char* id = cJSON_GetObjectItem(task, "id")->valuestring;
    const char* prompt = cJSON_GetObjectItem(task, "prompt")->valuestring;
    static uint32_t s_turn;
    char session[96];
    snprintf(session, sizeof(session), "%s/%s/%d", id, st->name, rep);

    llm_route_policy_t pol;
    llm_route_get_policy(&pol);
    pol.judge_backend = st->judge ? EFFICIENT : -1;
    llm_route_set_policy(&pol);

    env_t env;
    memset(&env, 0, sizeof(env));
    signals_t sig;
    memset(&sig, 0, sizeof(sig));

    cJSON* msgs = cJSON_CreateArray();
    cJSON* u = cJSON_CreateObject();
    cJSON_AddStringToObject(u, "role", "user");
    cJSON_AddStringToObject(u, "content", prompt);
    cJSON_AddItemToArray(msgs, u);

    llm_route_turn_t turn;
    memset(&turn, 0, sizeof(turn));
    turn.session = session;
    turn.user_turn = ++s_turn;
    turn.task_text = prompt;
    llm_complexity_t cx = llm_route_estimate_complexity(prompt,
                                                        strlen(prompt));

    uint32_t pt0[2], ct0[2], n0[2];
    backend_tokens(pt0, ct0, n0);
    uint32_t t0 = agent_os_ms();
    int tool_calls = 0, tool_errors = 0, iters = 0;
    char* answer = NULL;
    const char* fail = NULL;

    for (int it = 0; it < MAX_ITER; it++) {
        iters = it + 1;
        int backend = st->fixed;
        llm_route_decision_t d = { .backend = st->fixed,
                                   .capable = st->fixed == CAPABLE };
        if (st->routed) {
            turn.iteration = it;
            signals_fill(&sig, &turn);
            if (llm_route_decide(&turn, cx, false, &d) != 0) {
                fail = "no backend";
                break;
            }
            backend = d.backend;
        }

        char* mj = cJSON_PrintUnformatted(msgs);
        llm_request_t req = { .system_prompt = s_system, .messages_json = mj,
                              .tools_json = s_tools_json };
        llm_budget_t budget = { .quality = LLM_ROUTE_AUTO };
        call_t r;
        memset(&r, 0, sizeof(r));
        uint32_t c0 = agent_os_ms();
        llm_infer_handle_t* h = llm_route_infer_on(backend, &req, &budget,
                                                   on_chunk, &r);
        free(mj);
        if (!h) {
            fail = "infer not started";
            break;
        }
        llm_route_join(h);
        uint32_t lat = agent_os_ms() - c0;

        cJSON* dj = cJSON_CreateObject();
        cJSON_AddStringToObject(dj, "task", id);
        cJSON_AddStringToObject(dj, "strategy", st->name);
        cJSON_AddNumberToObject(dj, "rep", rep);
        cJSON_AddNumberToObject(dj, "iter", it);
        cJSON_AddNumberToObject(dj, "complexity", cx);
        cJSON_AddNumberToObject(dj, "results", turn.results);
        cJSON_AddNumberToObject(dj, "ok", turn.successes);
        cJSON_AddNumberToObject(dj, "err", turn.errors);
        cJSON_AddNumberToObject(dj, "repeat", turn.repeated_failures);
        cJSON_AddBoolToObject(dj, "critical", turn.critical);
        cJSON_AddNumberToObject(dj, "backend", backend);
        cJSON_AddBoolToObject(dj, "capable", backend == CAPABLE);
        cJSON_AddNumberToObject(dj, "source", st->routed ? d.source : -1);
        cJSON_AddNumberToObject(dj, "latency_ms", lat);
        cJSON_AddNumberToObject(dj, "http", r.http);
        cJSON_AddNumberToObject(dj, "tool_calls", r.ncalls);
        char* dl = cJSON_PrintUnformatted(dj);
        fprintf(decisions, "%s\n", dl);
        fflush(decisions);
        free(dl);
        cJSON_Delete(dj);

        if (r.stop < 0) {
            fail = "llm error";
            fprintf(stderr, "  [%s/%s] backend %d HTTP %d %.100s\n", id,
                    st->name, backend, r.http, r.error);
            call_free(&r);
            break;
        }
        if (r.ncalls == 0) {
            answer = r.text ? strdup(r.text) : NULL;
            call_free(&r);
            break;
        }

        cJSON* am = cJSON_CreateObject();
        cJSON_AddStringToObject(am, "role", "assistant");
        cJSON_AddStringToObject(am, "content", r.text ? r.text : "");
        if (r.reasoning) {
            cJSON_AddStringToObject(am, "reasoning_content", r.reasoning);
        }
        cJSON* tcs = cJSON_AddArrayToObject(am, "tool_calls");
        for (int i = 0; i < r.ncalls; i++) {
            cJSON* tc = cJSON_CreateObject();
            cJSON_AddStringToObject(tc, "id", r.ids[i]);
            cJSON_AddStringToObject(tc, "type", "function");
            cJSON* fn = cJSON_AddObjectToObject(tc, "function");
            cJSON_AddStringToObject(fn, "name", r.names[i]);
            cJSON_AddStringToObject(fn, "arguments", r.args[i]);
            cJSON_AddItemToArray(tcs, tc);
        }
        cJSON_AddItemToArray(msgs, am);

        for (int i = 0; i < r.ncalls; i++) {
            char out[1024];
            run_tool(&env, r.names[i], r.args[i], out, sizeof(out));
            tool_calls++;
            bool crit = false;
            if (classify(out, &crit) < 0) {
                tool_errors++;
            }
            signals_add(&sig, r.names[i], out);
            cJSON* tm = cJSON_CreateObject();
            cJSON_AddStringToObject(tm, "role", "tool");
            cJSON_AddStringToObject(tm, "tool_call_id", r.ids[i]);
            cJSON_AddStringToObject(tm, "content", out);
            cJSON_AddItemToArray(msgs, tm);
        }
        call_free(&r);
        if (it == MAX_ITER - 1) {
            fail = "iteration limit";
        }
    }

    uint32_t pt1[2], ct1[2], n1[2];
    backend_tokens(pt1, ct1, n1);
    bool ok = !fail && judge_task(task, answer, &env);

    cJSON* rj = cJSON_CreateObject();
    cJSON_AddStringToObject(rj, "task", id);
    cJSON_AddStringToObject(rj, "kind",
                            cJSON_GetObjectItem(task, "kind")->valuestring);
    cJSON_AddStringToObject(rj, "strategy", st->name);
    cJSON_AddNumberToObject(rj, "rep", rep);
    cJSON_AddBoolToObject(rj, "success", ok);
    cJSON_AddStringToObject(rj, "fail", fail ? fail : (ok ? "" : "wrong"));
    cJSON_AddNumberToObject(rj, "iters", iters);
    cJSON_AddNumberToObject(rj, "tool_calls", tool_calls);
    cJSON_AddNumberToObject(rj, "tool_errors", tool_errors);
    cJSON_AddNumberToObject(rj, "latency_ms", agent_os_ms() - t0);
    for (int i = 0; i < 2; i++) {
        char k[32];
        snprintf(k, sizeof(k), "calls_%s", i ? "pro" : "flash");
        cJSON_AddNumberToObject(rj, k, n1[i] - n0[i]);
        snprintf(k, sizeof(k), "prompt_tok_%s", i ? "pro" : "flash");
        cJSON_AddNumberToObject(rj, k, pt1[i] - pt0[i]);
        snprintf(k, sizeof(k), "compl_tok_%s", i ? "pro" : "flash");
        cJSON_AddNumberToObject(rj, k, ct1[i] - ct0[i]);
    }
    cJSON_AddStringToObject(rj, "answer", answer ? answer : "");
    char* rl = cJSON_PrintUnformatted(rj);
    fprintf(results, "%s\n", rl);
    fflush(results);
    free(rl);
    cJSON_Delete(rj);

    printf("%-16s %-13s rep%d %s iters=%d tools=%d err=%d %ums\n", id,
           st->name, rep, ok ? "PASS" : "FAIL", iters, tool_calls,
           tool_errors, agent_os_ms() - t0);
    fflush(stdout);
    llm_route_session_end(session);
    free(answer);
    cJSON_Delete(msgs);
}

/* ── Setup ───────────────────────────────────────────────────── */

static int init_route(const char* key, llm_transport_t tr)
{
    llm_route_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    for (int i = 0; i < 2; i++) {
        llm_backend_t* b = &cfg.backends[i];
        snprintf(b->host, sizeof(b->host), "%s", s_host);
        snprintf(b->port, sizeof(b->port), "443");
        snprintf(b->path, sizeof(b->path), "/v1/chat/completions");
        snprintf(b->api_key, sizeof(b->api_key), "%s", key);
        snprintf(b->model, sizeof(b->model), "%s", s_models[i]);
        b->cost_tier = 1;
        b->priority = i;
        b->tier = i;
        b->max_tokens = 16384; /* same as agent_main on this host */
    }
    cfg.backend_count = 2;
    cfg.default_profile = LLM_ROUTE_AUTO;
    cfg.transport = tr;
    return llm_route_init(&cfg);
}

static char* read_file_all(const char* path)
{
    FILE* f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* s = malloc((size_t)n + 1);
    if (s && fread(s, 1, (size_t)n, f) != (size_t)n) {
        free(s);
        s = NULL;
    }
    if (s) {
        s[n] = '\0';
    }
    fclose(f);
    return s;
}

/* Exact match against a comma-separated list. */
static bool in_list(const char* list, const char* name)
{
    size_t n = strlen(name);
    for (const char* p = list; p && *p;) {
        const char* end = strchr(p, ',');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len == n && strncmp(p, name, n) == 0) {
            return true;
        }
        p = end ? end + 1 : NULL;
    }
    return false;
}

static int cmd_run(int argc, char** argv)
{
    const char* key = getenv("MIMO_API_KEY");
    if (!key || !key[0]) {
        fprintf(stderr, "set MIMO_API_KEY\n");
        return 2;
    }
    char* tj = read_file_all(argv[2]);
    cJSON* tasks = tj ? cJSON_Parse(tj) : NULL;
    free(tj);
    if (!cJSON_IsArray(tasks)) {
        fprintf(stderr, "bad tasks file\n");
        return 2;
    }
    const char* out = argv[3];
    const char* only = argc > 4 ? argv[4] : "flash,pro,routed,routed_judge";
    int reps = argc > 5 ? atoi(argv[5]) : 1;
    const char* filter = argc > 6 ? argv[6] : NULL;
    mkdir(out, 0755);

    char p[512];
    snprintf(p, sizeof(p), "%s/results.jsonl", out);
    FILE* results = fopen(p, "a");
    snprintf(p, sizeof(p), "%s/decisions.jsonl", out);
    FILE* decisions = fopen(p, "a");
    if (!results || !decisions) {
        return 2;
    }

    llm_transport_t tr = { .request = curl_request };
    if (init_route(key, tr) != 0) {
        return 2;
    }

    for (int rep = 0; rep < reps; rep++) {
        cJSON* task;
        cJSON_ArrayForEach(task, tasks) {
            const char* id = cJSON_GetObjectItem(task, "id")->valuestring;
            if (filter && !in_list(filter, id)) {
                continue;
            }
            for (size_t s = 0; s < sizeof(s_strategies) / sizeof(*s_strategies);
                 s++) {
                if (in_list(only, s_strategies[s].name)) {
                    run_one(task, &s_strategies[s], rep, results, decisions);
                }
            }
        }
    }
    fclose(results);
    fclose(decisions);
    llm_route_deinit();
    cJSON_Delete(tasks);
    return 0;
}

/* ── Replay ──────────────────────────────────────────────────── */

static int null_transport(const char* h, const char* po, const char* pa,
                          const char* hd, const char* b, size_t bl,
                          llm_body_chunk_fn cb, void* ctx, void* u)
{
    return -1;
}

/* Feeds the recorded signal sequences of routed runs into decide() under
 * a grid of policies. Only the tier choice is recomputed: the outcome of
 * a counterfactual run is unknown, so this shows how often each policy
 * would have used the capable tier and from which source. */
static int cmd_replay(const char* path)
{
    char* all = read_file_all(path);
    if (!all) {
        return 2;
    }
    llm_transport_t tr = { .request = null_transport };
    init_route("x", tr);

    static const int confs[] = { 30, 46, 50, 70 };
    static const int holds[] = { 0, 2, -1 };
    printf("%-6s %-5s %8s %9s  %s\n", "conf", "hold", "calls", "capable%",
           "sources default/profile/hold/override/signals/judge");
    for (size_t ci = 0; ci < sizeof(confs) / sizeof(*confs); ci++) {
        for (size_t hi = 0; hi < sizeof(holds) / sizeof(*holds); hi++) {
            llm_route_policy_t pol;
            llm_route_get_policy(&pol);
            pol.confidence_pct = confs[ci];
            pol.capable_hold_turns = holds[hi];
            pol.judge_backend = -1;
            llm_route_set_policy(&pol);
            llm_route_session_end(NULL);

            int calls = 0, capable = 0, src[LLM_DECIDE_COUNT] = { 0 };
            char* save = NULL;
            char* buf = strdup(all);
            for (char* line = strtok_r(buf, "\n", &save); line;
                 line = strtok_r(NULL, "\n", &save)) {
                cJSON* j = cJSON_Parse(line);
                cJSON* s = j ? cJSON_GetObjectItem(j, "strategy") : NULL;
                if (!cJSON_IsString(s) || strcmp(s->valuestring, "routed") != 0) {
                    cJSON_Delete(j);
                    continue;
                }
                char session[96];
                snprintf(session, sizeof(session), "%s/%d", 
                         cJSON_GetObjectItem(j, "task")->valuestring,
                         (int)cJSON_GetObjectItem(j, "rep")->valueint);
                llm_route_turn_t t = {
                    .session = session,
                    .user_turn = 1,
                    .iteration = cJSON_GetObjectItem(j, "iter")->valueint,
                    .results = cJSON_GetObjectItem(j, "results")->valueint,
                    .successes = cJSON_GetObjectItem(j, "ok")->valueint,
                    .errors = cJSON_GetObjectItem(j, "err")->valueint,
                    .repeated_failures =
                        cJSON_GetObjectItem(j, "repeat")->valueint,
                    .critical = cJSON_IsTrue(
                        cJSON_GetObjectItem(j, "critical")),
                };
                if (t.iteration == 0) {
                    llm_route_session_end(session);
                }
                llm_route_decision_t d;
                if (llm_route_decide(&t,
                        cJSON_GetObjectItem(j, "complexity")->valueint, false,
                        &d) == 0) {
                    calls++;
                    capable += d.capable;
                    src[d.source]++;
                }
                cJSON_Delete(j);
            }
            free(buf);
            printf("%-6d %-5d %8d %8.1f%%  %d/%d/%d/%d/%d/%d\n", confs[ci],
                   holds[hi], calls, calls ? 100.0 * capable / calls : 0.0,
                   src[0], src[1], src[2], src[3], src[4], src[5]);
        }
    }
    free(all);
    llm_route_deinit();
    return 0;
}

int main(int argc, char** argv)
{
    agent_os_set_log_hook(NULL);
    if (argc >= 4 && strcmp(argv[1], "run") == 0) {
        return cmd_run(argc, argv);
    }
    if (argc >= 3 && strcmp(argv[1], "replay") == 0) {
        return cmd_replay(argv[2]);
    }
    fprintf(stderr,
            "usage: MIMO_API_KEY=... %s run tasks.json out [strategies] [reps]"
            " [task_ids]\n       %s replay out/decisions.jsonl\n",
            argv[0], argv[0]);
    return 2;
}
