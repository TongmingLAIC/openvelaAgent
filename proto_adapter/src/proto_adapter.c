/****************************************************************************
 * apps/frameworks/agent/proto_adapter/src/proto_adapter.c
 *
 * proto_adapter facade: endpoint registry + protocol dispatch.
 *
 * Collapses MCP and A2A client operations behind discover/invoke/health.
 * invoke() routing: if name is "endpoint.tool", the prefix selects the
 * endpoint; otherwise the first endpoint whose discovered tool set owns
 * the name is used (MCP names are already server-prefixed at discovery).
 *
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
 *
 ****************************************************************************/

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* for strdup on strict libc */

/****************************************************************************
 * Included Files
 ****************************************************************************/

#endif
#include "proto_adapter_internal.h"

#include "cJSON.h"

#include <stdlib.h>
#include <string.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#define TAG "proto_adapter"

/****************************************************************************
 * Private Data
 ****************************************************************************/

static proto_adapter_state_t g_state =
{
  .lock = AGENT_OS_MUTEX_INITIALIZER,
};

/****************************************************************************
 * Public Functions
 ****************************************************************************/

proto_adapter_state_t *proto_adapter_state(void)
{
  return &g_state;
}

bool proto_mcp_version_supported(const char *version)
{
  static const char *const known[] =
  {
    "2025-11-25",
    "2025-06-18",
    "2025-03-26",
    "2024-11-05",
  };

  if (!version)
    {
      return false;
    }

  for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++)
    {
      if (strcmp(version, known[i]) == 0)
        {
          return true;
        }
    }

  return false;
}

int proto_split_host_port(const char *endpoint, char *host, size_t host_sz,
                          char *port, size_t port_sz, bool *use_tls)
{
  if (!endpoint || !host || !port)
    {
      return -1;
    }

  bool tls = true;
  if (strncmp(endpoint, "https://", 8) == 0)
    {
      endpoint += 8;
    }
  else if (strncmp(endpoint, "http://", 7) == 0)
    {
      endpoint += 7;
      tls = false;
    }

  if (use_tls)
    {
      *use_tls = tls;
    }

  const char *colon = strrchr(endpoint, ':');
  if (!colon)
    {
      strncpy(host, endpoint, host_sz - 1);
      host[host_sz - 1] = '\0';
      strncpy(port, tls ? "443" : "80", port_sz - 1);
      port[port_sz - 1] = '\0';
      return 0;
    }

  size_t hlen = (size_t)(colon - endpoint);
  if (hlen >= host_sz)
    {
      hlen = host_sz - 1;
    }

  memcpy(host, endpoint, hlen);
  host[hlen] = '\0';
  strncpy(port, colon + 1, port_sz - 1);
  port[port_sz - 1] = '\0';
  return 0;
}

int proto_adapter_init(const proto_transport_t *transport)
{
  if (!transport || !transport->request)
    {
      return -1;
    }

  agent_os_mutex_lock(&g_state.lock);
  memset(g_state.endpoints, 0, sizeof(g_state.endpoints));
  g_state.count = 0;
  g_state.transport = *transport;
  g_state.inited = true;
  agent_os_mutex_unlock(&g_state.lock);
  mcp_adapter_forget(NULL);
  return 0;
}

void proto_adapter_deinit(void)
{
  agent_os_mutex_lock(&g_state.lock);
  memset(g_state.endpoints, 0, sizeof(g_state.endpoints));
  g_state.count = 0;
  g_state.inited = false;
  agent_os_mutex_unlock(&g_state.lock);
  mcp_adapter_forget(NULL);
}

int proto_adapter_find(const char *name)
{
  if (!name)
    {
      return -1;
    }

  for (int i = 0; i < g_state.count; i++)
    {
      if (strcmp(g_state.endpoints[i].name, name) == 0)
        {
          return i;
        }
    }

  return -1;
}

int proto_adapter_add(const proto_endpoint_t *ep)
{
  if (!ep || ep->name[0] == '\0')
    {
      return -1;
    }

  if (ep->kind != PROTO_MCP && ep->kind != PROTO_A2A)
    {
      return -1;
    }

  agent_os_mutex_lock(&g_state.lock);
  if (g_state.count >= PROTO_ADAPTER_MAX_ENDPOINTS)
    {
      agent_os_mutex_unlock(&g_state.lock);
      syslog(LOG_ERR, "[%s] endpoint limit reached\n", TAG);
      return -1;
    }

  if (proto_adapter_find(ep->name) >= 0)
    {
      agent_os_mutex_unlock(&g_state.lock);
      syslog(LOG_WARNING, "[%s] endpoint '%s' exists\n", TAG, ep->name);
      return -1;
    }

  g_state.endpoints[g_state.count++] = *ep;
  agent_os_mutex_unlock(&g_state.lock);
  syslog(LOG_INFO, "[%s] added %s endpoint '%s'\n", TAG,
         ep->kind == PROTO_MCP ? "MCP" : "A2A", ep->name);
  return 0;
}

int proto_adapter_remove(const char *name)
{
  agent_os_mutex_lock(&g_state.lock);
  int idx = proto_adapter_find(name);
  if (idx < 0)
    {
      agent_os_mutex_unlock(&g_state.lock);
      return -1;
    }

  mcp_adapter_forget(name);
  if (idx < g_state.count - 1)
    {
      memmove(&g_state.endpoints[idx], &g_state.endpoints[idx + 1],
              (g_state.count - idx - 1) * sizeof(proto_endpoint_t));
    }

  g_state.count--;
  agent_os_mutex_unlock(&g_state.lock);
  return 0;
}

int proto_adapter_count(void)
{
  agent_os_mutex_lock(&g_state.lock);
  int n = g_state.count;
  agent_os_mutex_unlock(&g_state.lock);
  return n;
}

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static char *dispatch_discover(const proto_endpoint_t *ep,
                               const proto_transport_t *tr)
{
  if (ep->kind == PROTO_MCP)
    {
      return mcp_adapter_discover(ep, tr);
    }

  return a2a_adapter_discover(ep, tr);
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

char *proto_adapter_discover_tools(void)
{
  agent_os_mutex_lock(&g_state.lock);
  if (!g_state.inited)
    {
      agent_os_mutex_unlock(&g_state.lock);
      return NULL;
    }

  /* Snapshot endpoints + transport so we don't hold the lock across I/O. */

  int n = g_state.count;
  proto_endpoint_t eps[PROTO_ADAPTER_MAX_ENDPOINTS];
  memcpy(eps, g_state.endpoints, sizeof(eps));
  proto_transport_t tr = g_state.transport;
  agent_os_mutex_unlock(&g_state.lock);

  cJSON *all = cJSON_CreateArray();
  if (!all)
    {
      return NULL;
    }

  for (int i = 0; i < n; i++)
    {
      char *tools = dispatch_discover(&eps[i], &tr);
      if (!tools)
        {
          continue;
        }

      cJSON *arr = cJSON_Parse(tools);
      free(tools);
      if (cJSON_IsArray(arr))
        {
          cJSON *t = NULL;
          cJSON_ArrayForEach (t, arr)
            {
              cJSON_AddItemToArray(all, cJSON_Duplicate(t, true));
            }
        }

      cJSON_Delete(arr);
    }

  char *json = cJSON_PrintUnformatted(all);
  cJSON_Delete(all);
  return json;
}

int proto_adapter_invoke(const char *name, const char *args_json, char *out,
                         size_t out_size)
{
  if (!name || !out || out_size == 0)
    {
      return -1;
    }

  agent_os_mutex_lock(&g_state.lock);
  if (!g_state.inited)
    {
      agent_os_mutex_unlock(&g_state.lock);
      return -1;
    }

  /* Resolve endpoint: "endpoint.tool" prefix, else unique endpoint. */

  char ep_name[64] = "";
  const char *tool = name;
  const char *dot = strchr(name, '.');
  if (dot && (size_t)(dot - name) < sizeof(ep_name))
    {
      size_t plen = (size_t)(dot - name);
      memcpy(ep_name, name, plen);
      ep_name[plen] = '\0';
      tool = dot + 1;
    }

  int idx = -1;
  if (ep_name[0])
    {
      idx = proto_adapter_find(ep_name);
    }
  else if (g_state.count == 1)
    {
      idx = 0;
    }

  if (idx < 0)
    {
      agent_os_mutex_unlock(&g_state.lock);
      syslog(LOG_ERR, "[%s] cannot route invoke '%s'\n", TAG, name);
      return -1;
    }

  proto_endpoint_t ep = g_state.endpoints[idx];
  proto_transport_t tr = g_state.transport;
  agent_os_mutex_unlock(&g_state.lock);

  if (ep.kind == PROTO_MCP)
    {
      return mcp_adapter_invoke(&ep, &tr, tool, args_json, out, out_size);
    }

  return a2a_adapter_invoke(&ep, &tr, tool, args_json, out, out_size);
}

int proto_adapter_health(const char *name)
{
  agent_os_mutex_lock(&g_state.lock);
  int idx = proto_adapter_find(name);
  if (idx < 0 || !g_state.inited)
    {
      agent_os_mutex_unlock(&g_state.lock);
      return -1;
    }

  proto_endpoint_t ep = g_state.endpoints[idx];
  proto_transport_t tr = g_state.transport;
  agent_os_mutex_unlock(&g_state.lock);

  if (ep.kind == PROTO_MCP)
    {
      return mcp_adapter_health(&ep, &tr);
    }

  return a2a_adapter_health(&ep, &tr);
}

/****************************************************************************
 * Private Functions
 ****************************************************************************/

/* Copy out a registered MCP endpoint and the transport. 0 on success. */

static int mcp_lookup(const char *name, proto_endpoint_t *ep,
                      proto_transport_t *tr)
{
  agent_os_mutex_lock(&g_state.lock);
  int idx = g_state.inited ? proto_adapter_find(name) : -1;
  if (idx < 0 || g_state.endpoints[idx].kind != PROTO_MCP)
    {
      agent_os_mutex_unlock(&g_state.lock);
      return -1;
    }

  *ep = g_state.endpoints[idx];
  *tr = g_state.transport;
  agent_os_mutex_unlock(&g_state.lock);
  return 0;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

char *proto_adapter_list_resources(const char *name)
{
  proto_endpoint_t ep;
  proto_transport_t tr;

  if (mcp_lookup(name, &ep, &tr) != 0)
    {
      return NULL;
    }

  return mcp_adapter_list_resources(&ep, &tr);
}

int proto_adapter_read_resource(const char *name, const char *uri, char *out,
                                size_t out_size)
{
  proto_endpoint_t ep;
  proto_transport_t tr;

  if (!uri || !out || out_size == 0 || mcp_lookup(name, &ep, &tr) != 0)
    {
      return -1;
    }

  return mcp_adapter_read_resource(&ep, &tr, uri, out, out_size);
}

char *proto_adapter_list_prompts(const char *name)
{
  proto_endpoint_t ep;
  proto_transport_t tr;

  if (mcp_lookup(name, &ep, &tr) != 0)
    {
      return NULL;
    }

  return mcp_adapter_list_prompts(&ep, &tr);
}

int proto_adapter_get_prompt(const char *name, const char *prompt,
                             const char *args_json, char *out,
                             size_t out_size)
{
  proto_endpoint_t ep;
  proto_transport_t tr;

  if (!prompt || !out || out_size == 0 || mcp_lookup(name, &ep, &tr) != 0)
    {
      return -1;
    }

  return mcp_adapter_get_prompt(&ep, &tr, prompt, args_json, out, out_size);
}
