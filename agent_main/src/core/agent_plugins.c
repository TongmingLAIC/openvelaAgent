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

/* Host table for plugins, the registries behind it, and the plugin
 * lifecycle. */

#include "agent_host.h"
#include "agent_plugin.h"
#include "agent_compat.h"
#include "agent_config.h"
#include "core/message_bus.h"
#include "infra/config_store.h"
#include "tools/tool_registry.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

static const char* TAG = "plugins";

#define MAX_CHANNELS 16
#define MAX_COMMANDS 64

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;

/* ── Channels ────────────────────────────────────────────────── */

static agent_channel_t s_channels[MAX_CHANNELS];
static int s_channel_count;

static int host_register_channel(const agent_channel_t* ch)
{
    if (!ch || !ch->name || !ch->send) {
        return -EINVAL;
    }
    pthread_mutex_lock(&s_lock);
    int i;
    for (i = 0; i < s_channel_count; i++) {
        if (strcmp(s_channels[i].name, ch->name) == 0) {
            break;
        }
    }
    if (i == MAX_CHANNELS) {
        pthread_mutex_unlock(&s_lock);
        return -ENOSPC;
    }
    s_channels[i] = *ch;
    if (i == s_channel_count) {
        s_channel_count++;
    }
    pthread_mutex_unlock(&s_lock);
    return 0;
}

const agent_channel_t* agent_channel_find(const char* name)
{
    const agent_channel_t* found = NULL;
    pthread_mutex_lock(&s_lock);
    for (int i = 0; name && i < s_channel_count; i++) {
        if (strcmp(s_channels[i].name, name) == 0) {
            found = &s_channels[i];
            break;
        }
    }
    pthread_mutex_unlock(&s_lock);
    return found;
}

/* ── Commands ────────────────────────────────────────────────── */

typedef struct {
    const char* name;
    const char* help;
    agent_command_fn fn;
} command_t;

static command_t s_commands[MAX_COMMANDS];
static int s_command_count;

static int host_register_command(const char* name, const char* help,
                                 agent_command_fn fn)
{
    if (!name || !fn) {
        return -EINVAL;
    }
    pthread_mutex_lock(&s_lock);
    int i;
    for (i = 0; i < s_command_count; i++) {
        if (strcmp(s_commands[i].name, name) == 0) {
            break;
        }
    }
    if (i == MAX_COMMANDS) {
        pthread_mutex_unlock(&s_lock);
        return -ENOSPC;
    }
    s_commands[i] = (command_t){ name, help, fn };
    if (i == s_command_count) {
        s_command_count++;
    }
    pthread_mutex_unlock(&s_lock);
    return 0;
}

int agent_command_run(int argc, char** argv)
{
    if (argc < 1) {
        return -EINVAL;
    }
    agent_command_fn fn = NULL;
    pthread_mutex_lock(&s_lock);
    for (int i = 0; i < s_command_count; i++) {
        if (strcmp(s_commands[i].name, argv[0]) == 0) {
            fn = s_commands[i].fn;
            break;
        }
    }
    pthread_mutex_unlock(&s_lock);
    if (!fn) {
        return -ENOENT;
    }
    fn(argc, argv);
    return 0;
}

void agent_command_help(void)
{
    pthread_mutex_lock(&s_lock);
    for (int i = 0; i < s_command_count; i++) {
        printf("  %-22s - %s\n", s_commands[i].name,
               s_commands[i].help ? s_commands[i].help : "");
    }
    pthread_mutex_unlock(&s_lock);
}

/* ── Device services ─────────────────────────────────────────── */

static agent_device_ops_t s_device;

#define MERGE(f) \
    if (!s_device.f && ops->f) { \
        s_device.f = ops->f; \
    }

static int host_register_device(const agent_device_ops_t* ops)
{
    if (!ops) {
        return -EINVAL;
    }
    pthread_mutex_lock(&s_lock);
    if (!s_device.name) {
        s_device.name = ops->name;
    }
    MERGE(battery);
    MERGE(wear_state);
    MERGE(screen_state);
    MERGE(heart_rate);
    MERGE(steps);
    MERGE(stress);
    MERGE(vibrate);
    MERGE(location);
    MERGE(sensor_read);
    MERGE(sensor_present);
    MERGE(camera_capture);
    MERGE(media);
    MERGE(audio);
    MERGE(audio_preproc);
    MERGE(app_launch);
    MERGE(app_home);
    pthread_mutex_unlock(&s_lock);
    syslog(LOG_INFO, "[%s] device services from %s\n", TAG,
           ops->name ? ops->name : "?");
    return 0;
}

const agent_device_ops_t* agent_device(void)
{
    return &s_device;
}

/* ── Remaining host operations ───────────────────────────────── */

static int host_push_inbound(const char* channel, const char* chat_id,
                             const char* text)
{
    if (!channel || !text) {
        return -EINVAL;
    }
    agent_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    snprintf(msg.channel, sizeof(msg.channel), "%s", channel);
    snprintf(msg.chat_id, sizeof(msg.chat_id), "%s", chat_id ? chat_id : "");
    msg.content = strdup(text);
    if (!msg.content) {
        return -ENOMEM;
    }
    if (message_bus_push_inbound(&msg) != OK) {
        free(msg.content);
        return -EAGAIN;
    }
    return 0;
}

static int host_register_tool(const char* name, const char* description,
                              const char* schema, agent_tool_exec_fn execute)
{
    agent_tool_t t = {
        .name = name,
        .description = description,
        .input_schema_json = schema ? schema : TOOL_NO_PARAMS,
        .execute = execute,
    };
    return tool_registry_add(&t) == OK ? 0 : -ENOSPC;
}

static int host_register_provider(const char* name, agent_tool_list_fn list,
                                  agent_tool_dispatch_fn execute)
{
    return tool_registry_register_provider(name, list, execute) == OK
        ? 0 : -ENOSPC;
}

static int host_config_get(const char* key, char* value, size_t size)
{
    return claw_config_get(key, value, size) == OK ? 0 : -ENOENT;
}

static int host_config_set(const char* key, const char* value)
{
    return claw_config_set(key, value) == OK ? 0 : -EIO;
}

static const agent_host_t s_host = {
    .api_version = AGENT_PLUGIN_API_VERSION,
    .data_dir = AGENT_DATA_DIR,
    .push_inbound = host_push_inbound,
    .register_channel = host_register_channel,
    .register_tool = host_register_tool,
    .register_tool_provider = host_register_provider,
    .tools_changed = tool_registry_invalidate,
    .register_device = host_register_device,
    .config_get = host_config_get,
    .config_set = host_config_set,
    .register_command = host_register_command,
};

const agent_host_t* agent_host(void)
{
    return &s_host;
}

/* ── Lifecycle ───────────────────────────────────────────────── */

/* Bit i set = plugin i initialized / started. */
static uint64_t s_inited;
static uint64_t s_started;

static int by_order(const void* a, const void* b)
{
    int oa = g_agent_plugins[*(const unsigned*)a]->order;
    int ob = g_agent_plugins[*(const unsigned*)b]->order;
    return (oa > ob) - (oa < ob);
}

/* Plugin indices sorted by order (stable for equal order is not needed:
 * equal-order plugins must not depend on each other). */
static unsigned s_sorted[64];

int agent_plugins_init(const agent_host_t* host)
{
    unsigned n = g_agent_plugin_count < 64 ? g_agent_plugin_count : 64;
    for (unsigned i = 0; i < n; i++) {
        s_sorted[i] = i;
    }
    qsort(s_sorted, n, sizeof(s_sorted[0]), by_order);

    int failed = 0;
    s_inited = s_started = 0;
    for (unsigned k = 0; k < n; k++) {
        unsigned i = s_sorted[k];
        const agent_plugin_t* p = g_agent_plugins[i];
        if (p->api_version != AGENT_PLUGIN_API_VERSION) {
            syslog(LOG_ERR, "[%s] %s: API %u, core has %u; skipped\n", TAG,
                   p->name, p->api_version, AGENT_PLUGIN_API_VERSION);
            failed++;
            continue;
        }
        int rc = p->init ? p->init(host) : 0;
        if (rc != 0) {
            syslog(LOG_ERR, "[%s] %s init failed: %d\n", TAG, p->name, rc);
            failed++;
            continue;
        }
        s_inited |= 1ull << i;
        syslog(LOG_INFO, "[%s] %s initialized\n", TAG, p->name);
    }
    return failed;
}

int agent_plugins_start(uint32_t ready)
{
    unsigned n = g_agent_plugin_count < 64 ? g_agent_plugin_count : 64;
    int failed = 0;
    for (unsigned k = 0; k < n; k++) {
        unsigned i = s_sorted[k];
        const agent_plugin_t* p = g_agent_plugins[i];
        uint64_t bit = 1ull << i;
        if (!(s_inited & bit) || (s_started & bit)
            || (p->needs & ~ready) != 0) {
            continue;
        }
        int rc = p->start ? p->start() : 0;
        if (rc != 0) {
            syslog(LOG_ERR, "[%s] %s start failed: %d\n", TAG, p->name, rc);
            failed++;
            continue;
        }
        s_started |= bit;
        syslog(LOG_INFO, "[%s] %s started\n", TAG, p->name);
    }
    return failed;
}

void agent_plugins_stop(void)
{
    unsigned n = g_agent_plugin_count < 64 ? g_agent_plugin_count : 64;
    for (unsigned k = n; k-- > 0;) {
        unsigned i = s_sorted[k];
        if ((s_started & (1ull << i)) && g_agent_plugins[i]->stop) {
            g_agent_plugins[i]->stop();
        }
    }
    s_started = 0;
}

bool agent_plugin_enabled(const char* name)
{
    for (unsigned i = 0; name && i < g_agent_plugin_count; i++) {
        if (strcmp(g_agent_plugins[i]->name, name) == 0) {
            return true;
        }
    }
    return false;
}
