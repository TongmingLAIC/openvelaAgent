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

/* What the core offers plugins. Plugins use only this table (plus
 * agent_os and their own platform headers), so the boundary between the
 * portable core and a plugin stays explicit. */

#include "agent_device.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Delivers an agent reply to the channel's user. chat_id is the id the
 * channel passed to push_inbound. */
typedef int (*agent_channel_send_fn)(const char* chat_id, const char* text,
                                     void* user);

typedef struct {
    const char* name;           /* e.g. "weixin"; matches agent_msg_t.channel */
    agent_channel_send_fn send;
    void* user;
} agent_channel_t;

typedef int (*agent_tool_exec_fn)(const char* input_json, char* output,
                                  size_t output_size);
typedef char* (*agent_tool_list_fn)(void);
typedef int (*agent_tool_dispatch_fn)(const char* name, const char* input_json,
                                      char* output, size_t output_size);

typedef void (*agent_command_fn)(int argc, char** argv);

typedef struct agent_host_s {
    unsigned api_version;
    const char* data_dir;       /* persistent storage root */

    /* Messages from users into the agent. */
    int (*push_inbound)(const char* channel, const char* chat_id,
                        const char* text);
    int (*register_channel)(const agent_channel_t* channel);

    /* Tools: one static tool, or a provider with its own list/dispatch. */
    int (*register_tool)(const char* name, const char* description,
                         const char* input_schema_json,
                         agent_tool_exec_fn execute);
    int (*register_tool_provider)(const char* name, agent_tool_list_fn list,
                                  agent_tool_dispatch_fn execute);
    void (*tools_changed)(void);

    /* Device services; a later registration fills only the operations the
     * earlier ones left NULL. */
    int (*register_device)(const agent_device_ops_t* ops);

    int (*config_get)(const char* key, char* value, size_t size);
    int (*config_set)(const char* key, const char* value);

    /* CLI command, available on every channel that runs commands. */
    int (*register_command)(const char* name, const char* help,
                            agent_command_fn fn);
} agent_host_t;

/* Core side: the host table handed to plugins, and lookups used by the
 * core's own dispatchers. */
const agent_host_t* agent_host(void);
const agent_channel_t* agent_channel_find(const char* name);
int  agent_command_run(int argc, char** argv);   /* 0 if found */
void agent_command_help(void);

#ifdef __cplusplus
}
#endif
