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

#include "core/memory_extract.h"
#include "core/memory_store.h"
#include "llm/llm_proxy.h"
#include "agent_config.h"
#include "agent_compat.h"

#include "cJSON.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char* TAG = "mem_extract";

/* ── Configuration ─────────────────────────────────────────── */

/* Stack size for the extraction thread.  The LLM call itself
 * allocates its buffers on the heap, so 8 KB stack is enough. */
#define EXTRACT_THREAD_STACK (8 * 1024)

/* Max size for the LLM response buffer (extraction output). */
#define EXTRACT_RESP_SIZE 2048

/* Max size for existing memory content read-back. */
#define EXTRACT_MEMORY_SIZE 2048

/* Guard against concurrent extractions — only one at a time.
 * If a new request arrives while one is in-flight, skip it.
 * This is fine because the next conversation turn will pick
 * up any missed facts. */
static volatile int s_extracting = 0;

/* ── Extraction prompt ─────────────────────────────────────── */

static const char* EXTRACT_SYSTEM_PROMPT =
    "You are a memory extraction assistant. Your ONLY job is to "
    "extract facts worth remembering from a conversation turn.\n\n"
    "Rules:\n"
    "- Extract ONLY concrete personal facts: name, location, "
    "preferences, habits, important dates, relationships.\n"
    "- Do NOT extract transient info (today's weather, current time).\n"
    "- Do NOT extract the assistant's responses, only user-provided facts.\n"
    "- If there is NOTHING worth remembering, reply with exactly: "
    "NONE\n"
    "- Output format: one fact per line, starting with '- '.\n"
    "  Example:\n"
    "  - 用户名字是小明\n"
    "  - 用户住在北京\n"
    "  - 用户喜欢喝咖啡\n"
    "- Be concise. Use the same language as the user.\n"
    "- If the existing memory already contains a fact, do NOT repeat it.\n";

/* ── Thread context ────────────────────────────────────────── */

typedef struct {
    char* user_msg;
    char* assistant_msg;
} extract_ctx_t;

static void extract_ctx_free(extract_ctx_t* ctx)
{
    if (ctx) {
        free(ctx->user_msg);
        ctx->user_msg = NULL;
        free(ctx->assistant_msg);
        ctx->assistant_msg = NULL;
        free(ctx);
    }
}

/* ── Memory compaction ─────────────────────────────────────── */

/* When MEMORY.md exceeds this size, trigger LLM-based compaction
 * to merge duplicates, remove stale info, and compress.
 * 1.5 KB keeps the system prompt well within context limits. */
#define MEMORY_COMPACT_THRESHOLD 1536

static const char* COMPACT_SYSTEM_PROMPT =
    "You are a memory compaction assistant. Merge the following "
    "memory entries into a concise, deduplicated list.\n\n"
    "Rules:\n"
    "- Merge duplicate or overlapping facts into one line.\n"
    "- Keep the MOST RECENT version when facts conflict "
    "(e.g. old: lives in Shanghai, new: lives in Beijing → keep Beijing).\n"
    "- Remove vague or redundant entries.\n"
    "- Preserve ALL concrete facts: name, location, preferences, "
    "relationships, dates.\n"
    "- Output format: start with '# Memory\\n\\n', then one fact "
    "per line starting with '- '.\n"
    "- Keep the same language as the input.\n"
    "- Be concise. Target under 20 lines.\n";

/**
 * Compact memory by asking the LLM to merge and deduplicate.
 * @param combined  The full text (existing + new facts) to compact.
 * @return OK if compaction succeeded and memory was rewritten.
 *         ERROR if compaction failed (caller should fall back to
 *         simple append).
 */
static int compact_memory(const char* combined)
{
    syslog(LOG_INFO, "[%s] Memory exceeds %d bytes, compacting\n",
        TAG, MEMORY_COMPACT_THRESHOLD);

    /* Build messages for compaction request */
    cJSON* messages = cJSON_CreateArray();
    if (!messages) {
        return ERROR;
    }

    cJSON* msg_obj = cJSON_CreateObject();
    if (!msg_obj) {
        cJSON_Delete(messages);
        return ERROR;
    }

    cJSON_AddStringToObject(msg_obj, "role", "user");
    cJSON_AddStringToObject(msg_obj, "content", combined);
    cJSON_AddItemToArray(messages, msg_obj);

    char* messages_json = cJSON_PrintUnformatted(messages);
    cJSON_Delete(messages);

    if (!messages_json) {
        return ERROR;
    }

    char* resp_buf = malloc(EXTRACT_RESP_SIZE);
    if (!resp_buf) {
        free(messages_json);
        return ERROR;
    }

    resp_buf[0] = '\0';
    int rc = llm_chat(COMPACT_SYSTEM_PROMPT, messages_json, resp_buf,
        EXTRACT_RESP_SIZE);

    free(messages_json);

    if (rc != OK || resp_buf[0] == '\0') {
        syslog(LOG_WARNING, "[%s] Compaction LLM call failed\n", TAG);
        free(resp_buf);
        return ERROR;
    }

    /* Sanity check: compacted result should be shorter than input.
     * If not, the LLM hallucinated — discard and fall back. */
    if (strlen(resp_buf) >= strlen(combined)) {
        syslog(LOG_WARNING,
            "[%s] Compacted result not shorter, discarding\n", TAG);
        free(resp_buf);
        return ERROR;
    }

    /* Ensure it starts with "# Memory" header */
    if (strncmp(resp_buf, "# Memory", 8) != 0) {
        /* Prepend header */
        size_t resp_len = strlen(resp_buf);
        size_t hdr_size = resp_len + 16;
        char* with_hdr = malloc(hdr_size);
        if (with_hdr) {
            snprintf(with_hdr, hdr_size, "# Memory\n\n%s", resp_buf);
            free(resp_buf);
            resp_buf = with_hdr;
        }
    }

    rc = memory_write_long_term(resp_buf);

    if (rc == OK) {
        syslog(LOG_INFO, "[%s] Memory compacted: %d bytes\n",
            TAG, (int)strlen(resp_buf));
    }

    free(resp_buf);
    return rc;
}

/* ── Merge new facts into existing memory ──────────────────── */

static int merge_memory(const char* new_facts)
{
    /* Read existing memory */
    char* existing = malloc(EXTRACT_MEMORY_SIZE);
    if (!existing) {
        syslog(LOG_ERR, "[%s] malloc failed for existing memory\n", TAG);
        return ERROR;
    }

    existing[0] = '\0';
    memory_read_long_term(existing, EXTRACT_MEMORY_SIZE);

    /* Check if existing memory is just the default placeholder */
    bool is_default = (strstr(existing, "用户要求记住的信息会保存在这里") != NULL);

    /* Build merged content */
    size_t exist_len = strlen(existing);
    size_t new_len = strlen(new_facts);
    size_t merged_size = exist_len + new_len + 64;
    char* merged = malloc(merged_size);

    if (!merged) {
        syslog(LOG_ERR, "[%s] malloc failed for merged memory\n", TAG);
        free(existing);
        return ERROR;
    }

    if (is_default) {
        /* Replace default content entirely */
        snprintf(merged, merged_size, "# Memory\n\n%s\n", new_facts);
    } else {
        /* Append new facts to existing content */
        snprintf(merged, merged_size, "%s\n%s\n", existing, new_facts);
    }

    free(existing);
    existing = NULL;

    /* Check if compaction is needed */
    if (strlen(merged) > MEMORY_COMPACT_THRESHOLD) {
        int rc = compact_memory(merged);
        if (rc == OK) {
            free(merged);
            return OK;
        }
        /* Compaction failed — fall through to simple write.
         * The file will be over threshold until next successful
         * compaction.  This is acceptable as a degraded mode. */
        syslog(LOG_WARNING,
            "[%s] Compaction failed, writing uncompacted\n", TAG);
    }

    int rc = memory_write_long_term(merged);

    if (rc == OK) {
        syslog(LOG_INFO, "[%s] Memory updated with new facts\n", TAG);
    }

    free(merged);
    return rc;
}

/* ── Background extraction thread ──────────────────────────── */

static void* extract_thread(void* arg)
{
    extract_ctx_t* ctx = (extract_ctx_t*)arg;

    syslog(LOG_INFO, "[%s] Starting memory extraction\n", TAG);

    /* Read existing memory to include in the prompt so the LLM
     * can avoid duplicating already-known facts. */
    char* existing = malloc(EXTRACT_MEMORY_SIZE);
    if (!existing) {
        syslog(LOG_ERR, "[%s] malloc failed\n", TAG);
        goto done;
    }

    existing[0] = '\0';
    memory_read_long_term(existing, EXTRACT_MEMORY_SIZE);

    /* Build the extraction request content.  Use a plain buffer
     * for the content string, then wrap it with cJSON to get
     * proper JSON escaping of quotes/backslashes in user text. */
    size_t content_size = strlen(existing) + strlen(ctx->user_msg)
        + strlen(ctx->assistant_msg) + 256;
    char* content_buf = malloc(content_size);
    if (!content_buf) {
        syslog(LOG_ERR, "[%s] malloc failed for content\n", TAG);
        free(existing);
        goto done;
    }

    snprintf(content_buf, content_size,
        "Existing memory:\n%s\n\n"
        "Conversation turn:\n"
        "User: %s\n"
        "Assistant: %s\n\n"
        "Extract new facts to remember (or reply NONE):",
        existing, ctx->user_msg, ctx->assistant_msg);

    free(existing);
    existing = NULL;

    /* Build messages JSON array using cJSON for safe escaping */
    cJSON* messages = cJSON_CreateArray();
    if (!messages) {
        syslog(LOG_ERR, "[%s] cJSON_CreateArray failed\n", TAG);
        free(content_buf);
        goto done;
    }

    cJSON* msg_obj = cJSON_CreateObject();
    if (!msg_obj) {
        syslog(LOG_ERR, "[%s] cJSON_CreateObject failed\n", TAG);
        cJSON_Delete(messages);
        free(content_buf);
        goto done;
    }

    cJSON_AddStringToObject(msg_obj, "role", "user");
    cJSON_AddStringToObject(msg_obj, "content", content_buf);
    cJSON_AddItemToArray(messages, msg_obj);
    free(content_buf);
    content_buf = NULL;

    char* messages_json = cJSON_PrintUnformatted(messages);
    cJSON_Delete(messages);

    if (!messages_json) {
        syslog(LOG_ERR, "[%s] cJSON_PrintUnformatted failed\n", TAG);
        goto done;
    }

    /* Call LLM (simple chat, no tools) */
    char* resp_buf = malloc(EXTRACT_RESP_SIZE);
    if (!resp_buf) {
        syslog(LOG_ERR, "[%s] malloc failed for response\n", TAG);
        free(messages_json);
        goto done;
    }

    resp_buf[0] = '\0';
    int rc = llm_chat(EXTRACT_SYSTEM_PROMPT, messages_json, resp_buf,
        EXTRACT_RESP_SIZE);

    free(messages_json);
    messages_json = NULL;

    if (rc != OK) {
        syslog(LOG_WARNING, "[%s] LLM call failed, skipping extraction\n",
            TAG);
        free(resp_buf);
        goto done;
    }

    /* Check if LLM found anything worth remembering */
    if (resp_buf[0] == '\0'
        || strncmp(resp_buf, "NONE", 4) == 0
        || strncmp(resp_buf, "none", 4) == 0) {
        syslog(LOG_INFO, "[%s] No new facts to extract\n", TAG);
        free(resp_buf);
        goto done;
    }

    syslog(LOG_INFO, "[%s] Extracted facts: %.80s%s\n",
        TAG, resp_buf, strlen(resp_buf) > 80 ? "..." : "");

    merge_memory(resp_buf);
    free(resp_buf);

done:
    extract_ctx_free(ctx);
    s_extracting = 0;
    return NULL;
}

/* ── Public API ────────────────────────────────────────────── */

int memory_extract_async(const char* user_msg, const char* assistant_msg)
{
    if (!user_msg || !assistant_msg) {
        return ERROR;
    }

    /* Skip if already extracting — atomic test-and-set to prevent
     * two concurrent threads from both passing the guard. */
    if (!__sync_bool_compare_and_swap(&s_extracting, 0, 1)) {
        syslog(LOG_INFO,
            "[%s] Extraction already in progress, skipping\n", TAG);
        return OK;
    }

    /* Skip very short messages — unlikely to contain memorable facts */
    if (strlen(user_msg) < 4) {
        return OK;
    }

    /* Keyword pre-filter: only trigger LLM extraction when the user
     * message contains words that suggest personal/preference info.
     * This avoids wasting ~500 tokens per turn on "今天几点" etc. */
    static const char* trigger_keywords[] = {
        /* Identity */
        "我叫", "我是", "我的名字", "my name",
        /* Location */
        "我在", "我住", "我家", "我的城市", "i live", "i'm in",
        /* Preferences */
        "我喜欢", "我爱", "我讨厌", "我不喜欢", "我偏好",
        "i like", "i love", "i hate", "i prefer",
        /* Relationships */
        "我老婆", "我老公", "我女朋友", "我男朋友",
        "我妈", "我爸", "我儿子", "我女儿",
        /* Habits */
        "我习惯", "我通常", "我每天", "我一般",
        /* Requests to remember */
        "记住", "别忘了", "remember",
        /* Important dates */
        "我的生日", "我生日", "纪念日",
        NULL
    };

    bool has_trigger = false;
    for (int i = 0; trigger_keywords[i]; i++) {
        if (strcasestr(user_msg, trigger_keywords[i]) != NULL) {
            has_trigger = true;
            break;
        }
    }

    if (!has_trigger) {
        s_extracting = 0;
        return OK;
    }

    /* Allocate context — thread owns and frees it */
    extract_ctx_t* ctx = calloc(1, sizeof(extract_ctx_t));
    if (!ctx) {
        syslog(LOG_ERR, "[%s] calloc failed for extract context\n", TAG);
        s_extracting = 0;
        return ERROR;
    }

    ctx->user_msg = strdup(user_msg);
    ctx->assistant_msg = strdup(assistant_msg);

    if (!ctx->user_msg || !ctx->assistant_msg) {
        syslog(LOG_ERR, "[%s] strdup failed\n", TAG);
        extract_ctx_free(ctx);
        s_extracting = 0;
        return ERROR;
    }

    /* Launch detached thread */
    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, EXTRACT_THREAD_STACK);

    int rc = pthread_create(&tid, &attr, extract_thread, ctx);
    pthread_attr_destroy(&attr);

    if (rc != 0) {
        syslog(LOG_ERR, "[%s] pthread_create failed: %d\n", TAG, rc);
        extract_ctx_free(ctx);
        s_extracting = 0;
        return ERROR;
    }

    syslog(LOG_INFO, "[%s] Memory extraction launched in background\n", TAG);
    return OK;
}
