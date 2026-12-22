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

#include "core/session_mgr.h"
#include "agent_config.h"
#include "agent_compat.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <dirent.h>
#include <time.h>
#include <sys/stat.h>
#include "cJSON.h"

static const char *TAG = "session";
static pthread_mutex_t s_session_lock = PTHREAD_MUTEX_INITIALIZER;

/* Heap-allocated chunk size for streaming reads. Used to discover line
 * boundaries; logical lines may span multiple chunks (LLM messages have
 * no fixed length cap). */
#define SESSION_CHUNK_SIZE 4096

/**
 * Read one logical (newline-terminated) line into a heap buffer.
 * Grows buffer as needed. On success *line_out points to a malloc'd
 * NUL-terminated string (without trailing '\n') and returns 1.
 * Returns 0 on EOF (line_out untouched), -1 on alloc failure.
 *
 * Caller must free *line_out when no longer needed. Buffer is reused
 * across calls if caller passes the same *line_out / *cap_out.
 */
static int read_full_line(FILE *f, char **line_out, size_t *cap_out)
{
    char chunk[SESSION_CHUNK_SIZE];

    if (!fgets(chunk, sizeof(chunk), f)) return 0;

    size_t chunk_len = strlen(chunk);
    int complete = (chunk_len > 0 && chunk[chunk_len - 1] == '\n');

    size_t cap = *cap_out;
    char *buf = *line_out;
    if (!buf || cap < chunk_len + 1) {
        cap = chunk_len + SESSION_CHUNK_SIZE;
        char *nb = realloc(buf, cap);
        if (!nb) { free(buf); *line_out = NULL; *cap_out = 0; return -1; }
        buf = nb;
    }
    memcpy(buf, chunk, chunk_len);
    size_t total_len = chunk_len;

    while (!complete) {
        if (!fgets(chunk, sizeof(chunk), f)) break;
        chunk_len = strlen(chunk);
        complete = (chunk_len > 0 && chunk[chunk_len - 1] == '\n');

        if (total_len + chunk_len + 1 > cap) {
            cap = (total_len + chunk_len + SESSION_CHUNK_SIZE) * 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); *line_out = NULL; *cap_out = 0; return -1; }
            buf = nb;
        }
        memcpy(buf + total_len, chunk, chunk_len);
        total_len += chunk_len;
    }

    if (total_len > 0 && buf[total_len - 1] == '\n') total_len--;
    buf[total_len] = '\0';

    *line_out = buf;
    *cap_out = cap;
    return 1;
}

/**
 * Sanitize a UTF-8 string in-place: replace invalid bytes with '?'.
 * This prevents "invalid unicode code point" errors from LLM APIs
 * when session history contains corrupted multi-byte sequences.
 */
static void sanitize_utf8(char *str)
{
    if (!str) return;

    unsigned char *p = (unsigned char *)str;
    while (*p) {
        if (*p < 0x80) {
            /* ASCII — always valid */
            p++;
        } else if ((*p & 0xE0) == 0xC0) {
            /* 2-byte sequence */
            if ((p[1] & 0xC0) == 0x80) {
                p += 2;
            } else {
                *p++ = '?';
            }
        } else if ((*p & 0xF0) == 0xE0) {
            /* 3-byte sequence */
            if ((p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
                p += 3;
            } else {
                *p++ = '?';
            }
        } else if ((*p & 0xF8) == 0xF0) {
            /* 4-byte sequence */
            if ((p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80
                && (p[3] & 0xC0) == 0x80) {
                p += 4;
            } else {
                *p++ = '?';
            }
        } else {
            /* Invalid leading byte */
            *p++ = '?';
        }
    }
}

static void sanitize_filename(const char *src, char *dst, size_t dst_size)
{
    size_t i;

    for (i = 0; i < dst_size - 1 && src[i] != '\0'; i++) {
        unsigned char c = (unsigned char)src[i];
        /* Strict allowlist: only alphanumeric, hyphen, underscore, dot */
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
            || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.') {
            dst[i] = (char)c;
        } else {
            dst[i] = '_';
        }
    }
    dst[i] = '\0';
}

static void session_path(const char *chat_id, char *buf, size_t size)
{
    char safe_id[64];

    sanitize_filename(chat_id, safe_id, sizeof(safe_id));
    snprintf(buf, size, "%s/tg_%s.jsonl", AGENT_SESSION_DIR, safe_id);
}

int session_mgr_init(void)
{
    syslog(LOG_INFO, "[%s] Session manager initialized at %s\n", TAG, AGENT_SESSION_DIR);
    return OK;
}

/**
 * Truncate session file to keep only the last max_lines entries.
 * Uses a temp file + rename for atomicity.
 *
 * Single-pass design: record byte offsets of the last max_lines logical
 * lines in a ring buffer during the first scan, then fseek to the keep
 * boundary and copy the remaining bytes (no second parse).
 *
 * Logical lines may span multiple read chunks since LLM messages have no
 * fixed length cap. read_full_line() handles chunk reassembly so the
 * recorded offsets always point to line starts.
 */
static void session_truncate(const char *chat_id, int max_lines)
{
    char path[128];
    session_path(chat_id, path, sizeof(path));

    FILE *f = fopen(path, "r");
    if (!f) return;

    long *ring = calloc(max_lines, sizeof(long));
    char *line = NULL;
    size_t line_cap = 0;
    if (!ring) {
        fclose(f);
        return;
    }

    int total_lines = 0;
    int ring_idx = 0;
    long line_start = ftell(f);

    int rc;
    while ((rc = read_full_line(f, &line, &line_cap)) == 1) {
        if (line[0] != '\0') {
            ring[ring_idx % max_lines] = line_start;
            ring_idx++;
            total_lines++;
        }
        line_start = ftell(f);
    }
    if (rc < 0) {
        free(ring);
        fclose(f);
        return;
    }

    if (total_lines <= max_lines) {
        free(line);
        free(ring);
        fclose(f);
        return;
    }

    /* The slot ring_idx points to (after wrap) holds the oldest of the
     * last max_lines lines — that's our keep boundary. */
    long keep_offset = ring[ring_idx % max_lines];

    char tmp_path[140];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    FILE *tmp = fopen(tmp_path, "w");
    if (!tmp) {
        free(line);
        free(ring);
        fclose(f);
        return;
    }

    fseek(f, keep_offset, SEEK_SET);

    /* Reuse line buffer for raw byte copy. */
    char copy_buf[SESSION_CHUNK_SIZE];
    size_t n;
    while ((n = fread(copy_buf, 1, sizeof(copy_buf), f)) > 0) {
        fwrite(copy_buf, 1, n, tmp);
    }

    fclose(f);
    fclose(tmp);
    free(line);
    free(ring);

    /* Atomic replace — POSIX rename() atomically overwrites dest */
    rename(tmp_path, path);

    syslog(LOG_INFO, "[%s] Truncated session %s: %d → %d lines\n",
           TAG, chat_id, total_lines, max_lines);
}

int session_append(const char *chat_id, const char *role, const char *content)
{
    pthread_mutex_lock(&s_session_lock);

    char path[128];
    session_path(chat_id, path, sizeof(path));

    FILE *f = fopen(path, "a");
    if (!f) {
        syslog(LOG_ERR, "[%s] Cannot open session file %s\n", TAG, path);
        pthread_mutex_unlock(&s_session_lock);
        return ERROR;
    }

    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "role", role);
    cJSON_AddStringToObject(obj, "content", content);
    cJSON_AddNumberToObject(obj, "ts", (double)time(NULL));

    char *line = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);

    if (line) {
        fprintf(f, "%s\n", line);
        free(line);
    }

    fclose(f);

    /* Auto-truncate: check periodically to avoid overhead on every append.
     * Truncate when file exceeds 2x the max to amortize the cost. */
    {
        static int s_append_count = 0;
        if (++s_append_count >= 10) {
            s_append_count = 0;
            session_truncate(chat_id, AGENT_SESSION_MAX_MSGS * 2);
        }
    }

    pthread_mutex_unlock(&s_session_lock);
    return OK;
}

int session_get_history_json(const char *chat_id, char *buf, size_t size, int max_msgs)
{
    pthread_mutex_lock(&s_session_lock);

    char path[128];
    session_path(chat_id, path, sizeof(path));

    FILE *f = fopen(path, "r");
    if (!f) {
        snprintf(buf, size, "[]");
        pthread_mutex_unlock(&s_session_lock);
        return OK;
    }

    /* VLA alternative: static ring buffer (max_msgs is bounded by caller) */
    if (max_msgs > AGENT_SESSION_MAX_MSGS) max_msgs = AGENT_SESSION_MAX_MSGS;

    cJSON *messages[AGENT_SESSION_MAX_MSGS];
    int count = 0;
    int write_idx = 0;

    char *line = NULL;
    size_t line_cap = 0;
    int rc;

    while ((rc = read_full_line(f, &line, &line_cap)) == 1) {
        if (line[0] == '\0') continue;

        cJSON *obj = cJSON_Parse(line);
        if (!obj) continue;

        if (count >= max_msgs) {
            cJSON_Delete(messages[write_idx]);
        }
        messages[write_idx] = obj;
        write_idx = (write_idx + 1) % max_msgs;
        if (count < max_msgs) count++;
    }
    fclose(f);
    free(line);

    if (rc < 0) {
        /* Cleanup any cJSON objects already cached in the ring */
        int cleanup_start = (count < max_msgs) ? 0 : write_idx;
        for (int i = 0; i < count; i++) {
            cJSON_Delete(messages[(cleanup_start + i) % max_msgs]);
        }
        snprintf(buf, size, "[]");
        pthread_mutex_unlock(&s_session_lock);
        return ERROR;
    }

    cJSON *arr = cJSON_CreateArray();
    int start = (count < max_msgs) ? 0 : write_idx;
    for (int i = 0; i < count; i++) {
        int idx = (start + i) % max_msgs;
        cJSON *src = messages[idx];

        cJSON *entry = cJSON_CreateObject();
        cJSON *role    = cJSON_GetObjectItem(src, "role");
        cJSON *content = cJSON_GetObjectItem(src, "content");
        if (role && content) {
            cJSON_AddStringToObject(entry, "role",    role->valuestring);
            /* Sanitize content to prevent invalid UTF-8 from causing
             * "invalid unicode code point" API errors */
            sanitize_utf8(content->valuestring);
            cJSON_AddStringToObject(entry, "content", content->valuestring);
        }
        cJSON_AddItemToArray(arr, entry);
    }

    /* Cleanup ring buffer */
    int cleanup_start = (count < max_msgs) ? 0 : write_idx;
    for (int i = 0; i < count; i++) {
        cJSON_Delete(messages[(cleanup_start + i) % max_msgs]);
    }

    char *json_str = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);

    if (json_str) {
        strncpy(buf, json_str, size - 1);
        buf[size - 1] = '\0';
        free(json_str);
    } else {
        snprintf(buf, size, "[]");
    }

    pthread_mutex_unlock(&s_session_lock);
    return OK;
}

int session_clear(const char *chat_id)
{
    char path[128];
    session_path(chat_id, path, sizeof(path));

    pthread_mutex_lock(&s_session_lock);
    if (remove(path) == 0) {
        syslog(LOG_INFO, "[%s] Session %s cleared\n", TAG, chat_id);
        pthread_mutex_unlock(&s_session_lock);
        return OK;
    }
    pthread_mutex_unlock(&s_session_lock);
    return ERROR;
}

int session_clear_all(void)
{
    pthread_mutex_lock(&s_session_lock);
    DIR *dir = opendir(AGENT_SESSION_DIR);
    if (!dir) {
        syslog(LOG_WARNING, "[%s] Cannot open session directory %s\n", TAG, AGENT_SESSION_DIR);
        pthread_mutex_unlock(&s_session_lock);
        return ERROR;
    }

    struct dirent *entry;
    int count = 0;
    while ((entry = readdir(dir)) != NULL) {
        if (strstr(entry->d_name, "tg_") && strstr(entry->d_name, ".jsonl")) {
            char path[384]; /* dir + '/' + NAME_MAX + NUL */
            snprintf(path, sizeof(path), "%s/%s", AGENT_SESSION_DIR, entry->d_name);
            if (remove(path) == 0) {
                count++;
            }
        }
    }
    closedir(dir);

    syslog(LOG_INFO, "[%s] Cleared all sessions (%d files)\n", TAG, count);
    pthread_mutex_unlock(&s_session_lock);
    return OK;
}

void session_list(void)
{
    DIR *dir = opendir(AGENT_SESSION_DIR);
    if (!dir) {
        dir = opendir(AGENT_DATA_DIR);
        if (!dir) {
            syslog(LOG_WARNING, "[%s] Cannot open data directory\n", TAG);
            return;
        }
    }

    struct dirent *entry;
    int count = 0;
    while ((entry = readdir(dir)) != NULL) {
        if (strstr(entry->d_name, "tg_") && strstr(entry->d_name, ".jsonl")) {
            syslog(LOG_INFO, "[%s]   Session: %s\n", TAG, entry->d_name);
            count++;
        }
    }
    closedir(dir);

    if (count == 0) {
        syslog(LOG_INFO, "[%s]   No sessions found\n", TAG);
    }
}

/**
 * Count newline-separated entries in a session file.
 * Used by session_list_json to populate msg_count metadata.
 */
static int session_count_msgs(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;

    int count = 0;
    int c;
    int last = '\n';
    while ((c = fgetc(f)) != EOF) {
        if (c == '\n' && last != '\n') count++;
        last = c;
    }
    /* trailing line without newline still counts */
    if (last != '\n' && last != EOF) count++;
    fclose(f);
    return count;
}

int session_list_json(char *buf, size_t size)
{
    pthread_mutex_lock(&s_session_lock);

    DIR *dir = opendir(AGENT_SESSION_DIR);
    if (!dir) {
        snprintf(buf, size, "[]");
        pthread_mutex_unlock(&s_session_lock);
        return OK;
    }

    cJSON *arr = cJSON_CreateArray();
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strncmp(entry->d_name, "tg_", 3) != 0
            || !strstr(entry->d_name, ".jsonl")) {
            continue;
        }

        char path[384]; /* dir + '/' + NAME_MAX + NUL */
        snprintf(path, sizeof(path), "%s/%s",
            AGENT_SESSION_DIR, entry->d_name);

        struct stat st;
        if (stat(path, &st) != 0) continue;

        /* Extract chat_id: strip "tg_" prefix and ".jsonl" suffix */
        char chat_id[64];
        const char *src = entry->d_name + 3;
        size_t i = 0;
        while (i < sizeof(chat_id) - 1 && src[i] != '\0' && src[i] != '.') {
            chat_id[i] = src[i];
            i++;
        }
        chat_id[i] = '\0';

        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "id", chat_id);
        cJSON_AddNumberToObject(item, "size", (double)st.st_size);
        cJSON_AddNumberToObject(item, "mtime", (double)st.st_mtime);
        cJSON_AddNumberToObject(item, "msg_count",
            (double)session_count_msgs(path));
        cJSON_AddItemToArray(arr, item);
    }
    closedir(dir);

    char *json_str = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);

    if (json_str) {
        strncpy(buf, json_str, size - 1);
        buf[size - 1] = '\0';
        free(json_str);
    } else {
        snprintf(buf, size, "[]");
    }

    pthread_mutex_unlock(&s_session_lock);
    return OK;
}
