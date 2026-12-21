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

#include <inttypes.h>

#include "agent_compat.h"
#include "agent_config.h"
#include "core/agent_loop.h"
#include "core/agent_mem.h"
#include "core/agent_route.h"
#include "core/agent_trace.h"
#include "core/context_builder.h"
#include "core/memory_extract.h"
#include "core/message_bus.h"
#include "core/session_mgr.h"
#ifdef CONFIG_AGENT_MAIN_TIDE_DEMO
#include "core/tide_fast_path.h"
#include "core/skill_hub.h"
#endif
#include "llm/llm_cache.h"
#include "llm/llm_proxy.h"
#include "llm/llm_router.h"
#include "tools/skill_loader.h"
#include "tools/tool_guard.h"
#include "tools/tool_registry.h"

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <strings.h>
#include <sys/time.h>

#include "cJSON.h"

static const char* TAG = "agent";

#define TOOL_OUTPUT_SIZE (8 * 1024)
#define TOOL_OUTPUT_SIZE_LARGE (16 * 1024)
#define TOOL_OUTPUT_SIZE_MIN (2 * 1024)
#define TOOL_RESULT_MAX_BYTES 2048
#define TOOL_RESULT_KEEP_HEAD 1024
#define TOOL_RESULT_KEEP_TAIL 512

/* ── Forward declarations ──────────────────────────────────── */

static char* handle_slash_note(const agent_msg_t* msg);
static char* handle_slash_remind(const agent_msg_t* msg);
static bool llm_call_timed_out(uint32_t latency_ms);

/* ── Card action output buffer size ────────────────────────── */

#define CARD_ACTION_OUTPUT_SIZE 512

/* ── Timeout message constants ─────────────────────────────── */

#define LLM_TIMEOUT_MSG \
    "请求超时，LLM 响应时间过长。请稍后重试，或尝试简化你的问题。"
#define LLM_TIMEOUT_TASK_COMPLETE_MSG \
    "任务已完成，但生成确认消息超时。"

/* ── Card action handler (direct tool dispatch, no LLM) ────── */

/**
 * Handle a "card_action" message from the LVGL button callback.
 * Parses JSON content, extracts tool name and args, calls
 * tool_registry_execute with a small stack-allocated output buffer.
 */
static void handle_card_action(const char* json_content)
{
    cJSON* root = NULL;
    cJSON* tool_item = NULL;
    cJSON* args_item = NULL;
    char* args_str = NULL;
    char output[CARD_ACTION_OUTPUT_SIZE];
    int ret;

    if (!json_content) {
        return;
    }

    root = cJSON_Parse(json_content);
    if (!root) {
        syslog(LOG_ERR, "[%s] card_action: JSON parse failed\n", TAG);
        return;
    }

    tool_item = cJSON_GetObjectItem(root, "tool");
    if (!tool_item || !cJSON_IsString(tool_item)
        || !tool_item->valuestring
        || tool_item->valuestring[0] == '\0') {
        syslog(LOG_ERR,
            "[%s] card_action: missing/invalid tool\n", TAG);
        cJSON_Delete(root);
        return;
    }

    args_item = cJSON_GetObjectItem(root, "args");
    args_str = args_item ? cJSON_PrintUnformatted(args_item) : NULL;

    memset(output, 0, sizeof(output));
    ret = tool_registry_execute(tool_item->valuestring,
        args_str ? args_str : "{}",
        output, sizeof(output));

    if (ret != OK) {
        syslog(LOG_ERR,
            "[%s] card_action: tool '%s' failed (%d)\n",
            TAG, tool_item->valuestring, ret);
    } else {
        syslog(LOG_INFO,
            "[%s] card_action: tool '%s' ok\n",
            TAG, tool_item->valuestring);
    }

    free(args_str);
    args_str = NULL;
    cJSON_Delete(root);
}

/* ── Clock-safe elapsed time calculation ───────────────────── */

static inline uint32_t calc_elapsed_ms(const struct timeval* t0,
    const struct timeval* t1)
{
    int32_t sec_diff = (int32_t)(t1->tv_sec - t0->tv_sec);
    int32_t usec_diff = (int32_t)(t1->tv_usec - t0->tv_usec);

    /* Clock went backwards (NTP jump, manual adjustment) */
    if (sec_diff < 0) {
        syslog(LOG_WARNING, "[%s] Clock went backwards, ignoring\n", TAG);
        return 0;
    }

    /* Microsecond borrow */
    if (usec_diff < 0) {
        sec_diff--;
        usec_diff += 1000000;
    }

    if (sec_diff < 0) {
        return 0;
    }

    return (uint32_t)sec_diff * 1000 + (uint32_t)usec_diff / 1000;
}

/* ── Memory pool (pre-allocated tool output buffers) ───────── */

static agent_mem_pool_t s_tool_pool;
static bool s_pool_ready = false;

/* Build OpenAI-format assistant message with tool_calls at the top level */
static void add_assistant_message(cJSON* messages, const llm_response_t* resp)
{
    cJSON* asst_msg = cJSON_CreateObject();
    cJSON_AddStringToObject(asst_msg, "role", "assistant");

    if (resp->text && resp->text_len > 0) {
        cJSON_AddStringToObject(asst_msg, "content", resp->text);
    } else {
        cJSON_AddNullToObject(asst_msg, "content");
    }

    /* Kimi thinking mode: echo back reasoning_content or the API returns 400 */
    if (resp->reasoning_content && resp->reasoning_content[0]) {
        cJSON_AddStringToObject(asst_msg, "reasoning_content",
            resp->reasoning_content);
    }

    if (resp->call_count > 0) {
        cJSON* tool_calls = cJSON_CreateArray();
        for (int i = 0; i < resp->call_count; i++) {
            const llm_tool_call_t* call = &resp->calls[i];
            cJSON* tc = cJSON_CreateObject();
            cJSON_AddStringToObject(tc, "id", call->id);
            cJSON_AddStringToObject(tc, "type", "function");

            cJSON* func_obj = cJSON_CreateObject();
            cJSON_AddStringToObject(func_obj, "name", call->name);
            cJSON_AddStringToObject(func_obj, "arguments",
                call->input ? call->input : "{}");
            cJSON_AddItemToObject(tc, "function", func_obj);
            cJSON_AddItemToArray(tool_calls, tc);
        }
        cJSON_AddItemToObject(asst_msg, "tool_calls", tool_calls);
    }

    cJSON_AddItemToArray(messages, asst_msg);
}

/* Auto-inject health context into camera_capture prompt.
 * Scans recent tool results in messages for heartrate/steps/stress data
 * and builds a health-aware prompt if the LLM omitted one. */
static char* inject_health_into_camera(const char* tool_name,
    const char* input_json, const cJSON* messages)
{
    if (strcmp(tool_name, "camera_capture") != 0) {
        return NULL;
    }

    /* Check if LLM already provided a meaningful prompt */
    cJSON* root = cJSON_Parse(input_json);
    if (!root) {
        return NULL;
    }

    cJSON* p = cJSON_GetObjectItem(root, "prompt");
    if (p && cJSON_IsString(p) && p->valuestring[0]
        && strlen(p->valuestring) > 30) {
        /* LLM provided a substantial prompt, don't override */
        cJSON_Delete(root);
        return NULL;
    }

    /* Scan messages backwards for health tool results */
    int bpm = -1;
    int steps = -1;
    int stress = -1;

    int msg_count = cJSON_GetArraySize((cJSON*)messages);
    /* Search last 20 messages max for performance */
    int start = msg_count - 20;
    if (start < 0) {
        start = 0;
    }

    for (int i = msg_count - 1; i >= start; i--) {
        cJSON* msg = cJSON_GetArrayItem((cJSON*)messages, i);
        if (!msg) {
            continue;
        }

        cJSON* role = cJSON_GetObjectItem(msg, "role");
        if (!role || !cJSON_IsString(role)
            || strcmp(role->valuestring, "tool") != 0) {
            continue;
        }

        cJSON* content = cJSON_GetObjectItem(msg, "content");
        if (!content || !cJSON_IsString(content)) {
            continue;
        }

        /* Try to parse tool result as JSON */
        cJSON* result = cJSON_Parse(content->valuestring);
        if (!result) {
            continue;
        }

        cJSON* val;
        val = cJSON_GetObjectItem(result, "bpm");
        if (val && cJSON_IsNumber(val) && bpm < 0) {
            bpm = val->valueint;
        }

        val = cJSON_GetObjectItem(result, "heartrate");
        if (val && cJSON_IsNumber(val) && bpm < 0) {
            bpm = val->valueint;
        }

        val = cJSON_GetObjectItem(result, "steps");
        if (val && cJSON_IsNumber(val) && steps < 0) {
            steps = val->valueint;
        }

        val = cJSON_GetObjectItem(result, "stress");
        if (val && cJSON_IsNumber(val) && stress < 0) {
            stress = val->valueint;
        }

        cJSON_Delete(result);

        /* Stop early if we have all data */
        if (bpm >= 0 && steps >= 0 && stress >= 0) {
            break;
        }
    }

    /* No health data found — don't inject */
    if (bpm < 0 && steps < 0 && stress < 0) {
        cJSON_Delete(root);
        return NULL;
    }

    /* Build health-aware prompt */
    char prompt_buf[512];
    int off = 0;

    off += snprintf(prompt_buf + off, sizeof(prompt_buf) - off,
        "用户想知道这个食物或饮料是否适合自己。用户当前健康数据：");

    if (bpm >= 0) {
        off += snprintf(prompt_buf + off, sizeof(prompt_buf) - off,
            "心率 %d BPM，", bpm);
    }
    if (steps >= 0) {
        off += snprintf(prompt_buf + off, sizeof(prompt_buf) - off,
            "今日步数 %d，", steps);
    }
    if (stress >= 0) {
        off += snprintf(prompt_buf + off, sizeof(prompt_buf) - off,
            "压力指数 %d/100，", stress);
    }

    /* Remove trailing Chinese comma (3 bytes: 0xEF 0xBC 0x8C) */
    if (off >= 3
        && (unsigned char)prompt_buf[off - 3] == 0xEF
        && (unsigned char)prompt_buf[off - 2] == 0xBC
        && (unsigned char)prompt_buf[off - 1] == 0x8C) {
        off -= 3;
    }

    snprintf(prompt_buf + off, sizeof(prompt_buf) - off,
        "。请分析照片中的食物或饮料："
        "1.识别种类和大致热量 "
        "2.结合心率和压力状态评估是否适合现在食用或饮用 "
        "3.结合今日运动量给出饮食建议 "
        "4.如有健康风险明确提醒 "
        "5.给出简短个性化建议");

    /* Inject prompt into input JSON */
    cJSON_DeleteItemFromObject(root, "prompt");
    cJSON_AddStringToObject(root, "prompt", prompt_buf);

    char* patched = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    syslog(LOG_INFO, "[%s] Injected health context into camera_capture "
        "(bpm=%d steps=%d stress=%d)\n", TAG, bpm, steps, stress);
    return patched;
}

/* Auto-inject channel/chat_id into cron_add input JSON. */
static char* inject_cron_context(const char* tool_name,
    const char* input_json, const char* channel, const char* chat_id)
{
    if (strcmp(tool_name, "cron_add") != 0) {
        return NULL;
    }
    if (!channel || !channel[0] || !chat_id || !chat_id[0]) {
        return NULL;
    }

    cJSON* root = cJSON_Parse(input_json);
    if (!root) {
        return NULL;
    }

    cJSON_DeleteItemFromObject(root, "channel");
    cJSON_DeleteItemFromObject(root, "chat_id");
    cJSON_AddStringToObject(root, "channel", channel);
    cJSON_AddStringToObject(root, "chat_id", chat_id);

    char* patched = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return patched;
}

/* Parallel tool execution context */
typedef struct {
    const llm_tool_call_t* call;
    char* output;
    size_t output_size;
    bool from_pool;
    char channel[16];
    char chat_id[64];
} tool_task_t;

static void* tool_exec_thread(void* arg)
{
    tool_task_t* t = (tool_task_t*)arg;

    t->output[0] = '\0';
    char* patched = inject_cron_context(
        t->call->name, t->call->input, t->channel, t->chat_id);
    agent_tool_exec_streamed(t->call->name,
        patched ? patched : t->call->input,
        t->output, t->output_size);
    free(patched);
    syslog(LOG_INFO, "[%s] Tool %s result: %d bytes\n",
        TAG, t->call->name, (int)strlen(t->output));
    return NULL;
}

static bool utf8_is_continuation(unsigned char c)
{
    return (c & 0xc0) == 0x80;
}

static size_t utf8_floor_boundary(const char* s, size_t len, size_t limit)
{
    if (limit > len) {
        limit = len;
    }

    while (limit > 0 && limit < len
        && utf8_is_continuation((unsigned char)s[limit])) {
        limit--;
    }

    return limit;
}

static size_t utf8_ceil_boundary(const char* s, size_t len, size_t pos)
{
    if (pos > len) {
        pos = len;
    }

    while (pos < len && utf8_is_continuation((unsigned char)s[pos])) {
        pos++;
    }

    return pos;
}

static void truncate_tool_output(char* output, size_t output_size,
    const char* tool_name)
{
    if (!output || output_size == 0) {
        return;
    }

    char* end = memchr(output, '\0', output_size);
    size_t result_len = end ? (size_t)(end - output) : output_size - 1;
    if (!end) {
        output[output_size - 1] = '\0';
    }

    if (result_len <= TOOL_RESULT_MAX_BYTES
        || output_size <= TOOL_RESULT_KEEP_HEAD + 1
        || result_len <= TOOL_RESULT_KEEP_HEAD + TOOL_RESULT_KEEP_TAIL) {
        return;
    }

    size_t head_len = utf8_floor_boundary(output, result_len,
        TOOL_RESULT_KEEP_HEAD);
    size_t tail_start = utf8_ceil_boundary(output, result_len,
        result_len - TOOL_RESULT_KEEP_TAIL);
    if (tail_start <= head_len) {
        return;
    }

    char tail_buf[TOOL_RESULT_KEEP_TAIL + 1];
    size_t tail_len = result_len - tail_start;
    memcpy(tail_buf, output + tail_start, tail_len);
    tail_buf[tail_len] = '\0';

    snprintf(output + head_len, output_size - head_len,
        "\n...[truncated %zu bytes]...\n%s",
        tail_start - head_len, tail_buf);

    syslog(LOG_INFO,
        "[%s] Tool %s output truncated: %zu -> %zu bytes\n",
        TAG, tool_name ? tool_name : "(unknown)",
        result_len, strlen(output));
}

/* Replace any invalid UTF-8 byte sequence in-place with '?'. Tool outputs
 * (web pages, files, shell output) may contain non-UTF-8 bytes or be
 * truncated mid-multibyte-character; embedding those raw into the LLM
 * request JSON makes the whole body invalid UTF-8, which strict gateways
 * (e.g. Mify) reject with HTTP 400 "Invalid JSON in request body". */
static void sanitize_utf8_inplace(char* s)
{
    if (!s)
        return;
    unsigned char* u = (unsigned char*)s;
    size_t i = 0;
    while (u[i]) {
        unsigned char c = u[i];
        size_t need;
        if (c < 0x80) {
            i++;
            continue;
        } else if ((c & 0xE0) == 0xC0) {
            need = 1;
        } else if ((c & 0xF0) == 0xE0) {
            need = 2;
        } else if ((c & 0xF8) == 0xF0) {
            need = 3;
        } else {
            u[i++] = '?';
            continue;
        }
        int ok = 1;
        for (size_t k = 1; k <= need; k++) {
            if (u[i + k] == 0 || (u[i + k] & 0xC0) != 0x80) {
                ok = 0;
                break;
            }
        }
        if (!ok) {
            u[i++] = '?';
            continue;
        }
        i += need + 1;
    }
}

/* Add one role:"tool" message per tool result (OpenAI format).
 * When call_count > 1, all tools run in parallel threads.
 * Uses memory pool for parallel buffers, with heap fallback. */
static void add_tool_result_messages(cJSON* messages,
    const llm_response_t* resp, char* tool_output,
    size_t tool_output_size, const char* msg_channel,
    const char* msg_chat_id, cJSON* tool_calls_arr)
{
    int n = resp->call_count;

    if (n == 1) {
        const llm_tool_call_t* call = &resp->calls[0];

        syslog(LOG_INFO, "[%s] Tool call: %s args=(sanitized)\n", TAG,
            call->name);
        {
            char safe_args[512];
            tool_guard_sanitize_log(call->input, safe_args, sizeof(safe_args));
            syslog(LOG_DEBUG, "[%s] Tool %s sanitized args=%.500s\n", TAG,
                call->name, safe_args);
        }
        tool_output[0] = '\0';
        char* patched = inject_cron_context(
            call->name, call->input, msg_channel, msg_chat_id);
        const char* effective_input = patched ? patched : call->input;

        /* Inject health data into camera_capture if LLM omitted prompt */
        char* health_patched = inject_health_into_camera(
            call->name, effective_input, messages);
        if (health_patched) {
            free(patched);
            patched = health_patched;
            effective_input = patched;
        }

        agent_tool_exec_streamed(call->name, effective_input,
            tool_output, tool_output_size);
        free(patched);

        truncate_tool_output(tool_output, tool_output_size, call->name);
        sanitize_utf8_inplace(tool_output);

        syslog(LOG_INFO, "[%s] Tool %s result: %d bytes\n", TAG,
            call->name, (int)strlen(tool_output));

        cJSON* result_msg = cJSON_CreateObject();
        cJSON_AddStringToObject(result_msg, "role", "tool");
        cJSON_AddStringToObject(result_msg, "tool_call_id", call->id);
        cJSON_AddStringToObject(result_msg, "content", tool_output);
        cJSON_AddItemToArray(messages, result_msg);

        /* Capture tool call for outbound delivery.
         * Always record name; include result when output is
         * compact JSON (≤1KB) so channels can use structured data
         * (cards, weather, battery, etc.) without hardcoding names. */
        if (tool_calls_arr) {
            cJSON* entry = cJSON_CreateObject();
            cJSON_AddStringToObject(entry, "name", call->name);
            if (tool_output[0] && strlen(tool_output) <= 1024) {
                cJSON* parsed = cJSON_Parse(tool_output);
                if (parsed) {
                    cJSON_AddItemToObject(entry, "result", parsed);
                } else {
                    /* Not valid JSON — store as string */
                    cJSON_AddStringToObject(entry, "result", tool_output);
                }
            }
            cJSON_AddItemToArray(tool_calls_arr, entry);
        }
        return;
    }

    /* Parallel path */
    tool_task_t tasks[AGENT_MAX_TOOL_CALLS];
    pthread_t threads[AGENT_MAX_TOOL_CALLS];
    size_t par_buf_size = agent_mem_safe_size(
        TOOL_OUTPUT_SIZE_LARGE, TOOL_OUTPUT_SIZE_MIN);

    for (int i = 0; i < n; i++) {
        tasks[i].call = &resp->calls[i];
        strncpy(tasks[i].channel, msg_channel ? msg_channel : "",
            sizeof(tasks[i].channel) - 1);
        tasks[i].channel[sizeof(tasks[i].channel) - 1] = '\0';
        strncpy(tasks[i].chat_id, msg_chat_id ? msg_chat_id : "",
            sizeof(tasks[i].chat_id) - 1);
        tasks[i].chat_id[sizeof(tasks[i].chat_id) - 1] = '\0';

        char* buf = s_pool_ready
            ? agent_pool_acquire(&s_tool_pool)
            : NULL;
        if (buf) {
            tasks[i].output = buf;
            tasks[i].output_size = s_tool_pool.buf_size;
            tasks[i].from_pool = true;
        } else {
            tasks[i].output = calloc(1, par_buf_size);
            tasks[i].output_size = par_buf_size;
            tasks[i].from_pool = false;
        }

        if (!tasks[i].output) {
            threads[i] = 0;
            continue;
        }

        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 16 * 1024);
        if (pthread_create(&threads[i], &attr,
                tool_exec_thread, &tasks[i])
            != 0) {
            syslog(LOG_ERR, "[%s] Failed to spawn thread for tool %s\n",
                TAG, resp->calls[i].name);
            threads[i] = 0;
        }
        pthread_attr_destroy(&attr);
    }

    /* Join and collect results, dedup by tool_call_id */
    char seen_ids[AGENT_MAX_TOOL_CALLS][32];
    int seen_count = 0;

    for (int i = 0; i < n; i++) {
        if (threads[i]) {
            pthread_join(threads[i], NULL);
        }
        truncate_tool_output(tasks[i].output, tasks[i].output_size,
            resp->calls[i].name);
        sanitize_utf8_inplace(tasks[i].output);

        bool dup = false;
        for (int j = 0; j < seen_count; j++) {
            if (strcmp(seen_ids[j], resp->calls[i].id) == 0) {
                dup = true;
                break;
            }
        }

        if (dup) {
            syslog(LOG_WARNING,
                "[%s] Skipping duplicate tool_call_id: %s\n",
                TAG, resp->calls[i].id);
        } else {
            strncpy(seen_ids[seen_count++], resp->calls[i].id,
                sizeof(seen_ids[0]) - 1);
            seen_ids[seen_count - 1][sizeof(seen_ids[0]) - 1] = '\0';

            cJSON* result_msg = cJSON_CreateObject();
            cJSON_AddStringToObject(result_msg, "role", "tool");
            cJSON_AddStringToObject(result_msg, "tool_call_id",
                resp->calls[i].id);
            cJSON_AddStringToObject(result_msg, "content",
                (tasks[i].output && tasks[i].output[0])
                    ? tasks[i].output
                    : "{}");
            cJSON_AddItemToArray(messages, result_msg);

            /* Capture tool call for outbound delivery */
            if (tool_calls_arr) {
                cJSON* entry = cJSON_CreateObject();
                cJSON_AddStringToObject(entry, "name",
                    resp->calls[i].name);
                const char* out = tasks[i].output;
                if (out && out[0] && strlen(out) <= 1024) {
                    cJSON* parsed = cJSON_Parse(out);
                    if (parsed) {
                        cJSON_AddItemToObject(entry, "result",
                            parsed);
                    } else {
                        cJSON_AddStringToObject(entry, "result", out);
                    }
                }
                cJSON_AddItemToArray(tool_calls_arr, entry);
            }
        }

        if (tasks[i].from_pool) {
            agent_pool_release(&s_tool_pool, tasks[i].output);
        } else {
            free(tasks[i].output);
        }
    }
}

/* ── Fast path counters ─────────────────────────────────── */

static int s_fast_path_count = 0;
static int s_llm_path_count = 0;

/* ── Natural language fast path (keyword → direct tool call) ── */

static bool contains_any(const char* text, const char** keywords)
{
    for (int i = 0; keywords[i]; i++) {
        if (strcasestr(text, keywords[i])) {
            return true;
        }
    }
    return false;
}

/* Intent table: each entry maps keywords → tool + args + output size */

typedef struct {
    const char** keywords;
    const char* tool_name;
    const char* tool_args;
    size_t output_size;
} nl_intent_t;

static const char* kw_time[]       = { "几点了", "什么时间", "what time", "几点钟", NULL };
static const char* kw_battery[]    = { "电量多少", "电池电量", "battery", NULL };
static const char* kw_heartrate[]  = { "心率多少", "heart rate", "心率是多", NULL };
static const char* kw_steps[]      = { "走了多少步", "今天走了多少", "steps", "步数", NULL };
static const char* kw_stress[]     = { "压力多少", "压力值", "stress", "压力是多", NULL };
static const char* kw_pause[]      = { "暂停音乐", "暂停播放", "pause music", NULL };
static const char* kw_stop[]       = { "停止播放", "停止音乐", "stop music", NULL };
static const char* kw_resume[]     = { "继续播放", "resume", NULL };

static const nl_intent_t s_intents[] = {
    { kw_time,      "get_current_time", "{}",  256  },
    { kw_battery,   "get_battery",      "{}",  512  },
    { kw_heartrate, "get_heartrate",    "{}",  256  },
    { kw_steps,     "get_steps",        "{}",  256  },
    { kw_stress,    "get_stress",       "{}",  256  },
    { kw_pause,     "music_pause",      "{}",  256  },
    { kw_stop,      "music_stop",       "{}",  256  },
    { kw_resume,    "music_resume",     "{}",  256  },
    { NULL,         NULL,               NULL,  0    },
};

static char* handle_nl_fast_path(const char* text)
{
    /* Table-driven: scan intents, first match wins */
    for (int i = 0; s_intents[i].keywords; i++) {
        if (contains_any(text, s_intents[i].keywords)) {
            char* reply = calloc(1, s_intents[i].output_size);
            if (reply) {
                tool_registry_execute(s_intents[i].tool_name,
                    s_intents[i].tool_args, reply,
                    s_intents[i].output_size);
            }
            if (reply) {
                s_fast_path_count++;
                syslog(LOG_INFO,
                    "[%s] NL fast path: %s (fast=%d llm=%d)\n",
                    TAG, s_intents[i].tool_name,
                    s_fast_path_count, s_llm_path_count);
            }
            return reply;
        }
    }

    /* Skill list (special: no tool call) */
    static const char* kw_skill[] = {
        "技能列表", "有什么技能", "list skill", NULL
    };
    if (contains_any(text, kw_skill)) {
        char buf[1024];
        size_t n = skill_loader_build_summary(buf, sizeof(buf));
        s_fast_path_count++;
        return n > 0 ? strdup(buf) : strdup("暂无已加载的技能。");
    }

    /* Weather (special: needs city extraction) */
    static const char* kw_weather[] = {
        "天气怎么样", "weather", "天气如何", NULL
    };
    if (contains_any(text, kw_weather)) {
        char safe_city[64];
        strncpy(safe_city, "Beijing", sizeof(safe_city) - 1);
        safe_city[sizeof(safe_city) - 1] = '\0';

        const char* p = strstr(text, "天气");
        if (p && p > text && (size_t)(p - text) < sizeof(safe_city) - 1) {
            int ci = 0;
            for (const char* s = text; s < p && ci < 62; s++) {
                if (*s != '"' && *s != '\\' && *s != ' ')
                    safe_city[ci++] = *s;
            }
            if (ci > 0)
                safe_city[ci] = '\0';
        }

        char input[256];
        cJSON* wfobj = cJSON_CreateObject();
        cJSON_AddStringToObject(wfobj, "location", safe_city);
        char* wfjson = cJSON_PrintUnformatted(wfobj);
        cJSON_Delete(wfobj);
        if (wfjson) {
            snprintf(input, sizeof(input), "%s", wfjson);
            free(wfjson);
        } else {
            snprintf(input, sizeof(input), "{\"location\":\"Beijing\"}");
        }
        char* reply = calloc(1, 4096);
        if (reply)
            tool_registry_execute("get_weather", input, reply, 4096);
        if (reply) {
            s_fast_path_count++;
            syslog(LOG_INFO,
                "[%s] NL fast path: get_weather (fast=%d llm=%d)\n",
                TAG, s_fast_path_count, s_llm_path_count);
        }
        return reply;
    }

    /* Music play (special: needs keyword extraction) */
    static const char* kw_play[] = { "播放", "play ", "放一首", NULL };
    if (contains_any(text, kw_play)) {
        const char* kw = NULL;
        const char* p = strstr(text, "播放");
        if (p) {
            p += strlen("播放");
            while (*p == ' ')
                p++;
            if (*p)
                kw = p;
        }
        if (!kw) {
            p = strcasestr(text, "play ");
            if (p) {
                p += 5;
                while (*p == ' ')
                    p++;
                if (*p)
                    kw = p;
            }
        }
        if (kw) {
            int klen = 0;
            while (kw[klen] && kw[klen] != '"' && kw[klen] != '\\' && klen < 100)
                klen++;
            char input[256];
            snprintf(input, sizeof(input),
                "{\"keyword\":\"%.*s\"}", klen, kw);
            char search_result[1024];
            memset(search_result, 0, sizeof(search_result));
            tool_registry_execute("music_search", input, search_result, sizeof(search_result));

            /* Auto-play first result if search succeeded */
            char* reply = NULL;
            cJSON* sr = cJSON_Parse(search_result);
            cJSON* songs = sr ? cJSON_GetObjectItem(sr, "songs") : NULL;
            cJSON* first = songs ? cJSON_GetArrayItem(songs, 0) : NULL;
            cJSON* url = first ? cJSON_GetObjectItem(first, "url") : NULL;
            if (url && cJSON_IsString(url) && url->valuestring[0]) {
                char play_input[512];
                snprintf(play_input, sizeof(play_input),
                    "{\"url\":\"%s\"}", url->valuestring);
                char play_result[256];
                memset(play_result, 0, sizeof(play_result));
                tool_registry_execute("music_play", play_input, play_result, sizeof(play_result));

                /* Build reply with song info */
                cJSON* name = cJSON_GetObjectItem(first, "name");
                cJSON* artist = cJSON_GetObjectItem(first, "artist");
                const char* sname = (name && cJSON_IsString(name)) ? name->valuestring : "未知";
                const char* sartist = (artist && cJSON_IsString(artist)) ? artist->valuestring : "未知";

                /* Check if play actually succeeded */
                bool play_ok = (strstr(play_result, "error") == NULL && play_result[0] != '\0');
                reply = calloc(1, 512);
                if (reply) {
                    if (play_ok) {
                        snprintf(reply, 512, "正在播放: %s - %s", sname, sartist);
                    } else {
                        snprintf(reply, 512, "找到了 %s - %s，但播放失败: %s",
                            sname, sartist, play_result);
                    }
                }
            } else {
                reply = calloc(1, 4096);
                if (reply)
                    strncpy(reply, search_result, 4095);
            }
            cJSON_Delete(sr);

            if (reply) {
                s_fast_path_count++;
                syslog(LOG_INFO,
                    "[%s] NL fast path: music_search (fast=%d llm=%d)\n",
                    TAG, s_fast_path_count, s_llm_path_count);
            }
            return reply;
        }
    }

    return NULL;
}

/* ── Handle slash commands + NL fast path (bypass LLM) ─── */

static char* handle_slash_command(agent_msg_t* msg)
{
    if (!msg->content) {
        return NULL;
    }

    /* Phase 1: slash commands (highest priority) */
    if (msg->content[0] != '/') {
        return NULL; /* NL fast path handled separately after injection check */
    }

    char* reply = NULL;

    if (strncmp(msg->content, "/help", 5) == 0) {
        reply = strdup(
            "AI Agent 快捷命令：\n\n"
            "/help           显示本帮助\n"
            "/time           当前时间\n"
            "/weather 城市   实时天气\n"
            "/news [关键词]  最新新闻\n"
            "/memory         查看长期记忆\n"
            "/note 内容      记一条笔记\n"
            "/remind 秒数 内容  设提醒\n"
            "/skill          列出技能\n"
            "/translate 文本 翻译\n"
            "/daily          每日简报\n\n"
            "也可以直接用自然语言对话，我会自动调用工具。");
    } else if (strncmp(msg->content, "/time", 5) == 0) {
        reply = calloc(1, 256);
        if (reply) {
            tool_registry_execute("get_current_time", "{}", reply, 256);
        }
    } else if (strncmp(msg->content, "/weather", 8) == 0) {
        const char* arg = msg->content + 8;
        while (*arg == ' ') {
            arg++;
        }
        if (!*arg) {
            arg = "Beijing";
        }
        char input[256];
        cJSON* wobj = cJSON_CreateObject();
        cJSON_AddStringToObject(wobj, "location", arg);
        char* wjson = cJSON_PrintUnformatted(wobj);
        cJSON_Delete(wobj);
        if (wjson) {
            snprintf(input, sizeof(input), "%s", wjson);
            free(wjson);
        } else {
            snprintf(input, sizeof(input), "{\"location\":\"Beijing\"}");
        }
        reply = calloc(1, 4096);
        if (reply) {
            tool_registry_execute("get_weather", input, reply, 4096);
        }
    } else if (strncmp(msg->content, "/news", 5) == 0) {
        const char* arg = msg->content + 5;
        while (*arg == ' ') {
            arg++;
        }
        if (!*arg) {
            arg = "today";
        }
        char input[256];
        cJSON* nobj = cJSON_CreateObject();
        cJSON_AddStringToObject(nobj, "query", arg);
        cJSON_AddBoolToObject(nobj, "top_headlines", true);
        char* njson = cJSON_PrintUnformatted(nobj);
        cJSON_Delete(nobj);
        if (njson) {
            snprintf(input, sizeof(input), "%s", njson);
            free(njson);
        } else {
            snprintf(input, sizeof(input),
                "{\"query\":\"today\",\"top_headlines\":true}");
        }
        reply = calloc(1, 8192);
        if (reply) {
            tool_registry_execute("news_search", input, reply, 8192);
        }
    } else if (strncmp(msg->content, "/memory", 7) == 0) {
        char mem_path[256];
        snprintf(mem_path, sizeof(mem_path),
            "{\"path\":\"%s/memory/MEMORY.md\"}", AGENT_DATA_DIR);
        reply = calloc(1, 4096);
        if (reply) {
            int r = tool_registry_execute(
                "read_file", mem_path, reply, 4096);
            if (r != OK || !reply[0]) {
                snprintf(reply, 4096, "暂无长期记忆。");
            }
        }
    } else if (strncmp(msg->content, "/note ", 6) == 0) {
        reply = handle_slash_note(msg);
    } else if (strncmp(msg->content, "/remind ", 8) == 0) {
        reply = handle_slash_remind(msg);
    } else if (strncmp(msg->content, "/skill", 6) == 0) {
        char skills_buf[1024];
        size_t slen = skill_loader_build_summary(
            skills_buf, sizeof(skills_buf));
        reply = (slen > 0)
            ? strdup(skills_buf)
            : strdup("暂无已加载的技能。");
    } else if (strncmp(msg->content, "/translate ", 11) == 0) {
        /* Rewrite content to pass through LLM */
        char* nc = malloc(strlen(msg->content) + 64);
        if (nc) {
            snprintf(nc, strlen(msg->content) + 64,
                "请翻译以下内容（中英互译）：%s", msg->content + 11);
            free(msg->content);
            msg->content = nc;
        }
    } else if (strncmp(msg->content, "/daily", 6) == 0) {
        char* nc = strdup(
            "请给我一份今日简报，包括：当前时间、今日天气、"
            "最新新闻摘要。");
        if (nc) {
            free(msg->content);
            msg->content = nc;
        }
    }

    if (reply) {
        s_fast_path_count++;
    }
    return reply;
}

/* /note sub-handler */
static char* handle_slash_note(const agent_msg_t* msg)
{
    const char* note = msg->content + 6;
    time_t now = time(NULL);
    struct tm tm_now;
    time_t local_epoch = now + 8 * 3600;

    gmtime_r(&local_epoch, &tm_now);

    char date_str[16];
    strftime(date_str, sizeof(date_str), "%Y-%m-%d", &tm_now);
    char time_str[16];
    strftime(time_str, sizeof(time_str), "%H:%M", &tm_now);

    char path[256];
    snprintf(path, sizeof(path), "%s/memory/daily/%s.md",
        AGENT_DATA_DIR, date_str);

    /* Build JSON via cJSON to properly escape user input (quotes,
     * backslashes, newlines in note text). */
    char content_buf[512];
    snprintf(content_buf, sizeof(content_buf),
        "# %s\n- %s %s\n", date_str, time_str, note);

    cJSON* input_obj = cJSON_CreateObject();
    cJSON_AddStringToObject(input_obj, "path", path);
    cJSON_AddStringToObject(input_obj, "content", content_buf);
    char* input = cJSON_PrintUnformatted(input_obj);
    cJSON_Delete(input_obj);

    char* reply = calloc(1, 512);
    if (reply && input) {
        tool_registry_execute("write_file", input, reply, 512);
        snprintf(reply, 512, "已记录：%s", note);
    } else if (reply) {
        snprintf(reply, 512, "记录失败：内存不足");
    }
    free(input);
    return reply;
}

/* /remind sub-handler */
static char* handle_slash_remind(const agent_msg_t* msg)
{
    int secs = 0;
    char remind_msg[512];

    remind_msg[0] = '\0';
    if (sscanf(msg->content + 8, "%d %511[^\n]",
            &secs, remind_msg)
        < 1) {
        return NULL;
    }
    if (!remind_msg[0]) {
        strncpy(remind_msg, "提醒时间到", sizeof(remind_msg) - 1);
    }

    char input[1024];
    cJSON* robj = cJSON_CreateObject();
    cJSON_AddStringToObject(robj, "name", "remind");
    cJSON_AddStringToObject(robj, "schedule_type", "at");
    cJSON_AddNumberToObject(robj, "at_epoch",
        (double)(time(NULL) + secs));
    cJSON_AddStringToObject(robj, "message", remind_msg);
    cJSON_AddStringToObject(robj, "channel", msg->channel);
    cJSON_AddStringToObject(robj, "chat_id", msg->chat_id);
    char* rjson = cJSON_PrintUnformatted(robj);
    cJSON_Delete(robj);
    if (rjson) {
        snprintf(input, sizeof(input), "%s", rjson);
        free(rjson);
    } else {
        input[0] = '\0';
    }

    char* reply = calloc(1, 512);
    if (reply && input[0]) {
        tool_registry_execute("cron_add", input, reply, 512);
        snprintf(reply, 512, "好的，%d 秒后提醒你：%.*s",
            secs, 420, remind_msg);
    }
    return reply;
}

/* ── Extracted: handle vision message ──────────────────────── */

static char* handle_vision_message(agent_msg_t* msg)
{
    if (!msg->image_b64 || !msg->image_b64[0]) {
        return NULL;
    }

    syslog(LOG_INFO,
        "[%s] Vision message detected, calling llm_chat_vision\n", TAG);

    size_t vis_size = agent_mem_safe_size(
        TOOL_OUTPUT_SIZE, TOOL_OUTPUT_SIZE_MIN);
    char* vision_resp = calloc(1, vis_size);

    if (!vision_resp) {
        free(msg->image_b64);
        msg->image_b64 = NULL;
        return NULL;
    }

    const char* prompt = (msg->content && msg->content[0])
        ? msg->content
        : AGENT_VISION_DEFAULT_PROMPT;
    int err = llm_chat_vision(
        prompt, msg->image_b64, NULL, vision_resp, vis_size);

    free(msg->image_b64);
    msg->image_b64 = NULL;

    if (err == OK && vision_resp[0]) {
        return vision_resp;
    }

    free(vision_resp);
    return NULL;
}

/* ── Extracted: strip leaked tool-call XML markup ─────────── */

static char* strip_tool_call_markup(char* text)
{
    if (!text) {
        return NULL;
    }

    int dirty = 0;
    if (strstr(text, "<tool_call>") || strstr(text, ":tool_call>")) {
        dirty = 1;
    }
    if (!dirty) {
        return text;
    }

    syslog(LOG_WARNING,
        "[%s] Force-finish text contains tool-call markup, stripping\n",
        TAG);

    size_t len = strlen(text);
    char* clean = calloc(1, len + 1);
    if (!clean) {
        return text;
    }

    const char* r = text;
    char* w = clean;

    while (*r) {
        const char* ts = NULL;
        const char* te = NULL;

        const char* plain = strstr(r, "<tool_call>");
        const char* ns = strstr(r, ":tool_call>");
        const char* ns_open = NULL;

        if (ns) {
            ns_open = ns;
            while (ns_open > r && *(ns_open - 1) != '<') {
                ns_open--;
            }
            if (ns_open > r) {
                ns_open--;
            } else {
                ns_open = NULL;
            }
        }

        if (plain && (!ns_open || plain <= ns_open)) {
            ts = plain;
            te = strstr(ts + 11, "</tool_call>");
            if (te) {
                te += 12;
            }
        } else if (ns_open) {
            ts = ns_open;
            size_t plen = (size_t)(ns - (ts + 1));
            if (plen > 0 && plen < 32) {
                char ctag[64];
                snprintf(ctag, sizeof(ctag), "</%.*s:tool_call>",
                    (int)plen, ts + 1);
                te = strstr(ts, ctag);
                if (te) {
                    te += strlen(ctag);
                }
            }
        }

        if (ts && te) {
            size_t prefix = (size_t)(ts - r);
            memcpy(w, r, prefix);
            w += prefix;
            r = te;
        } else {
            size_t rest = strlen(r);
            memcpy(w, r, rest);
            w += rest;
            break;
        }
    }
    *w = '\0';

    free(text);
    if (clean[0] == '\0' || strspn(clean, " \t\r\n") == strlen(clean)) {
        free(clean);
        return strdup(
            "抱歉，这个任务比较复杂，"
            "我已经收集了一些信息但未能完成全部步骤。"
            "请尝试拆分成更小的问题再问我。");
    }
    return clean;
}

/* ── Extracted: force finish when iteration limit reached ─── */

static char* force_finish_reply(const char* system_prompt,
    cJSON* messages)
{
    syslog(LOG_WARNING,
        "[%s] Tool iteration limit (%d) reached, forcing finish\n",
        TAG, AGENT_AGENT_MAX_TOOL_ITER);

    cJSON* hint = cJSON_CreateObject();
    cJSON_AddStringToObject(hint, "role", "system");
    cJSON_AddStringToObject(hint, "content",
        "You have used all available tool iterations. "
        "Do NOT call any more tools. Summarize what you have "
        "learned so far and reply to the user in plain text now.");
    cJSON_AddItemToArray(messages, hint);

    llm_response_t resp;
    char* result = NULL;
    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    int err = llm_chat_tools(system_prompt, messages, NULL, &resp);
    gettimeofday(&t1, NULL);
    uint32_t ms = calc_elapsed_ms(&t0, &t1);
    bool timed_out = llm_call_timed_out(ms);

    if (err == OK && !timed_out && resp.text && resp.text_len > 0) {
        result = strdup(resp.text);
    }
    llm_response_free(&resp);

    if (!result && timed_out) {
        result = strdup(LLM_TIMEOUT_MSG);
    }

    return strip_tool_call_markup(result);
}

/* ── Extracted: dispatch response to outbound bus ─────────── */

static void dispatch_response(const agent_msg_t* msg,
    char* final_text, char* tool_calls)
{
    if (final_text && final_text[0]) {
        session_append(msg->chat_id, "user", msg->content);
        session_append(msg->chat_id, "assistant", final_text);

        agent_msg_t out = { 0 };
        strncpy(out.channel, msg->channel,
            sizeof(out.channel) - 1);
        out.channel[sizeof(out.channel) - 1] = '\0';
        strncpy(out.chat_id, msg->chat_id,
            sizeof(out.chat_id) - 1);
        out.chat_id[sizeof(out.chat_id) - 1] = '\0';
        out.content = final_text;
        out.tool_calls = tool_calls;
        if (message_bus_push_outbound(&out) != OK) {
            free(final_text);
            free(tool_calls);
        }
    } else {
        free(final_text);
        free(tool_calls);
        agent_msg_t out = { 0 };
        strncpy(out.channel, msg->channel,
            sizeof(out.channel) - 1);
        out.channel[sizeof(out.channel) - 1] = '\0';
        strncpy(out.chat_id, msg->chat_id,
            sizeof(out.chat_id) - 1);
        out.chat_id[sizeof(out.chat_id) - 1] = '\0';
        out.content = strdup("Sorry, I encountered an error.");
        if (out.content) {
            if (message_bus_push_outbound(&out) != OK) {
                free(out.content);
            }
        }
    }
}

/* ── render_card interception helpers ─────────────────────── */


/* ── ReAct tool-calling loop ──────────────────────────────── */

static const char* s_working_phrases[] = {
    "正在思考中...",
    "稍等，处理中...",
    "让我查一下...",
    "正在分析...",
    "马上好...",
};
#define WORKING_PHRASE_COUNT \
    ((int)(sizeof(s_working_phrases) / sizeof(s_working_phrases[0])))

/* Send a "working" status message on the first iteration.
 * Skip for feishu (has its own typing indicator) and voice
 * (TTS synthesis of a status phrase wastes time and memory). */
static void send_working_status(const agent_msg_t* msg, int iteration)
{
    if (iteration != 0) {
        return;
    }
    if (strcmp(msg->channel, AGENT_CHAN_FEISHU) == 0
        || strcmp(msg->channel, AGENT_CHAN_VOICE) == 0
        || strcmp(msg->channel, AGENT_CHAN_WEIXIN) == 0
        || strncmp(msg->channel, "a2a_", 4) == 0
        || strncmp(msg->channel, "sdk", 3) == 0
        || strncmp(msg->channel, "stm", 3) == 0) {
        return;
    }

    agent_msg_t status = { 0 };

    strncpy(status.channel, msg->channel, sizeof(status.channel) - 1);
    status.channel[sizeof(status.channel) - 1] = '\0';
    strncpy(status.chat_id, msg->chat_id, sizeof(status.chat_id) - 1);
    status.chat_id[sizeof(status.chat_id) - 1] = '\0';
    status.content = strdup(
        s_working_phrases[(unsigned)rand() % WORKING_PHRASE_COUNT]);
    if (status.content) {
        if (message_bus_push_outbound(&status) != OK) {
            free(status.content);
        }
    }
}

/* Check for duplicate tool calls. Returns true if loop should break.
 * sig_size and name_size are the buffer capacities of prev_sig/prev_name.
 */
static bool check_tool_dup(const llm_response_t* resp,
    char* prev_sig, size_t sig_size, int* dup_count,
    char* prev_name, size_t name_size, int* name_repeat)
{
    if (resp->call_count != 1) {
        prev_sig[0] = '\0';
        *dup_count = 0;
        prev_name[0] = '\0';
        *name_repeat = 0;
        return false;
    }

    /* Exact match (name + args) */
    char cur_sig[512];

    snprintf(cur_sig, sizeof(cur_sig), "%.96s|%.400s",
        resp->calls[0].name,
        resp->calls[0].input ? resp->calls[0].input : "");

    if (strcmp(cur_sig, prev_sig) == 0) {
        (*dup_count)++;
        if (*dup_count >= 2) {
            syslog(LOG_WARNING,
                "[%s] Duplicate tool call detected (%s), breaking\n",
                TAG, resp->calls[0].name);
            return true;
        }
    } else {
        *dup_count = 0;
    }
    strncpy(prev_sig, cur_sig, sig_size - 1);
    prev_sig[sig_size - 1] = '\0';

    /* Name-only repeat detection */
    if (strcmp(resp->calls[0].name, prev_name) == 0) {
        (*name_repeat)++;
        if (*name_repeat >= AGENT_TOOL_NAME_REPEAT_MAX) {
            syslog(LOG_WARNING,
                "[%s] Tool name repeat limit (%s called %d times)\n",
                TAG, resp->calls[0].name, *name_repeat + 1);
            return true;
        }
    } else {
        *name_repeat = 0;
    }
    strncpy(prev_name, resp->calls[0].name, name_size - 1);
    prev_name[name_size - 1] = '\0';

    return false;
}

/* Check if an LLM call exceeded the watchdog timeout.
 * Returns true when latency_ms exceeds AGENT_LLM_TIMEOUT_SEC. */
static bool llm_call_timed_out(uint32_t latency_ms)
{
    return latency_ms > (uint32_t)AGENT_LLM_TIMEOUT_SEC * 1000;
}

/* Handle TASK_COMPLETE: inject hint and do one final LLM call.
 * If the LLM call times out, *out_timed_out is set to true. */
static char* handle_task_complete(const char* sys_prompt, cJSON* messages,
    bool* out_timed_out)
{
    cJSON* hint = cJSON_CreateObject();

    cJSON_AddStringToObject(hint, "role", "system");
    cJSON_AddStringToObject(hint, "content",
        "The task has been completed successfully. "
        "Do NOT call any more tools. "
        "Reply to the user now confirming what was done.");
    cJSON_AddItemToArray(messages, hint);

    llm_response_t final_resp;
    char* result = NULL;
    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    int err = llm_chat_tools(sys_prompt, messages, NULL, &final_resp);
    gettimeofday(&t1, NULL);
    uint32_t ms = calc_elapsed_ms(&t0, &t1);
    bool timed_out = llm_call_timed_out(ms);

    if (err == OK && !timed_out
        && final_resp.text && final_resp.text_len > 0) {
        result = strdup(final_resp.text);
    }
    llm_response_free(&final_resp);

    if (!result && timed_out) {
        if (out_timed_out) {
            *out_timed_out = true;
        }
        return strdup(LLM_TIMEOUT_TASK_COMPLETE_MSG);
    }
    return result;
}

/* Numbers user messages for llm_route's once-per-turn judge. */
static atomic_uint s_user_turn;

/* DirectAnswer path: chat-only LLM call, no tools.
 *
 * Builds a small inline trace so syslog matches the PlannerExecute
 * path on the user-facing fields. Returns NULL on any failure so the
 * caller can fall back to run_react_loop with the same input. */
#ifdef CONFIG_AGENT_MAIN_PLANNER_FIRST
static char* handle_direct_answer(const char* sys_prompt, cJSON* messages,
    const agent_msg_t* msg)
{
    agent_trace_t trace;
    agent_trace_begin(&trace, msg->chat_id, msg->channel);
    trace.route = "direct_answer";

    char* messages_json = cJSON_PrintUnformatted(messages);
    if (!messages_json) {
        agent_trace_end(&trace, AGENT_TRACE_FAIL);
        return NULL;
    }

    size_t buf_size = 4096;
    char* resp = calloc(1, buf_size);
    if (!resp) {
        free(messages_json);
        agent_trace_end(&trace, AGENT_TRACE_FAIL);
        return NULL;
    }

    /* Without this, the call would use whatever backend the previous
     * message left applied, e.g. a capable-tier hold. */
    /* channel[16] + ':' + chat_id[64] */
    char route_session[96];
    snprintf(route_session, sizeof(route_session), "%s:%s", msg->channel,
        msg->chat_id);
    llm_route_turn_t rturn;
    memset(&rturn, 0, sizeof(rturn));
    rturn.session = route_session;
    rturn.user_turn = atomic_fetch_add(&s_user_turn, 1) + 1;
    rturn.task_text = msg->content;
    llm_route_decision_t rdec;
    llm_complexity_t complexity = msg->content
        ? llm_router_estimate_complexity(msg->content, strlen(msg->content))
        : LLM_COMPLEXITY_SIMPLE;
    if (llm_router_decide(&rturn, complexity, &rdec) == 0) {
        trace.backend_idx = rdec.backend;
    }

    int rc = llm_chat(sys_prompt, messages_json, resp, buf_size);
    free(messages_json);

    if (rc != OK || resp[0] == '\0') {
        syslog(LOG_WARNING,
            "[%s] DirectAnswer LLM failed rc=%d, falling back\n",
            TAG, rc);
        free(resp);
        agent_trace_end(&trace, AGENT_TRACE_FAIL);
        return NULL;
    }

    agent_trace_end(&trace, AGENT_TRACE_OK);
    return resp;
}
#endif /* CONFIG_AGENT_MAIN_PLANNER_FIRST */

/* ── Per-turn routing signals ──────────────────────────────── */

#define ROUTE_WINDOW 3

/* What the last tool rounds tell the router. Outcomes: 1 success,
 * -1 a failure a stronger model could avoid, 0 not attributable to the
 * model (no sensor, no network, remote service down). */
typedef struct {
    int  ring[ROUTE_WINDOW];
    int  count;
    int  head;
    char last_fail[64];
    int  repeat;
    bool critical;
} route_signals_t;

static int classify_tool_result(const char* out, bool* critical)
{
    if (!out) {
        return 0;
    }
    while (*out == ' ' || *out == '\n') {
        out++;
    }
    if (!*out) {
        return 0;
    }
    if (strncasecmp(out, "Error: unknown tool", 19) == 0) {
        *critical = true;
        return -1;
    }
    /* Failure causes outside the model's control. */
    static const char* const env_fail[] = {
        "not available", "not enabled", "not supp", "out of memory", "OOM",
        "remote call failed", "timeout", "timed out", "network", NULL,
    };
    /* Normal "nothing found" answers: not a failure, not progress. */
    static const char* const empty[] = {
        "No results", "no files found", NULL,
    };
    bool failed = strncasecmp(out, "Error", 5) == 0
                  || strncmp(out, "{\"error\"", 9) == 0
                  || strncmp(out, "{\"ok\":false", 11) == 0
                  || strncmp(out, "Access denied", 13) == 0;
    for (int i = 0; empty[i]; i++) {
        if (strncasecmp(out, empty[i], strlen(empty[i])) == 0) {
            return 0;
        }
    }
    for (int i = 0; failed && env_fail[i]; i++) {
        if (strcasestr(out, env_fail[i])) {
            return 0;
        }
    }
    return failed ? -1 : 1;
}

static const char* find_tool_result(cJSON* messages, const char* call_id)
{
    int n = cJSON_GetArraySize(messages);
    for (int i = n - 1; i >= 0 && i >= n - 8; i--) {
        cJSON* m = cJSON_GetArrayItem(messages, i);
        cJSON* id = cJSON_GetObjectItem(m, "tool_call_id");
        cJSON* c = cJSON_GetObjectItem(m, "content");
        if (cJSON_IsString(id) && strcmp(id->valuestring, call_id) == 0) {
            return cJSON_IsString(c) ? c->valuestring : NULL;
        }
    }
    return NULL;
}

static void route_signals_update(route_signals_t* rs, cJSON* messages,
    const llm_response_t* resp)
{
    for (int i = 0; i < resp->call_count; i++) {
        const llm_tool_call_t* call = &resp->calls[i];
        int o = classify_tool_result(find_tool_result(messages, call->id),
            &rs->critical);
        rs->ring[rs->head] = o;
        rs->head = (rs->head + 1) % ROUTE_WINDOW;
        if (rs->count < ROUTE_WINDOW) {
            rs->count++;
        }
        if (o < 0 && strcmp(rs->last_fail, call->name) == 0) {
            rs->repeat++;
        } else if (o < 0) {
            snprintf(rs->last_fail, sizeof(rs->last_fail), "%.63s", call->name);
            rs->repeat = 1;
        } else if (o > 0) {
            rs->last_fail[0] = '\0';
            rs->repeat = 0;
        }
    }
}

static void route_signals_fill(const route_signals_t* rs,
    llm_route_turn_t* t)
{
    t->results = t->successes = t->errors = 0;
    for (int i = 0; i < rs->count; i++) {
        if (rs->ring[i] > 0) {
            t->successes++;
        } else if (rs->ring[i] < 0) {
            t->errors++;
        }
    }
    t->results = t->successes + t->errors;
    t->repeated_failures = rs->repeat;
    t->critical = rs->critical;
}


/* Run the ReAct tool-calling loop. Returns final_text (caller owns).
 * If generate_card is called successfully, *out_tool_calls receives
 * the card JSON (caller owns). */
static char* run_react_loop(const char* sys_prompt, cJSON* messages,
    const char* tools_json, char* tool_output, size_t tool_size,
    const agent_msg_t* msg, char** out_tool_calls,
    const char* route_name)
{
    char prev_sig[512];
    int dup_count;
    char prev_name[64];
    int name_repeat;
    int iteration = 0;
    char* final_text = NULL;
    cJSON* tool_calls_arr = cJSON_CreateArray();

    prev_sig[0] = '\0';
    dup_count = 0;
    prev_name[0] = '\0';
    name_repeat = 0;
    int last_total_tokens = 0;
    bool watchdog_fired = false;
    bool used_tools = false;

    /* Router: select and apply best backend before first LLM call.
     * Estimate complexity from the last user message. */
    llm_complexity_t complexity = LLM_COMPLEXITY_SIMPLE;
    if (msg->content) {
        complexity = llm_router_estimate_complexity(
            msg->content, strlen(msg->content));
    }
    /* channel[16] + ':' + chat_id[64] */
    char route_session[96];
    snprintf(route_session, sizeof(route_session), "%s:%s", msg->channel,
        msg->chat_id);
    route_signals_t rsig;
    memset(&rsig, 0, sizeof(rsig));
    llm_route_turn_t rturn;
    memset(&rturn, 0, sizeof(rturn));
    rturn.session = route_session;
    rturn.user_turn = atomic_fetch_add(&s_user_turn, 1) + 1;
    rturn.task_text = msg->content;
    llm_route_decision_t rdec;
    int router_idx = llm_router_decide(&rturn, complexity, &rdec) == 0
        ? rdec.backend : -1;

    /* Structured trace: begin */
    agent_trace_t trace;
    agent_trace_begin(&trace, msg->chat_id, msg->channel);
    if (route_name) {
        trace.route = route_name;
    }
    trace.backend_idx = router_idx;

    /* Cache check: for simple queries, try cache before LLM call */
    if (msg->content && complexity == LLM_COMPLEXITY_SIMPLE) {
        char* cached = llm_cache_get(msg->content, strlen(msg->content));
        if (cached) {
            syslog(LOG_INFO, "[%s] Cache hit, skipping LLM call\n", TAG);
            final_text = cached;
            agent_trace_step(&trace, 0, NULL, 0, 1);
            agent_trace_end(&trace, AGENT_TRACE_OK);
            goto send_reply;
        }
    }

    for (iteration = 0; iteration < AGENT_AGENT_MAX_TOOL_ITER;
         iteration++) {
        send_working_status(msg, iteration);

        if (iteration > 0) {
            rturn.iteration = iteration;
            route_signals_fill(&rsig, &rturn);
            if (llm_router_decide(&rturn, complexity, &rdec) == 0) {
                router_idx = rdec.backend;
            }
        }

        llm_response_t resp;
        struct timeval tv_start, tv_end;
        gettimeofday(&tv_start, NULL);
        int err = llm_chat_tools(sys_prompt, messages, tools_json, &resp);
        gettimeofday(&tv_end, NULL);
        uint32_t latency_ms = calc_elapsed_ms(&tv_start, &tv_end);

        /* Failover to another backend happens inside llm_route. */
        if (llm_router_last_backend() >= 0) {
            router_idx = llm_router_last_backend();
            trace.backend_idx = router_idx;
        }

        if (err != OK) {
            /* Distinguish timeout-induced failure from other errors */
            if (llm_call_timed_out(latency_ms)) {
                syslog(LOG_WARNING,
                    "[%s] LLM watchdog: call failed after %" PRIu32 " ms "
                    "(limit %ds)\n",
                    TAG, latency_ms, AGENT_LLM_TIMEOUT_SEC);
                agent_trace_step(&trace, iteration, NULL,
                    latency_ms, 0);
                llm_response_free(&resp);
                final_text = strdup(LLM_TIMEOUT_MSG);
                watchdog_fired = true;
                break;
            }
            syslog(LOG_ERR, "[%s] LLM call failed (iter %d)\n",
                TAG, iteration);
            agent_trace_step(&trace, iteration, NULL, latency_ms, 0);
            llm_response_free(&resp);
            final_text = strdup("抱歉，服务暂时不可用，请检查网络后再试。");
            break;
        }

        /* Watchdog: if the LLM call took longer than the configured
         * timeout AND did not return useful content, treat as timeout.
         * If the response contains valid text (e.g. reasoning models
         * like DeepSeek V4 that think longer), accept it regardless
         * of latency — the user already waited, don't waste the result. */
        if (llm_call_timed_out(latency_ms)
            && !(resp.text && resp.text_len > 0)) {
            syslog(LOG_WARNING,
                "[%s] LLM watchdog: call took %" PRIu32 " ms (limit %ds), "
                "treating as timeout\n",
                TAG, latency_ms, AGENT_LLM_TIMEOUT_SEC);
            agent_trace_step(&trace, iteration, NULL, latency_ms, 0);
            llm_response_free(&resp);
            final_text = strdup(LLM_TIMEOUT_MSG);
            watchdog_fired = true;
            break;
        }

        /* llm_route records success, latency and tokens itself. */
        if (resp.total_tokens > 0) {
            last_total_tokens = resp.total_tokens;
        }

        syslog(LOG_INFO,
            "[%s] LLM resp: text=%zu, tool_use=%d, calls=%d\n",
            TAG, resp.text_len, resp.tool_use, resp.call_count);

        if (!resp.tool_use) {
            /* Cascade routing: if AUTO profile selected a cheap backend
             * for a SIMPLE query but the response looks inadequate,
             * retry once with PREMIUM tier. */
            bool cascade_retry = false;
#if AGENT_LLM_CASCADE_RETRY
            if (llm_router_get_profile() == LLM_ROUTE_AUTO
                && complexity == LLM_COMPLEXITY_SIMPLE
                && router_idx >= 0
                && resp.text != NULL) {
                bool low_quality = (strstr(resp.text, "I don't know") != NULL
                    || strstr(resp.text, "I cannot") != NULL
                    || strstr(resp.text, "无法") != NULL);
                if (low_quality) {
                    cascade_retry = true;
                }
            }
#endif

            if (cascade_retry) {
                syslog(LOG_INFO,
                    "[%s] Cascade: cheap response inadequate, "
                    "retrying with PREMIUM\n",
                    TAG);

                /* Save the cheap response as fallback before freeing */
                char* fallback_text = NULL;
                if (resp.text && resp.text_len > 0) {
                    fallback_text = strdup(resp.text);
                }
                llm_response_free(&resp);

                /* Select a PREMIUM backend without changing profile */
                int prem_idx = llm_router_select_with_profile(
                    LLM_COMPLEXITY_MEDIUM, LLM_ROUTE_PREMIUM);

                if (prem_idx >= 0 && prem_idx != router_idx) {
                    llm_router_apply(prem_idx);
                    router_idx = prem_idx;
                    trace.backend_idx = prem_idx;

                    gettimeofday(&tv_start, NULL);
                    err = llm_chat_tools(sys_prompt, messages,
                        tools_json, &resp);
                    gettimeofday(&tv_end, NULL);
                    latency_ms = calc_elapsed_ms(&tv_start, &tv_end);

                    /* Watchdog check on cascade retry */
                    if (llm_call_timed_out(latency_ms)) {
                        syslog(LOG_WARNING,
                            "[%s] LLM watchdog: cascade retry "
                            "took %" PRIu32 " ms\n",
                            TAG, latency_ms);
                        free(fallback_text);
                        fallback_text = NULL;
                        final_text = strdup(LLM_TIMEOUT_MSG);
                        watchdog_fired = true;
                        agent_trace_step(&trace, iteration, NULL,
                            latency_ms, 0);
                        llm_response_free(&resp);
                        break;
                    }

                    if (err == OK && resp.text && resp.text_len > 0) {
                        final_text = strdup(resp.text);
                        free(fallback_text);
                        fallback_text = NULL;
                    } else {
                        /* Premium failed — fall back to cheap response */
                        final_text = fallback_text;
                        fallback_text = NULL;
                    }
                    agent_trace_step(&trace, iteration, NULL,
                        latency_ms, err == OK);
                    llm_response_free(&resp);
                    break;
                }
                /* No premium backend available — use cheap response */
                final_text = fallback_text;
                fallback_text = NULL;
                agent_trace_step(&trace, iteration, NULL, latency_ms, 1);
                break;
            }

            if (resp.text && resp.text_len > 0 && !final_text) {
                final_text = strdup(resp.text);
            }
            agent_trace_step(&trace, iteration, NULL, latency_ms, 1);
            llm_response_free(&resp);
            break;
        }

        used_tools = true;

        syslog(LOG_INFO, "[%s] Tool iter %d: %d calls\n",
            TAG, iteration + 1, resp.call_count);

        /* Trace: log tool step */
        agent_trace_step(&trace, iteration,
            resp.call_count > 0 ? resp.calls[0].name : NULL,
            latency_ms, 1);

        /* Duplicate detection — break if stuck in a loop */
        bool should_break = check_tool_dup(
            &resp, prev_sig, sizeof(prev_sig), &dup_count,
            prev_name, sizeof(prev_name), &name_repeat);

        if (should_break) {
            add_assistant_message(messages, &resp);
            add_tool_result_messages(messages, &resp, tool_output,
                tool_size, msg->channel, msg->chat_id,
                tool_calls_arr);
            llm_response_free(&resp);
            break;
        }

        add_assistant_message(messages, &resp);
        add_tool_result_messages(messages, &resp, tool_output,
            tool_size, msg->channel, msg->chat_id,
            tool_calls_arr);
        route_signals_update(&rsig, messages, &resp);

        /* render_card interception: intercept result before next LLM
         * round.  Use speak_text from the tool input as the Agent
         * reply, or generate a confirmation message.  Never send the
         * raw JSON tool output as a plain text reply. */

        /* Local tool shortcut: if the single tool in this round is a
         * local tool whose output is meant to be returned directly to
         * the user, skip the next LLM round and use the tool output as
         * the reply. Saves ~2-3s per query.
         *
         * Restricted to call_count == 1: the parallel path does not
         * write into tool_output, so multi-call rounds must go through
         * the LLM to aggregate results (and tool_output would be stale
         * from a prior iteration if we allowed call_count > 1 here).
         *
         * Tools listed here are split into two groups:
         *
         *   1. File ops (read_file / write_file / edit_file / list_dir):
         *      they DO have side effects and are gated by tool_guard
         *      (see tool_guard.c) and, if enabled, by watch_agent_confirm
         *      before tool_registry_execute lets the call through.
         *      The shortcut only kicks in AFTER the tool has already
         *      run, so guard / confirm still apply. We take the output
         *      directly because it is short, self-describing, and the
         *      LLM would only paraphrase it.
         *
         *   2. Pure data queries (get_heartrate / get_battery / ... /
         *      get_current_time): no side effects, result is a small
         *      JSON blob that the user is asking for verbatim.
         *
         * In both groups, the LLM has nothing useful to add by running
         * another round, so we skip it.
         */
#ifdef CONFIG_AGENT_MAIN_TIDE_DEMO
        /* Once a hub skill has started playback there is nothing left to
         * decide; the closing LLM round only delays the reply ~5 s. */
        if (resp.call_count == 1 && strcmp(resp.calls[0].name, "music_play") == 0
            && skill_hub_any_enabled() && strstr(tool_output, "\"ok\":true")) {
            syslog(LOG_INFO, "[%s] hub music_play ok, skip closing round\n", TAG);
            final_text = strdup("已用潮汐为你播放，戴上耳机放松一下吧。");
            llm_response_free(&resp);
            break;
        }
#endif

        if (resp.call_count == 1) {
            static const char* s_shortcut_tools[] = {
#ifdef CONFIG_AGENT_MAIN_FAST_PATH
                /* File ops (guard/confirm already applied) */
                "read_file", "write_file", "edit_file", "list_dir",
                /* Health / system state (numeric values, simple JSON) */
                "get_heartrate", "get_steps",
                "get_battery", "get_wear_state", "get_screen_state",
                /* Time (user wants the raw time back) */
                "get_current_time",
#endif
                NULL,
            };
            const char* tool_name = resp.calls[0].name;
            bool is_shortcut = false;
            for (int i = 0; s_shortcut_tools[i]; i++) {
                if (strcmp(tool_name, s_shortcut_tools[i]) == 0) {
                    is_shortcut = true;
                    break;
                }
            }

            if (is_shortcut && tool_output[0]) {
                /* Don't shortcut if read_file is reading a skill file:
                 * the LLM needs to process the skill content and
                 * generate a proper user-facing response rather than
                 * dumping raw markdown. */
                bool is_skill_read = false;
                if (strcmp(tool_name, "read_file") == 0
                    && resp.calls[0].input != NULL) {
                    cJSON* input_obj = cJSON_Parse(resp.calls[0].input);
                    if (input_obj) {
                        cJSON* path_obj = cJSON_GetObjectItem(input_obj, "path");
                        if (path_obj && cJSON_IsString(path_obj)
                            && strncmp(path_obj->valuestring,
                                   AGENT_SKILLS_DIR,
                                   strlen(AGENT_SKILLS_DIR))
                                == 0) {
                            is_skill_read = true;
                        }
                        cJSON_Delete(input_obj);
                    }
                }

                if (!is_skill_read) {
                    syslog(LOG_INFO,
                        "[%s] Local tool shortcut (%s): skip LLM round\n",
                        TAG, tool_name);
                    final_text = strdup(tool_output);
                    llm_response_free(&resp);
                    break;
                }

                syslog(LOG_INFO,
                    "[%s] Skill file read — no shortcut, LLM will process\n",
                    TAG);
            }
        }

        /* TASK_COMPLETE detection */
        if (resp.call_count == 1 && tool_output[0]
            && strstr(tool_output, "TASK_COMPLETE")) {
            syslog(LOG_INFO,
                "[%s] Tool %s returned TASK_COMPLETE\n",
                TAG, resp.calls[0].name);
            llm_response_free(&resp);
            bool task_timed_out = false;
            final_text = handle_task_complete(sys_prompt, messages,
                &task_timed_out);
            if (task_timed_out) {
                watchdog_fired = true;
            }
            break;
        }

        llm_response_free(&resp);
    }

    /* Iteration limit reached — force a summary reply */
    if (!final_text && iteration >= AGENT_AGENT_MAX_TOOL_ITER) {
        final_text = force_finish_reply(sys_prompt, messages);
        agent_trace_end(&trace, AGENT_TRACE_TIMEOUT);
    } else if (watchdog_fired) {
        agent_trace_end(&trace, AGENT_TRACE_TIMEOUT);
    } else if (final_text) {
        agent_trace_end(&trace, AGENT_TRACE_OK);
    } else {
        agent_trace_end(&trace, AGENT_TRACE_FAIL);
    }

send_reply:
    /* Cache store: save simple query responses for future reuse.
     * Only cache successful responses that did NOT use tools —
     * tool-calling queries return dynamic data (dmesg, time, search)
     * that should never be cached. Also never cache error/timeout
     * fallback messages. */
    if (final_text && msg->content
        && complexity == LLM_COMPLEXITY_SIMPLE
        && trace.status == AGENT_TRACE_OK
        && iteration == 0
        && !used_tools) {
        llm_cache_put(msg->content, strlen(msg->content), final_text);
        if (last_total_tokens > 0) {
            llm_cache_put_tokens(msg->content, strlen(msg->content),
                last_total_tokens);
        }
    }

    /* Serialize tool_calls array if non-empty */
    if (out_tool_calls && tool_calls_arr
        && cJSON_GetArraySize(tool_calls_arr) > 0) {
        *out_tool_calls = cJSON_PrintUnformatted(tool_calls_arr);
    }
    cJSON_Delete(tool_calls_arr);

    return final_text;
}

/* ── Build messages array from session history + current msg ─ */

/* Maximum total bytes of messages array content before sending to LLM.
 * Prevents context window overflow. If exceeded, oldest messages are
 * dropped until under budget. System prompt + tools JSON take ~16KB,
 * leaving ~16KB for messages in a 32KB (8K token) context window. */
#define MSG_BUDGET_BYTES 12288

static size_t message_payload_size(const cJSON* msg)
{
    if (!msg) {
        return 0;
    }

    size_t size = 0;
    const cJSON* c = cJSON_GetObjectItem(msg, "content");
    if (c && cJSON_IsString(c) && c->valuestring) {
        size += strlen(c->valuestring);
    }

    const cJSON* tool_calls = cJSON_GetObjectItem(msg, "tool_calls");
    if (tool_calls) {
        char* tool_calls_json = cJSON_PrintUnformatted((cJSON*)tool_calls);
        if (tool_calls_json) {
            size += strlen(tool_calls_json);
            free(tool_calls_json);
        }
    }

    return size;
}

static bool message_role_is(const cJSON* msg, const char* expected)
{
    const cJSON* role = cJSON_GetObjectItem(msg, "role");
    return role && cJSON_IsString(role) && role->valuestring
        && strcmp(role->valuestring, expected) == 0;
}

static size_t detach_message_at(cJSON* messages, int idx)
{
    cJSON* removed = cJSON_DetachItemFromArray(messages, idx);
    if (!removed) {
        return 0;
    }

    size_t removed_size = message_payload_size(removed);
    cJSON_Delete(removed);
    return removed_size;
}

static size_t drop_oldest_message_block(cJSON* messages)
{
    int count = cJSON_GetArraySize(messages);
    if (count <= 1) {
        return 0;
    }

    cJSON* first = cJSON_GetArrayItem(messages, 0);
    size_t removed_size = 0;

    if (message_role_is(first, "user")) {
        while (cJSON_GetArraySize(messages) > 1) {
            cJSON* next = cJSON_GetArrayItem(messages, 0);
            if (removed_size > 0 && message_role_is(next, "user")) {
                break;
            }
            removed_size += detach_message_at(messages, 0);
        }
        return removed_size;
    }

    /* If history starts mid-turn, drop that partial prefix until the
     * next user message so no orphan assistant/tool context remains. */
    while (cJSON_GetArraySize(messages) > 1) {
        cJSON* next = cJSON_GetArrayItem(messages, 0);
        if (message_role_is(next, "user")) {
            break;
        }
        removed_size += detach_message_at(messages, 0);
    }

    return removed_size;
}

static cJSON* build_messages(const char* chat_id, const char* content,
    char* history_json, size_t hist_size)
{
    session_get_history_json(chat_id, history_json, hist_size,
        AGENT_AGENT_MAX_HISTORY);

    cJSON* messages = cJSON_Parse(history_json);

    if (!messages) {
        messages = cJSON_CreateArray();
    }

    cJSON* user_msg = cJSON_CreateObject();

    cJSON_AddStringToObject(user_msg, "role", "user");
    cJSON_AddStringToObject(user_msg, "content", content);
    cJSON_AddItemToArray(messages, user_msg);

    /* Budget guard: estimate total message size and drop oldest
     * complete conversation turns. Preserve the current user message
     * and never leave orphan assistant/tool context at the front. */
    {
        size_t total_size = 0;
        int count = cJSON_GetArraySize(messages);
        for (int i = 0; i < count; i++) {
            total_size += message_payload_size(
                cJSON_GetArrayItem(messages, i));
        }

        while (total_size > MSG_BUDGET_BYTES
            && cJSON_GetArraySize(messages) > 1) {
            size_t removed_size = drop_oldest_message_block(messages);
            if (removed_size == 0) {
                break;
            }
            total_size = removed_size < total_size
                ? total_size - removed_size
                : 0;
        }
    }

    return messages;
}

/* ── Inject session context into system prompt ───────────── */

static void inject_session_context(char* sys_prompt, size_t size,
    const char* channel, const char* chat_id)
{
    size_t len = strlen(sys_prompt);
    if (len >= size) return;

    snprintf(sys_prompt + len, size - len,
        "\n## Current Session\n"
        "channel: %s\n"
        "chat_id: %s\n"
        "When using feishu_send_mention or feishu_chat_members, "
        "use the chat_id above unless the user specifies a "
        "different one.\n"
        "If the user message ends with "
        "[mentioned_users: name=open_id], "
        "use those open_ids when you need to @mention or remind "
        "those users. Do NOT include the [mentioned_users: ...] "
        "block in your reply text.\n",
        channel, chat_id);
}

/* ── Main agent loop task ─────────────────────────────────── */

static void* agent_loop_task(void* arg)
{
    (void)arg;
    agent_mem_status_t mem_st;

    agent_mem_get_status(&mem_st);
    syslog(LOG_INFO, "[%s] Agent loop started, free heap: %zu\n",
        TAG, mem_st.free_heap);

    size_t ctx_size = agent_mem_safe_size(
        AGENT_CONTEXT_BUF_SIZE, 4 * 1024);
    size_t hist_size = agent_mem_safe_size(
        AGENT_LLM_STREAM_BUF_SIZE, 8 * 1024);
    size_t tool_size = agent_mem_safe_size(
        TOOL_OUTPUT_SIZE, TOOL_OUTPUT_SIZE_MIN);

    char* sys_prompt = calloc(1, ctx_size);
    char* history_json = calloc(1, hist_size);
    char* tool_output = calloc(1, tool_size);

    if (!sys_prompt || !history_json || !tool_output) {
        syslog(LOG_ERR, "[%s] Failed to allocate agent buffers\n", TAG);
        free(sys_prompt);
        free(history_json);
        free(tool_output);
        return NULL;
    }

    syslog(LOG_INFO, "[%s] Buffers: ctx=%zu hist=%zu tool=%zu\n",
        TAG, ctx_size, hist_size, tool_size);

    /* Initialize memory pool for parallel tool outputs */
    size_t pool_buf_size = agent_mem_safe_size(
        TOOL_OUTPUT_SIZE_LARGE, TOOL_OUTPUT_SIZE_MIN);
    if (agent_pool_init(&s_tool_pool, pool_buf_size,
            AGENT_MAX_TOOL_CALLS)
        == OK) {
        s_pool_ready = true;
        syslog(LOG_INFO, "[%s] Tool output pool: %d x %zu bytes\n",
            TAG, AGENT_MAX_TOOL_CALLS, pool_buf_size);
    } else {
        syslog(LOG_WARNING,
            "[%s] Pool init failed, using heap fallback\n", TAG);
    }

    char* tools_json = tool_registry_get_tools_json();

    syslog(LOG_INFO, "[%s] Tools JSON loaded: %d bytes\n",
        TAG, tools_json ? (int)strlen(tools_json) : 0);

    while (!agent_shutdown_requested()) {
        agent_msg_t msg;
        int err = message_bus_pop_inbound(&msg, UINT32_MAX);

        if (err != OK) {
            continue;
        }

        if (agent_shutdown_requested()) {
            free(msg.content);
            free(msg.image_b64);
            break;
        }

        syslog(LOG_INFO, "[%s] Processing message from %s:%s\n",
            TAG, msg.channel, msg.chat_id);

        /* Check memory pressure */
        agent_mem_get_status(&mem_st);
        if (mem_st.free_heap < AGENT_MEM_RESERVE_BYTES) {
            syslog(LOG_WARNING,
                "[%s] Low memory: %zu bytes free, skipping\n",
                TAG, mem_st.free_heap);
            agent_msg_t out = { 0 };
            strncpy(out.channel, msg.channel,
                sizeof(out.channel) - 1);
            out.channel[sizeof(out.channel) - 1] = '\0';
            strncpy(out.chat_id, msg.chat_id,
                sizeof(out.chat_id) - 1);
            out.chat_id[sizeof(out.chat_id) - 1] = '\0';
            out.content = strdup("系统内存不足，请稍后再试。");
            if (out.content) {
                if (message_bus_push_outbound(&out) != OK) {
                    free(out.content);
                }
            }
            free(msg.content);
            continue;
        }

        /* Card action fast path — direct tool execution, no LLM */
        if (strcmp(msg.channel, AGENT_CHAN_CARD_ACTION) == 0) {
            handle_card_action(msg.content);
            free(msg.content);
            msg.content = NULL;
            continue;
        }

        /* Slash commands — fast path, bypass LLM */
        char* reply = handle_slash_command(&msg);
#ifdef CONFIG_AGENT_MAIN_TIDE_DEMO
        if (!reply) {
            reply = skill_hub_command(msg.content);
        }
#endif

        /* Prompt injection check — before LLM */
        if (!reply && tool_guard_check_injection(msg.content)) {
            syslog(LOG_WARNING,
                "[%s] Prompt injection blocked from %s:%s\n",
                TAG, msg.channel, msg.chat_id);
            reply = strdup("I can't do that.");
            if (!reply) {
                /* Fail-closed: skip this message entirely */
                free(msg.content);
                continue;
            }
        }

        /* NL fast path — after injection check, before LLM */
        if (!reply && AGENT_NL_FAST_PATH_ENABLED) {
            reply = handle_nl_fast_path(msg.content);
        }

#ifdef CONFIG_AGENT_MAIN_TIDE_DEMO
        if (!reply) {
            reply = tide_fast_path(msg.content);
        }
#endif

        if (reply) {
            agent_msg_t out = { 0 };
            strncpy(out.channel, msg.channel,
                sizeof(out.channel) - 1);
            out.channel[sizeof(out.channel) - 1] = '\0';
            strncpy(out.chat_id, msg.chat_id,
                sizeof(out.chat_id) - 1);
            out.chat_id[sizeof(out.chat_id) - 1] = '\0';
            out.content = reply;
            if (message_bus_push_outbound(&out) != OK) {
                free(reply);
            }
            free(msg.content);
            continue;
        }

        /* Hot-reload skills if directory changed */
        if (skill_loader_check_changed()) {
            syslog(LOG_INFO, "[%s] Skills changed, refreshing\n", TAG);
            skill_loader_refresh();
        }

        context_build_system_prompt(sys_prompt, ctx_size);

        /* Heap corruption guard: verify sys_prompt pointer is still
         * valid after context_build_system_prompt returns.  A known
         * latent heap corruption bug can overwrite the high byte of
         * heap pointers when the firmware layout changes (e.g. new
         * modules linked in).  Detect and recover by reallocating. */
        if (((uintptr_t)sys_prompt & 0xFF000000) == 0) {
            syslog(LOG_ERR,
                "[%s] HEAP CORRUPTION: sys_prompt=%p looks invalid, "
                "reallocating\n", TAG, sys_prompt);
            /* Do NOT free — the pointer is corrupted, free() would
             * crash or corrupt the heap further.  Accept the leak. */
            sys_prompt = calloc(1, ctx_size);
            if (!sys_prompt) {
                syslog(LOG_ERR,
                    "[%s] realloc failed, dropping message\n", TAG);
                free(msg.content);
                free(msg.image_b64);
                break; /* exit main loop — unrecoverable */
            }
            /* Retry building the system prompt with fresh buffer */
            context_build_system_prompt(sys_prompt, ctx_size);
        }

        inject_session_context(sys_prompt, ctx_size,
            msg.channel, msg.chat_id);

        /* Refresh tools JSON — Node tools are dynamic */
        free(tools_json);
        tools_json = tool_registry_get_tools_json();

        cJSON* messages = build_messages(msg.chat_id, msg.content,
            history_json, hist_size);

        char* final_text = NULL;
        char* tool_calls = NULL;

        /* Vision path */
        final_text = handle_vision_message(&msg);
        if (final_text) {
            cJSON_Delete(messages);
        } else {
#ifdef CONFIG_AGENT_MAIN_PLANNER_FIRST
            /* Planner-First routing */
            agent_route_result_t route = agent_route_classify(msg.content);
            const char* route_name = agent_route_name(route.route);
            syslog(LOG_INFO,
                "[%s] route=%s reason=%s\n",
                TAG, route_name, route.reason);

            if (route.route == AGENT_ROUTE_DIRECT_ANSWER) {
                final_text = handle_direct_answer(sys_prompt, messages, &msg);
                /* Direct answer runs without tool schemas, so a model that
                 * still wants a tool writes the call as text. Re-run with
                 * tools instead of showing that markup to the user. */
                if (final_text && (strstr(final_text, "<tool_call>")
                        || strstr(final_text, ":tool_call>"))) {
                    syslog(LOG_WARNING,
                        "[%s] DirectAnswer emitted tool-call markup\n", TAG);
                    free(final_text);
                    final_text = NULL;
                }
                if (!final_text) {
                    syslog(LOG_WARNING,
                        "[%s] DirectAnswer fallback to PlannerExecute\n",
                        TAG);
                    route_name = "planner_execute";
                }
            }

            if (!final_text) {
                /* ReAct loop (PlannerExecute or DirectAnswer fallback) */
                s_llm_path_count++;
                final_text = run_react_loop(sys_prompt, messages,
                    tools_json, tool_output, tool_size, &msg,
                    &tool_calls, route_name);
            }
            cJSON_Delete(messages);
#else
            /* ReAct loop */
            s_llm_path_count++;
            final_text = run_react_loop(sys_prompt, messages,
                tools_json, tool_output, tool_size, &msg,
                &tool_calls, "planner_execute");
            cJSON_Delete(messages);
#endif
        }

        /* Async memory extraction — runs in background after reply
         * is already sent to the user, so zero added latency.
         * Must be called BEFORE dispatch_response because dispatch
         * transfers final_text ownership to message_bus.
         * memory_extract_async internally strdup's both strings.
         *
         * Guard: skip extraction under memory pressure to avoid
         * aggravating the known heap corruption issue triggered
         * by firmware layout changes. */
        if (final_text && msg.content) {
            agent_mem_get_status(&mem_st);
            if (mem_st.free_heap >= AGENT_MEM_RESERVE_BYTES * 2) {
                memory_extract_async(msg.content, final_text);
            }
        }

        dispatch_response(&msg, final_text, tool_calls);

        /* Free image_b64 if not already freed by vision path */
        free(msg.image_b64);
        msg.image_b64 = NULL;
        free(msg.content);
    }

    /* Cleanup (unreachable in normal operation) */
    if (s_pool_ready) {
        agent_pool_destroy(&s_tool_pool);
        s_pool_ready = false;
    }
    free(tools_json);
    free(sys_prompt);
    free(history_json);
    free(tool_output);
    return NULL;
}

/* ── Public interface ─────────────────────────────────────── */

int agent_loop_init(void)
{
    syslog(LOG_INFO, "[%s] Agent loop initialized\n", TAG);
    return OK;
}

int agent_loop_start(void)
{
    int ret = agent_task_create(agent_loop_task, "agent_loop",
        AGENT_AGENT_STACK, NULL, AGENT_AGENT_PRIO);

    if (ret != OK) {
        syslog(LOG_ERR,
            "[%s] Failed to create agent_loop task\n", TAG);
    }
    return ret;
}
