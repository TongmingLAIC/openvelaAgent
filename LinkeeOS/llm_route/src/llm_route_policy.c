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

/* Per-turn routing between an efficient and a capable tier.
 *
 * The decision order and the corroborative tool-signal score follow the
 * "stage router" idea from NVIDIA Switchyard: rules first, then signals
 * that must agree before acting alone, then an optional judge for the
 * ambiguous band, then a cheap default. The host classifies tool results;
 * this unit only sees counts, so it stays free of agent knowledge. */


#include "llm_route_internal.h"

#include "cJSON.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TAG "llm_route"

#ifdef CONFIG_LLM_ROUTE_MAX_SESSIONS
#define MAX_SESSIONS CONFIG_LLM_ROUTE_MAX_SESSIONS
#else
#define MAX_SESSIONS 4
#endif

#ifdef CONFIG_LLM_ROUTE_CONFIDENCE_PCT
#define DEF_CONFIDENCE_PCT CONFIG_LLM_ROUTE_CONFIDENCE_PCT
#else
#define DEF_CONFIDENCE_PCT 50
#endif

#ifdef CONFIG_LLM_ROUTE_CAPABLE_HOLD_TURNS
#define DEF_HOLD_TURNS CONFIG_LLM_ROUTE_CAPABLE_HOLD_TURNS
#else
#define DEF_HOLD_TURNS 2
#endif

#ifdef CONFIG_LLM_ROUTE_JUDGE_THRESHOLD_PCT
#define DEF_JUDGE_THRESHOLD_PCT CONFIG_LLM_ROUTE_JUDGE_THRESHOLD_PCT
#else
#define DEF_JUDGE_THRESHOLD_PCT 50
#endif

#ifdef CONFIG_LLM_ROUTE_JUDGE_TIMEOUT_MS
#define DEF_JUDGE_TIMEOUT_MS CONFIG_LLM_ROUTE_JUDGE_TIMEOUT_MS
#else
#define DEF_JUDGE_TIMEOUT_MS 6000
#endif

#define REPEAT_OVERRIDE   2   /* same tool failing this many times in a row */
#define SPIN_ITERATION    3   /* tool rounds with no success count as stuck */
#define JUDGE_TASK_MAX    1000
#define JUDGE_TEXT_MAX    512
#define JUDGE_MAX_TOKENS  256

typedef struct {
    bool     used;
    char     id[48];
    uint32_t last_use;
    bool     capable;
    int      hold;          /* calls left on capable; -1 = pinned */
    bool     judged;        /* judge already tried in judged_turn */
    bool     judge_ok;
    uint32_t judged_turn;
    bool     judge_capable;
} session_t;

static struct {
    agent_os_mutex_t      lock;
    llm_route_policy_t   policy;
    session_t            sessions[MAX_SESSIONS];
    uint32_t             seq;
    uint32_t             decisions[LLM_DECIDE_COUNT];
    uint32_t             tier_calls[2];
    uint32_t             failovers;
    uint32_t             judge_calls;
    uint32_t             judge_failures;
    uint32_t             judge_timeouts;
    llm_route_decision_t last;
    bool                 has_last;
} g_pol = {
    .lock = AGENT_OS_MUTEX_INITIALIZER,
};

static const char* const s_source_names[LLM_DECIDE_COUNT] = {
    "default", "profile", "hold", "override", "signals", "judge",
};

/* ── Policy / stats ──────────────────────────────────────────── */

static void default_policy(llm_route_policy_t* p)
{
    p->confidence_pct = DEF_CONFIDENCE_PCT;
    p->capable_hold_turns = DEF_HOLD_TURNS;
    p->judge_backend = -1;
    p->judge_threshold_pct = DEF_JUDGE_THRESHOLD_PCT;
    p->judge_timeout_ms = DEF_JUDGE_TIMEOUT_MS;
}

void llm_route_policy_reset(void)
{
    agent_os_mutex_lock(&g_pol.lock);
    default_policy(&g_pol.policy);
    memset(g_pol.sessions, 0, sizeof(g_pol.sessions));
    memset(g_pol.decisions, 0, sizeof(g_pol.decisions));
    memset(g_pol.tier_calls, 0, sizeof(g_pol.tier_calls));
    g_pol.seq = 0;
    g_pol.failovers = 0;
    g_pol.judge_calls = 0;
    g_pol.judge_failures = 0;
    g_pol.judge_timeouts = 0;
    g_pol.has_last = false;
    agent_os_mutex_unlock(&g_pol.lock);
}

void llm_route_set_policy(const llm_route_policy_t* policy)
{
    if (!policy) {
        return;
    }
    llm_route_policy_t p = *policy;
    if (p.confidence_pct < 0) {
        p.confidence_pct = 0;
    } else if (p.confidence_pct > 100) {
        p.confidence_pct = 100;
    }
    if (p.capable_hold_turns < -1) {
        p.capable_hold_turns = -1;
    }
    if (p.judge_backend < -1 || p.judge_backend >= LLM_ROUTE_MAX_BACKENDS) {
        p.judge_backend = -1;
    }
    agent_os_mutex_lock(&g_pol.lock);
    g_pol.policy = p;
    agent_os_mutex_unlock(&g_pol.lock);
}

void llm_route_get_policy(llm_route_policy_t* policy)
{
    if (!policy) {
        return;
    }
    agent_os_mutex_lock(&g_pol.lock);
    *policy = g_pol.policy;
    agent_os_mutex_unlock(&g_pol.lock);
}

void llm_route_stats_failover(void)
{
    agent_os_mutex_lock(&g_pol.lock);
    g_pol.failovers++;
    agent_os_mutex_unlock(&g_pol.lock);
}

void llm_route_policy_status(cJSON* root)
{
    cJSON* r = cJSON_AddObjectToObject(root, "routing");
    if (!r) {
        return;
    }

    agent_os_mutex_lock(&g_pol.lock);
    cJSON* p = cJSON_AddObjectToObject(r, "policy");
    if (p) {
        cJSON_AddNumberToObject(p, "confidence_pct",
                                g_pol.policy.confidence_pct);
        cJSON_AddNumberToObject(p, "capable_hold_turns",
                                g_pol.policy.capable_hold_turns);
        cJSON_AddNumberToObject(p, "judge_backend",
                                g_pol.policy.judge_backend);
        cJSON_AddNumberToObject(p, "judge_threshold_pct",
                                g_pol.policy.judge_threshold_pct);
        cJSON_AddNumberToObject(p, "judge_timeout_ms",
                                g_pol.policy.judge_timeout_ms);
    }
    cJSON* d = cJSON_AddObjectToObject(r, "decisions");
    for (int i = 0; d && i < LLM_DECIDE_COUNT; i++) {
        cJSON_AddNumberToObject(d, s_source_names[i], g_pol.decisions[i]);
    }
    cJSON* t = cJSON_AddObjectToObject(r, "tier_calls");
    if (t) {
        cJSON_AddNumberToObject(t, "efficient", g_pol.tier_calls[0]);
        cJSON_AddNumberToObject(t, "capable", g_pol.tier_calls[1]);
    }
    cJSON_AddNumberToObject(r, "failovers", g_pol.failovers);
    cJSON* j = cJSON_AddObjectToObject(r, "judge");
    if (j) {
        cJSON_AddNumberToObject(j, "calls", g_pol.judge_calls);
        cJSON_AddNumberToObject(j, "failures", g_pol.judge_failures);
        cJSON_AddNumberToObject(j, "timeouts", g_pol.judge_timeouts);
    }
    int active = 0;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        active += g_pol.sessions[i].used;
    }
    cJSON_AddNumberToObject(r, "sessions", active);
    if (g_pol.has_last) {
        cJSON* l = cJSON_AddObjectToObject(r, "last");
        if (l) {
            cJSON_AddNumberToObject(l, "backend", g_pol.last.backend);
            cJSON_AddStringToObject(l, "tier",
                                    g_pol.last.capable ? "capable"
                                                       : "efficient");
            cJSON_AddStringToObject(l, "source",
                                    s_source_names[g_pol.last.source]);
            cJSON_AddNumberToObject(l, "confidence_pct",
                                    g_pol.last.confidence_pct);
        }
    }
    agent_os_mutex_unlock(&g_pol.lock);
}

/* ── Sessions (caller holds g_pol.lock) ──────────────────────── */

static session_t* session_find(const char* id, bool create)
{
    if (!id || !id[0]) {
        return NULL;
    }
    session_t* victim = NULL;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        session_t* s = &g_pol.sessions[i];
        if (s->used && strncmp(s->id, id, sizeof(s->id) - 1) == 0) {
            s->last_use = ++g_pol.seq;
            return s;
        }
    }
    if (!create) {
        return NULL;
    }
    /* Reuse a free slot, else the least recently used one. */
    for (int i = 0; i < MAX_SESSIONS; i++) {
        session_t* s = &g_pol.sessions[i];
        if (!s->used) {
            victim = s;
            break;
        }
        if (!victim || s->last_use < victim->last_use) {
            victim = s;
        }
    }
    memset(victim, 0, sizeof(*victim));
    victim->used = true;
    snprintf(victim->id, sizeof(victim->id), "%s", id);
    victim->last_use = ++g_pol.seq;
    return victim;
}

void llm_route_session_end(const char* session)
{
    agent_os_mutex_lock(&g_pol.lock);
    if (!session) {
        memset(g_pol.sessions, 0, sizeof(g_pol.sessions));
        agent_os_mutex_unlock(&g_pol.lock);
        return;
    }
    session_t* s = session_find(session, false);
    if (s) {
        memset(s, 0, sizeof(*s));
    }
    agent_os_mutex_unlock(&g_pol.lock);
}

/* ── Tool-signal score ───────────────────────────────────────── */

/* tanh without libm; error below 2% on the range the score reaches. */
static float squash(float x)
{
    if (x > 3.0f) {
        return 1.0f;
    }
    if (x < -3.0f) {
        return -1.0f;
    }
    float x2 = x * x;
    return x * (27.0f + x2) / (27.0f + 9.0f * x2);
}

/* Signed score in (-1, 1): positive means the capable tier is needed.
 * One failing call alone reaches about 0.46, below the default 0.5
 * threshold, so a single environmental-looking error cannot escalate on
 * its own; it needs a second signal (being stuck) or the judge. */
static float signal_score(const llm_route_turn_t* t)
{
    if (t->results <= 0) {
        return 0.0f;
    }
    float n = (float)t->results;
    float capable = 0.5f * (float)t->errors / n;
    if (t->iteration >= SPIN_ITERATION && t->successes == 0) {
        capable += 0.6f;
    }
    float efficient = 0.0f;
    if (t->successes > 0) {
        efficient = 0.8f * (float)t->successes / n;
        if (t->errors == 0) {
            efficient += 0.4f;
        }
    }
    return squash(capable - efficient);
}

/* ── Judge ───────────────────────────────────────────────────── */

typedef struct {
    agent_os_sem_t           done;
    agent_os_mutex_t lock;
    int             refs;
    char            text[JUDGE_TEXT_MAX];
    size_t          len;
    bool            ok;
} judge_ctx_t;

static void judge_unref(judge_ctx_t* c)
{
    agent_os_mutex_lock(&c->lock);
    int left = --c->refs;
    agent_os_mutex_unlock(&c->lock);
    if (left == 0) {
        agent_os_sem_destroy(&c->done);
        agent_os_mutex_destroy(&c->lock);
        free(c);
    }
}

static void judge_on_chunk(const llm_chunk_t* chunk, void* user)
{
    judge_ctx_t* c = (judge_ctx_t*)user;
    agent_os_mutex_lock(&c->lock);
    if (chunk->text_delta) {
        size_t n = strlen(chunk->text_delta);
        if (n > sizeof(c->text) - 1 - c->len) {
            n = sizeof(c->text) - 1 - c->len;
        }
        memcpy(c->text + c->len, chunk->text_delta, n);
        c->len += n;
        c->text[c->len] = '\0';
    }
    if (chunk->done) {
        c->ok = chunk->stop_reason >= 0;
    }
    agent_os_mutex_unlock(&c->lock);
    if (chunk->done) {
        agent_os_sem_post(&c->done);
        judge_unref(c);
    }
}

/* Accepts {"p_solve":x} anywhere in the text, or a bare number. */
static bool parse_p_solve(const char* text, float* p)
{
    const char* brace = strchr(text, '{');
    if (brace) {
        cJSON* j = cJSON_ParseWithOpts(brace, NULL, false);
        cJSON* v = j ? cJSON_GetObjectItem(j, "p_solve") : NULL;
        bool ok = cJSON_IsNumber(v);
        if (ok) {
            *p = (float)v->valuedouble;
        }
        cJSON_Delete(j);
        if (ok) {
            return *p >= 0.0f && *p <= 1.0f;
        }
    }
    char* end = NULL;
    float v = strtof(text, &end);
    if (end != text && v >= 0.0f && v <= 1.0f) {
        *p = v;
        return true;
    }
    return false;
}

static const char s_judge_prompt[] =
    "You route requests between a small fast model and a stronger model. "
    "Estimate the probability that the small model alone completes the "
    "user's request correctly, including any tool use it needs. "
    "Reply with JSON only: {\"p_solve\": <number from 0 to 1>}";

/* 0 with *capable set, or -1 (failure or timeout; caller falls open). */
static int run_judge(const char* task, const llm_route_policy_t* pol,
                     bool* capable)
{
    cJSON* msgs = cJSON_CreateArray();
    cJSON* m = cJSON_CreateObject();
    char task_buf[JUDGE_TASK_MAX + 1];
    snprintf(task_buf, sizeof(task_buf), "%s", task);
    cJSON_AddStringToObject(m, "role", "user");
    cJSON_AddStringToObject(m, "content", task_buf);
    cJSON_AddItemToArray(msgs, m);
    char* msgs_json = cJSON_PrintUnformatted(msgs);
    cJSON_Delete(msgs);
    if (!msgs_json) {
        return -1;
    }

    judge_ctx_t* c = calloc(1, sizeof(*c));
    if (!c) {
        free(msgs_json);
        return -1;
    }
    agent_os_sem_init(&c->done, 0);
    agent_os_mutex_init(&c->lock);
    c->refs = 2; /* this function + the done callback */

    llm_request_t req;
    memset(&req, 0, sizeof(req));
    req.system_prompt = s_judge_prompt;
    req.messages_json = msgs_json;
    llm_budget_t budget = {
        .quality = LLM_ROUTE_AUTO,
        .max_output_tokens = JUDGE_MAX_TOKENS,
    };

    llm_infer_handle_t* h = llm_route_infer_on(pol->judge_backend, &req,
                                               &budget, judge_on_chunk, c);
    free(msgs_json);
    if (!h) {
        c->refs = 1;
        judge_unref(c);
        return -1;
    }

    int rc = agent_os_sem_timedwait(&c->done, pol->judge_timeout_ms);

    if (rc != 0) {
        llm_route_cancel(h);
        llm_route_detach(h);
        agent_os_mutex_lock(&g_pol.lock);
        g_pol.judge_timeouts++;
        agent_os_mutex_unlock(&g_pol.lock);
        syslog(LOG_WARNING, "[%s] judge timed out after %" PRIu32 " ms\n",
               TAG, pol->judge_timeout_ms);
        judge_unref(c);
        return -1;
    }
    llm_route_join(h);

    float p = 0.0f;
    agent_os_mutex_lock(&c->lock);
    bool ok = c->ok && parse_p_solve(c->text, &p);
    agent_os_mutex_unlock(&c->lock);
    judge_unref(c);
    if (!ok) {
        return -1;
    }
    *capable = (int)(p * 100.0f + 0.5f) < pol->judge_threshold_pct;
    syslog(LOG_INFO, "[%s] judge p_solve=%.2f -> %s\n", TAG, (double)p,
           *capable ? "capable" : "efficient");
    return 0;
}

/* ── Decide ──────────────────────────────────────────────────── */

static void record(const llm_route_decision_t* d)
{
    g_pol.decisions[d->source]++;
    g_pol.tier_calls[d->capable ? 1 : 0]++;
    g_pol.last = *d;
    g_pol.has_last = true;
}

int llm_route_decide(const llm_route_turn_t* turn,
                     llm_complexity_t complexity, bool need_vision,
                     llm_route_decision_t* out)
{
    if (!turn || !out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->backend = -1;

    llm_route_profile_t profile = llm_route_get_profile();
    int lo = 0;
    int hi = 0;
    if (!llm_router_core_tier_range(need_vision, &lo, &hi)) {
        return -1;
    }

    if (lo == hi) {
        out->backend = llm_router_core_select(complexity, profile, 0,
                                              need_vision);
        out->source = LLM_DECIDE_DEFAULT;
        agent_os_mutex_lock(&g_pol.lock);
        record(out);
        agent_os_mutex_unlock(&g_pol.lock);
        return out->backend >= 0 ? 0 : -1;
    }

    bool override = turn->critical
                    || turn->repeated_failures >= REPEAT_OVERRIDE;
    float score = signal_score(turn);
    int conf = (int)((score < 0 ? -score : score) * 100.0f + 0.5f);
    bool capable = false;
    bool need_judge = false;
    llm_decide_source_t src = LLM_DECIDE_DEFAULT;
    llm_route_policy_t pol;

    agent_os_mutex_lock(&g_pol.lock);
    pol = g_pol.policy;
    session_t* s = session_find(turn->session, true);

    if (profile == LLM_ROUTE_PREMIUM) {
        capable = true;
        src = LLM_DECIDE_PROFILE;
    } else if (profile == LLM_ROUTE_ECO) {
        capable = override;
        src = override ? LLM_DECIDE_OVERRIDE : LLM_DECIDE_PROFILE;
    } else if (s && s->capable && s->hold != 0) {
        capable = true;
        src = LLM_DECIDE_HOLD;
        if (s->hold > 0) {
            s->hold--;
        }
    } else if (override) {
        capable = true;
        src = LLM_DECIDE_OVERRIDE;
    } else if (turn->results > 0 && conf > pol.confidence_pct) {
        capable = score > 0;
        src = LLM_DECIDE_SIGNALS;
    } else if (s && s->judged && s->judged_turn == turn->user_turn) {
        if (s->judge_ok) {
            capable = s->judge_capable;
            src = LLM_DECIDE_JUDGE;
        } else {
            capable = turn->iteration == 0
                      && complexity == LLM_COMPLEXITY_COMPLEX;
        }
    } else if (s && pol.judge_backend >= 0 && turn->task_text
               && turn->task_text[0]) {
        need_judge = true;
    } else {
        capable = turn->iteration == 0
                  && complexity == LLM_COMPLEXITY_COMPLEX;
    }
    if (src != LLM_DECIDE_SIGNALS) {
        conf = (src == LLM_DECIDE_DEFAULT) ? 0 : 100;
    }
    agent_os_mutex_unlock(&g_pol.lock);

    if (need_judge) {
        agent_os_mutex_lock(&g_pol.lock);
        g_pol.judge_calls++;
        agent_os_mutex_unlock(&g_pol.lock);

        bool jc = false;
        int jr = run_judge(turn->task_text, &pol, &jc);

        agent_os_mutex_lock(&g_pol.lock);
        s = session_find(turn->session, true);
        if (s) {
            /* A failed judge also uses up this turn's one attempt. */
            s->judged = true;
            s->judge_ok = jr == 0;
            s->judged_turn = turn->user_turn;
            s->judge_capable = jc;
        }
        if (jr == 0) {
            capable = jc;
            src = LLM_DECIDE_JUDGE;
            conf = 100;
        } else {
            g_pol.judge_failures++;
            capable = turn->iteration == 0
                      && complexity == LLM_COMPLEXITY_COMPLEX;
            src = LLM_DECIDE_DEFAULT;
            conf = 0;
        }
        agent_os_mutex_unlock(&g_pol.lock);
    }

    int idx = llm_router_core_select_ex(complexity, LLM_ROUTE_AUTO, 0,
                                        need_vision, 0, capable ? hi : lo);
    if (idx < 0) {
        idx = llm_router_core_select(complexity, profile, 0, need_vision);
    }

    out->backend = idx;
    out->capable = capable;
    out->source = src;
    out->confidence_pct = conf;

    agent_os_mutex_lock(&g_pol.lock);
    s = session_find(turn->session, true);
    if (s) {
        bool escalation = capable && (src == LLM_DECIDE_OVERRIDE
                                      || src == LLM_DECIDE_SIGNALS
                                      || src == LLM_DECIDE_JUDGE);
        if (escalation && !(s->capable && s->hold != 0)) {
            s->hold = pol.capable_hold_turns;
        }
        if (!capable) {
            s->hold = 0;
        }
        s->capable = capable;
    }
    record(out);
    agent_os_mutex_unlock(&g_pol.lock);

    syslog(LOG_INFO, "[%s] decide iter=%d backend=%d tier=%s source=%s "
           "conf=%d (res=%d ok=%d err=%d rep=%d)\n", TAG, turn->iteration,
           idx, capable ? "capable" : "efficient", s_source_names[src], conf,
           turn->results, turn->successes, turn->errors,
           turn->repeated_failures);
    return idx >= 0 ? 0 : -1;
}
