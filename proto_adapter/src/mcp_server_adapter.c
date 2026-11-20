/****************************************************************************
 * apps/frameworks/agent/proto_adapter/src/mcp_server_adapter.c
 *
 * MCP server adapter: Streamable HTTP endpoint /mcp (MCP 2025-11-25, older
 * revisions negotiated down). Only protocol framing lives here; the tool,
 * resource and prompt catalogs and their execution belong to the host and
 * arrive through proto_server_handler_t.
 *
 *   POST   /mcp  JSON-RPC request -> JSON reply; notification or
 *                response -> 202
 *   GET    /mcp  server-to-client event stream (needs a session)
 *   DELETE /mcp  end a session
 *
 * Sessions are optional: a client that never sends Mcp-Session-Id is served
 * statelessly, as before. Tasks and logging push need a session or, for
 * tasks, work without one.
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
#define _GNU_SOURCE /* strdup */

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

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#define MCP_INVOKE_TIMEOUT_SEC 30
#define MCP_SSE_KEEPALIVE_MS 15000
#define MCP_SSE_POLL_MS 50
#define MCP_COMPLETION_MAX 100
#define MCP_ERR_NOT_FOUND (-32002)

/****************************************************************************
 * Private Types
 ****************************************************************************/

typedef struct
{
  const proto_server_handler_t *h;
  char sid[MCP_ID_LEN];     /* Mcp-Session-Id of the request, or "" */
  char new_sid[MCP_ID_LEN]; /* session created by initialize, or "" */
  int status;               /* HTTP status of the reply */
} mcp_req_t;

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static char *jsonrpc_result(cJSON *id, cJSON *result)
{
  cJSON *root = cJSON_CreateObject();
  if (!root)
    {
      cJSON_Delete(result);
      return NULL;
    }

  cJSON_AddStringToObject(root, "jsonrpc", "2.0");
  cJSON_AddItemToObject(root, "result", result);
  if (id)
    {
      cJSON_AddItemToObject(root, "id", cJSON_Duplicate(id, true));
    }
  else
    {
      cJSON_AddNullToObject(root, "id");
    }

  char *json = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  return json;
}

static char *jsonrpc_error(cJSON *id, int code, const char *message)
{
  cJSON *root = cJSON_CreateObject();
  if (!root)
    {
      return NULL;
    }

  cJSON_AddStringToObject(root, "jsonrpc", "2.0");
  cJSON *err = cJSON_AddObjectToObject(root, "error");
  cJSON_AddNumberToObject(err, "code", code);
  cJSON_AddStringToObject(err, "message", message ? message : "error");
  if (id)
    {
      cJSON_AddItemToObject(root, "id", cJSON_Duplicate(id, true));
    }
  else
    {
      cJSON_AddNullToObject(root, "id");
    }

  char *json = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  return json;
}

/* Consume items and return {key:[page], nextCursor?}. The cursor is the
 * decimal offset of the next item. *bad is set for an unusable cursor.
 */

static cJSON *list_page(cJSON *items, const char *key, cJSON *params,
                        const proto_server_handler_t *h, bool *bad)
{
  int total = cJSON_GetArraySize(items);
  int start = 0;
  cJSON *cur = params ? cJSON_GetObjectItem(params, "cursor") : NULL;

  if (cJSON_IsString(cur))
    {
      char *end = NULL;
      long v = strtol(cur->valuestring, &end, 10);
      if (!cur->valuestring[0] || *end != '\0' || v < 0 || v > total)
        {
          *bad = true;
          cJSON_Delete(items);
          return NULL;
        }

      start = (int)v;
    }

  int n = total - start;
  if (h->page_size > 0 && n > h->page_size)
    {
      n = h->page_size;
    }

  cJSON *page = cJSON_CreateArray();
  cJSON *result = cJSON_CreateObject();
  if (!page || !result)
    {
      cJSON_Delete(page);
      cJSON_Delete(result);
      cJSON_Delete(items);
      return NULL;
    }

  for (int i = 0; i < n; i++)
    {
      cJSON *dup =
          cJSON_Duplicate(cJSON_GetArrayItem(items, start + i), true);
      if (dup)
        {
          cJSON_AddItemToArray(page, dup);
        }
    }

  cJSON_Delete(items);
  cJSON_AddItemToObject(result, key, page);
  if (start + n < total)
    {
      char next[16];
      snprintf(next, sizeof(next), "%d", start + n);
      cJSON_AddStringToObject(result, "nextCursor", next);
    }

  return result;
}

static char *reply_page(cJSON *id, cJSON *items, const char *key,
                        cJSON *params, const proto_server_handler_t *h)
{
  if (!items)
    {
      return NULL;
    }

  bool bad = false;
  cJSON *result = list_page(items, key, params, h, &bad);
  if (bad)
    {
      return jsonrpc_error(id, -32602, "invalid cursor");
    }

  return result ? jsonrpc_result(id, result) : NULL;
}

/* Parse a heap JSON array string from a host callback; always returns an
 * array (empty when the callback gave nothing usable).
 */

static cJSON *take_array(char *json)
{
  cJSON *arr = json ? cJSON_Parse(json) : NULL;
  free(json);
  if (!cJSON_IsArray(arr))
    {
      cJSON_Delete(arr);
      arr = cJSON_CreateArray();
    }

  return arr;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

char *mcp_run_tool(const proto_server_handler_t *h, const char *tool,
                   const char *args_json, bool *is_error)
{
  char *out;

  *is_error = false;
  if (h->on_tool_call)
    {
      out = h->on_tool_call(tool, args_json, is_error, h->handler_user);
    }
  else
    {
      out = h->on_invoke(tool, args_json, MCP_INVOKE_TIMEOUT_SEC,
                         h->handler_user);
    }

  if (!out)
    {
      *is_error = true;
    }

  return out;
}

/****************************************************************************
 * Private Functions
 ****************************************************************************/

/* Tool failures are reported inside the result, per MCP, not as JSON-RPC
 * errors.
 */

static cJSON *tool_result_obj(const char *out, bool is_error)
{
  cJSON *result = cJSON_CreateObject();
  if (!result)
    {
      return NULL;
    }

  cJSON *content = cJSON_AddArrayToObject(result, "content");
  cJSON *item = cJSON_CreateObject();
  if (content && item)
    {
      cJSON_AddStringToObject(item, "type", "text");
      cJSON_AddStringToObject(
          item, "text", (out && out[0]) ? out : "tool execution failed");
      cJSON_AddItemToArray(content, item);
    }
  else
    {
      cJSON_Delete(item);
    }

  if (is_error)
    {
      cJSON_AddBoolToObject(result, "isError", true);
    }

  return result;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

char *mcp_tool_result_string(const char *out, bool is_error)
{
  cJSON *result = tool_result_obj(out, is_error);
  char *s = result ? cJSON_PrintUnformatted(result) : NULL;
  cJSON_Delete(result);
  return s;
}

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static char *do_initialize(mcp_req_t *rq, cJSON *id, cJSON *params)
{
  const proto_server_handler_t *h = rq->h;
  cJSON *pv = params ? cJSON_GetObjectItem(params, "protocolVersion") : NULL;
  const char *version = PROTO_MCP_LATEST_VERSION;

  if (cJSON_IsString(pv) && proto_mcp_version_supported(pv->valuestring))
    {
      version = pv->valuestring;
    }

  if (mcp_session_create(h, version, rq->new_sid) != 0)
    {
      rq->new_sid[0] = '\0'; /* out of slots: serve this client stateless */
    }

  cJSON *result = cJSON_CreateObject();
  if (!result)
    {
      return NULL;
    }

  cJSON_AddStringToObject(result, "protocolVersion", version);

  cJSON *caps = cJSON_AddObjectToObject(result, "capabilities");
  cJSON *tools = cJSON_AddObjectToObject(caps, "tools");
  cJSON_AddBoolToObject(tools, "listChanged", true);
  cJSON_AddObjectToObject(caps, "logging");
  if (h->list_resources && h->read_resource)
    {
      cJSON *res = cJSON_AddObjectToObject(caps, "resources");
      cJSON_AddBoolToObject(res, "listChanged", true);
    }

  if (h->list_prompts && h->get_prompt)
    {
      cJSON *pr = cJSON_AddObjectToObject(caps, "prompts");
      cJSON_AddBoolToObject(pr, "listChanged", true);
    }

  if (h->complete)
    {
      cJSON_AddObjectToObject(caps, "completions");
    }

  cJSON *tasks = cJSON_AddObjectToObject(caps, "tasks");
  cJSON_AddObjectToObject(tasks, "list");
  cJSON_AddObjectToObject(tasks, "cancel");
  cJSON *req = cJSON_AddObjectToObject(tasks, "requests");
  cJSON *rt = cJSON_AddObjectToObject(req, "tools");
  cJSON_AddObjectToObject(rt, "call");

  cJSON *info = cJSON_AddObjectToObject(result, "serverInfo");
  cJSON_AddStringToObject(info, "name",
                          h->agent_name ? h->agent_name : "vela-agent");
  cJSON_AddStringToObject(info, "version", "1.0.0");
  if (h->description)
    {
      cJSON_AddStringToObject(info, "description", h->description);
    }

  return jsonrpc_result(id, result);
}

static char *do_tools_list(cJSON *id, cJSON *params,
                           const proto_server_handler_t *h)
{
  cJSON *out = cJSON_CreateArray();
  char *caps =
      h->get_capabilities ? h->get_capabilities(h->handler_user) : NULL;
  cJSON *tools = caps ? cJSON_Parse(caps) : NULL;

  free(caps);
  if (out && cJSON_IsArray(tools))
    {
      cJSON *t = NULL;
      cJSON_ArrayForEach (t, tools)
        {
          cJSON *name = cJSON_GetObjectItem(t, "name");
          if (!cJSON_IsString(name))
            {
              continue;
            }

          cJSON *desc = cJSON_GetObjectItem(t, "description");
          cJSON *schema = cJSON_GetObjectItem(t, "input_schema");
          cJSON *item = cJSON_CreateObject();
          if (!item)
            {
              continue;
            }

          cJSON_AddStringToObject(item, "name", name->valuestring);
          cJSON_AddStringToObject(item, "description",
                                  cJSON_IsString(desc) ? desc->valuestring :
                                                         "");

          /* MCP requires inputSchema on every tool. */

          cJSON *in =
              schema ? cJSON_Duplicate(schema, true) : cJSON_CreateObject();
          if (!schema && in)
            {
              cJSON_AddStringToObject(in, "type", "object");
              cJSON_AddItemToObject(in, "properties", cJSON_CreateObject());
            }

          cJSON_AddItemToObject(item, "inputSchema", in);
          cJSON *exec = cJSON_AddObjectToObject(item, "execution");
          cJSON_AddStringToObject(exec, "taskSupport", "optional");
          cJSON_AddItemToArray(out, item);
        }
    }

  cJSON_Delete(tools);
  return reply_page(id, out, "tools", params, h);
}

static cJSON *task_obj(const mcp_task_info_t *t)
{
  char ts[40];
  cJSON *o = cJSON_CreateObject();

  if (!o)
    {
      return NULL;
    }

  cJSON_AddStringToObject(o, "taskId", t->id);
  cJSON_AddStringToObject(o, "status", mcp_task_state_name(t->state));
  mcp_iso_time(t->created_ms, ts, sizeof(ts));
  cJSON_AddStringToObject(o, "createdAt", ts);
  mcp_iso_time(t->updated_ms, ts, sizeof(ts));
  cJSON_AddStringToObject(o, "lastUpdatedAt", ts);
  if (t->ttl_ms)
    {
      cJSON_AddNumberToObject(o, "ttl", (double)t->ttl_ms);
    }
  else
    {
      cJSON_AddNullToObject(o, "ttl");
    }

  cJSON_AddNumberToObject(o, "pollInterval", t->poll_ms);
  return o;
}

static char *do_tools_call(mcp_req_t *rq, cJSON *id, cJSON *params)
{
  const proto_server_handler_t *h = rq->h;
  cJSON *name = params ? cJSON_GetObjectItem(params, "name") : NULL;

  if (!cJSON_IsString(name))
    {
      return jsonrpc_error(id, -32602, "missing tool name");
    }

  cJSON *args = cJSON_GetObjectItem(params, "arguments");
  char *args_str = args ? cJSON_PrintUnformatted(args) : strdup("{}");
  if (!args_str)
    {
      return NULL;
    }

  cJSON *task = cJSON_GetObjectItem(params, "task");
  if (cJSON_IsObject(task))
    {
      cJSON *ttl = cJSON_GetObjectItem(task, "ttl");
      uint32_t ttl_ms = (cJSON_IsNumber(ttl) && ttl->valuedouble > 0) ?
                            (uint32_t)(ttl->valuedouble > MCP_TASK_MAX_TTL ?
                                           MCP_TASK_MAX_TTL :
                                           ttl->valuedouble) :
                            0;
      mcp_task_info_t info;
      int rc = mcp_task_start(h, name->valuestring, args_str, ttl_ms, &info);
      free(args_str);
      if (rc != 0)
        {
          return jsonrpc_error(
              id, -32603, rc == -1 ? "too many tasks" : "cannot start task");
        }

      cJSON *result = cJSON_CreateObject();
      if (!result)
        {
          return NULL;
        }

      cJSON_AddItemToObject(result, "task", task_obj(&info));
      return jsonrpc_result(id, result);
    }

  bool is_error = false;
  char *out = mcp_run_tool(h, name->valuestring, args_str, &is_error);
  free(args_str);
  cJSON *result = tool_result_obj(out, is_error);
  free(out);
  return result ? jsonrpc_result(id, result) : NULL;
}

static const char *task_id_param(cJSON *params)
{
  cJSON *tid = params ? cJSON_GetObjectItem(params, "taskId") : NULL;
  return cJSON_IsString(tid) ? tid->valuestring : NULL;
}

static char *do_tasks_list(cJSON *id, cJSON *params,
                           const proto_server_handler_t *h)
{
  mcp_task_info_t infos[MCP_MAX_TASKS];
  int n = mcp_task_list(infos, MCP_MAX_TASKS);
  cJSON *arr = cJSON_CreateArray();

  for (int i = 0; arr && i < n; i++)
    {
      cJSON *o = task_obj(&infos[i]);
      if (o)
        {
          cJSON_AddItemToArray(arr, o);
        }
    }

  return reply_page(id, arr, "tasks", params, h);
}

static char *do_tasks_get(cJSON *id, cJSON *params)
{
  mcp_task_info_t info;
  const char *tid = task_id_param(params);

  if (!tid || mcp_task_get(tid, &info) != 0)
    {
      return jsonrpc_error(id, -32602, "task not found");
    }

  cJSON *o = task_obj(&info);
  return o ? jsonrpc_result(id, o) : NULL;
}

static char *do_tasks_result(cJSON *id, cJSON *params)
{
  const char *tid = task_id_param(params);
  char *json = NULL;

  if (!tid)
    {
      return jsonrpc_error(id, -32602, "missing taskId");
    }

  int rc = mcp_task_result(tid, &json, MCP_TASK_WAIT_MS);
  if (rc == -1)
    {
      return jsonrpc_error(id, -32602, "task not found");
    }

  if (rc == -2)
    {
      return jsonrpc_error(id, -32603, "task not finished, retry");
    }

  if (rc == -3)
    {
      return jsonrpc_error(id, -32603, "task cancelled");
    }

  cJSON *result = cJSON_Parse(json);
  free(json);
  if (!cJSON_IsObject(result))
    {
      cJSON_Delete(result);
      return jsonrpc_error(id, -32603, "task result unavailable");
    }

  cJSON *meta = cJSON_AddObjectToObject(result, "_meta");
  cJSON *rel = meta ? cJSON_AddObjectToObject(
                          meta, "io.modelcontextprotocol/related-task") :
                      NULL;
  if (rel)
    {
      cJSON_AddStringToObject(rel, "taskId", tid);
    }

  return jsonrpc_result(id, result);
}

static char *do_tasks_cancel(cJSON *id, cJSON *params)
{
  mcp_task_info_t info;
  const char *tid = task_id_param(params);
  int rc = tid ? mcp_task_cancel(tid, &info) : -1;

  if (rc == -1)
    {
      return jsonrpc_error(id, -32602, "task not found");
    }

  if (rc == -2)
    {
      return jsonrpc_error(id, -32602, "task already finished");
    }

  cJSON *o = task_obj(&info);
  return o ? jsonrpc_result(id, o) : NULL;
}

static char *do_resources_list(cJSON *id, cJSON *params,
                               const proto_server_handler_t *h)
{
  return reply_page(id, take_array(h->list_resources(h->handler_user)),
                    "resources", params, h);
}

static char *do_resources_read(cJSON *id, cJSON *params,
                               const proto_server_handler_t *h)
{
  cJSON *uri = params ? cJSON_GetObjectItem(params, "uri") : NULL;
  char mime[64] = "";

  if (!cJSON_IsString(uri))
    {
      return jsonrpc_error(id, -32602, "missing uri");
    }

  char *text = h->read_resource(uri->valuestring, mime, sizeof(mime),
                                h->handler_user);
  if (!text)
    {
      return jsonrpc_error(id, MCP_ERR_NOT_FOUND, "resource not found");
    }

  cJSON *result = cJSON_CreateObject();
  cJSON *contents =
      result ? cJSON_AddArrayToObject(result, "contents") : NULL;
  cJSON *item = cJSON_CreateObject();
  if (!contents || !item)
    {
      cJSON_Delete(result);
      cJSON_Delete(item);
      free(text);
      return NULL;
    }

  cJSON_AddStringToObject(item, "uri", uri->valuestring);
  cJSON_AddStringToObject(item, "mimeType", mime[0] ? mime : "text/plain");
  cJSON_AddStringToObject(item, "text", text);
  cJSON_AddItemToArray(contents, item);
  free(text);
  return jsonrpc_result(id, result);
}

static char *do_prompts_list(cJSON *id, cJSON *params,
                             const proto_server_handler_t *h)
{
  return reply_page(id, take_array(h->list_prompts(h->handler_user)),
                    "prompts", params, h);
}

static char *do_prompts_get(cJSON *id, cJSON *params,
                            const proto_server_handler_t *h)
{
  cJSON *name = params ? cJSON_GetObjectItem(params, "name") : NULL;
  cJSON *args = params ? cJSON_GetObjectItem(params, "arguments") : NULL;

  if (!cJSON_IsString(name))
    {
      return jsonrpc_error(id, -32602, "missing prompt name");
    }

  char *args_str =
      cJSON_IsObject(args) ? cJSON_PrintUnformatted(args) : strdup("{}");
  if (!args_str)
    {
      return NULL;
    }

  char *out = h->get_prompt(name->valuestring, args_str, h->handler_user);
  free(args_str);
  if (!out)
    {
      return jsonrpc_error(id, -32602, "unknown prompt");
    }

  cJSON *result = cJSON_Parse(out);
  free(out);
  if (!cJSON_IsObject(result))
    {
      cJSON_Delete(result);
      return jsonrpc_error(id, -32603, "invalid prompt");
    }

  return jsonrpc_result(id, result);
}

static char *do_set_level(mcp_req_t *rq, cJSON *id, cJSON *params)
{
  cJSON *lv = params ? cJSON_GetObjectItem(params, "level") : NULL;
  int level = cJSON_IsString(lv) ? mcp_level_from_name(lv->valuestring) : -1;

  if (level < 0)
    {
      return jsonrpc_error(id, -32602, "invalid log level");
    }

  if (rq->sid[0])
    {
      mcp_session_set_level(rq->sid, level);
    }

  cJSON *result = cJSON_CreateObject();
  return result ? jsonrpc_result(id, result) : NULL;
}

static char *do_complete(cJSON *id, cJSON *params,
                         const proto_server_handler_t *h)
{
  cJSON *ref = params ? cJSON_GetObjectItem(params, "ref") : NULL;
  cJSON *arg = params ? cJSON_GetObjectItem(params, "argument") : NULL;
  cJSON *type = ref ? cJSON_GetObjectItem(ref, "type") : NULL;
  cJSON *an = arg ? cJSON_GetObjectItem(arg, "name") : NULL;
  cJSON *av = arg ? cJSON_GetObjectItem(arg, "value") : NULL;
  cJSON *rv = NULL;

  if (cJSON_IsString(type))
    {
      rv = cJSON_GetObjectItem(
          ref,
          strcmp(type->valuestring, "ref/resource") == 0 ? "uri" : "name");
    }

  if (!cJSON_IsString(rv) || !cJSON_IsString(an) || !cJSON_IsString(av))
    {
      return jsonrpc_error(id, -32602, "invalid completion request");
    }

  cJSON *all = take_array(h->complete(type->valuestring, rv->valuestring,
                                      an->valuestring, av->valuestring,
                                      h->handler_user));
  cJSON *result = cJSON_CreateObject();
  cJSON *comp =
      result ? cJSON_AddObjectToObject(result, "completion") : NULL;
  cJSON *values = comp ? cJSON_AddArrayToObject(comp, "values") : NULL;
  if (!values)
    {
      cJSON_Delete(all);
      cJSON_Delete(result);
      return NULL;
    }

  int total = 0;
  cJSON *v = NULL;
  cJSON_ArrayForEach (v, all)
    {
      if (!cJSON_IsString(v))
        {
          continue;
        }

      if (total < MCP_COMPLETION_MAX)
        {
          cJSON_AddItemToArray(values, cJSON_CreateString(v->valuestring));
        }

      total++;
    }

  cJSON_Delete(all);
  cJSON_AddNumberToObject(comp, "total", total);
  cJSON_AddBoolToObject(comp, "hasMore", total > MCP_COMPLETION_MAX);
  return jsonrpc_result(id, result);
}

/* Returns the reply body; "" means "no body" (HTTP 202); NULL is OOM. */

static char *dispatch(mcp_req_t *rq, const char *body)
{
  const proto_server_handler_t *h = rq->h;
  cJSON *req = cJSON_Parse(body);

  if (!req)
    {
      return jsonrpc_error(NULL, -32700, "parse error");
    }

  cJSON *method = cJSON_GetObjectItem(req, "method");
  cJSON *id = cJSON_GetObjectItem(req, "id");
  cJSON *params = cJSON_GetObjectItem(req, "params");
  char *resp = NULL;

  if (!cJSON_IsString(method))
    {
      /* A client answering a server request carries result or error. */

      if (cJSON_GetObjectItem(req, "result") ||
          cJSON_GetObjectItem(req, "error"))
        {
          resp = strdup("");
        }
      else
        {
          resp = jsonrpc_error(id, -32600, "invalid request");
        }

      cJSON_Delete(req);
      return resp;
    }

  const char *m = method->valuestring;

  if (strcmp(m, "initialize") != 0 && rq->sid[0] &&
      mcp_session_touch(rq->sid) != 0)
    {
      rq->status = 404;
      resp = jsonrpc_error(id, -32001, "session not found");
      cJSON_Delete(req);
      return resp;
    }

  /* A request without an id is a notification and is never answered. */

  if (!id)
    {
      if (strcmp(m, "notifications/initialized") == 0 && rq->sid[0])
        {
          mcp_session_mark_initialized(rq->sid);
        }

      resp = strdup("");
    }
  else if (strcmp(m, "initialize") == 0)
    {
      resp = do_initialize(rq, id, params);
    }
  else if (strcmp(m, "ping") == 0)
    {
      cJSON *r = cJSON_CreateObject();
      resp = r ? jsonrpc_result(id, r) : NULL;
    }
  else if (strcmp(m, "tools/list") == 0)
    {
      resp = do_tools_list(id, params, h);
    }
  else if (strcmp(m, "tools/call") == 0)
    {
      resp = do_tools_call(rq, id, params);
    }
  else if (strcmp(m, "tasks/list") == 0)
    {
      resp = do_tasks_list(id, params, h);
    }
  else if (strcmp(m, "tasks/get") == 0)
    {
      resp = do_tasks_get(id, params);
    }
  else if (strcmp(m, "tasks/result") == 0)
    {
      resp = do_tasks_result(id, params);
    }
  else if (strcmp(m, "tasks/cancel") == 0)
    {
      resp = do_tasks_cancel(id, params);
    }
  else if (strcmp(m, "logging/setLevel") == 0)
    {
      resp = do_set_level(rq, id, params);
    }
  else if (h->list_resources && h->read_resource &&
           strcmp(m, "resources/list") == 0)
    {
      resp = do_resources_list(id, params, h);
    }
  else if (h->list_resources && h->read_resource &&
           strcmp(m, "resources/read") == 0)
    {
      resp = do_resources_read(id, params, h);
    }
  else if (h->list_resources && h->read_resource &&
           strcmp(m, "resources/templates/list") == 0)
    {
      resp = reply_page(id, cJSON_CreateArray(), "resourceTemplates", params,
                        h);
    }
  else if (h->list_prompts && h->get_prompt &&
           strcmp(m, "prompts/list") == 0)
    {
      resp = do_prompts_list(id, params, h);
    }
  else if (h->list_prompts && h->get_prompt && strcmp(m, "prompts/get") == 0)
    {
      resp = do_prompts_get(id, params, h);
    }
  else if (h->complete && strcmp(m, "completion/complete") == 0)
    {
      resp = do_complete(id, params, h);
    }
  else
    {
      resp = jsonrpc_error(id, -32601, "method not found");
    }

  cJSON_Delete(req);
  return resp;
}

static bool token_equal(const char *a, const char *b)
{
  size_t la = strlen(a);
  size_t lb = strlen(b);
  unsigned diff = (unsigned)(la ^ lb);

  for (size_t i = 0; i < lb; i++)
    {
      diff |=
          (unsigned)((unsigned char)a[i < la ? i : 0] ^ (unsigned char)b[i]);
    }

  return diff == 0;
}

static bool authorized(const char *buf, const proto_server_handler_t *h)
{
  char val[192];

  if (!h->auth_token || !h->auth_token[0])
    {
      return true;
    }

  if (proto_http_header(buf, "Authorization", val, sizeof(val)) != 0 ||
      strncmp(val, "Bearer ", 7) != 0)
    {
      return false;
    }

  return token_equal(val + 7, h->auth_token);
}

static void respond_text(int fd, int status, const char *text,
                         const char *extra, const char *body)
{
  proto_http_respond_ex(fd, status, text, "application/json", extra, body);
}

static void handle_post(int fd, const char *buf, int buf_len,
                        const proto_server_handler_t *h)
{
  char ver[24];
  char body[4096];

  if (proto_http_header(buf, "MCP-Protocol-Version", ver, sizeof(ver)) ==
          0 &&
      !proto_mcp_version_supported(ver))
    {
      respond_text(fd, 400, "Bad Request", NULL,
                   "{\"error\":\"unsupported MCP-Protocol-Version\"}");
      return;
    }

  int rc = proto_http_read_body(fd, buf, buf_len, body, sizeof(body));
  if (rc == -2)
    {
      respond_text(fd, 413, "Payload Too Large", NULL,
                   "{\"error\":\"body too large\"}");
      return;
    }

  if (rc < 0)
    {
      respond_text(fd, 400, "Bad Request", NULL, "{\"error\":\"no body\"}");
      return;
    }

  mcp_req_t rq;
  memset(&rq, 0, sizeof(rq));
  rq.h = h;
  rq.status = 200;
  proto_http_header(buf, "Mcp-Session-Id", rq.sid, sizeof(rq.sid));

  char *resp = dispatch(&rq, body);
  if (!resp)
    {
      respond_text(fd, 500, "Internal Server Error", NULL,
                   "{\"error\":\"OOM\"}");
      return;
    }

  if (resp[0] == '\0')
    {
      respond_text(fd, 202, "Accepted", NULL, NULL);
    }
  else
    {
      char extra[64] = "";
      if (rq.new_sid[0])
        {
          snprintf(extra, sizeof(extra), "Mcp-Session-Id: %s\r\n",
                   rq.new_sid);
        }

      respond_text(fd, rq.status, rq.status == 404 ? "Not Found" : "OK",
                   extra, resp);
    }

  free(resp);
}

/* Holds the calling thread until the client leaves, the session ends or
 * the stream times out.
 */

static void handle_get(int fd, const char *buf,
                       const proto_server_handler_t *h)
{
  static const char hdr[] = "HTTP/1.1 200 OK\r\n"
                            "Content-Type: text/event-stream\r\n"
                            "Cache-Control: no-cache\r\n"
                            "Connection: close\r\n"
                            "Access-Control-Allow-Origin: *\r\n\r\n";
  char sid[MCP_ID_LEN];
  char accept[96];

  if (proto_http_header(buf, "Mcp-Session-Id", sid, sizeof(sid)) != 0)
    {
      respond_text(fd, 405, "Method Not Allowed", "Allow: POST, DELETE\r\n",
                   "{\"error\":\"GET needs an Mcp-Session-Id\"}");
      return;
    }

  if (proto_http_header(buf, "Accept", accept, sizeof(accept)) != 0 ||
      !agent_os_strcasestr(accept, "text/event-stream"))
    {
      respond_text(fd, 406, "Not Acceptable", NULL,
                   "{\"error\":\"Accept must include text/event-stream\"}");
      return;
    }

  int rc = mcp_session_stream_begin(sid);
  if (rc == -1)
    {
      respond_text(fd, 404, "Not Found", NULL,
                   "{\"error\":\"session not found\"}");
      return;
    }

  if (rc == -2)
    {
      respond_text(fd, 409, "Conflict", NULL,
                   "{\"error\":\"stream already open\"}");
      return;
    }

  if (proto_http_send_all(fd, hdr, sizeof(hdr) - 1) != 0)
    {
      mcp_session_stream_end(sid);
      return;
    }

  uint32_t start = agent_os_ms();
  uint32_t last = start;
  uint32_t max_ms =
      (uint32_t)(h->sse_max_sec > 0 ? h->sse_max_sec : MCP_SSE_DEFAULT_SEC) *
      1000u;

  while (proto_server_handler() &&
         (uint32_t)(agent_os_ms() - start) < max_ms)
    {
      char *msg = NULL;
      int r = mcp_session_pop(sid, &msg);

      if (r < 0)
        {
          break;
        }

      if (r == 1)
        {
          size_t n = strlen(msg) + 24;
          char *ev = malloc(n);
          int ok = -1;
          if (ev)
            {
              int len = snprintf(ev, n, "event: message\ndata: %s\n\n", msg);
              ok = proto_http_send_all(fd, ev, (size_t)len);
            }

          free(ev);
          free(msg);
          if (ok != 0)
            {
              break;
            }

          last = agent_os_ms();
        }
      else if ((uint32_t)(agent_os_ms() - last) >= MCP_SSE_KEEPALIVE_MS)
        {
          static const char ka[] = ": keepalive\n\n";
          if (proto_http_send_all(fd, ka, sizeof(ka) - 1) != 0)
            {
              break;
            }

          last = agent_os_ms();
        }
      else
        {
          agent_os_sleep_ms(MCP_SSE_POLL_MS);
        }
    }

  mcp_session_stream_end(sid);
}

static void handle_delete(int fd, const char *buf)
{
  char sid[MCP_ID_LEN];

  if (proto_http_header(buf, "Mcp-Session-Id", sid, sizeof(sid)) != 0)
    {
      respond_text(fd, 405, "Method Not Allowed", "Allow: POST, GET\r\n",
                   "{\"error\":\"DELETE needs an Mcp-Session-Id\"}");
      return;
    }

  if (mcp_session_delete(sid) != 0)
    {
      respond_text(fd, 404, "Not Found", NULL,
                   "{\"error\":\"session not found\"}");
      return;
    }

  respond_text(fd, 200, "OK", NULL, NULL);
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

bool mcp_server_try_handle(int fd, const char *buf, int buf_len,
                           const char *method, const char *path)
{
  if (strcmp(path, "/mcp") != 0)
    {
      return false;
    }

  const proto_server_handler_t *h = proto_server_handler();
  if (!h)
    {
      return false;
    }

  if (!authorized(buf, h))
    {
      proto_http_respond_ex(fd, 401, "Unauthorized", "application/json",
                            "WWW-Authenticate: Bearer\r\n",
                            "{\"error\":\"unauthorized\"}");
      return true;
    }

  if (strcmp(method, "POST") == 0)
    {
      handle_post(fd, buf, buf_len, h);
    }
  else if (strcmp(method, "GET") == 0)
    {
      handle_get(fd, buf, h);
    }
  else if (strcmp(method, "DELETE") == 0)
    {
      handle_delete(fd, buf);
    }
  else
    {
      respond_text(fd, 405, "Method Not Allowed",
                   "Allow: POST, GET, DELETE\r\n",
                   "{\"error\":\"method not allowed\"}");
    }

  return true;
}

#endif /* CONFIG_PROTO_ADAPTER_SERVER */
