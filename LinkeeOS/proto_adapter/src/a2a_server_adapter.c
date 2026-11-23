/****************************************************************************
 * apps/frameworks/agent/proto_adapter/src/a2a_server_adapter.c
 *
 * A2A server adapter. Ported from watch_agent a2a_handler.c server role, with
 * the agent_loop / message_bus coupling replaced by the injected handler:
 *   invoke_agent_sync()           -> handler->on_invoke()
 *   tool_registry_get_tools_json  -> handler->get_capabilities()
 *   AGENT_NODE_ID / PROGNAME      -> handler->device_id / agent_name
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
#define _GNU_SOURCE /* for strdup */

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
#include <stdatomic.h>
#include <time.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#define TAG "a2a_server"
#define A2A_INVOKE_TIMEOUT_SEC 30

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static char *build_agent_card(const proto_server_handler_t *h)
{
  char *tools_json =
      h->get_capabilities ? h->get_capabilities(h->handler_user) : NULL;

  cJSON *card = cJSON_CreateObject();
  if (!card)
    {
      free(tools_json);
      return NULL;
    }

  cJSON_AddStringToObject(card, "name",
                          h->agent_name ? h->agent_name : "vela-agent");
  cJSON_AddStringToObject(card, "description",
                          h->description ? h->description : "Vela agent");
  cJSON_AddStringToObject(card, "protocolVersion", "2025-03-26");

  cJSON *caps = cJSON_AddObjectToObject(card, "capabilities");
  if (caps)
    {
      cJSON_AddBoolToObject(caps, "streaming", false);
      cJSON_AddBoolToObject(caps, "pushNotifications", false);
    }

  cJSON *skills = cJSON_AddArrayToObject(card, "skills");
  if (skills && tools_json)
    {
      cJSON *tools = cJSON_Parse(tools_json);
      if (tools)
        {
          cJSON *t = NULL;
          cJSON_ArrayForEach (t, tools)
            {
              cJSON *name = cJSON_GetObjectItem(t, "name");
              cJSON *desc = cJSON_GetObjectItem(t, "description");
              if (!cJSON_IsString(name))
                {
                  continue;
                }

              cJSON *skill = cJSON_CreateObject();
              if (!skill)
                {
                  continue;
                }

              cJSON_AddStringToObject(skill, "id", name->valuestring);
              cJSON_AddStringToObject(skill, "name", name->valuestring);
              if (cJSON_IsString(desc))
                {
                  cJSON_AddStringToObject(skill, "description",
                                          desc->valuestring);
                }

              cJSON_AddItemToArray(skills, skill);
            }

          cJSON_Delete(tools);
        }
    }

  free(tools_json);

  char *json = cJSON_PrintUnformatted(card);
  cJSON_Delete(card);
  return json;
}

/* Joins all text parts with '\n'. A part counts as text when its kind
 * (or type) is "text", or when it has no kind but carries a text field.
 */

static char *text_from_parts(cJSON *parts)
{
  if (!cJSON_IsArray(parts))
    {
      return NULL;
    }

  size_t total = 0;
  cJSON *p = NULL;
  cJSON_ArrayForEach (p, parts)
    {
      cJSON *kind = cJSON_GetObjectItem(p, "kind");
      if (!kind)
        {
          kind = cJSON_GetObjectItem(p, "type");
        }

      if (kind &&
          (!cJSON_IsString(kind) || strcmp(kind->valuestring, "text") != 0))
        {
          continue;
        }

      cJSON *text = cJSON_GetObjectItem(p, "text");
      if (cJSON_IsString(text))
        {
          total += strlen(text->valuestring) + 1;
        }
    }

  if (total == 0)
    {
      return NULL;
    }

  char *buf = malloc(total);
  if (!buf)
    {
      return NULL;
    }

  size_t off = 0;
  cJSON_ArrayForEach (p, parts)
    {
      cJSON *kind = cJSON_GetObjectItem(p, "kind");
      if (!kind)
        {
          kind = cJSON_GetObjectItem(p, "type");
        }

      if (kind &&
          (!cJSON_IsString(kind) || strcmp(kind->valuestring, "text") != 0))
        {
          continue;
        }

      cJSON *text = cJSON_GetObjectItem(p, "text");
      if (!cJSON_IsString(text))
        {
          continue;
        }

      if (off > 0)
        {
          buf[off++] = '\n';
        }

      size_t n = strlen(text->valuestring);
      memcpy(buf + off, text->valuestring, n);
      off += n;
    }

  buf[off] = '\0';
  return buf;
}

static char *error_json(const char *message)
{
  cJSON *resp = cJSON_CreateObject();
  if (!resp)
    {
      return NULL;
    }

  cJSON_AddStringToObject(resp, "error", message);
  char *json = cJSON_PrintUnformatted(resp);
  cJSON_Delete(resp);
  return json;
}

/****************************************************************************
 * Private Data
 ****************************************************************************/

static atomic_uint s_rpc_id;

static atomic_uint s_artifact_seq;

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static void iso_timestamp(char *buf, size_t size)
{
  struct tm tm_val;
  uint64_t now = agent_os_wall_ms();
  time_t t = (time_t)(now / 1000u);
  if (!gmtime_r(&t, &tm_val))
    {
      buf[0] = '\0';
      return;
    }

  size_t n = strftime(buf, size, "%Y-%m-%dT%H:%M:%S", &tm_val);
  if (n == 0 || n + 6 > size)
    {
      buf[0] = '\0';
      return;
    }

  snprintf(buf + n, size - n, ".%03dZ", (int)(now % 1000u));
}

/* Peers match the response id to the request; a generated id is only a
 * fallback for requests without one.
 */

static cJSON *rpc_envelope(cJSON *id)
{
  cJSON *resp = cJSON_CreateObject();
  if (!resp)
    {
      return NULL;
    }

  cJSON_AddStringToObject(resp, "jsonrpc", "2.0");
  if (id)
    {
      cJSON_AddItemToObject(resp, "id", cJSON_Duplicate(id, true));
    }
  else
    {
      cJSON_AddNumberToObject(resp, "id",
                              (double)(atomic_fetch_add(&s_rpc_id, 1) + 1));
    }

  cJSON_AddStringToObject(resp, "method", "ssedata");
  return resp;
}

static void respond_rpc(int fd, cJSON *resp)
{
  char *json = resp ? cJSON_PrintUnformatted(resp) : NULL;
  cJSON_Delete(resp);
  if (json)
    {
      proto_http_respond_json(fd, 200, "OK", json);
      free(json);
    }
  else
    {
      proto_http_respond_json(fd, 500, "Internal Server Error",
                              "{\"error\":\"OOM\"}");
    }
}

static void respond_status_failed(int fd, cJSON *id)
{
  char ts[40];
  iso_timestamp(ts, sizeof(ts));
  cJSON *resp = rpc_envelope(id);
  if (resp)
    {
      cJSON *res = cJSON_AddObjectToObject(resp, "result");
      cJSON_AddStringToObject(res, "kind", "status-update");
      cJSON_AddStringToObject(res, "contextId", "");
      cJSON_AddStringToObject(res, "taskId", "");
      cJSON *st = cJSON_AddObjectToObject(res, "status");
      cJSON_AddStringToObject(st, "state", "failed");
      cJSON_AddStringToObject(st, "timestamp", ts);
      cJSON_AddBoolToObject(res, "final", false);
    }

  respond_rpc(fd, resp);
}

/* taskId may be "contextId/subtaskId"; contextId falls back to the
 * message's own contextId field.
 */

static void task_context(cJSON *message, char *task, size_t task_sz,
                         char *ctx, size_t ctx_sz)
{
  task[0] = '\0';
  ctx[0] = '\0';
  cJSON *tid = message ? cJSON_GetObjectItem(message, "taskId") : NULL;
  if (cJSON_IsString(tid))
    {
      snprintf(task, task_sz, "%s", tid->valuestring);
      const char *slash = strchr(task, '/');
      snprintf(ctx, ctx_sz, "%.*s",
               (int)(slash ? (size_t)(slash - task) : strlen(task)), task);
    }

  cJSON *cid = message ? cJSON_GetObjectItem(message, "contextId") : NULL;
  if (!ctx[0] && cJSON_IsString(cid))
    {
      snprintf(ctx, ctx_sz, "%s", cid->valuestring);
    }
}

static void handle_message_stream(int fd, const proto_server_handler_t *h,
                                  cJSON *id, cJSON *params)
{
  cJSON *message = params ? cJSON_GetObjectItem(params, "message") : NULL;
  if (!message)
    {
      respond_status_failed(fd, id);
      return;
    }

  char *text = text_from_parts(cJSON_GetObjectItem(message, "parts"));
  if (!text)
    {
      cJSON *meta = cJSON_GetObjectItem(params, "metadata");
      cJSON *instr =
          meta ? cJSON_GetObjectItem(meta, "agentInstruction") : NULL;
      if (cJSON_IsString(instr) && instr->valuestring[0])
        {
          text = strdup(instr->valuestring);
        }
    }

  if (!text)
    {
      respond_status_failed(fd, id);
      return;
    }

  char task[300];
  char ctx[128];
  task_context(message, task, sizeof(task), ctx, sizeof(ctx));

  char *result =
      h->on_invoke(text, NULL, A2A_INVOKE_TIMEOUT_SEC, h->handler_user);
  free(text);

  const char *device = h->device_id ? h->device_id : "";
  char artifact_id[48];
  snprintf(artifact_id, sizeof(artifact_id), "a2a-%ld-%u",
           (long)(agent_os_wall_ms() / 1000u),
           atomic_fetch_add(&s_artifact_seq, 1));

  cJSON *resp = rpc_envelope(id);
  if (resp)
    {
      cJSON *res = cJSON_AddObjectToObject(resp, "result");
      cJSON_AddStringToObject(res, "kind", "artifact-update");
      cJSON_AddStringToObject(res, "contextId", ctx);
      cJSON_AddStringToObject(res, "taskId", task);
      cJSON *artifact = cJSON_AddObjectToObject(res, "artifact");
      cJSON_AddStringToObject(artifact, "artifactId", artifact_id);
      cJSON_AddStringToObject(artifact, "name", "task-result");
      cJSON *parts = cJSON_AddArrayToObject(artifact, "parts");
      cJSON *part = cJSON_CreateObject();
      cJSON_AddStringToObject(part, "kind", "text");
      cJSON_AddStringToObject(
          part, "text",
          result ? result : "Agent execution failed or timed out");
      cJSON_AddItemToArray(parts, part);
      cJSON *ameta = cJSON_AddObjectToObject(artifact, "metadata");
      cJSON_AddStringToObject(ameta, "workerDeviceId", device);
      cJSON_AddBoolToObject(res, "append", false);
      cJSON_AddBoolToObject(res, "lastChunk", true);
      cJSON *meta = cJSON_AddObjectToObject(res, "metadata");
      cJSON_AddStringToObject(meta, "finalState",
                              result ? "completed" : "failed");
      cJSON_AddStringToObject(meta, "workerDeviceId", device);
    }

  free(result);
  respond_rpc(fd, resp);
}

static void respond_rpc_error(int fd, cJSON *id, int code, const char *msg)
{
  cJSON *resp = cJSON_CreateObject();
  if (resp)
    {
      cJSON_AddStringToObject(resp, "jsonrpc", "2.0");
      if (id)
        {
          cJSON_AddItemToObject(resp, "id", cJSON_Duplicate(id, true));
        }
      else
        {
          cJSON_AddNullToObject(resp, "id");
        }

      cJSON *err = cJSON_AddObjectToObject(resp, "error");
      cJSON_AddNumberToObject(err, "code", code);
      cJSON_AddStringToObject(err, "message", msg);
    }

  respond_rpc(fd, resp);
}

/* Accepts {"message":"text"}, {"message":{"parts":[...]}} or
 * {"skill_id":"...","args":{...}}. Returns the response JSON and sets
 * *http_status; NULL only on OOM.
 */

static char *rest_invoke_json(const proto_server_handler_t *h, cJSON *req,
                              int timeout_sec, int *http_status)
{
  const char *skill = NULL;
  char *args_str = NULL;
  char *text = NULL;

  cJSON *msg = cJSON_GetObjectItem(req, "message");
  if (cJSON_IsString(msg))
    {
      text = strdup(msg->valuestring);
    }
  else if (cJSON_IsObject(msg))
    {
      text = text_from_parts(cJSON_GetObjectItem(msg, "parts"));
    }

  if (!text)
    {
      cJSON *sk = cJSON_GetObjectItem(req, "skill_id");
      cJSON *args = cJSON_GetObjectItem(req, "args");
      if (cJSON_IsString(sk))
        {
          skill = sk->valuestring;

          /* Non-NULL args tells the handler this is a skill call. */

          args_str = args ? cJSON_PrintUnformatted(args) : strdup("{}");
          if (!args_str)
            {
              *http_status = 500;
              return NULL;
            }
        }
    }

  if (!text && !skill)
    {
      *http_status = 400;
      return error_json("missing message or skill_id");
    }

  char *result = h->on_invoke(text ? text : skill, args_str, timeout_sec,
                              h->handler_user);
  free(text);
  free(args_str);

  if (!result)
    {
      *http_status = 504;
      return error_json("agent timeout");
    }

  cJSON *resp = cJSON_CreateObject();
  char *json = NULL;
  if (resp)
    {
      cJSON_AddStringToObject(resp, "status", "completed");
      cJSON *out_msg = cJSON_AddObjectToObject(resp, "message");
      cJSON_AddStringToObject(out_msg, "role", "agent");
      cJSON *parts = cJSON_AddArrayToObject(out_msg, "parts");
      cJSON *part = cJSON_CreateObject();
      if (part)
        {
          cJSON_AddStringToObject(part, "type", "text");
          cJSON_AddStringToObject(part, "text", result);
          cJSON_AddItemToArray(parts, part);
        }

      json = cJSON_PrintUnformatted(resp);
      cJSON_Delete(resp);
    }

  free(result);
  *http_status = 200;
  return json;
}

static void handle_rest_invoke(int fd, const proto_server_handler_t *h,
                               cJSON *req)
{
  int status = 500;
  char *json = rest_invoke_json(h, req, A2A_INVOKE_TIMEOUT_SEC, &status);
  if (!json)
    {
      proto_http_respond_json(fd, 500, "Internal Server Error",
                              "{\"error\":\"OOM\"}");
      return;
    }

  const char *text = status == 200 ? "OK" :
                     status == 400 ? "Bad Request" :
                                     "Gateway Timeout";
  proto_http_respond_json(fd, status, text, json);
  free(json);
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

char *proto_server_a2a_invoke_json(const char *request_json, int timeout_sec)
{
  const proto_server_handler_t *h = proto_server_handler();
  if (!h)
    {
      return NULL;
    }

  cJSON *req = request_json ? cJSON_Parse(request_json) : NULL;
  if (!req)
    {
      return error_json("invalid JSON");
    }

  int status = 0;
  char *json = rest_invoke_json(h, req, timeout_sec, &status);
  cJSON_Delete(req);
  return json;
}

char *proto_server_agent_card_json(void)
{
  const proto_server_handler_t *h = proto_server_handler();
  return h ? build_agent_card(h) : NULL;
}

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static void handle_post_a2a(int fd, const proto_server_handler_t *h,
                            const char *body)
{
  cJSON *parsed = cJSON_Parse(body);
  if (!parsed)
    {
      proto_http_respond_json(fd, 400, "Bad Request",
                              "{\"error\":\"invalid JSON\"}");
      return;
    }

  if (cJSON_GetObjectItem(parsed, "jsonrpc"))
    {
      cJSON *method = cJSON_GetObjectItem(parsed, "method");
      cJSON *id = cJSON_GetObjectItem(parsed, "id");
      cJSON *params = cJSON_GetObjectItem(parsed, "params");
      if (!cJSON_IsString(method))
        {
          proto_http_respond_json(
              fd, 400, "Bad Request",
              "{\"jsonrpc\":\"2.0\",\"error\":"
              "{\"code\":-32600,\"message\":\"missing method\"},"
              "\"id\":null}");
        }
      else if (strcmp(method->valuestring, "message/stream") == 0 ||
               strcmp(method->valuestring, "discuss/stream") == 0)
        {
          handle_message_stream(fd, h, id, params);
        }
      else if (strcmp(method->valuestring, "tasks/cancel") == 0)
        {
          respond_rpc_error(fd, id, -32601, "tasks/cancel is not supported");
        }
      else
        {
          /* Unknown methods are ignored for forward compatibility. */

          proto_http_respond_json(
              fd, 200, "OK",
              "{\"jsonrpc\":\"2.0\",\"result\":{},\"id\":null}");
        }
    }
  else
    {
      handle_rest_invoke(fd, h, parsed);
    }

  cJSON_Delete(parsed);
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

bool a2a_server_try_handle(int fd, const char *buf, int buf_len,
                           const char *method, const char *path)
{
  const proto_server_handler_t *h = proto_server_handler();
  if (!h)
    {
      return false;
    }

  bool is_get = strcmp(method, "GET") == 0;
  bool is_post = strcmp(method, "POST") == 0;

  if (is_get && strcmp(path, "/.well-known/agent.json") == 0)
    {
      char *json = build_agent_card(h);
      if (json)
        {
          proto_http_respond_json(fd, 200, "OK", json);
          free(json);
        }
      else
        {
          proto_http_respond_json(fd, 500, "Internal Server Error",
                                  "{\"error\":\"OOM\"}");
        }

      return true;
    }

  if (is_get && strcmp(path, "/a2a/health") == 0)
    {
      proto_http_respond_json(fd, 200, "OK", "{\"status\":\"ok\"}");
      return true;
    }

  if (is_post &&
      (strcmp(path, "/a2a") == 0 || strcmp(path, "/a2a/invoke") == 0))
    {
      char body[4096];
      int rc = proto_http_read_body(fd, buf, buf_len, body, sizeof(body));
      if (rc == -2)
        {
          proto_http_respond_json(fd, 413, "Payload Too Large",
                                  "{\"error\":\"body too large\"}");
          return true;
        }

      if (rc < 0)
        {
          proto_http_respond_json(fd, 400, "Bad Request",
                                  "{\"error\":\"no body\"}");
          return true;
        }

      if (strcmp(path, "/a2a") == 0)
        {
          handle_post_a2a(fd, h, body);
        }
      else
        {
          cJSON *req = cJSON_Parse(body);
          if (!req)
            {
              proto_http_respond_json(fd, 400, "Bad Request",
                                      "{\"error\":\"invalid JSON\"}");
            }
          else
            {
              handle_rest_invoke(fd, h, req);
              cJSON_Delete(req);
            }
        }

      return true;
    }

  return false;
}

#endif /* CONFIG_PROTO_ADAPTER_SERVER */
