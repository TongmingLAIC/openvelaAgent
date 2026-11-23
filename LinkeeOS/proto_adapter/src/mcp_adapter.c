/****************************************************************************
 * apps/frameworks/agent/proto_adapter/src/mcp_adapter.c
 *
 * MCP client adapter: JSON-RPC 2.0 over the injected HTTP transport.
 * Ported from watch_agent mcp_client.c, with vela_tls replaced by the
 * injected proto_transport_t and URL split locally (no url_parse dep).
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

#include "cJSON.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#define TAG "mcp_adapter"

/****************************************************************************
 * Private Data
 ****************************************************************************/

static atomic_int s_req_id = 1;

/****************************************************************************
 * Private Types
 ****************************************************************************/

typedef struct
{
  char *data;
  size_t len;
  size_t cap;
} sink_t;

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static void sink_cb(const char *data, size_t len, void *ctx)
{
  sink_t *s = (sink_t *)ctx;
  if (!s->data || s->len + len + 1 > s->cap)
    {
      size_t newcap = s->cap ? s->cap : 2048;
      while (s->len + len + 1 > newcap)
        {
          newcap *= 2;
        }

      char *p = realloc(s->data, newcap);
      if (!p)
        {
          return; /* drop fragment on OOM; parse will fail cleanly */
        }

      s->data = p;
      s->cap = newcap;
    }

  memcpy(s->data + s->len, data, len);
  s->len += len;
  s->data[s->len] = '\0';
}

static int mcp_url_split(const char *url, char *host, size_t host_sz,
                         char *port, size_t port_sz, char *path,
                         size_t path_sz, bool *use_tls)
{
  if (!url)
    {
      return -1;
    }

  bool tls = false;
  const char *p = url;
  if (strncmp(p, "https://", 8) == 0)
    {
      tls = true;
      p += 8;
    }
  else if (strncmp(p, "http://", 7) == 0)
    {
      p += 7;
    }

  if (use_tls)
    {
      *use_tls = tls;
    }

  const char *slash = strchr(p, '/');
  const char *hostport_end = slash ? slash : p + strlen(p);

  const char *colon = memchr(p, ':', (size_t)(hostport_end - p));
  if (colon)
    {
      size_t hlen = (size_t)(colon - p);
      if (hlen >= host_sz)
        hlen = host_sz - 1;
      memcpy(host, p, hlen);
      host[hlen] = '\0';
      size_t plen = (size_t)(hostport_end - colon - 1);
      if (plen >= port_sz)
        plen = port_sz - 1;
      memcpy(port, colon + 1, plen);
      port[plen] = '\0';
    }
  else
    {
      size_t hlen = (size_t)(hostport_end - p);
      if (hlen >= host_sz)
        hlen = host_sz - 1;
      memcpy(host, p, hlen);
      host[hlen] = '\0';
      strncpy(port, tls ? "443" : "80", port_sz - 1);
      port[port_sz - 1] = '\0';
    }

  if (slash)
    {
      strncpy(path, slash, path_sz - 1);
      path[path_sz - 1] = '\0';
    }
  else
    {
      strncpy(path, "/", path_sz - 1);
      path[path_sz - 1] = '\0';
    }

  return 0;
}

static char *build_jsonrpc(const char *method, cJSON *params)
{
  cJSON *req = cJSON_CreateObject();
  if (!req)
    {
      cJSON_Delete(params);
      return NULL;
    }

  cJSON_AddStringToObject(req, "jsonrpc", "2.0");
  cJSON_AddStringToObject(req, "method", method);
  cJSON_AddNumberToObject(req, "id", atomic_fetch_add(&s_req_id, 1));
  if (params)
    {
      cJSON_AddItemToObject(req, "params", params);
    }
  else
    {
      cJSON_AddItemToObject(req, "params", cJSON_CreateObject());
    }

  char *json = cJSON_PrintUnformatted(req);
  cJSON_Delete(req);
  return json;
}

static char *build_notification(const char *method)
{
  cJSON *req = cJSON_CreateObject();
  if (!req)
    {
      return NULL;
    }

  cJSON_AddStringToObject(req, "jsonrpc", "2.0");
  cJSON_AddStringToObject(req, "method", method);
  char *json = cJSON_PrintUnformatted(req);
  cJSON_Delete(req);
  return json;
}

static void sse_flush(char *ev, size_t *ev_len, char **found)
{
  if (*ev_len == 0)
    {
      return;
    }

  ev[*ev_len] = '\0';
  *ev_len = 0;
  cJSON *j = cJSON_Parse(ev);
  if (j &&
      (cJSON_GetObjectItem(j, "result") || cJSON_GetObjectItem(j, "error")))
    {
      free(*found);
      *found = strdup(ev);
    }

  cJSON_Delete(j);
}

/* Streamable-HTTP servers may answer a POST with an SSE stream instead of
 * plain JSON. Returns the data of the last event that is a JSON-RPC
 * response (has result or error), heap-allocated; NULL if none. A
 * multi-line event's data lines are joined with '\n' as SSE specifies.
 */

static char *sse_extract_response(const char *body)
{
  char *ev = malloc(strlen(body) + 1);
  if (!ev)
    {
      return NULL;
    }

  size_t ev_len = 0;
  char *found = NULL;

  const char *p = body;
  while (*p)
    {
      const char *eol = strchr(p, '\n');
      size_t n = eol ? (size_t)(eol - p) : strlen(p);
      const char *next = eol ? eol + 1 : p + n;
      if (n > 0 && p[n - 1] == '\r')
        {
          n--;
        }

      if (n == 0)
        {
          sse_flush(ev, &ev_len, &found);
        }
      else if (n >= 5 && strncmp(p, "data:", 5) == 0)
        {
          const char *d = p + 5;
          if (d < p + n && *d == ' ')
            {
              d++;
            }

          size_t dn = (size_t)(p + n - d);
          if (ev_len)
            {
              ev[ev_len++] = '\n';
            }

          memcpy(ev + ev_len, d, dn);
          ev_len += dn;
        }

      p = next;
    }

  sse_flush(ev, &ev_len, &found);
  free(ev);
  return found;
}

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#define MCP_TRUNC_TEXT_MAX 8192
#define MCP_TRUNC_MARK "\n[truncated]"

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static int hex4(const char *p)
{
  int v = 0;
  for (int i = 0; i < 4; i++)
    {
      char c = p[i];
      v <<= 4;
      if (c >= '0' && c <= '9')
        {
          v |= c - '0';
        }
      else if (c >= 'a' && c <= 'f')
        {
          v |= c - 'a' + 10;
        }
      else if (c >= 'A' && c <= 'F')
        {
          v |= c - 'A' + 10;
        }
      else
        {
          return -1;
        }
    }

  return v;
}

static size_t put_utf8(char *out, int cp)
{
  if (cp < 0x80)
    {
      out[0] = (char)cp;
      return 1;
    }

  if (cp < 0x800)
    {
      out[0] = (char)(0xc0 | (cp >> 6));
      out[1] = (char)(0x80 | (cp & 0x3f));
      return 2;
    }

  out[0] = (char)(0xe0 | (cp >> 12));
  out[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
  out[2] = (char)(0x80 | (cp & 0x3f));
  return 3;
}

/* A tools/call body the transport cut short (or that is otherwise not
 * valid JSON) still usually starts with content[0].text. The agent only
 * keeps a few KB of tool output, so the start of that string is decoded
 * up to MCP_TRUNC_TEXT_MAX and returned as a normal result with a
 * truncation mark. Returns NULL when no text field is found.
 */

static cJSON *truncated_text_result(const char *body)
{
  const char *p = strstr(body, "\"text\":");
  if (!p)
    {
      return NULL;
    }

  p += 7;
  while (*p == ' ')
    {
      p++;
    }

  if (*p != '"')
    {
      return NULL;
    }

  p++;

  char *out = malloc(MCP_TRUNC_TEXT_MAX + sizeof(MCP_TRUNC_MARK));
  if (!out)
    {
      return NULL;
    }

  size_t n = 0;
  while (*p && *p != '"' && n + 4 < MCP_TRUNC_TEXT_MAX)
    {
      if (*p != '\\')
        {
          out[n++] = *p++;
          continue;
        }

      char e = p[1];
      if (!e)
        {
          break;
        }

      p += 2;
      switch (e)
        {
          case 'n':
            out[n++] = '\n';
            break;
          case 't':
            out[n++] = '\t';
            break;
          case 'r':
            out[n++] = '\r';
            break;
          case 'b':
            out[n++] = '\b';
            break;
          case 'f':
            out[n++] = '\f';
            break;
          case 'u':
            {
              int cp = (strlen(p) >= 4) ? hex4(p) : -1;
              if (cp < 0)
                {
                  goto done;
                }

              p += 4;

              /* Surrogate halves are dropped; BMP is enough for a preview.
               */

              if (cp < 0xd800 || cp > 0xdfff)
                {
                  n += put_utf8(out + n, cp);
                }
              break;
            }

          default:
            out[n++] = e;
            break;
        }
    }

done:

  /* Do not end inside a UTF-8 sequence cut by the transport. */

  while (n > 0 && ((unsigned char)out[n - 1] & 0xc0) == 0x80)
    {
      n--;
    }

  if (n > 0 && ((unsigned char)out[n - 1] & 0xc0) == 0xc0)
    {
      n--;
    }

  memcpy(out + n, MCP_TRUNC_MARK, sizeof(MCP_TRUNC_MARK));

  cJSON *result = cJSON_CreateObject();
  cJSON *content = cJSON_AddArrayToObject(result, "content");
  cJSON *item = cJSON_CreateObject();
  cJSON_AddStringToObject(item, "type", "text");
  cJSON_AddStringToObject(item, "text", out);
  cJSON_AddItemToArray(content, item);
  free(out);
  return result;
}

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/* Per-endpoint session cache *
 * A stateful server hands out Mcp-Session-Id on initialize. The id and the
 * negotiated version are cached per endpoint name, so initialize runs once
 * and not before every request.
 */

#define MCP_ERR_METHOD_NOT_FOUND (-32601)
#define MCP_CLI_SID_LEN 96
#define MCP_CLI_MAX_PAGES 32
#define MCP_CLI_CURSOR_LEN 128

/****************************************************************************
 * Private Types
 ****************************************************************************/

typedef struct
{
  char sid[MCP_CLI_SID_LEN]; /* "" for a stateless server */
  char ver[16];              /* negotiated protocolVersion, "" before init */
} mcp_ctx_t;

typedef struct
{
  bool used;
  char name[64];
  mcp_ctx_t ctx;
} mcp_cli_sess_t;

/****************************************************************************
 * Private Data
 ****************************************************************************/

static mcp_cli_sess_t s_cs[PROTO_ADAPTER_MAX_ENDPOINTS];

static agent_os_mutex_t s_cs_lock = AGENT_OS_MUTEX_INITIALIZER;

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static mcp_cli_sess_t *cs_find_locked(const char *name)
{
  for (int i = 0; i < PROTO_ADAPTER_MAX_ENDPOINTS; i++)
    {
      if (s_cs[i].used && strcmp(s_cs[i].name, name) == 0)
        {
          return &s_cs[i];
        }
    }

  return NULL;
}

static bool cs_get(const char *name, mcp_ctx_t *ctx)
{
  agent_os_mutex_lock(&s_cs_lock);
  mcp_cli_sess_t *c = cs_find_locked(name);
  if (c)
    {
      *ctx = c->ctx;
    }

  agent_os_mutex_unlock(&s_cs_lock);
  return c != NULL;
}

static void cs_set(const char *name, const mcp_ctx_t *ctx)
{
  agent_os_mutex_lock(&s_cs_lock);
  mcp_cli_sess_t *c = cs_find_locked(name);
  for (int i = 0; !c && i < PROTO_ADAPTER_MAX_ENDPOINTS; i++)
    {
      if (!s_cs[i].used)
        {
          c = &s_cs[i];
        }
    }

  if (c)
    {
      c->used = true;
      snprintf(c->name, sizeof(c->name), "%s", name);
      c->ctx = *ctx;
    }

  agent_os_mutex_unlock(&s_cs_lock);
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

void mcp_adapter_forget(const char *name)
{
  agent_os_mutex_lock(&s_cs_lock);
  for (int i = 0; i < PROTO_ADAPTER_MAX_ENDPOINTS; i++)
    {
      if (s_cs[i].used && (!name || strcmp(s_cs[i].name, name) == 0))
        {
          memset(&s_cs[i], 0, sizeof(s_cs[i]));
        }
    }

  agent_os_mutex_unlock(&s_cs_lock);
}

/****************************************************************************
 * Private Types
 ****************************************************************************/

typedef struct
{
  char sid[MCP_CLI_SID_LEN];
} hdr_sink_t;

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static bool name_equal_ci(const char *a, const char *b)
{
  for (; *a && *b; a++, b++)
    {
      char x = *a;
      char y = *b;
      if (x >= 'A' && x <= 'Z')
        {
          x = (char)(x - 'A' + 'a');
        }

      if (y >= 'A' && y <= 'Z')
        {
          y = (char)(y - 'A' + 'a');
        }

      if (x != y)
        {
          return false;
        }
    }

  return *a == *b;
}

static void header_cb(const char *name, const char *value, void *ctx)
{
  hdr_sink_t *h = (hdr_sink_t *)ctx;

  if (name && value && name_equal_ci(name, "Mcp-Session-Id"))
    {
      snprintf(h->sid, sizeof(h->sid), "%s", value);
    }
}

/* POST body; the response body is left in sink. Returns the HTTP status
 * or the transport's negative error. A session id announced by the server
 * lands in sid_out when it is not NULL.
 */

static int mcp_post(const proto_endpoint_t *ep, const proto_transport_t *tr,
                    const mcp_ctx_t *ctx, const char *body, sink_t *sink,
                    char *sid_out, size_t sid_out_sz)
{
  char host[128];
  char port[8];
  char path[128];
  bool use_tls = false;
  if (mcp_url_split(ep->endpoint, host, sizeof(host), port, sizeof(port),
                    path, sizeof(path), &use_tls) != 0)
    {
      return -1;
    }

  char headers[512];
  int hn = snprintf(headers, sizeof(headers),
                    "Content-Type: application/json\r\n"
                    "Accept: application/json, text/event-stream\r\n"
                    "Connection: close\r\n");
  if (ep->token[0] && hn > 0 && hn < (int)sizeof(headers))
    {
      hn += snprintf(headers + hn, sizeof(headers) - hn,
                     "Authorization: Bearer %s\r\n", ep->token);
    }

  if (ctx && ctx->sid[0] && hn > 0 && hn < (int)sizeof(headers))
    {
      hn += snprintf(headers + hn, sizeof(headers) - hn,
                     "Mcp-Session-Id: %s\r\n", ctx->sid);
    }

  if (ctx && ctx->ver[0] && hn > 0 && hn < (int)sizeof(headers))
    {
      snprintf(headers + hn, sizeof(headers) - hn,
               "MCP-Protocol-Version: %s\r\n", ctx->ver);
    }

  hdr_sink_t hs;

  memset(&hs, 0, sizeof(hs));
  int status;
  if (tr->request_ex)
    {
      status = tr->request_ex(host, port, use_tls, path, "POST", headers,
                              body, strlen(body), sink_cb, sink, header_cb,
                              &hs, tr->transport_user);
    }
  else
    {
      status = tr->request(host, port, use_tls, path, "POST", headers, body,
                           strlen(body), sink_cb, sink, tr->transport_user);
    }

  if (sid_out && sid_out_sz > 0)
    {
      snprintf(sid_out, sid_out_sz, "%s", hs.sid);
    }

  return status;
}

/* One request/response exchange. params is consumed. Returns the detached
 * "result", or NULL on any failure; *status_out is the HTTP status, and
 * becomes the JSON-RPC error code when the server answered with an error.
 */

static cJSON *mcp_rpc(const proto_endpoint_t *ep,
                      const proto_transport_t *tr, const mcp_ctx_t *ctx,
                      const char *method, cJSON *params, int *status_out,
                      char *sid_out, size_t sid_out_sz)
{
  char *body = build_jsonrpc(method, params);
  if (!body)
    {
      return NULL;
    }

  sink_t sink;

  memset(&sink, 0, sizeof(sink));
  int status = mcp_post(ep, tr, ctx, body, &sink, sid_out, sid_out_sz);
  free(body);
  if (status_out)
    {
      *status_out = status;
    }

  if (status < 200 || status >= 300 || !sink.data)
    {
      syslog(LOG_ERR, "[%s] %s %s failed: HTTP %d\n", TAG, ep->name, method,
             status);
      free(sink.data);
      return NULL;
    }

  cJSON *root = cJSON_Parse(sink.data);
  if (!root)
    {
      char *json = sse_extract_response(sink.data);
      root = json ? cJSON_Parse(json) : NULL;
      free(json);
    }

  if (!root)
    {
      cJSON *partial = strcmp(method, "tools/call") == 0 ?
                           truncated_text_result(sink.data) :
                           NULL;
      free(sink.data);
      if (partial)
        {
          syslog(LOG_WARNING,
                 "[%s] %s %s: incomplete response, using "
                 "truncated text\n",
                 TAG, ep->name, method);
          return partial;
        }

      syslog(LOG_ERR, "[%s] %s %s: unparsable response\n", TAG, ep->name,
             method);
      return NULL;
    }

  free(sink.data);
  cJSON *err = cJSON_GetObjectItem(root, "error");
  if (err)
    {
      cJSON *msg = cJSON_GetObjectItem(err, "message");
      cJSON *code = cJSON_GetObjectItem(err, "code");

      if (status_out && cJSON_IsNumber(code))
        {
          *status_out = code->valueint;
        }

      syslog(LOG_ERR, "[%s] %s JSON-RPC error: %s\n", TAG, ep->name,
             cJSON_IsString(msg) ? msg->valuestring : "unknown");
      cJSON_Delete(root);
      return NULL;
    }

  cJSON *result = cJSON_DetachItemFromObject(root, "result");
  cJSON_Delete(root);
  return result;
}

static void mcp_notify(const proto_endpoint_t *ep,
                       const proto_transport_t *tr, const mcp_ctx_t *ctx,
                       const char *method)
{
  char *body = build_notification(method);
  if (!body)
    {
      return;
    }

  sink_t sink;

  memset(&sink, 0, sizeof(sink));
  int status = mcp_post(ep, tr, ctx, body, &sink, NULL, 0);
  free(body);
  free(sink.data);
  if (status < 200 || status >= 300)
    {
      /* Older servers may not know the notification; not fatal. */

      syslog(LOG_WARNING, "[%s] %s %s: HTTP %d\n", TAG, ep->name, method,
             status);
    }
}

/* initialize + notifications/initialized, once per endpoint. Fills ctx. */

static int mcp_open(const proto_endpoint_t *ep, const proto_transport_t *tr,
                    mcp_ctx_t *ctx)
{
  if (cs_get(ep->name, ctx))
    {
      return 0;
    }

  cJSON *ip = cJSON_CreateObject();
  if (!ip)
    {
      return -1;
    }

  cJSON_AddItemToObject(ip, "capabilities", cJSON_CreateObject());
  cJSON *info = cJSON_AddObjectToObject(ip, "clientInfo");
  if (info)
    {
      cJSON_AddStringToObject(info, "name", "agent");
      cJSON_AddStringToObject(info, "version", "1.0.0");
    }

  cJSON_AddStringToObject(ip, "protocolVersion", PROTO_MCP_LATEST_VERSION);

  mcp_ctx_t fresh;

  memset(&fresh, 0, sizeof(fresh));
  char sid[MCP_CLI_SID_LEN] = "";
  cJSON *init =
      mcp_rpc(ep, tr, &fresh, "initialize", ip, NULL, sid, sizeof(sid));
  if (!init)
    {
      return -1;
    }

  cJSON *pv = cJSON_GetObjectItem(init, "protocolVersion");
  snprintf(fresh.ver, sizeof(fresh.ver), "%s",
           cJSON_IsString(pv) ? pv->valuestring : "2024-11-05");
  snprintf(fresh.sid, sizeof(fresh.sid), "%s", sid);
  cJSON_Delete(init);

  mcp_notify(ep, tr, &fresh, "notifications/initialized");
  cs_set(ep->name, &fresh);
  *ctx = fresh;
  return 0;
}

/* Request on an open session. A server that dropped the session answers
 * 404; the session is then re-opened and the request sent once more.
 * params is consumed.
 */

static cJSON *mcp_call_ex(const proto_endpoint_t *ep,
                          const proto_transport_t *tr, const char *method,
                          cJSON *params, int *status_out)
{
  mcp_ctx_t ctx;
  cJSON *result = NULL;
  int status = 0;

  for (int attempt = 0; attempt < 2; attempt++)
    {
      if (mcp_open(ep, tr, &ctx) != 0)
        {
          break;
        }

      status = 0;
      result = mcp_rpc(ep, tr, &ctx, method, cJSON_Duplicate(params, true),
                       &status, NULL, 0);
      if (result || status != 404 || !ctx.sid[0])
        {
          break;
        }

      mcp_adapter_forget(ep->name);
    }

  cJSON_Delete(params);
  if (status_out)
    {
      *status_out = status;
    }

  return result;
}

static cJSON *mcp_call(const proto_endpoint_t *ep,
                       const proto_transport_t *tr, const char *method,
                       cJSON *params)
{
  return mcp_call_ex(ep, tr, method, params, NULL);
}

/* Every page of a list method, merged into one array of the items found
 * under key. NULL when any page fails.
 */

static cJSON *mcp_list_all(const proto_endpoint_t *ep,
                           const proto_transport_t *tr, const char *method,
                           const char *key)
{
  cJSON *all = cJSON_CreateArray();
  char cursor[MCP_CLI_CURSOR_LEN] = "";

  if (!all)
    {
      return NULL;
    }

  for (int page = 0; page < MCP_CLI_MAX_PAGES; page++)
    {
      cJSON *params = NULL;
      if (cursor[0])
        {
          params = cJSON_CreateObject();
          if (params)
            {
              cJSON_AddStringToObject(params, "cursor", cursor);
            }
        }

      cJSON *result = mcp_call(ep, tr, method, params);
      if (!result)
        {
          cJSON_Delete(all);
          return NULL;
        }

      cJSON *items = cJSON_GetObjectItem(result, key);
      cJSON *it = NULL;
      if (cJSON_IsArray(items))
        {
          cJSON_ArrayForEach (it, items)
            {
              cJSON *dup = cJSON_Duplicate(it, true);
              if (dup)
                {
                  cJSON_AddItemToArray(all, dup);
                }
            }
        }

      cJSON *next = cJSON_GetObjectItem(result, "nextCursor");
      bool more = cJSON_IsString(next) && next->valuestring[0] &&
                  strlen(next->valuestring) < sizeof(cursor);
      if (more)
        {
          snprintf(cursor, sizeof(cursor), "%s", next->valuestring);
        }

      cJSON_Delete(result);
      if (!more)
        {
          return all;
        }
    }

  syslog(LOG_WARNING, "[%s] %s %s: stopped after %d pages\n", TAG, ep->name,
         method, MCP_CLI_MAX_PAGES);
  return all;
}

static int print_result(cJSON *result, char *out, size_t out_size)
{
  if (!result)
    {
      return -1;
    }

  char *s = cJSON_PrintUnformatted(result);
  cJSON_Delete(result);
  if (!s)
    {
      return -1;
    }

  strncpy(out, s, out_size - 1);
  out[out_size - 1] = '\0';
  free(s);
  return 0;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

char *mcp_adapter_discover(const proto_endpoint_t *ep,
                           const proto_transport_t *tr)
{
  cJSON *tools = mcp_list_all(ep, tr, "tools/list", "tools");
  if (!tools)
    {
      return NULL;
    }

  cJSON *out = cJSON_CreateArray();
  cJSON *t = NULL;
  cJSON_ArrayForEach (t, tools)
    {
      cJSON *name = cJSON_GetObjectItem(t, "name");
      if (!out || !cJSON_IsString(name))
        {
          continue;
        }

      cJSON *desc = cJSON_GetObjectItem(t, "description");
      cJSON *schema = cJSON_GetObjectItem(t, "inputSchema");

      cJSON *item = cJSON_CreateObject();
      if (!item)
        {
          continue;
        }

      char prefixed[192];
      snprintf(prefixed, sizeof(prefixed), "%s.%s", ep->name,
               name->valuestring);
      cJSON_AddStringToObject(item, "name", prefixed);
      cJSON_AddStringToObject(item, "description",
                              cJSON_IsString(desc) ? desc->valuestring : "");
      if (schema)
        {
          cJSON_AddItemToObject(item, "input_schema",
                                cJSON_Duplicate(schema, true));
        }

      cJSON_AddItemToArray(out, item);
    }

  cJSON_Delete(tools);

  char *json = out ? cJSON_PrintUnformatted(out) : NULL;
  cJSON_Delete(out);
  return json;
}

int mcp_adapter_invoke(const proto_endpoint_t *ep,
                       const proto_transport_t *tr, const char *tool,
                       const char *args_json, char *out, size_t out_size)
{
  cJSON *params = cJSON_CreateObject();
  if (!params)
    {
      return -1;
    }

  cJSON_AddStringToObject(params, "name", tool);
  if (args_json && args_json[0])
    {
      cJSON *args = cJSON_Parse(args_json);
      cJSON_AddItemToObject(params, "arguments",
                            args ? args : cJSON_CreateObject());
    }
  else
    {
      cJSON_AddItemToObject(params, "arguments", cJSON_CreateObject());
    }

  return print_result(mcp_call(ep, tr, "tools/call", params), out, out_size);
}

int mcp_adapter_health(const proto_endpoint_t *ep,
                       const proto_transport_t *tr)
{
  mcp_ctx_t ctx;
  int status = 0;
  cJSON *pong = mcp_call_ex(ep, tr, "ping", NULL, &status);

  if (pong)
    {
      cJSON_Delete(pong);
      return 0;
    }

  /* Older servers answer ping with "method not found". The server is up;
   * a fresh initialize is the only liveness probe they offer.
   */

  mcp_adapter_forget(ep->name);
  if (status == MCP_ERR_METHOD_NOT_FOUND)
    {
      return mcp_open(ep, tr, &ctx);
    }

  return -1;
}

char *mcp_adapter_list_resources(const proto_endpoint_t *ep,
                                 const proto_transport_t *tr)
{
  cJSON *all = mcp_list_all(ep, tr, "resources/list", "resources");
  char *json = all ? cJSON_PrintUnformatted(all) : NULL;
  cJSON_Delete(all);
  return json;
}

int mcp_adapter_read_resource(const proto_endpoint_t *ep,
                              const proto_transport_t *tr, const char *uri,
                              char *out, size_t out_size)
{
  cJSON *params = cJSON_CreateObject();
  if (!params)
    {
      return -1;
    }

  cJSON_AddStringToObject(params, "uri", uri);
  return print_result(mcp_call(ep, tr, "resources/read", params), out,
                      out_size);
}

char *mcp_adapter_list_prompts(const proto_endpoint_t *ep,
                               const proto_transport_t *tr)
{
  cJSON *all = mcp_list_all(ep, tr, "prompts/list", "prompts");
  char *json = all ? cJSON_PrintUnformatted(all) : NULL;
  cJSON_Delete(all);
  return json;
}

int mcp_adapter_get_prompt(const proto_endpoint_t *ep,
                           const proto_transport_t *tr, const char *prompt,
                           const char *args_json, char *out, size_t out_size)
{
  cJSON *params = cJSON_CreateObject();
  if (!params)
    {
      return -1;
    }

  cJSON_AddStringToObject(params, "name", prompt);
  cJSON *args = (args_json && args_json[0]) ? cJSON_Parse(args_json) : NULL;
  cJSON_AddItemToObject(params, "arguments",
                        cJSON_IsObject(args) ? args : cJSON_CreateObject());
  if (args && !cJSON_IsObject(args))
    {
      cJSON_Delete(args);
    }

  return print_result(mcp_call(ep, tr, "prompts/get", params), out,
                      out_size);
}
