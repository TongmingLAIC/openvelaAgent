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

#pragma once

#include "agent_compat.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline int watch_hal_write_error(char *output,
                                        size_t output_size,
                                        const char *code,
                                        const char *message,
                                        const char *domain,
                                        int retryable)
{
    if (!output || output_size == 0) {
        return ERROR;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        snprintf(output, output_size,
                 "{\"ok\":false,\"code\":\"internal_error\",\"message\":\"OOM\",\"domain\":\"%s\",\"retryable\":false}",
                 domain ? domain : "watch");
        return ERROR;
    }

    cJSON_AddBoolToObject(root, "ok", 0);
    cJSON_AddStringToObject(root, "code", code ? code : "internal_error");
    cJSON_AddStringToObject(root, "message", message ? message : "error");
    cJSON_AddStringToObject(root, "domain", domain ? domain : "watch");
    cJSON_AddBoolToObject(root, "retryable", retryable != 0);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) {
        snprintf(output, output_size,
                 "{\"ok\":false,\"code\":\"internal_error\",\"message\":\"OOM\",\"domain\":\"%s\",\"retryable\":false}",
                 domain ? domain : "watch");
        return ERROR;
    }

    strncpy(output, json, output_size - 1);
    output[output_size - 1] = '\0';
    free(json);
    return ERROR;
}

static inline int watch_hal_write_ok_json(char *output,
                                          size_t output_size,
                                          cJSON *payload)
{
    if (!output || output_size == 0) {
        cJSON_Delete(payload);
        return ERROR;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        cJSON_Delete(payload);
        return watch_hal_write_error(output, output_size,
                                     "internal_error", "OOM", "watch", 0);
    }
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddItemToObject(root, "data",
                          payload ? payload : cJSON_CreateObject());

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) {
        return watch_hal_write_error(output, output_size,
                                     "internal_error", "OOM", "watch", 0);
    }
    strncpy(output, json, output_size - 1);
    output[output_size - 1] = '\0';
    free(json);
    return OK;
}
