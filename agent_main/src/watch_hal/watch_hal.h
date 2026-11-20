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

#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*watch_hal_exec_fn_t)(const char *input_json,
                                   char *output,
                                   size_t output_size);

typedef struct {
    const char *name;
    watch_hal_exec_fn_t execute;
} watch_hal_dispatch_entry_t;

static inline int watch_hal_dispatch(const watch_hal_dispatch_entry_t *entries,
                                     size_t count,
                                     const char *name,
                                     const char *input_json,
                                     char *output,
                                     size_t output_size)
{
    if (!name || !output || output_size == 0) {
        return ERROR;
    }

    for (size_t i = 0; i < count; i++) {
        if (strcmp(entries[i].name, name) == 0) {
            return entries[i].execute(input_json, output, output_size);
        }
    }

    return ERROR;
}

int watch_hal_init(void);
void watch_hal_deinit(void);
char *watch_hal_get_tools_json(void);
const char *watch_hal_get_tool_risk(const char *name);
int watch_hal_execute(const char *name,
                      const char *input_json,
                      char *output,
                      size_t output_size);

int watch_hal_p0_execute(const char *name,
                         const char *input_json,
                         char *output,
                         size_t output_size);

int watch_hal_p1_execute(const char *name,
                         const char *input_json,
                         char *output,
                         size_t output_size);

int watch_hal_p2_execute(const char *name,
                         const char *input_json,
                         char *output,
                         size_t output_size);

/* Audit logging (P2 security domain) */
void watch_hal_audit_record(const char *tool,
                            const char *app_id,
                            const char *transport,
                            const char *result_code,
                            int duration_ms);

#ifdef __cplusplus
}
#endif
