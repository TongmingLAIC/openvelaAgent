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
#include "agent_host.h"
#include "agent_plugin.h"

#include "agent_compat.h"
#include "agent_config.h"
#include "tools/tool_registry.h"

#include "cJSON.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>

static const char *TAG = "watch_hal";
static pthread_mutex_t s_watch_hal_mtx = PTHREAD_MUTEX_INITIALIZER;
static int s_watch_hal_ready;

typedef struct {
    const char *name;
    const char *description;
    const char *risk;
    const char *permission;
    const char *schema;
} watch_hal_tool_desc_t;

static const watch_hal_tool_desc_t s_p0_tools[] = {
    {
        "watch_system_get_status",
        "Get local watch system status including heap and uptime.",
        "public",
        "watch.basic",
        TOOL_NO_PARAMS
    },
    {
        "watch_power_get_status",
        "Get battery and charging status.",
        "public",
        "watch.basic",
        TOOL_NO_PARAMS
    },
    {
        "watch_display_get_state",
        "Get current screen/display state.",
        "public",
        "watch.basic",
        TOOL_NO_PARAMS
    },
    {
        "watch_media_control",
        "Control local media playback.",
        "control",
        "watch.control.media",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_ENUM("action", "Media action",
                            "\"status\",\"pause\",\"resume\",\"stop\","
                            "\"set_volume\"")
            "," TOOL_PARAM_NUM("volume", "Volume 0-100 for set_volume")
            TOOL_SCHEMA_END_REQUIRED("\"action\"")
    },
    {
        "watch_vibrator_play",
        "Play a one-shot watch vibration.",
        "control",
        "watch.control.haptics",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_NUM("duration_ms", "Duration in milliseconds")
            "," TOOL_PARAM_NUM("amplitude", "Amplitude 1-255")
            TOOL_SCHEMA_END()
    },
    {
        "watch_config_get",
        "Read an agent runtime config value.",
        "public",
        "watch.basic",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("key", "Config key")
            TOOL_SCHEMA_END_REQUIRED("\"key\"")
    },
    {
        "watch_config_set",
        "Write an agent runtime config value.",
        "control",
        "watch.config.write",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("key", "Config key")
            "," TOOL_PARAM_STR("value", "Config value")
            TOOL_SCHEMA_END_REQUIRED("\"key\",\"value\"")
    },
    {
        "watch_app_launch",
        "Launch a watch application or QuickApp URL through the local activity path.",
        "control",
        "watch.control.app",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("package", "Application package or QuickApp URL")
            TOOL_SCHEMA_END_REQUIRED("\"package\"")
    },
};

#ifdef CONFIG_AGENT_MAIN_WATCH_HAL_P1
static const watch_hal_tool_desc_t s_p1_tools[] = {
    {
        "watch_connectivity_get_status",
        "Get local connectivity stack status.",
        "public",
        "watch.basic",
        TOOL_NO_PARAMS
    },
    {
        "watch_sensor_get_status",
        "Get sensor adapter availability status.",
        "public",
        "watch.basic",
        TOOL_NO_PARAMS
    },
    {
        "watch_sensor_read",
        "Read a named sensor value (accel, gyro, baro, compass).",
        "public",
        "watch.basic",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_ENUM("sensor", "Sensor name",
                            "\"accel\",\"gyro\",\"baro\",\"compass\"")
            TOOL_SCHEMA_END_REQUIRED("\"sensor\"")
    },
    {
        "watch_health_get_status",
        "Get health domain availability status.",
        "public",
        "watch.basic",
        TOOL_NO_PARAMS
    },
    {
        "watch_fitness_get_steps",
        "Read step-count information when a fitness provider is available.",
        "public",
        "watch.basic",
        TOOL_NO_PARAMS
    },
    {
        "watch_fitness_get_heart_rate",
        "Read heart-rate information when a fitness provider is available.",
        "public",
        "watch.basic",
        TOOL_NO_PARAMS
    },
    {
        "watch_location_get_last",
        "Read the last known location when a location provider is available.",
        "private",
        "watch.location",
        TOOL_NO_PARAMS
    },
};
#endif

#ifdef CONFIG_AGENT_MAIN_WATCH_HAL_P2
static const watch_hal_tool_desc_t s_p2_tools[] = {
    {
        "watch_phone_get_state",
        "Get current telephony/call state.",
        "private",
        "watch.phone",
        TOOL_NO_PARAMS
    },
    {
        "watch_phone_dial",
        "Initiate a phone call to a number.",
        "sensitive",
        "watch.phone.call",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("number", "Phone number to dial")
            TOOL_SCHEMA_END_REQUIRED("\"number\"")
    },
    {
        "watch_phone_hangup",
        "End the current active call.",
        "sensitive",
        "watch.phone.call",
        TOOL_NO_PARAMS
    },
    {
        "watch_notification_send",
        "Send a local notification to the watch UI.",
        "control",
        "watch.control.notification",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("title", "Notification title")
            "," TOOL_PARAM_STR("body", "Notification body text")
            "," TOOL_PARAM_STR("category", "Notification category tag")
            TOOL_SCHEMA_END_REQUIRED("\"title\",\"body\"")
    },
    {
        "watch_notification_cancel",
        "Cancel a previously sent notification by id.",
        "control",
        "watch.control.notification",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("id", "Notification id to cancel")
            TOOL_SCHEMA_END_REQUIRED("\"id\"")
    },
    {
        "watch_notification_list",
        "List recent notification events.",
        "private",
        "watch.notification.read",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_NUM("limit", "Max number of notifications to return")
            TOOL_SCHEMA_END()
    },
    {
        "watch_account_get_state",
        "Get current account/login state.",
        "private",
        "watch.account",
        TOOL_NO_PARAMS
    },
    {
        "watch_security_get_permissions",
        "Get current tool permission and guard state.",
        "public",
        "watch.basic",
        TOOL_NO_PARAMS
    },
    {
        "watch_security_get_audit",
        "Get recent audit log entries.",
        "private",
        "watch.security.audit",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_NUM("limit", "Max number of audit entries to return")
            TOOL_SCHEMA_END()
    },
    {
        "watch_security_set_tool_enabled",
        "Enable or disable a tool at runtime.",
        "sensitive",
        "watch.security.admin",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("tool", "Tool name to enable/disable")
            "," TOOL_PARAM_BOOL("enabled", "true to enable, false to disable")
            TOOL_SCHEMA_END_REQUIRED("\"tool\",\"enabled\"")
    },
};
#endif

static int append_tool_descs(cJSON *arr,
                             const watch_hal_tool_desc_t *tools,
                             size_t count)
{
    for (size_t i = 0; i < count; i++) {
        cJSON *tool = cJSON_CreateObject();
        if (!tool) {
            return ERROR;
        }
        cJSON_AddStringToObject(tool, "name", tools[i].name);
        cJSON_AddStringToObject(tool, "description", tools[i].description);
        cJSON_AddStringToObject(tool, "domain", "watch");
        cJSON_AddStringToObject(tool, "risk", tools[i].risk);
        cJSON_AddStringToObject(tool, "permission", tools[i].permission);
        cJSON_AddBoolToObject(tool, "remoteAllowed", 0);
        cJSON *schema = cJSON_Parse(tools[i].schema);
        cJSON_AddItemToObject(tool, "input_schema",
                              schema ? schema : cJSON_CreateObject());
        cJSON_AddItemToArray(arr, tool);
    }
    return OK;
}

static const char *find_tool_risk(const watch_hal_tool_desc_t *tools,
                                  size_t count,
                                  const char *name)
{
    for (size_t i = 0; i < count; i++) {
        if (strcmp(tools[i].name, name) == 0) {
            return tools[i].risk;
        }
    }
    return NULL;
}

char *watch_hal_get_tools_json(void)
{
    cJSON *arr = cJSON_CreateArray();
    if (!arr) {
        return NULL;
    }

#ifdef CONFIG_AGENT_MAIN_WATCH_HAL_P0
    if (append_tool_descs(arr, s_p0_tools,
                          sizeof(s_p0_tools) / sizeof(s_p0_tools[0])) != OK) {
        cJSON_Delete(arr);
        return NULL;
    }
#endif

#ifdef CONFIG_AGENT_MAIN_WATCH_HAL_P1
    if (append_tool_descs(arr, s_p1_tools,
                          sizeof(s_p1_tools) / sizeof(s_p1_tools[0])) != OK) {
        cJSON_Delete(arr);
        return NULL;
    }
#endif

#ifdef CONFIG_AGENT_MAIN_WATCH_HAL_P2
    if (append_tool_descs(arr, s_p2_tools,
                          sizeof(s_p2_tools) / sizeof(s_p2_tools[0])) != OK) {
        cJSON_Delete(arr);
        return NULL;
    }
#endif

    char *json = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    return json;
}

const char *watch_hal_get_tool_risk(const char *name)
{
    if (!name) {
        return NULL;
    }
    const char *risk = NULL;

#ifdef CONFIG_AGENT_MAIN_WATCH_HAL_P0
    risk = find_tool_risk(s_p0_tools,
                          sizeof(s_p0_tools) / sizeof(s_p0_tools[0]),
                          name);
    if (risk) {
        return risk;
    }
#endif
#ifdef CONFIG_AGENT_MAIN_WATCH_HAL_P1
    risk = find_tool_risk(s_p1_tools,
                          sizeof(s_p1_tools) / sizeof(s_p1_tools[0]),
                          name);
    if (risk) {
        return risk;
    }
#endif
#ifdef CONFIG_AGENT_MAIN_WATCH_HAL_P2
    risk = find_tool_risk(s_p2_tools,
                          sizeof(s_p2_tools) / sizeof(s_p2_tools[0]),
                          name);
    if (risk) {
        return risk;
    }
#endif
    return risk;
}

int watch_hal_execute(const char *name,
                      const char *input_json,
                      char *output,
                      size_t output_size)
{
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    int rc = ERROR;
    if (output && output_size > 0) {
        output[0] = '\0';
    }

    /* The tool list publishes "watch_<domain>_<action>" because LLM tool
     * names cannot contain dots; dispatch tables use the dotted form, and
     * no domain name contains an underscore. */
    char dotted[64];
    if (name && !strchr(name, '.') && strncmp(name, "watch_", 6) == 0 &&
        strlen(name) < sizeof(dotted)) {
        strcpy(dotted, name);
        char *sep = strchr(dotted + 6, '_');
        dotted[5] = '.';
        if (sep) {
            *sep = '.';
        }
        name = dotted;
    }

#ifdef CONFIG_AGENT_MAIN_WATCH_HAL_P0
    rc = watch_hal_p0_execute(name, input_json, output, output_size);
    if (rc == OK || (output && output[0])) {
        goto done;
    }
#endif
#ifdef CONFIG_AGENT_MAIN_WATCH_HAL_P1
    rc = watch_hal_p1_execute(name, input_json, output, output_size);
    if (rc == OK || (output && output[0])) {
        goto done;
    }
#endif
#ifdef CONFIG_AGENT_MAIN_WATCH_HAL_P2
    rc = watch_hal_p2_execute(name, input_json, output, output_size);
#else
    (void)name;
    (void)input_json;
    (void)output;
    (void)output_size;
    return ERROR;
#endif

done:
    {
        struct timespec t1;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        int ms = (int)((t1.tv_sec - t0.tv_sec) * 1000 +
                        (t1.tv_nsec - t0.tv_nsec) / 1000000);
#ifdef CONFIG_AGENT_MAIN_WATCH_HAL_P2
        watch_hal_audit_record(name, NULL, "local",
                               rc == OK ? "ok" : "error", ms);
#else
        (void)ms;
#endif
    }
    return rc;
}

int watch_hal_init(void)
{
    pthread_mutex_lock(&s_watch_hal_mtx);
    if (s_watch_hal_ready) {
        pthread_mutex_unlock(&s_watch_hal_mtx);
        return OK;
    }
    if (tool_registry_register_provider("watch_hal",
                                        watch_hal_get_tools_json,
                                        watch_hal_execute) != OK) {
        pthread_mutex_unlock(&s_watch_hal_mtx);
        syslog(LOG_ERR, "[%s] provider registration failed\n", TAG);
        return ERROR;
    }
    tool_registry_invalidate();
    s_watch_hal_ready = 1;
    pthread_mutex_unlock(&s_watch_hal_mtx);
    syslog(LOG_INFO, "[%s] initialized\n", TAG);
    return OK;
}

void watch_hal_deinit(void)
{
    pthread_mutex_lock(&s_watch_hal_mtx);
    s_watch_hal_ready = 0;
    pthread_mutex_unlock(&s_watch_hal_mtx);
}

/* ── Plugin ──────────────────────────────────────────────────── */

static int watch_hal_plugin_init(const agent_host_t* host)
{
    (void)host;
    return watch_hal_init() == OK ? 0 : -1;
}

AGENT_PLUGIN(watch_hal,
             .order = AGENT_ORDER_TOOLS,
             .init = watch_hal_plugin_init,
             .stop = watch_hal_deinit);
