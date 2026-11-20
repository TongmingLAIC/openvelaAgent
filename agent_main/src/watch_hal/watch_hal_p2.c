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

#include "watch_hal/watch_hal.h"
#include "watch_hal/watch_hal_errors.h"

#include "agent_compat.h"
#include "agent_config.h"
#include "tools/tool_guard.h"

#include "cJSON.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>

/* ── Audit log ring buffer ─────────────────────────────────────── */

#define AUDIT_LOG_MAX 64

typedef struct {
    char tool[64];
    char app_id[64];
    char transport[16];
    char result_code[32];
    int  duration_ms;
    time_t timestamp;
} audit_entry_t;

static audit_entry_t s_audit_ring[AUDIT_LOG_MAX];
static int s_audit_head;
static int s_audit_count;
static pthread_mutex_t s_audit_mtx = PTHREAD_MUTEX_INITIALIZER;

void watch_hal_audit_record(const char *tool,
                            const char *app_id,
                            const char *transport,
                            const char *result_code,
                            int duration_ms)
{
    pthread_mutex_lock(&s_audit_mtx);
    audit_entry_t *entry = &s_audit_ring[s_audit_head];
    snprintf(entry->tool, sizeof(entry->tool), "%s",
             tool ? tool : "unknown");
    snprintf(entry->app_id, sizeof(entry->app_id), "%s",
             app_id ? app_id : "unknown");
    snprintf(entry->transport, sizeof(entry->transport), "%s",
             transport ? transport : "local");
    snprintf(entry->result_code, sizeof(entry->result_code), "%s",
             result_code ? result_code : "ok");
    entry->duration_ms = duration_ms;
    entry->timestamp = time(NULL);
    s_audit_head = (s_audit_head + 1) % AUDIT_LOG_MAX;
    if (s_audit_count < AUDIT_LOG_MAX) {
        s_audit_count++;
    }
    pthread_mutex_unlock(&s_audit_mtx);
}

/* ── Notification store (in-memory ring) ───────────────────────── */

#define NOTIF_MAX 32

typedef struct {
    int  id;
    char title[128];
    char body[256];
    char category[32];
    time_t timestamp;
    int  active;
} notif_entry_t;

static notif_entry_t s_notif_ring[NOTIF_MAX];
static int s_notif_next_id = 1;
static int s_notif_head;
static int s_notif_count;
static pthread_mutex_t s_notif_mtx = PTHREAD_MUTEX_INITIALIZER;

/* ── watch.phone domain ────────────────────────────────────────── */

static int watch_phone_get_state(char *output, size_t output_size)
{
    cJSON *payload = cJSON_CreateObject();
    if (!payload) {
        return watch_hal_write_error(output, output_size,
                                     "internal_error", "OOM",
                                     "watch.phone", 1);
    }

    /* Phone service integration: try reading call state.
     * When phoneservice is not available, return structured status. */
#ifdef CONFIG_PHONESERVICE
    /* TODO: integrate with phoneservice_get_call_state() when
     * the phoneservice header is available in the build. */
    cJSON_AddStringToObject(payload, "state", "idle");
    cJSON_AddStringToObject(payload, "adapter", "device.phoneservice");
#else
    cJSON_AddStringToObject(payload, "state", "unknown");
    cJSON_AddBoolToObject(payload, "phoneservice_available", 0);
    cJSON_AddStringToObject(payload, "adapter", "device.phone.stub");
#endif
    return watch_hal_write_ok_json(output, output_size, payload);
}

static int watch_phone_dial(const char *input_json,
                            char *output,
                            size_t output_size)
{
    cJSON *root = cJSON_Parse(input_json ? input_json : "{}");
    cJSON *number = root ? cJSON_GetObjectItem(root, "number") : NULL;
    if (!cJSON_IsString(number) || !number->valuestring[0]) {
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     "invalid_request",
                                     "missing phone number",
                                     "watch.phone", 0);
    }

#ifdef CONFIG_PHONESERVICE
    /* TODO: integrate with phoneservice_dial(number->valuestring) */
    cJSON_Delete(root);
    return watch_hal_write_error(output, output_size,
                                 "unsupported",
                                 "phoneservice integration pending",
                                 "watch.phone", 0);
#else
    cJSON_Delete(root);
    return watch_hal_write_error(output, output_size,
                                 "capability_unavailable",
                                 "phoneservice not available",
                                 "watch.phone", 0);
#endif
}

static int watch_phone_hangup(char *output, size_t output_size)
{
#ifdef CONFIG_PHONESERVICE
    /* TODO: integrate with phoneservice_hangup() */
    return watch_hal_write_error(output, output_size,
                                 "unsupported",
                                 "phoneservice integration pending",
                                 "watch.phone", 0);
#else
    return watch_hal_write_error(output, output_size,
                                 "capability_unavailable",
                                 "phoneservice not available",
                                 "watch.phone", 0);
#endif
}

/* ── watch.notification domain ─────────────────────────────────── */

static int watch_notification_send(const char *input_json,
                                   char *output,
                                   size_t output_size)
{
    cJSON *root = cJSON_Parse(input_json ? input_json : "{}");
    cJSON *title = root ? cJSON_GetObjectItem(root, "title") : NULL;
    cJSON *body = root ? cJSON_GetObjectItem(root, "body") : NULL;
    cJSON *category = root ? cJSON_GetObjectItem(root, "category") : NULL;

    if (!cJSON_IsString(title) || !title->valuestring[0] ||
        !cJSON_IsString(body) || !body->valuestring[0]) {
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     "invalid_request",
                                     "missing title or body",
                                     "watch.notification", 0);
    }

    pthread_mutex_lock(&s_notif_mtx);
    int idx = s_notif_head;
    notif_entry_t *entry = &s_notif_ring[idx];
    entry->id = s_notif_next_id++;
    snprintf(entry->title, sizeof(entry->title), "%s",
             title->valuestring);
    snprintf(entry->body, sizeof(entry->body), "%s",
             body->valuestring);
    snprintf(entry->category, sizeof(entry->category), "%s",
             (cJSON_IsString(category) && category->valuestring[0])
                 ? category->valuestring : "general");
    entry->timestamp = time(NULL);
    entry->active = 1;
    s_notif_head = (s_notif_head + 1) % NOTIF_MAX;
    if (s_notif_count < NOTIF_MAX) {
        s_notif_count++;
    }
    int notif_id = entry->id;
    pthread_mutex_unlock(&s_notif_mtx);

    syslog(LOG_INFO, "[watch.notification] sent id=%d title=%.32s\n",
           notif_id, title->valuestring);

    cJSON *payload = cJSON_CreateObject();
    cJSON_AddNumberToObject(payload, "id", notif_id);
    cJSON_AddBoolToObject(payload, "sent", 1);
    cJSON_Delete(root);
    return watch_hal_write_ok_json(output, output_size, payload);
}

static int watch_notification_cancel(const char *input_json,
                                     char *output,
                                     size_t output_size)
{
    cJSON *root = cJSON_Parse(input_json ? input_json : "{}");
    cJSON *id_json = root ? cJSON_GetObjectItem(root, "id") : NULL;
    if (!cJSON_IsString(id_json) && !cJSON_IsNumber(id_json)) {
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     "invalid_request",
                                     "missing notification id",
                                     "watch.notification", 0);
    }

    int target_id = cJSON_IsNumber(id_json)
                        ? id_json->valueint
                        : atoi(id_json->valuestring);
    cJSON_Delete(root);

    int found = 0;
    pthread_mutex_lock(&s_notif_mtx);
    for (int i = 0; i < s_notif_count; i++) {
        int idx = (s_notif_head - s_notif_count + i + NOTIF_MAX) % NOTIF_MAX;
        if (s_notif_ring[idx].id == target_id && s_notif_ring[idx].active) {
            s_notif_ring[idx].active = 0;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&s_notif_mtx);

    cJSON *payload = cJSON_CreateObject();
    cJSON_AddNumberToObject(payload, "id", target_id);
    cJSON_AddBoolToObject(payload, "canceled", found);
    return watch_hal_write_ok_json(output, output_size, payload);
}

static int watch_notification_list(const char *input_json,
                                   char *output,
                                   size_t output_size)
{
    cJSON *root = cJSON_Parse(input_json ? input_json : "{}");
    cJSON *limit_json = root ? cJSON_GetObjectItem(root, "limit") : NULL;
    int limit = (cJSON_IsNumber(limit_json) && limit_json->valueint > 0)
                    ? limit_json->valueint : 10;
    cJSON_Delete(root);

    if (limit > NOTIF_MAX) {
        limit = NOTIF_MAX;
    }

    cJSON *arr = cJSON_CreateArray();
    pthread_mutex_lock(&s_notif_mtx);
    int count = s_notif_count < limit ? s_notif_count : limit;
    for (int i = 0; i < count; i++) {
        /* Most recent first */
        int idx = (s_notif_head - 1 - i + NOTIF_MAX) % NOTIF_MAX;
        notif_entry_t *e = &s_notif_ring[idx];
        cJSON *item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "id", e->id);
        cJSON_AddStringToObject(item, "title", e->title);
        cJSON_AddStringToObject(item, "body", e->body);
        cJSON_AddStringToObject(item, "category", e->category);
        cJSON_AddBoolToObject(item, "active", e->active);
        cJSON_AddNumberToObject(item, "timestamp", (double)e->timestamp);
        cJSON_AddItemToArray(arr, item);
    }
    pthread_mutex_unlock(&s_notif_mtx);

    cJSON *payload = cJSON_CreateObject();
    cJSON_AddItemToObject(payload, "notifications", arr);
    cJSON_AddNumberToObject(payload, "count", count);
    return watch_hal_write_ok_json(output, output_size, payload);
}

/* ── watch.account domain ──────────────────────────────────────── */

static int watch_account_get_state(char *output, size_t output_size)
{
    cJSON *payload = cJSON_CreateObject();
    if (!payload) {
        return watch_hal_write_error(output, output_size,
                                     "internal_error", "OOM",
                                     "watch.account", 1);
    }

    cJSON_AddBoolToObject(payload, "logged_in", 0);
    cJSON_AddStringToObject(payload, "reason",
                            "account framework not available");
    cJSON_AddStringToObject(payload, "adapter", "device.account.stub");
    return watch_hal_write_ok_json(output, output_size, payload);
}

/* ── watch.security domain ─────────────────────────────────────── */

static int watch_security_get_permissions(char *output, size_t output_size)
{
    cJSON *payload = cJSON_CreateObject();
    if (!payload) {
        return watch_hal_write_error(output, output_size,
                                     "internal_error", "OOM",
                                     "watch.security", 1);
    }

    cJSON_AddBoolToObject(payload, "tool_guard_active", 1);

    /* Report risk level categories */
    cJSON *levels = cJSON_CreateArray();
    cJSON_AddItemToArray(levels, cJSON_CreateString("public"));
    cJSON_AddItemToArray(levels, cJSON_CreateString("private"));
    cJSON_AddItemToArray(levels, cJSON_CreateString("control"));
    cJSON_AddItemToArray(levels, cJSON_CreateString("sensitive"));
    cJSON_AddItemToArray(levels, cJSON_CreateString("dangerous"));
    cJSON_AddItemToObject(payload, "risk_levels", levels);

    /* Report guard result types */
    cJSON *guards = cJSON_CreateArray();
    cJSON_AddItemToArray(guards, cJSON_CreateString("GUARD_ALLOW"));
    cJSON_AddItemToArray(guards, cJSON_CreateString("GUARD_DENY_DISABLED"));
    cJSON_AddItemToArray(guards, cJSON_CreateString("GUARD_DENY_RATE_LIMIT"));
    cJSON_AddItemToArray(guards, cJSON_CreateString("GUARD_DENY_INPUT_SIZE"));
    cJSON_AddItemToArray(guards, cJSON_CreateString("GUARD_DENY_INPUT_INVALID"));
    cJSON_AddItemToObject(payload, "guard_results", guards);

    cJSON_AddStringToObject(payload, "adapter", "device.tool_guard");
    return watch_hal_write_ok_json(output, output_size, payload);
}

static int watch_security_get_audit(const char *input_json,
                                    char *output,
                                    size_t output_size)
{
    cJSON *root = cJSON_Parse(input_json ? input_json : "{}");
    cJSON *limit_json = root ? cJSON_GetObjectItem(root, "limit") : NULL;
    int limit = (cJSON_IsNumber(limit_json) && limit_json->valueint > 0)
                    ? limit_json->valueint : 20;
    cJSON_Delete(root);

    if (limit > AUDIT_LOG_MAX) {
        limit = AUDIT_LOG_MAX;
    }

    cJSON *arr = cJSON_CreateArray();
    pthread_mutex_lock(&s_audit_mtx);
    int count = s_audit_count < limit ? s_audit_count : limit;
    for (int i = 0; i < count; i++) {
        int idx = (s_audit_head - 1 - i + AUDIT_LOG_MAX) % AUDIT_LOG_MAX;
        audit_entry_t *e = &s_audit_ring[idx];
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "tool", e->tool);
        cJSON_AddStringToObject(item, "app_id", e->app_id);
        cJSON_AddStringToObject(item, "transport", e->transport);
        cJSON_AddStringToObject(item, "result_code", e->result_code);
        cJSON_AddNumberToObject(item, "duration_ms", e->duration_ms);
        cJSON_AddNumberToObject(item, "timestamp", (double)e->timestamp);
        cJSON_AddItemToArray(arr, item);
    }
    pthread_mutex_unlock(&s_audit_mtx);

    cJSON *payload = cJSON_CreateObject();
    cJSON_AddItemToObject(payload, "entries", arr);
    cJSON_AddNumberToObject(payload, "count", count);
    cJSON_AddNumberToObject(payload, "capacity", AUDIT_LOG_MAX);
    return watch_hal_write_ok_json(output, output_size, payload);
}

static int watch_security_set_tool_enabled(const char *input_json,
                                           char *output,
                                           size_t output_size)
{
    cJSON *root = cJSON_Parse(input_json ? input_json : "{}");
    cJSON *tool = root ? cJSON_GetObjectItem(root, "tool") : NULL;
    cJSON *enabled = root ? cJSON_GetObjectItem(root, "enabled") : NULL;

    if (!cJSON_IsString(tool) || !tool->valuestring[0] ||
        !cJSON_IsBool(enabled)) {
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     "invalid_request",
                                     "missing tool or enabled",
                                     "watch.security", 0);
    }

    int rc = tool_guard_set_enabled(tool->valuestring,
                                    cJSON_IsTrue(enabled));
    if (rc != 0) {
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     "adapter_error",
                                     "tool_guard_set_enabled failed",
                                     "watch.security", 1);
    }

    cJSON *payload = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "tool", tool->valuestring);
    cJSON_AddBoolToObject(payload, "enabled", cJSON_IsTrue(enabled));
    cJSON_AddBoolToObject(payload, "applied", 1);
    cJSON_Delete(root);
    return watch_hal_write_ok_json(output, output_size, payload);
}

static int watch_phone_get_state_entry(const char *input_json,
                                       char *output,
                                       size_t output_size)
{
    (void)input_json;
    return watch_phone_get_state(output, output_size);
}

static int watch_phone_hangup_entry(const char *input_json,
                                    char *output,
                                    size_t output_size)
{
    (void)input_json;
    return watch_phone_hangup(output, output_size);
}

static int watch_account_get_state_entry(const char *input_json,
                                         char *output,
                                         size_t output_size)
{
    (void)input_json;
    return watch_account_get_state(output, output_size);
}

static int watch_security_get_permissions_entry(const char *input_json,
                                                char *output,
                                                size_t output_size)
{
    (void)input_json;
    return watch_security_get_permissions(output, output_size);
}

static const watch_hal_dispatch_entry_t s_p2_dispatch[] = {
    { "watch.phone.get_state", watch_phone_get_state_entry },
    { "watch.phone.dial", watch_phone_dial },
    { "watch.phone.hangup", watch_phone_hangup_entry },
    { "watch.notification.send", watch_notification_send },
    { "watch.notification.cancel", watch_notification_cancel },
    { "watch.notification.list", watch_notification_list },
    { "watch.account.get_state", watch_account_get_state_entry },
    { "watch.security.get_permissions", watch_security_get_permissions_entry },
    { "watch.security.get_audit", watch_security_get_audit },
    { "watch.security.set_tool_enabled", watch_security_set_tool_enabled },
};

/* ── P2 dispatch ───────────────────────────────────────────────── */

int watch_hal_p2_execute(const char *name,
                         const char *input_json,
                         char *output,
                         size_t output_size)
{
    return watch_hal_dispatch(s_p2_dispatch,
                              sizeof(s_p2_dispatch) / sizeof(s_p2_dispatch[0]),
                              name, input_json, output, output_size);
}
