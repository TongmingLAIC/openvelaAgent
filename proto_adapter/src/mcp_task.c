/****************************************************************************
 * apps/frameworks/agent/proto_adapter/src/mcp_task.c
 *
 * MCP tasks: tools/call run on a worker thread, polled by tasks/get and
 * collected by tasks/result. A running handler cannot be interrupted, so a
 * cancelled task keeps its slot until the handler returns and its result
 * is then discarded.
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
#define _GNU_SOURCE

/****************************************************************************
 * Included Files
 ****************************************************************************/

#endif
#include "proto_adapter_internal.h"

#ifdef CONFIG_PROTO_ADAPTER_SERVER
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#define MCP_TASK_SHUTDOWN_WAIT_MS 5000

/****************************************************************************
 * Private Types
 ****************************************************************************/

typedef struct
{
  bool used;
  bool running;
  mcp_task_info_t info;
  proto_server_handler_t h;
  char *tool;
  char *args;
  char *result;
} mcp_task_t;

/****************************************************************************
 * Private Data
 ****************************************************************************/

static mcp_task_t s_tasks[MCP_MAX_TASKS];

static agent_os_mutex_t s_lock = AGENT_OS_MUTEX_INITIALIZER;

/****************************************************************************
 * Public Functions
 ****************************************************************************/

const char *mcp_task_state_name(int state)
{
  switch (state)
    {
      case MCP_TASK_WORKING:
        return "working";
      case MCP_TASK_COMPLETED:
        return "completed";
      case MCP_TASK_FAILED:
        return "failed";
      case MCP_TASK_CANCELLED:
        return "cancelled";
      default:
        return "unknown";
    }
}

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static void slot_free(mcp_task_t *t)
{
  free(t->tool);
  free(t->args);
  free(t->result);
  memset(t, 0, sizeof(*t));
}

/* Drop finished tasks whose ttl has run out. Caller holds the lock. */

static void reap_locked(void)
{
  uint64_t now = agent_os_wall_ms();

  for (int i = 0; i < MCP_MAX_TASKS; i++)
    {
      mcp_task_t *t = &s_tasks[i];
      if (t->used && !t->running && t->info.ttl_ms != 0 &&
          now > t->info.updated_ms + t->info.ttl_ms)
        {
          slot_free(t);
        }
    }
}

static mcp_task_t *find_locked(const char *id)
{
  if (!id || !id[0])
    {
      return NULL;
    }

  for (int i = 0; i < MCP_MAX_TASKS; i++)
    {
      if (s_tasks[i].used && strcmp(s_tasks[i].info.id, id) == 0)
        {
          return &s_tasks[i];
        }
    }

  return NULL;
}

static void *task_worker(void *arg)
{
  mcp_task_t *t = (mcp_task_t *)arg;
  bool is_error = false;

  /* The slot is pinned while running, so these stay valid unlocked. */

  char *out = mcp_run_tool(&t->h, t->tool, t->args, &is_error);
  char *res = mcp_tool_result_string(out, is_error);
  free(out);

  agent_os_mutex_lock(&s_lock);
  if (t->info.state == MCP_TASK_WORKING)
    {
      t->info.state = is_error ? MCP_TASK_FAILED : MCP_TASK_COMPLETED;
      t->result = res;
      res = NULL;
    }

  t->info.updated_ms = agent_os_wall_ms();
  free(t->tool);
  free(t->args);
  t->tool = NULL;
  t->args = NULL;
  t->running = false;
  agent_os_mutex_unlock(&s_lock);

  free(res);
  return NULL;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

int mcp_task_start(const proto_server_handler_t *h, const char *tool,
                   const char *args_json, uint32_t ttl_ms,
                   mcp_task_info_t *out)
{
  char hex[MCP_ID_LEN];

  mcp_random_hex(h, hex, 16);
  if (ttl_ms == 0)
    {
      ttl_ms = MCP_TASK_DEFAULT_TTL;
    }

  if (ttl_ms > MCP_TASK_MAX_TTL)
    {
      ttl_ms = MCP_TASK_MAX_TTL;
    }

  agent_os_mutex_lock(&s_lock);
  reap_locked();

  mcp_task_t *t = NULL;
  for (int i = 0; i < MCP_MAX_TASKS; i++)
    {
      if (!s_tasks[i].used)
        {
          t = &s_tasks[i];
          break;
        }
    }

  if (!t)
    {
      agent_os_mutex_unlock(&s_lock);
      return -1;
    }

  memset(t, 0, sizeof(*t));
  t->tool = strdup(tool);
  t->args = strdup(args_json ? args_json : "{}");
  if (!t->tool || !t->args)
    {
      slot_free(t);
      agent_os_mutex_unlock(&s_lock);
      return -2;
    }

  t->used = true;
  t->running = true;
  t->h = *h;
  snprintf(t->info.id, sizeof(t->info.id), "%s", hex);
  t->info.state = MCP_TASK_WORKING;
  t->info.created_ms = agent_os_wall_ms();
  t->info.updated_ms = t->info.created_ms;
  t->info.ttl_ms = ttl_ms;
  t->info.poll_ms = MCP_TASK_POLL_MS;

  agent_os_thread_t th;
  if (agent_os_thread_create(&th, "mcp_task", MCP_TASK_STACK, task_worker,
                             t) != 0)
    {
      slot_free(t);
      agent_os_mutex_unlock(&s_lock);
      return -2;
    }

  agent_os_thread_detach(th);
  *out = t->info;
  agent_os_mutex_unlock(&s_lock);
  return 0;
}

int mcp_task_get(const char *id, mcp_task_info_t *out)
{
  agent_os_mutex_lock(&s_lock);
  reap_locked();
  mcp_task_t *t = find_locked(id);
  if (t)
    {
      *out = t->info;
    }

  agent_os_mutex_unlock(&s_lock);
  return t ? 0 : -1;
}

int mcp_task_result(const char *id, char **json, int wait_ms)
{
  uint32_t start = agent_os_ms();

  for (; ; )
    {
      agent_os_mutex_lock(&s_lock);
      mcp_task_t *t = find_locked(id);
      if (!t)
        {
          agent_os_mutex_unlock(&s_lock);
          return -1;
        }

      if (t->info.state != MCP_TASK_WORKING)
        {
          int ret = 0;
          if (t->info.state == MCP_TASK_CANCELLED)
            {
              ret = -3;
            }
          else
            {
              *json = strdup(t->result ? t->result : "{}");
              if (!*json)
                {
                  ret = -1;
                }
            }

          agent_os_mutex_unlock(&s_lock);
          return ret;
        }

      agent_os_mutex_unlock(&s_lock);

      if ((int)(agent_os_ms() - start) >= wait_ms)
        {
          return -2;
        }

      agent_os_sleep_ms(20);
    }
}

int mcp_task_cancel(const char *id, mcp_task_info_t *out)
{
  int ret = 0;

  agent_os_mutex_lock(&s_lock);
  mcp_task_t *t = find_locked(id);
  if (!t)
    {
      ret = -1;
    }
  else if (t->info.state != MCP_TASK_WORKING)
    {
      ret = -2;
    }
  else
    {
      t->info.state = MCP_TASK_CANCELLED;
      t->info.updated_ms = agent_os_wall_ms();
      *out = t->info;
    }

  agent_os_mutex_unlock(&s_lock);
  return ret;
}

int mcp_task_list(mcp_task_info_t *out, int max)
{
  int n = 0;

  agent_os_mutex_lock(&s_lock);
  reap_locked();
  for (int i = 0; i < MCP_MAX_TASKS && n < max; i++)
    {
      if (s_tasks[i].used)
        {
          out[n++] = s_tasks[i].info;
        }
    }

  agent_os_mutex_unlock(&s_lock);
  return n;
}

void mcp_task_shutdown(void)
{
  uint32_t start = agent_os_ms();

  for (; ; )
    {
      bool busy = false;

      agent_os_mutex_lock(&s_lock);
      for (int i = 0; i < MCP_MAX_TASKS; i++)
        {
          if (s_tasks[i].used && s_tasks[i].running)
            {
              busy = true;
            }
        }

      if (!busy)
        {
          for (int i = 0; i < MCP_MAX_TASKS; i++)
            {
              slot_free(&s_tasks[i]);
            }
        }

      agent_os_mutex_unlock(&s_lock);

      if (!busy || (int)(agent_os_ms() - start) >= MCP_TASK_SHUTDOWN_WAIT_MS)
        {
          return;
        }

      agent_os_sleep_ms(20);
    }
}

#endif /* CONFIG_PROTO_ADAPTER_SERVER */
