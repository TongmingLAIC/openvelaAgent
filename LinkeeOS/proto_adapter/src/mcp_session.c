/****************************************************************************
 * apps/frameworks/agent/proto_adapter/src/mcp_session.c
 *
 * MCP server sessions (Mcp-Session-Id) and the per-session notification
 * queue that feeds the GET /mcp event stream.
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
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#define MCP_SESSION_IDLE_MS (30u * 60u * 1000u)

/****************************************************************************
 * Private Types
 ****************************************************************************/

typedef struct
{
  bool used;
  bool initialized;
  bool streaming;
  int level;
  char id[MCP_ID_LEN];
  char version[16];
  uint32_t last_ms;
  char *queue[MCP_QUEUE_DEPTH];
  int head;
  int count;
} mcp_session_t;

/****************************************************************************
 * Private Data
 ****************************************************************************/

static mcp_session_t s_sess[MCP_MAX_SESSIONS];

static agent_os_mutex_t s_lock = AGENT_OS_MUTEX_INITIALIZER;

static const char *const s_level_names[] =
{
  "debug", "info",     "notice", "warning",
  "error", "critical", "alert",  "emergency",
};

/****************************************************************************
 * Public Functions
 ****************************************************************************/

int mcp_level_from_name(const char *name)
{
  if (!name)
    {
      return -1;
    }

  for (size_t i = 0; i < sizeof(s_level_names) / sizeof(s_level_names[0]);
       i++)
    {
      if (strcmp(name, s_level_names[i]) == 0)
        {
          return (int)i;
        }
    }

  return -1;
}

void mcp_iso_time(uint64_t ms, char *buf, size_t size)
{
  struct tm tm_val;
  time_t t = (time_t)(ms / 1000u);

  buf[0] = '\0';
  if (size < 25 || !gmtime_r(&t, &tm_val))
    {
      return;
    }

  size_t n = strftime(buf, size, "%Y-%m-%dT%H:%M:%S", &tm_val);
  if (n == 0 || n + 6 > size)
    {
      buf[0] = '\0';
      return;
    }

  snprintf(buf + n, size - n, ".%03dZ", (int)(ms % 1000u));
}

void mcp_random_hex(const proto_server_handler_t *h, char *out,
                    size_t nbytes)
{
  static const char hex[] = "0123456789abcdef";
  static uint32_t state;
  uint8_t buf[16];

  if (nbytes > sizeof(buf))
    {
      nbytes = sizeof(buf);
    }

  if (h && h->fill_random)
    {
      h->fill_random(buf, nbytes, h->handler_user);
    }
  else
    {
      /* xorshift32 seeded from the clocks: unique, not unpredictable. */

      if (state == 0)
        {
          state = agent_os_ms() ^ (uint32_t)agent_os_wall_ms() ^ 0x9e3779b9u;
        }

      for (size_t i = 0; i < nbytes; i++)
        {
          state ^= state << 13;
          state ^= state >> 17;
          state ^= state << 5;
          buf[i] = (uint8_t)(state >> 11);
        }
    }

  for (size_t i = 0; i < nbytes; i++)
    {
      out[2 * i] = hex[buf[i] >> 4];
      out[2 * i + 1] = hex[buf[i] & 0xf];
    }

  out[2 * nbytes] = '\0';
}

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static void slot_free(mcp_session_t *s)
{
  for (int i = 0; i < MCP_QUEUE_DEPTH; i++)
    {
      free(s->queue[i]);
    }

  memset(s, 0, sizeof(*s));
}

static mcp_session_t *find_locked(const char *id)
{
  if (!id || !id[0])
    {
      return NULL;
    }

  for (int i = 0; i < MCP_MAX_SESSIONS; i++)
    {
      if (s_sess[i].used && strcmp(s_sess[i].id, id) == 0)
        {
          return &s_sess[i];
        }
    }

  return NULL;
}

/* Drop the oldest dropped-out session, else the oldest one nobody is
 * streaming on. Caller holds the lock.
 */

static mcp_session_t *alloc_locked(void)
{
  uint32_t now = agent_os_ms();
  mcp_session_t *oldest = NULL;

  for (int i = 0; i < MCP_MAX_SESSIONS; i++)
    {
      mcp_session_t *s = &s_sess[i];
      if (s->used && !s->streaming &&
          (uint32_t)(now - s->last_ms) > MCP_SESSION_IDLE_MS)
        {
          slot_free(s);
        }
    }

  for (int i = 0; i < MCP_MAX_SESSIONS; i++)
    {
      mcp_session_t *s = &s_sess[i];
      if (!s->used)
        {
          return s;
        }

      if (!s->streaming &&
          (!oldest ||
           (uint32_t)(now - s->last_ms) > (uint32_t)(now - oldest->last_ms)))
        {
          oldest = s;
        }
    }

  if (oldest)
    {
      slot_free(oldest);
    }

  return oldest;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

int mcp_session_create(const proto_server_handler_t *h, const char *version,
                       char *id_out)
{
  char id[MCP_ID_LEN];

  mcp_random_hex(h, id, 16);
  agent_os_mutex_lock(&s_lock);
  mcp_session_t *s = alloc_locked();
  if (!s)
    {
      agent_os_mutex_unlock(&s_lock);
      return -1;
    }

  memset(s, 0, sizeof(*s));
  s->used = true;
  s->level = MCP_LEVEL_OFF;
  s->last_ms = agent_os_ms();
  snprintf(s->id, sizeof(s->id), "%s", id);
  snprintf(s->version, sizeof(s->version), "%s", version ? version : "");
  snprintf(id_out, MCP_ID_LEN, "%s", id);
  agent_os_mutex_unlock(&s_lock);
  return 0;
}

int mcp_session_touch(const char *id)
{
  agent_os_mutex_lock(&s_lock);
  mcp_session_t *s = find_locked(id);
  if (s)
    {
      s->last_ms = agent_os_ms();
    }

  agent_os_mutex_unlock(&s_lock);
  return s ? 0 : -1;
}

int mcp_session_info(const char *id, char *version, size_t version_sz,
                     bool *initialized)
{
  agent_os_mutex_lock(&s_lock);
  mcp_session_t *s = find_locked(id);
  if (s)
    {
      if (version && version_sz > 0)
        {
          snprintf(version, version_sz, "%s", s->version);
        }

      if (initialized)
        {
          *initialized = s->initialized;
        }
    }

  agent_os_mutex_unlock(&s_lock);
  return s ? 0 : -1;
}

int mcp_session_mark_initialized(const char *id)
{
  agent_os_mutex_lock(&s_lock);
  mcp_session_t *s = find_locked(id);
  if (s)
    {
      s->initialized = true;
    }

  agent_os_mutex_unlock(&s_lock);
  return s ? 0 : -1;
}

int mcp_session_set_level(const char *id, int level)
{
  agent_os_mutex_lock(&s_lock);
  mcp_session_t *s = find_locked(id);
  if (s)
    {
      s->level = level;
    }

  agent_os_mutex_unlock(&s_lock);
  return s ? 0 : -1;
}

int mcp_session_delete(const char *id)
{
  agent_os_mutex_lock(&s_lock);
  mcp_session_t *s = find_locked(id);
  if (s)
    {
      slot_free(s);
    }

  agent_os_mutex_unlock(&s_lock);
  return s ? 0 : -1;
}

int mcp_session_pop(const char *id, char **msg)
{
  int ret;

  agent_os_mutex_lock(&s_lock);
  mcp_session_t *s = find_locked(id);
  if (!s)
    {
      ret = -1;
    }
  else if (s->count == 0)
    {
      ret = 0;
    }
  else
    {
      *msg = s->queue[s->head];
      s->queue[s->head] = NULL;
      s->head = (s->head + 1) % MCP_QUEUE_DEPTH;
      s->count--;
      s->last_ms = agent_os_ms();
      ret = 1;
    }

  agent_os_mutex_unlock(&s_lock);
  return ret;
}

int mcp_session_stream_begin(const char *id)
{
  int ret;

  agent_os_mutex_lock(&s_lock);
  mcp_session_t *s = find_locked(id);
  if (!s)
    {
      ret = -1;
    }
  else if (s->streaming)
    {
      ret = -2;
    }
  else
    {
      s->streaming = true;
      s->last_ms = agent_os_ms();
      ret = 0;
    }

  agent_os_mutex_unlock(&s_lock);
  return ret;
}

void mcp_session_stream_end(const char *id)
{
  agent_os_mutex_lock(&s_lock);
  mcp_session_t *s = find_locked(id);
  if (s)
    {
      s->streaming = false;
      s->last_ms = agent_os_ms();
    }

  agent_os_mutex_unlock(&s_lock);
}

void mcp_session_reset(void)
{
  agent_os_mutex_lock(&s_lock);
  for (int i = 0; i < MCP_MAX_SESSIONS; i++)
    {
      slot_free(&s_sess[i]);
    }

  agent_os_mutex_unlock(&s_lock);
}

/****************************************************************************
 * Private Functions
 ****************************************************************************/

/* Queue a copy of json on s; the oldest entry is dropped when full.
 * Caller holds the lock.
 */

static void enqueue_locked(mcp_session_t *s, const char *json)
{
  char *copy = strdup(json);

  if (!copy)
    {
      return;
    }

  if (s->count == MCP_QUEUE_DEPTH)
    {
      free(s->queue[s->head]);
      s->queue[s->head] = NULL;
      s->head = (s->head + 1) % MCP_QUEUE_DEPTH;
      s->count--;
    }

  s->queue[(s->head + s->count) % MCP_QUEUE_DEPTH] = copy;
  s->count++;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

void proto_server_mcp_log(proto_mcp_level_t level, const char *logger,
                          const char *message)
{
  if ((int)level < 0 ||
      (size_t)level >= sizeof(s_level_names) / sizeof(s_level_names[0]) ||
      !message)
    {
      return;
    }

  cJSON *root = cJSON_CreateObject();
  if (!root)
    {
      return;
    }

  cJSON_AddStringToObject(root, "jsonrpc", "2.0");
  cJSON_AddStringToObject(root, "method", "notifications/message");
  cJSON *params = cJSON_AddObjectToObject(root, "params");
  if (params)
    {
      cJSON_AddStringToObject(params, "level", s_level_names[level]);
      if (logger && logger[0])
        {
          cJSON_AddStringToObject(params, "logger", logger);
        }

      cJSON_AddStringToObject(params, "data", message);
    }

  char *json = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!json)
    {
      return;
    }

  agent_os_mutex_lock(&s_lock);
  for (int i = 0; i < MCP_MAX_SESSIONS; i++)
    {
      if (s_sess[i].used && (int)level >= s_sess[i].level)
        {
          enqueue_locked(&s_sess[i], json);
        }
    }

  agent_os_mutex_unlock(&s_lock);
  free(json);
}

void proto_server_mcp_list_changed(proto_mcp_list_t kind)
{
  static const char *const msg[] =
  {
    "{\"jsonrpc\":\"2.0\",\"method\":"
    "\"notifications/tools/list_changed\"}",
    "{\"jsonrpc\":\"2.0\",\"method\":"
    "\"notifications/resources/list_changed\"}",
    "{\"jsonrpc\":\"2.0\",\"method\":"
    "\"notifications/prompts/list_changed\"}",
  };

  if ((int)kind < 0 || (size_t)kind >= sizeof(msg) / sizeof(msg[0]))
    {
      return;
    }

  agent_os_mutex_lock(&s_lock);
  for (int i = 0; i < MCP_MAX_SESSIONS; i++)
    {
      if (s_sess[i].used)
        {
          enqueue_locked(&s_sess[i], msg[kind]);
        }
    }

  agent_os_mutex_unlock(&s_lock);
}

#endif /* CONFIG_PROTO_ADAPTER_SERVER */
