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
#include "tools/tool_health.h"

#include "cJSON.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "agent_device.h"

static int write_tool_payload(char *output, size_t output_size, cJSON *payload)
{
    if (!payload) {
        return watch_hal_write_error(output, output_size,
                                     "internal_error", "OOM",
                                     "watch", 1);
    }
    return watch_hal_write_ok_json(output, output_size, payload);
}

static int wrap_health_tool(const char *domain,
                            const char *input_json,
                            int (*fn)(const char *, char *, size_t),
                            char *output,
                            size_t output_size)
{
    char tmp[512];
    tmp[0] = '\0';
    int rc = fn(input_json && input_json[0] ? input_json : "{}",
                tmp, sizeof(tmp));
    if (rc != OK) {
        return watch_hal_write_error(output, output_size,
                                     "capability_unavailable",
                                     tmp[0] ? tmp : "provider unavailable",
                                     domain, 0);
    }
    cJSON *payload = cJSON_Parse(tmp);
    if (!payload) {
        payload = cJSON_CreateString(tmp);
    }
    return watch_hal_write_ok_json(output, output_size, payload);
}

static int watch_connectivity_get_status(char *output, size_t output_size)
{
    cJSON *payload = cJSON_CreateObject();
    if (!payload) {
        return watch_hal_write_error(output, output_size,
                                     "internal_error", "OOM",
                                     "watch.connectivity", 1);
    }
    cJSON_AddBoolToObject(payload, "net_stack", 1);
    cJSON_AddBoolToObject(payload, "ble_net", 0);
    return write_tool_payload(output, output_size, payload);
}

static int watch_sensor_get_status(char *output, size_t output_size)
{
    cJSON *payload = cJSON_CreateObject();
    if (!payload) {
        return watch_hal_write_error(output, output_size,
                                     "internal_error", "OOM",
                                     "watch.sensor", 1);
    }
    const agent_device_ops_t *dev = agent_device();
    cJSON_AddStringToObject(payload, "provider",
                            dev->name ? dev->name : "none");
    cJSON_AddBoolToObject(payload, "sensor_read", dev->sensor_read != NULL);
    cJSON_AddBoolToObject(payload, "fitness_algo",
                          dev->heart_rate != NULL || dev->steps != NULL);
    cJSON_AddBoolToObject(payload, "accel_dev",
                          dev->sensor_present &&
                              dev->sensor_present(AGENT_SENSOR_ACCEL));
    cJSON_AddBoolToObject(payload, "gyro_dev",
                          dev->sensor_present &&
                              dev->sensor_present(AGENT_SENSOR_GYRO));
    cJSON_AddStringToObject(payload, "adapter", "device.sensor");
    return write_tool_payload(output, output_size, payload);
}

static int watch_health_get_status(char *output, size_t output_size)
{
    cJSON *payload = cJSON_CreateObject();
    if (!payload) {
        return watch_hal_write_error(output, output_size,
                                     "internal_error", "OOM",
                                     "watch.health", 1);
    }
    cJSON_AddBoolToObject(payload, "domain_enabled", 1);
    cJSON_AddBoolToObject(payload, "heart_rate_provider",
                          agent_device()->heart_rate != NULL);
    cJSON_AddStringToObject(payload, "adapter", "device.health");
    return write_tool_payload(output, output_size, payload);
}

static int watch_location_get_last(char *output, size_t output_size)
{
    const agent_device_ops_t *dev = agent_device();
    if (!dev->location) {
        return watch_hal_write_error(output, output_size,
                                     "capability_unavailable",
                                     "location provider unavailable in current build",
                                     "watch.location", 0);
    }

    agent_location_t loc;
    memset(&loc, 0, sizeof(loc));
    int rc = dev->location(&loc);
    if (rc == -ENODEV) {
        return watch_hal_write_error(output, output_size,
                                     "capability_unavailable",
                                     "gnss topic not available",
                                     "watch.location", 0);
    }
    if (rc != 0) {
        return watch_hal_write_error(output, output_size,
                                     "adapter_error",
                                     "no gnss fix",
                                     "watch.location", 1);
    }

    cJSON *payload = cJSON_CreateObject();
    if (!payload) {
        return watch_hal_write_error(output, output_size,
                                     "internal_error", "OOM",
                                     "watch.location", 1);
    }
    cJSON_AddNumberToObject(payload, "latitude", loc.latitude);
    cJSON_AddNumberToObject(payload, "longitude", loc.longitude);
    cJSON_AddNumberToObject(payload, "altitude", loc.altitude);
    cJSON_AddNumberToObject(payload, "ground_speed", loc.ground_speed);
    cJSON_AddNumberToObject(payload, "course", loc.course);
    cJSON_AddNumberToObject(payload, "satellites_used", loc.satellites_used);
    cJSON_AddNumberToObject(payload, "timestamp", (double)loc.timestamp_us);
    cJSON_AddStringToObject(payload, "source",
                            dev->name ? dev->name : "device");
    return write_tool_payload(output, output_size, payload);
}

static int watch_sensor_read(const char *input_json,
                             char *output,
                             size_t output_size)
{
    cJSON *root = cJSON_Parse(input_json ? input_json : "{}");
    cJSON *sensor = root ? cJSON_GetObjectItem(root, "sensor") : NULL;
    if (!cJSON_IsString(sensor) || !sensor->valuestring[0]) {
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     "invalid_request",
                                     "missing sensor name",
                                     "watch.sensor", 0);
    }

    const char *name = sensor->valuestring;
    agent_sensor_t kind;
    if (strcmp(name, "accel") == 0) {
        kind = AGENT_SENSOR_ACCEL;
    } else if (strcmp(name, "gyro") == 0) {
        kind = AGENT_SENSOR_GYRO;
    } else if (strcmp(name, "baro") == 0) {
        kind = AGENT_SENSOR_BARO;
    } else if (strcmp(name, "compass") == 0) {
        kind = AGENT_SENSOR_MAG;
    } else {
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     "unsupported",
                                     "unknown sensor name",
                                     "watch.sensor", 0);
    }

    const agent_device_ops_t *dev = agent_device();
    if (!dev->sensor_read) {
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     "capability_unavailable",
                                     "sensors not available in current build",
                                     "watch.sensor", 0);
    }

    agent_sensor_sample_t smp;
    int rc = dev->sensor_read(kind, &smp);
    if (rc != 0) {
        char msg[64];
        snprintf(msg, sizeof(msg), rc == -ENODEV ? "%s sensor not available"
                                                 : "%s read failed", name);
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     rc == -ENODEV ? "capability_unavailable"
                                                   : "adapter_error",
                                     msg, "watch.sensor", rc != -ENODEV);
    }

    cJSON *payload = cJSON_CreateObject();
    if (!payload) {
        cJSON_Delete(root);
        return watch_hal_write_error(output, output_size,
                                     "internal_error", "OOM",
                                     "watch.sensor", 1);
    }
    cJSON_AddStringToObject(payload, "sensor", name);
    if (kind == AGENT_SENSOR_BARO) {
        cJSON_AddNumberToObject(payload, "pressure", smp.pressure);
        cJSON_AddNumberToObject(payload, "temperature", smp.temperature);
    } else {
        cJSON_AddNumberToObject(payload, "x", smp.v[0]);
        cJSON_AddNumberToObject(payload, "y", smp.v[1]);
        cJSON_AddNumberToObject(payload, "z", smp.v[2]);
    }
    cJSON_AddNumberToObject(payload, "timestamp", (double)smp.timestamp_us);

    cJSON_Delete(root);
    return write_tool_payload(output, output_size, payload);
}

static int watch_connectivity_get_status_entry(const char *input_json,
                                               char *output,
                                               size_t output_size)
{
    (void)input_json;
    return watch_connectivity_get_status(output, output_size);
}

static int watch_sensor_get_status_entry(const char *input_json,
                                         char *output,
                                         size_t output_size)
{
    (void)input_json;
    return watch_sensor_get_status(output, output_size);
}

static int watch_health_get_status_entry(const char *input_json,
                                         char *output,
                                         size_t output_size)
{
    (void)input_json;
    return watch_health_get_status(output, output_size);
}

static int watch_fitness_get_steps(const char *input_json,
                                   char *output,
                                   size_t output_size)
{
    return wrap_health_tool("watch.fitness", input_json,
                            tool_get_steps_execute, output, output_size);
}

static int watch_fitness_get_heart_rate(const char *input_json,
                                        char *output,
                                        size_t output_size)
{
    return wrap_health_tool("watch.fitness", input_json,
                            tool_get_heartrate_execute, output, output_size);
}

static int watch_location_get_last_entry(const char *input_json,
                                         char *output,
                                         size_t output_size)
{
    (void)input_json;
    return watch_location_get_last(output, output_size);
}

static const watch_hal_dispatch_entry_t s_p1_dispatch[] = {
    { "watch.connectivity.get_status", watch_connectivity_get_status_entry },
    { "watch.sensor.get_status", watch_sensor_get_status_entry },
    { "watch.sensor.read", watch_sensor_read },
    { "watch.health.get_status", watch_health_get_status_entry },
    { "watch.fitness.get_steps", watch_fitness_get_steps },
    { "watch.fitness.get_heart_rate", watch_fitness_get_heart_rate },
    { "watch.location.get_last", watch_location_get_last_entry },
};

int watch_hal_p1_execute(const char *name,
                         const char *input_json,
                         char *output,
                         size_t output_size)
{
    return watch_hal_dispatch(s_p1_dispatch,
                              sizeof(s_p1_dispatch) / sizeof(s_p1_dispatch[0]),
                              name, input_json, output, output_size);
}
