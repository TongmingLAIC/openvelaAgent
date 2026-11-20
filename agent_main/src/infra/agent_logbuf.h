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
 * agent_logbuf.h — Ring buffer for agent logs (accessed by /api/logs)
 */

#pragma once

#include "cJSON.h"

/** Initialize the log ring buffer */
void agent_logbuf_init(void);

/** Push a formatted log line into the ring buffer */
void agent_logbuf_push(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/** Dump all buffered logs as a cJSON array (caller must cJSON_Delete) */
cJSON *agent_logbuf_dump(void);
