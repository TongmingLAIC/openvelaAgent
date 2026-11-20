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

/* Static plugins.
 *
 * A plugin is one const agent_plugin_t, defined with AGENT_PLUGIN(). The
 * build lists the enabled plugins in a generated agent_plugins_gen.c (see
 * cmake/agent_plugins.cmake), so no linker sections or constructors are
 * involved and disabled plugins are not compiled at all.
 *
 * Lifecycle, driven by agent_plugins_*() in the core:
 *   init   all plugins, ascending order; register tools, channels,
 *          device services and CLI commands through the host
 *   start  once the plugin's `needs` are met (e.g. network up)
 *   stop   all started plugins, descending order */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AGENT_PLUGIN_API_VERSION 1

/* Conditions a plugin waits for before start(). */
#define AGENT_NEED_NETWORK (1u << 0)
#define AGENT_NEED_STORAGE (1u << 1)

/* Conventional order bands: platform services first, channels last. */
#define AGENT_ORDER_PLATFORM 100
#define AGENT_ORDER_SERVICE  200
#define AGENT_ORDER_TOOLS    300
#define AGENT_ORDER_CHANNEL  400

struct agent_host_s;

typedef struct {
    const char* name;
    uint16_t    api_version;
    int16_t     order;
    uint32_t    needs;
    int  (*init)(const struct agent_host_s* host);
    int  (*start)(void);
    void (*stop)(void);
} agent_plugin_t;

#define AGENT_PLUGIN(sym, ...) \
    const agent_plugin_t agent_plugin_##sym = { \
        .name = #sym, .api_version = AGENT_PLUGIN_API_VERSION, __VA_ARGS__ }

/* Defined in the generated agent_plugins_gen.c. */
extern const agent_plugin_t* const g_agent_plugins[];
extern const unsigned int g_agent_plugin_count;

/* Core side (agent_plugins.c). Each returns the number of plugins that
 * failed; a failing plugin is logged and skipped, the others continue. */
int  agent_plugins_init(const struct agent_host_s* host);
int  agent_plugins_start(uint32_t ready);  /* starts plugins whose needs ⊆ ready */
void agent_plugins_stop(void);
bool agent_plugin_enabled(const char* name);

#ifdef __cplusplus
}
#endif
