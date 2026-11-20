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
#include "infra/config_store.h"
#include "tools/tool_control.h"
#include "tools/tool_media.h"
#include "tools/tool_registry.h"
#include "tools/tool_system.h"

#include "cJSON.h"

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int wrap_existing_tool(const char *domain,
                              int (*fn)(const char *, char *, size_t),
                              const char *input_json,
                              char *output,
                              size_t output_size)
{
    char tmp[1024];
    tmp[0] = '\0';
    int rc = fn(input_json ? input_json : "{}", tmp, sizeof(tmp));
    if (rc != OK) {
        const char *code = "adapter_error";
        const char *message = tmp[0] ? tmp : "adapter unavailable";
        char message_buf[512];
        int retryable = 1;
        cJSON *err = tmp[0] ? cJSON_Parse(tmp) : NULL;
        cJSON *legacy_msg = err ? cJSON_GetObjectItem(err, "error") : NULL;
        if (cJSON_IsString(legacy_msg) && legacy_msg->valuestring[0]) {
            strncpy(message_buf, legacy_msg->valuestring,
                    sizeof(message_buf) - 1);
            message_buf[sizeof(message_buf) - 1] = '\0';
            message = message_buf;
        }
        if (strstr(message, "missing") || strstr(message, "invalid") ||
            strstr(message, "parse")) {
            code = "invalid_request";
            retryable = 0;
        } else if (strstr(message, "not available") ||
                   strstr(message, "unavailable") ||
                   strstr(message, "not supported")) {
            code = "capability_unavailable";
            retryable = 0;
        }
        rc = watch_hal_write_error(output, output_size,
                                   code,
                                   message,
                                   domain,
                                   retryable);
        cJSON_Delete(err);
        return rc;
    }

    cJSON *payload = cJSON_Parse(tmp);
    if (!payload) {
        payload = cJSON_CreateString(tmp);
    }
    return watch_hal_write_ok_json(output, output_size, payload);
}

/* Quick apps are an optional platform module; reach them by tool name so
 * watch_hal does not link against it. */
static int launch_quickapp(const char *input_json, char *output,
                           size_t output_size)
{
    return tool_registry_execute("launch_quickapp", input_json, output,
                                 output_size);
}

static int watch_system_get_status(const char *input_json,
                                   char *output,
                                   size_t output_size)
{
    (void)input_json;
    struct mallinfo mi = mallinfo();
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);

    cJSON *payload = cJSON_CreateObject();
    if (!payload) {
        return watch_hal_write_error(output, output_size,
                                     "internal_error", "OOM",
                                     "watch.system", 1);
    }
    cJSON_AddNumberToObject(payload, "uptime_s", (double)ts.tv_sec);
    cJSON_AddNumberToObject(payload, "heap_arena", mi.arena);
    cJSON_AddNumberToObject(payload, "heap_free", mi.fordblks);
    cJSON_AddNumberToObject(payload, "heap_used", mi.uordblks);
    cJSON_AddStringToObject(payload, "runtime", AGENT_MAIN_PROGNAME);
    return watch_hal_write_ok_json(output, output_size, payload);
}

static int watch_config_get(const char *input_json,
                            char *output,
                            size_t output_size)
{
    cJSON *root = cJSON_Parse(input_json ? input_json : "{}");
    cJSON *key = root ? cJSON_GetObjectItem(root, "key") : NULL;
    if (!cJSON_IsString(key) || !key->valuestring[0]) {
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     "invalid_request",
                                     "missing key",
                                     "watch.config",
                                     0);
    }

    char value[512];
    int rc = claw_config_get(key->valuestring, value, sizeof(value));
    if (rc != OK) {
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     "capability_unavailable",
                                     "config key not found",
                                     "watch.config",
                                     0);
    }

    cJSON *payload = cJSON_CreateObject();
    if (!payload) {
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     "internal_error", "OOM",
                                     "watch.config", 1);
    }
    cJSON_AddStringToObject(payload, "key", key->valuestring);
    cJSON_AddStringToObject(payload, "value", value);
    cJSON_Delete(root);
    return watch_hal_write_ok_json(output, output_size, payload);
}

static int watch_config_set(const char *input_json,
                            char *output,
                            size_t output_size)
{
    cJSON *root = cJSON_Parse(input_json ? input_json : "{}");
    cJSON *key = root ? cJSON_GetObjectItem(root, "key") : NULL;
    cJSON *value = root ? cJSON_GetObjectItem(root, "value") : NULL;
    if (!cJSON_IsString(key) || !key->valuestring[0] ||
        !cJSON_IsString(value)) {
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     "invalid_request",
                                     "missing key or value",
                                     "watch.config",
                                     0);
    }

    int rc = claw_config_set(key->valuestring, value->valuestring);
    if (rc != OK) {
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     "adapter_error",
                                     "config write failed",
                                     "watch.config",
                                     1);
    }

    cJSON *payload = cJSON_CreateObject();
    if (!payload) {
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     "internal_error", "OOM",
                                     "watch.config", 1);
    }
    cJSON_AddStringToObject(payload, "key", key->valuestring);
    cJSON_AddBoolToObject(payload, "saved", 1);
    cJSON_Delete(root);
    return watch_hal_write_ok_json(output, output_size, payload);
}

static int watch_media_control(const char *input_json,
                               char *output,
                               size_t output_size)
{
    cJSON *root = cJSON_Parse(input_json ? input_json : "{}");
    cJSON *action = root ? cJSON_GetObjectItem(root, "action") : NULL;
    if (!cJSON_IsString(action) || !action->valuestring[0]) {
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     "invalid_request",
                                     "missing action",
                                     "watch.media",
                                     0);
    }

    int rc;
    if (strcmp(action->valuestring, "status") == 0) {
        rc = wrap_existing_tool("watch.media", tool_music_status_execute,
                                "{}", output, output_size);
    } else if (strcmp(action->valuestring, "pause") == 0) {
        rc = wrap_existing_tool("watch.media", tool_music_pause_execute,
                                "{}", output, output_size);
    } else if (strcmp(action->valuestring, "resume") == 0) {
        rc = wrap_existing_tool("watch.media", tool_music_resume_execute,
                                "{}", output, output_size);
    } else if (strcmp(action->valuestring, "stop") == 0) {
        rc = wrap_existing_tool("watch.media", tool_music_stop_execute,
                                "{}", output, output_size);
    } else if (strcmp(action->valuestring, "set_volume") == 0) {
        rc = wrap_existing_tool("watch.media", tool_music_set_volume_execute,
                                input_json, output, output_size);
    } else {
        rc = watch_hal_write_error(output, output_size,
                                   "unsupported",
                                   "unsupported media action",
                                   "watch.media",
                                   0);
    }

    cJSON_Delete(root);
    return rc;
}

static int watch_app_launch(const char *input_json,
                            char *output,
                            size_t output_size)
{
    cJSON *root = cJSON_Parse(input_json ? input_json : "{}");
    cJSON *pkg = root ? cJSON_GetObjectItem(root, "package") : NULL;
    if (!cJSON_IsString(pkg) || !pkg->valuestring[0]) {
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     "invalid_request",
                                     "missing package",
                                     "watch.app",
                                     0);
    }

    cJSON *legacy = cJSON_CreateObject();
    if (!legacy) {
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     "internal_error", "OOM",
                                     "watch.app", 1);
    }
    cJSON_AddStringToObject(legacy, "package_name", pkg->valuestring);
    char *legacy_json = cJSON_PrintUnformatted(legacy);
    cJSON_Delete(legacy);
    cJSON_Delete(root);
    if (!legacy_json) {
        return watch_hal_write_error(output, output_size,
                                     "internal_error", "OOM",
                                     "watch.app", 1);
    }

    int rc = wrap_existing_tool("watch.app", launch_quickapp,
                                legacy_json, output, output_size);
    free(legacy_json);
    return rc;
}

static int watch_power_get_status(const char *input_json,
                                  char *output,
                                  size_t output_size)
{
    return wrap_existing_tool("watch.power", tool_get_battery_execute,
                              input_json, output, output_size);
}

static int watch_display_get_state(const char *input_json,
                                   char *output,
                                   size_t output_size)
{
    return wrap_existing_tool("watch.display", tool_get_screen_state_execute,
                              input_json, output, output_size);
}

static int watch_vibrator_play(const char *input_json,
                               char *output,
                               size_t output_size)
{
    return wrap_existing_tool("watch.vibrator", tool_vibrate_execute,
                              input_json, output, output_size);
}

static const watch_hal_dispatch_entry_t s_p0_dispatch[] = {
    { "watch.system.get_status", watch_system_get_status },
    { "watch.power.get_status", watch_power_get_status },
    { "watch.display.get_state", watch_display_get_state },
    { "watch.media.control", watch_media_control },
    { "watch.vibrator.play", watch_vibrator_play },
    { "watch.config.get", watch_config_get },
    { "watch.config.set", watch_config_set },
    { "watch.app.launch", watch_app_launch },
};

int watch_hal_p0_execute(const char *name,
                         const char *input_json,
                         char *output,
                         size_t output_size)
{
    return watch_hal_dispatch(s_p0_dispatch,
                              sizeof(s_p0_dispatch) / sizeof(s_p0_dispatch[0]),
                              name, input_json, output, output_size);
}
