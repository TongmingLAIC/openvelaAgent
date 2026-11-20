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

/* Remote MCP client with the watch_agent API, on the proto_adapter component.
 *
 * The protocol work (initialize, tools/list, tools/call) is the
 * component's. This file keeps the server list for status output and
 * caches the discovered tool list, because tool_registry asks for it on
 * every rebuild and discovery is a network round trip per server. */

#include "tools/mcp_client.h"
#include "infra/agent_transport.h"
#include "tools/tool_registry.h"
#include "agent_compat.h"

#include "cJSON.h"
#include "proto_adapter/proto_adapter.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

static const char* TAG = "mcp_client";

#define MCP_RESULT_BUF_SIZE 8192

typedef struct {
    char name[64];
    char url[256];
    bool initialized;
    int  tools;
} server_info_t;

static pthread_mutex_t s_mtx = PTHREAD_MUTEX_INITIALIZER;
static server_info_t s_servers[MCP_CLIENT_MAX_SERVERS];
static int s_server_count;
static char* s_tools_json;
static int s_tool_count;
static bool s_inited;

int mcp_client_init(void)
{
    pthread_mutex_lock(&s_mtx);
    if (s_inited) {
        pthread_mutex_unlock(&s_mtx);
        return OK;
    }
    if (agent_proto_client_init() != 0) {
        pthread_mutex_unlock(&s_mtx);
        syslog(LOG_ERR, "[%s] proto_adapter init failed\n", TAG);
        return ERROR;
    }
    s_server_count = 0;
    s_tool_count = 0;
    s_inited = true;
    pthread_mutex_unlock(&s_mtx);

    tool_registry_register_provider("mcp_client", mcp_client_get_tools_json,
                                    mcp_client_execute);
    syslog(LOG_INFO, "[%s] MCP client initialized\n", TAG);
    return OK;
}

int mcp_client_add_server(const char* name, const char* url,
                          const char* token)
{
    if (!name || !url || !name[0] || !url[0]) {
        return ERROR;
    }

    pthread_mutex_lock(&s_mtx);
    if (s_server_count >= MCP_CLIENT_MAX_SERVERS) {
        syslog(LOG_ERR, "[%s] Max servers reached (%d)\n", TAG,
               MCP_CLIENT_MAX_SERVERS);
        pthread_mutex_unlock(&s_mtx);
        return ERROR;
    }
    for (int i = 0; i < s_server_count; i++) {
        if (strcmp(s_servers[i].name, name) == 0) {
            syslog(LOG_WARNING, "[%s] Server '%s' already exists\n", TAG,
                   name);
            pthread_mutex_unlock(&s_mtx);
            return ERROR;
        }
    }

    proto_endpoint_t ep;
    memset(&ep, 0, sizeof(ep));
    ep.kind = PROTO_MCP;
    snprintf(ep.name, sizeof(ep.name), "%s", name);
    snprintf(ep.endpoint, sizeof(ep.endpoint), "%s", url);
    snprintf(ep.token, sizeof(ep.token), "%s", token ? token : "");
    if (proto_adapter_add(&ep) != 0) {
        syslog(LOG_ERR, "[%s] Invalid URL: %s\n", TAG, url);
        pthread_mutex_unlock(&s_mtx);
        return ERROR;
    }

    server_info_t* srv = &s_servers[s_server_count++];
    memset(srv, 0, sizeof(*srv));
    snprintf(srv->name, sizeof(srv->name), "%s", name);
    snprintf(srv->url, sizeof(srv->url), "%s", url);
    pthread_mutex_unlock(&s_mtx);

    syslog(LOG_INFO, "[%s] Added server '%s' -> %s\n", TAG, name, url);
    return OK;
}

/* Drops cached tools whose name starts with "<server>." and recounts. */
static void drop_server_tools_locked(const char* server)
{
    if (!s_tools_json) {
        return;
    }
    cJSON* arr = cJSON_Parse(s_tools_json);
    free(s_tools_json);
    s_tools_json = NULL;
    s_tool_count = 0;
    if (!arr) {
        return;
    }

    size_t plen = strlen(server);
    int n = cJSON_GetArraySize(arr);
    for (int i = n - 1; i >= 0; i--) {
        cJSON* nm = cJSON_GetObjectItem(cJSON_GetArrayItem(arr, i), "name");
        if (cJSON_IsString(nm) && strncmp(nm->valuestring, server, plen) == 0
            && nm->valuestring[plen] == '.') {
            cJSON_DeleteItemFromArray(arr, i);
        }
    }
    s_tool_count = cJSON_GetArraySize(arr);
    if (s_tool_count > 0) {
        s_tools_json = cJSON_PrintUnformatted(arr);
    }
    cJSON_Delete(arr);
}

int mcp_client_remove_server(const char* name)
{
    if (!name) {
        return ERROR;
    }

    pthread_mutex_lock(&s_mtx);
    int idx = -1;
    for (int i = 0; i < s_server_count; i++) {
        if (strcmp(s_servers[i].name, name) == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        pthread_mutex_unlock(&s_mtx);
        return ERROR;
    }

    proto_adapter_remove(name);
    for (int i = idx; i < s_server_count - 1; i++) {
        s_servers[i] = s_servers[i + 1];
    }
    s_server_count--;
    drop_server_tools_locked(name);
    pthread_mutex_unlock(&s_mtx);

    tool_registry_invalidate();
    syslog(LOG_INFO, "[%s] Removed server '%s'\n", TAG, name);
    return OK;
}

int mcp_client_discover(void)
{
    /* Network calls run unlocked; proto_adapter has its own lock. */
    char* json = proto_adapter_discover_tools();
    cJSON* arr = json ? cJSON_Parse(json) : NULL;

    pthread_mutex_lock(&s_mtx);
    free(s_tools_json);
    s_tools_json = NULL;
    s_tool_count = 0;

    for (int i = 0; i < s_server_count; i++) {
        s_servers[i].tools = 0;
    }

    if (arr && cJSON_IsArray(arr)) {
        /* Cap to the same limit watch_agent used so prompts stay bounded. */
        while (cJSON_GetArraySize(arr) > MCP_CLIENT_MAX_TOOLS) {
            cJSON_DeleteItemFromArray(arr, cJSON_GetArraySize(arr) - 1);
        }
        s_tool_count = cJSON_GetArraySize(arr);

        cJSON* t;
        cJSON_ArrayForEach(t, arr) {
            cJSON* nm = cJSON_GetObjectItem(t, "name");
            if (!cJSON_IsString(nm)) {
                continue;
            }
            for (int i = 0; i < s_server_count; i++) {
                size_t plen = strlen(s_servers[i].name);
                if (strncmp(nm->valuestring, s_servers[i].name, plen) == 0
                    && nm->valuestring[plen] == '.') {
                    s_servers[i].tools++;
                }
            }
        }
        if (s_tool_count > 0) {
            s_tools_json = cJSON_PrintUnformatted(arr);
        }
    }

    for (int i = 0; i < s_server_count; i++) {
        s_servers[i].initialized = s_servers[i].tools > 0;
    }
    int total = s_tool_count;
    pthread_mutex_unlock(&s_mtx);

    cJSON_Delete(arr);
    free(json);

    tool_registry_invalidate();
    syslog(LOG_INFO, "[%s] Discovery complete: %d tools\n", TAG, total);
    return total;
}

static bool owns_tool_locked(const char* name)
{
    if (!s_tools_json) {
        return false;
    }
    /* Exact quoted match against the cached JSON avoids a parse per call. */
    size_t n = strlen(name);
    const char* p = s_tools_json;
    while ((p = strstr(p, name)) != NULL) {
        if (p > s_tools_json && p[-1] == '"' && p[n] == '"') {
            return true;
        }
        p += n;
    }
    return false;
}

int mcp_client_execute(const char* name, const char* input_json,
                       char* output, size_t output_size)
{
    if (!name || !output || output_size == 0) {
        return ERROR;
    }

    pthread_mutex_lock(&s_mtx);
    bool owned = owns_tool_locked(name);
    pthread_mutex_unlock(&s_mtx);
    if (!owned) {
        return ERROR;
    }

    char* buf = malloc(MCP_RESULT_BUF_SIZE);
    if (!buf) {
        return ERROR;
    }
    buf[0] = '\0';

    if (proto_adapter_invoke(name, input_json ? input_json : "{}", buf,
                             MCP_RESULT_BUF_SIZE) != 0) {
        snprintf(output, output_size,
                 "{\"error\":\"MCP remote call failed\"}");
        free(buf);
        return ERROR;
    }

    /* Callers expect content[0].text, else the whole result. */
    cJSON* result = cJSON_Parse(buf);
    const char* text = NULL;
    if (result) {
        cJSON* content = cJSON_GetObjectItem(result, "content");
        cJSON* first = cJSON_IsArray(content)
                           ? cJSON_GetArrayItem(content, 0) : NULL;
        cJSON* t = first ? cJSON_GetObjectItem(first, "text") : NULL;
        if (cJSON_IsString(t)) {
            text = t->valuestring;
        }
    }
    snprintf(output, output_size, "%s", text ? text : buf);
    cJSON_Delete(result);
    free(buf);
    return OK;
}

char* mcp_client_get_tools_json(void)
{
    pthread_mutex_lock(&s_mtx);
    char* copy = s_tools_json ? strdup(s_tools_json) : NULL;
    pthread_mutex_unlock(&s_mtx);
    return copy;
}

int mcp_client_server_count(void)
{
    pthread_mutex_lock(&s_mtx);
    int n = s_server_count;
    pthread_mutex_unlock(&s_mtx);
    return n;
}

char* mcp_client_status_json(void)
{
    cJSON* root = cJSON_CreateObject();
    if (!root) {
        return NULL;
    }

    pthread_mutex_lock(&s_mtx);
    cJSON_AddNumberToObject(root, "server_count", s_server_count);
    cJSON_AddNumberToObject(root, "tool_count", s_tool_count);
    cJSON* servers = cJSON_AddArrayToObject(root, "servers");
    for (int i = 0; servers && i < s_server_count; i++) {
        cJSON* s = cJSON_CreateObject();
        if (!s) {
            continue;
        }
        cJSON_AddStringToObject(s, "name", s_servers[i].name);
        cJSON_AddStringToObject(s, "url", s_servers[i].url);
        cJSON_AddBoolToObject(s, "initialized", s_servers[i].initialized);
        cJSON_AddNumberToObject(s, "tools", s_servers[i].tools);
        cJSON_AddItemToArray(servers, s);
    }
    pthread_mutex_unlock(&s_mtx);

    char* json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

void mcp_client_cleanup(void)
{
    pthread_mutex_lock(&s_mtx);
    for (int i = 0; i < s_server_count; i++) {
        proto_adapter_remove(s_servers[i].name);
    }
    s_server_count = 0;
    free(s_tools_json);
    s_tools_json = NULL;
    s_tool_count = 0;
    pthread_mutex_unlock(&s_mtx);
}
