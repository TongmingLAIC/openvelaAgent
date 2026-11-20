/****************************************************************************
 * apps/frameworks/agent/proto_adapter/tests/test_proto_adapter.c
 *
 * cmocka unit tests for proto_adapter.
 * Client side: a mock transport plays the MCP server / A2A agent.
 * Server side: a socketpair stands in for the host's accepted connection,
 * so the real HTTP framing code writes a real response we can read back.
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
#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cmocka.h>

#include "cJSON.h"
#include "proto_adapter/proto_adapter.h"
#include "proto_adapter_internal.h"
#include "agent_os/agent_os.h"

#ifdef CONFIG_PROTO_ADAPTER_SERVER
#include "proto_adapter/proto_server.h"

/****************************************************************************
 * Private Types
 ****************************************************************************/

#endif
typedef struct
{
  int calls;
  int fail_status; /* nonzero -> return this status */
  bool sse;        /* answer MCP calls as an SSE stream */
  bool cut;        /* answer MCP calls with a cut-off body */
  bool last_tls;
  char last_host[128];
  char last_port[8];
  char last_path[128];
  char last_method[8];
  char last_headers[320];
  char last_body[2048];
  char seen[8192];   /* every request body, newline separated */
  char sid_hdr[64];  /* Mcp-Session-Id to announce on initialize */
  bool paginate;     /* serve tools/list in two pages */
  bool drop_session; /* answer 404 once for a stale session id */
  bool no_ping;      /* answer ping with -32601, as old servers do */
  int inits;         /* initialize requests seen */
  int resp_hdr_cb;   /* response headers reported */
} mock_tr_t;

/****************************************************************************
 * Private Data
 ****************************************************************************/

static mock_tr_t g_tr;

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static void reply(proto_body_chunk_fn cb, void *ctx, const char *s)
{
  cb(s, strlen(s), ctx);
}

/****************************************************************************
 * Private Function Prototypes
 ****************************************************************************/

static int mock_request_ex(const char *host, const char *port, bool use_tls,
                           const char *path, const char *method,
                           const char *headers, const char *body,
                           size_t body_len, proto_body_chunk_fn cb,
                           void *ctx, proto_header_fn on_header,
                           void *header_ctx, void *user);

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static int mock_request(const char *host, const char *port, bool use_tls,
                        const char *path, const char *method,
                        const char *headers, const char *body,
                        size_t body_len, proto_body_chunk_fn cb, void *ctx,
                        void *user)
{
  return mock_request_ex(host, port, use_tls, path, method, headers, body,
                         body_len, cb, ctx, NULL, NULL, user);
}

static int mock_request_ex(const char *host, const char *port, bool use_tls,
                           const char *path, const char *method,
                           const char *headers, const char *body,
                           size_t body_len, proto_body_chunk_fn cb,
                           void *ctx, proto_header_fn on_header,
                           void *header_ctx, void *user)
{
  mock_tr_t *m = (mock_tr_t *)user;
  m->calls++;
  if (body && strlen(m->seen) + body_len + 2 < sizeof(m->seen))
    {
      strncat(m->seen, body, body_len);
      strcat(m->seen, "\n");
    }

  m->last_tls = use_tls;
  snprintf(m->last_host, sizeof(m->last_host), "%s", host);
  snprintf(m->last_port, sizeof(m->last_port), "%s", port);
  snprintf(m->last_path, sizeof(m->last_path), "%s", path);
  snprintf(m->last_method, sizeof(m->last_method), "%s", method);
  snprintf(m->last_headers, sizeof(m->last_headers), "%s",
           headers ? headers : "");
  m->last_body[0] = '\0';
  if (body && body_len < sizeof(m->last_body))
    {
      memcpy(m->last_body, body, body_len);
      m->last_body[body_len] = '\0';
    }

  if (m->fail_status)
    {
      return m->fail_status;
    }

  /* A2A agent routes. */

  if (strcmp(path, "/.well-known/agent.json") == 0)
    {
      reply(cb, ctx,
            "{\"name\":\"remote\",\"skills\":["
            "{\"id\":\"skillx\",\"description\":\"do x\"}]}");
      return 200;
    }

  if (strcmp(path, "/a2a/health") == 0)
    {
      reply(cb, ctx, "{\"status\":\"ok\"}");
      return 200;
    }

  if (strcmp(path, "/a2a/invoke") == 0)
    {
      reply(cb, ctx, "{\"status\":\"completed\"}");
      return 200;
    }

  /* Body cut by a full transport buffer: JSON never closes, and the
   * last byte is the first half of a two-byte UTF-8 character.
   */

  if (m->cut && body && strstr(body, "\"tools/call\""))
    {
      reply(cb, ctx,
            "event: message\n"
            "data: {\"jsonrpc\":\"2.0\",\"id\":3,\"result\":"
            "{\"content\":[{\"text\":\"# Title\\nline \\\"q\\\" "
            "\\u4e2d\xc3");
      return 200;
    }

  if (m->cut && body && strstr(body, "\"tools/list\""))
    {
      reply(cb, ctx,
            "data: {\"jsonrpc\":\"2.0\",\"id\":2,\"result\":"
            "{\"tools\":[{\"name\":\"a\",\"description\":\"text\":\"x");
      return 200;
    }

  /* Streamable-HTTP style: a notification event first, then the
   * response split over two data lines.
   */

  if (m->sse && body && strstr(body, "\"tools/list\""))
    {
      reply(cb, ctx,
            "event: message\r\n"
            "data: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/x\"}\r\n"
            "\r\n"
            "event: message\r\n"
            "data: {\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"tools\":[\r\n"
            "data: {\"name\":\"ask\",\"description\":\"a\"}]}}\r\n"
            "\r\n");
      return 200;
    }

  if (m->sse && body && strstr(body, "\"tools/call\""))
    {
      reply(cb, ctx,
            "event: message\n"
            "data: {\"jsonrpc\":\"2.0\",\"id\":3,\"result\":"
            "{\"content\":[{\"type\":\"text\",\"text\":\"sse-ok\"}]}}\n");
      return 200;
    }

  /* MCP server: JSON-RPC by method. */

  if (m->drop_session && headers && strstr(headers, "Mcp-Session-Id: old") &&
      body && !strstr(body, "\"initialize\""))
    {
      m->drop_session = false;
      return 404;
    }

  if (body && strstr(body, "\"initialize\""))
    {
      m->inits++;
      if (m->sid_hdr[0] && on_header)
        {
          on_header("mcp-session-id", m->sid_hdr, header_ctx);
          m->resp_hdr_cb++;
        }

      reply(cb, ctx,
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":"
            "{\"protocolVersion\":\"2025-11-25\"}}");
      return 200;
    }

  if (body && strstr(body, "\"notifications/"))
    {
      return 202;
    }

  if (body && strstr(body, "\"ping\""))
    {
      if (m->no_ping)
        {
          reply(cb, ctx, "{\"jsonrpc\":\"2.0\",\"id\":9,\"error\":"
                         "{\"code\":-32601,"
                         "\"message\":\"Unknown method\"}}");
          return 200;
        }

      reply(cb, ctx, "{\"jsonrpc\":\"2.0\",\"id\":9,\"result\":{}}");
      return 200;
    }

  if (m->paginate && body && strstr(body, "\"tools/list\""))
    {
      if (strstr(body, "\"cursor\":\"p2\""))
        {
          reply(cb, ctx,
                "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":"
                "{\"tools\":[{\"name\":\"second\"}]}}");
        }
      else
        {
          reply(cb, ctx,
                "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":"
                "{\"tools\":[{\"name\":\"first\"}],"
                "\"nextCursor\":\"p2\"}}");
        }

      return 200;
    }

  if (body && strstr(body, "\"resources/list\""))
    {
      reply(cb, ctx,
            "{\"jsonrpc\":\"2.0\",\"id\":4,\"result\":"
            "{\"resources\":[{\"uri\":\"file:///a\","
            "\"name\":\"a\"}]}}");
      return 200;
    }

  if (body && strstr(body, "\"resources/read\""))
    {
      reply(cb, ctx,
            "{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":"
            "{\"contents\":[{\"uri\":\"file:///a\","
            "\"text\":\"body-a\"}]}}");
      return 200;
    }

  if (body && strstr(body, "\"prompts/list\""))
    {
      reply(cb, ctx,
            "{\"jsonrpc\":\"2.0\",\"id\":6,\"result\":"
            "{\"prompts\":[{\"name\":\"greet\"}]}}");
      return 200;
    }

  if (body && strstr(body, "\"prompts/get\""))
    {
      reply(cb, ctx,
            "{\"jsonrpc\":\"2.0\",\"id\":7,\"result\":"
            "{\"messages\":[{\"role\":\"user\"}]}}");
      return 200;
    }

  if (body && strstr(body, "\"tools/list\""))
    {
      reply(cb, ctx,
            "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"tools\":["
            "{\"name\":\"weather\",\"description\":\"w\","
            "\"inputSchema\":{\"type\":\"object\"}}]}}");
      return 200;
    }

  if (body && strstr(body, "\"tools/call\""))
    {
      reply(cb, ctx,
            "{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":"
            "{\"content\":[{\"type\":\"text\",\"text\":\"sunny\"}]}}");
      return 200;
    }

  return 404;
}

static proto_endpoint_t make_ep(proto_kind_t kind, const char *name,
                                const char *endpoint, const char *token)
{
  proto_endpoint_t ep;
  memset(&ep, 0, sizeof(ep));
  ep.kind = kind;
  snprintf(ep.name, sizeof(ep.name), "%s", name);
  snprintf(ep.endpoint, sizeof(ep.endpoint), "%s", endpoint);
  snprintf(ep.token, sizeof(ep.token), "%s", token ? token : "");
  return ep;
}

static int client_setup(void **state)
{
  (void)state;
  memset(&g_tr, 0, sizeof(g_tr));
  proto_transport_t tr;

  memset(&tr, 0, sizeof(tr));
  tr.request = mock_request;
  tr.request_ex = mock_request_ex;
  tr.transport_user = &g_tr;
  return proto_adapter_init(&tr);
}

static int client_teardown(void **state)
{
  (void)state;
  proto_adapter_deinit();
  return 0;
}

static void test_init_rejects_missing_transport(void **state)
{
  (void)state;
  proto_transport_t empty;

  memset(&empty, 0, sizeof(empty));
  assert_int_not_equal(proto_adapter_init(NULL), 0);
  assert_int_not_equal(proto_adapter_init(&empty), 0);
}

static void test_registry_add_remove(void **state)
{
  (void)state;
  proto_endpoint_t a = make_ep(PROTO_MCP, "amap", "http://h/mcp", NULL);
  proto_endpoint_t b = make_ep(PROTO_A2A, "agent1", "10.0.0.2:8080", NULL);

  assert_int_equal(proto_adapter_add(&a), 0);
  assert_int_equal(proto_adapter_add(&b), 0);
  assert_int_equal(proto_adapter_count(), 2);

  assert_int_not_equal(proto_adapter_add(&a), 0); /* duplicate name */

  assert_int_equal(proto_adapter_remove("amap"), 0);
  assert_int_equal(proto_adapter_count(), 1);
  assert_int_not_equal(proto_adapter_remove("amap"), 0);
}

static void test_registry_rejects_invalid(void **state)
{
  (void)state;
  proto_endpoint_t bad_kind = make_ep((proto_kind_t)7, "x", "h:1", NULL);
  proto_endpoint_t no_name = make_ep(PROTO_A2A, "", "h:1", NULL);
  assert_int_not_equal(proto_adapter_add(&bad_kind), 0);
  assert_int_not_equal(proto_adapter_add(&no_name), 0);
  assert_int_not_equal(proto_adapter_add(NULL), 0);
  assert_int_equal(proto_adapter_count(), 0);
}

static void test_registry_limit(void **state)
{
  (void)state;
  char name[16];
  for (int i = 0; i < PROTO_ADAPTER_MAX_ENDPOINTS; i++)
    {
      snprintf(name, sizeof(name), "ep%d", i);
      proto_endpoint_t ep = make_ep(PROTO_A2A, name, "h:1", NULL);
      assert_int_equal(proto_adapter_add(&ep), 0);
    }

  proto_endpoint_t extra = make_ep(PROTO_A2A, "extra", "h:1", NULL);
  assert_int_not_equal(proto_adapter_add(&extra), 0);
}

static void test_split_host_port(void **state)
{
  (void)state;
  char host[64];
  char port[8];
  bool tls = false;
  assert_int_equal(proto_split_host_port("10.0.0.2:8080", host, sizeof(host),
                                         port, sizeof(port), &tls),
                   0);
  assert_string_equal(host, "10.0.0.2");
  assert_string_equal(port, "8080");
  assert_true(tls);

  assert_int_equal(proto_split_host_port("agent.local", host, sizeof(host),
                                         port, sizeof(port), &tls),
                   0);
  assert_string_equal(host, "agent.local");
  assert_string_equal(port, "443");

  assert_int_equal(proto_split_host_port("http://10.0.0.3", host,
                                         sizeof(host), port, sizeof(port),
                                         &tls),
                   0);
  assert_string_equal(host, "10.0.0.3");
  assert_string_equal(port, "80");
  assert_false(tls);

  assert_int_equal(proto_split_host_port("https://h:9443", host,
                                         sizeof(host), port, sizeof(port),
                                         NULL),
                   0);
  assert_string_equal(host, "h");
  assert_string_equal(port, "9443");
}

static void test_invoke_routes_to_mcp(void **state)
{
  (void)state;
  proto_endpoint_t ep =
      make_ep(PROTO_MCP, "amap", "https://mcp.example:8443/api/mcp", "tok");
  assert_int_equal(proto_adapter_add(&ep), 0);

  char out[512];
  assert_int_equal(proto_adapter_invoke("amap.weather", "{\"city\":\"bj\"}",
                                        out, sizeof(out)),
                   0);
  assert_string_equal(g_tr.last_host, "mcp.example");
  assert_string_equal(g_tr.last_port, "8443");
  assert_true(g_tr.last_tls);
  assert_string_equal(g_tr.last_path, "/api/mcp");
  assert_string_equal(g_tr.last_method, "POST");
  assert_non_null(strstr(g_tr.last_body, "\"tools/call\""));
  assert_non_null(strstr(g_tr.last_body, "\"name\":\"weather\""));
  assert_non_null(strstr(g_tr.last_body, "\"city\":\"bj\""));
  assert_non_null(strstr(g_tr.last_headers, "Bearer tok"));
  assert_non_null(
      strstr(g_tr.last_headers, "Content-Type: application/json"));
  assert_non_null(strstr(out, "sunny"));
}

static void test_mcp_truncated_tool_result(void **state)
{
  (void)state;
  g_tr.cut = true;
  proto_endpoint_t ep =
      make_ep(PROTO_MCP, "dw", "https://dw.example/mcp", NULL);
  assert_int_equal(proto_adapter_add(&ep), 0);

  char out[256];
  assert_int_equal(proto_adapter_invoke("dw.read", "{}", out, sizeof(out)),
                   0);
  cJSON *r = cJSON_Parse(out);
  assert_non_null(r);
  cJSON *t = cJSON_GetObjectItem(
      cJSON_GetArrayItem(cJSON_GetObjectItem(r, "content"), 0), "text");
  assert_true(cJSON_IsString(t));
  assert_string_equal(t->valuestring,
                      "# Title\nline \"q\" \xe4\xb8\xad\n[truncated]");
  cJSON_Delete(r);

  /* A partial tool list is not usable, so discovery reports nothing. */

  char *tools = proto_adapter_discover_tools();
  assert_true(tools == NULL || strstr(tools, "dw.") == NULL);
  free(tools);
}

static void test_mcp_sse_responses(void **state)
{
  (void)state;
  g_tr.sse = true;
  proto_endpoint_t ep =
      make_ep(PROTO_MCP, "dw", "https://dw.example/mcp", NULL);
  assert_int_equal(proto_adapter_add(&ep), 0);

  char *tools = proto_adapter_discover_tools();
  assert_non_null(tools);
  assert_non_null(strstr(tools, "\"dw.ask\""));
  free(tools);

  char out[256];
  assert_int_equal(proto_adapter_invoke("dw.ask", "{}", out, sizeof(out)),
                   0);
  assert_non_null(strstr(out, "sse-ok"));
}

static void test_mcp_handshake_and_session(void **state)
{
  (void)state;
  snprintf(g_tr.sid_hdr, sizeof(g_tr.sid_hdr), "sess-1");
  proto_endpoint_t ep = make_ep(PROTO_MCP, "m", "http://h/mcp", NULL);
  assert_int_equal(proto_adapter_add(&ep), 0);

  char out[256];
  assert_int_equal(proto_adapter_invoke("m.weather", "{}", out, sizeof(out)),
                   0);
  assert_int_equal(g_tr.resp_hdr_cb, 1);

  /* initialize, then the initialized notification, then the call. */

  assert_non_null(strstr(g_tr.seen, "\"initialize\""));
  assert_non_null(strstr(g_tr.seen, "\"2025-11-25\""));
  assert_non_null(strstr(g_tr.seen, "notifications/initialized"));
  assert_true(strstr(g_tr.seen, "notifications/initialized") <
              strstr(g_tr.seen, "tools/call"));
  assert_non_null(strstr(g_tr.last_headers, "Mcp-Session-Id: sess-1"));
  assert_non_null(
      strstr(g_tr.last_headers, "MCP-Protocol-Version: 2025-11-25"));

  /* The handshake is cached: a second call does not initialize again. */

  assert_int_equal(proto_adapter_invoke("m.weather", "{}", out, sizeof(out)),
                   0);
  assert_int_equal(g_tr.inits, 1);
}

static void test_mcp_stateless_server(void **state)
{
  (void)state;
  proto_endpoint_t ep = make_ep(PROTO_MCP, "m", "http://h/mcp", NULL);
  assert_int_equal(proto_adapter_add(&ep), 0);

  char out[256];
  assert_int_equal(proto_adapter_invoke("m.weather", "{}", out, sizeof(out)),
                   0);
  assert_null(strstr(g_tr.last_headers, "Mcp-Session-Id"));
}

static void test_mcp_session_expired_reinitializes(void **state)
{
  (void)state;
  snprintf(g_tr.sid_hdr, sizeof(g_tr.sid_hdr), "old");
  proto_endpoint_t ep = make_ep(PROTO_MCP, "m", "http://h/mcp", NULL);
  assert_int_equal(proto_adapter_add(&ep), 0);

  char out[256];
  assert_int_equal(proto_adapter_invoke("m.weather", "{}", out, sizeof(out)),
                   0);
  assert_int_equal(g_tr.inits, 1);

  g_tr.drop_session = true;
  snprintf(g_tr.sid_hdr, sizeof(g_tr.sid_hdr), "new");
  assert_int_equal(proto_adapter_invoke("m.weather", "{}", out, sizeof(out)),
                   0);
  assert_int_equal(g_tr.inits, 2);
  assert_non_null(strstr(g_tr.last_headers, "Mcp-Session-Id: new"));
}

static void test_mcp_health_without_ping(void **state)
{
  (void)state;
  g_tr.no_ping = true;
  proto_endpoint_t ep = make_ep(PROTO_MCP, "m", "http://h/mcp", NULL);
  assert_int_equal(proto_adapter_add(&ep), 0);

  /* ping is unknown to the server, so health falls back to initialize. */

  assert_int_equal(proto_adapter_health("m"), 0);
  assert_int_equal(g_tr.inits, 2);
  assert_non_null(strstr(g_tr.last_body, "notifications/initialized"));

  g_tr.fail_status = 500;
  assert_int_not_equal(proto_adapter_health("m"), 0);
}

static void test_mcp_health_uses_ping(void **state)
{
  (void)state;
  proto_endpoint_t ep = make_ep(PROTO_MCP, "m", "http://h/mcp", NULL);
  assert_int_equal(proto_adapter_add(&ep), 0);

  assert_int_equal(proto_adapter_health("m"), 0);
  assert_non_null(strstr(g_tr.last_body, "\"ping\""));

  g_tr.fail_status = 500;
  assert_int_not_equal(proto_adapter_health("m"), 0);
}

static void test_mcp_discover_follows_pagination(void **state)
{
  (void)state;
  g_tr.paginate = true;
  proto_endpoint_t ep = make_ep(PROTO_MCP, "m", "http://h/mcp", NULL);
  assert_int_equal(proto_adapter_add(&ep), 0);

  char *tools = proto_adapter_discover_tools();
  assert_non_null(tools);
  assert_non_null(strstr(tools, "\"m.first\""));
  assert_non_null(strstr(tools, "\"m.second\""));
  free(tools);
}

static void test_mcp_resources_and_prompts(void **state)
{
  (void)state;
  proto_endpoint_t m = make_ep(PROTO_MCP, "m", "http://h/mcp", NULL);
  proto_endpoint_t a = make_ep(PROTO_A2A, "a", "h:1", NULL);
  assert_int_equal(proto_adapter_add(&m), 0);
  assert_int_equal(proto_adapter_add(&a), 0);

  char *res = proto_adapter_list_resources("m");
  assert_non_null(res);
  assert_non_null(strstr(res, "file:///a"));
  free(res);

  char out[256];
  assert_int_equal(
      proto_adapter_read_resource("m", "file:///a", out, sizeof(out)), 0);
  assert_non_null(strstr(out, "body-a"));
  assert_non_null(strstr(g_tr.last_body, "\"uri\":\"file:///a\""));

  char *pr = proto_adapter_list_prompts("m");
  assert_non_null(pr);
  assert_non_null(strstr(pr, "greet"));
  free(pr);

  assert_int_equal(proto_adapter_get_prompt("m", "greet", "{\"who\":\"x\"}",
                                            out, sizeof(out)),
                   0);
  assert_non_null(strstr(out, "messages"));
  assert_non_null(strstr(g_tr.last_body, "\"who\":\"x\""));

  /* Not an MCP endpoint, or unknown. */

  assert_null(proto_adapter_list_resources("a"));
  assert_null(proto_adapter_list_prompts("nope"));
  assert_int_not_equal(
      proto_adapter_read_resource("a", "u", out, sizeof(out)), 0);
}

static void test_invoke_routes_to_a2a(void **state)
{
  (void)state;
  proto_endpoint_t ep = make_ep(PROTO_A2A, "agent1", "10.0.0.2:8080", NULL);
  assert_int_equal(proto_adapter_add(&ep), 0);

  char out[256];
  assert_int_equal(
      proto_adapter_invoke("agent1.skillx", "{\"k\":1}", out, sizeof(out)),
      0);
  assert_string_equal(g_tr.last_host, "10.0.0.2");
  assert_string_equal(g_tr.last_port, "8080");
  assert_true(g_tr.last_tls);
  assert_string_equal(g_tr.last_path, "/a2a/invoke");
  assert_string_equal(g_tr.last_method, "POST");
  assert_non_null(strstr(g_tr.last_body, "\"skill_id\":\"skillx\""));
  assert_non_null(strstr(out, "completed"));
}

static void test_invoke_single_endpoint_without_prefix(void **state)
{
  (void)state;
  proto_endpoint_t ep = make_ep(PROTO_A2A, "agent1", "10.0.0.2:8080", NULL);
  assert_int_equal(proto_adapter_add(&ep), 0);

  char out[256];
  assert_int_equal(proto_adapter_invoke("skillx", NULL, out, sizeof(out)),
                   0);
  assert_non_null(strstr(g_tr.last_body, "\"skill_id\":\"skillx\""));
}

static void test_invoke_unroutable(void **state)
{
  (void)state;
  proto_endpoint_t a = make_ep(PROTO_MCP, "amap", "http://h/mcp", NULL);
  proto_endpoint_t b = make_ep(PROTO_A2A, "agent1", "h:1", NULL);
  assert_int_equal(proto_adapter_add(&a), 0);
  assert_int_equal(proto_adapter_add(&b), 0);

  char out[64];

  /* Two endpoints and no prefix: ambiguous. */

  assert_int_not_equal(
      proto_adapter_invoke("weather", NULL, out, sizeof(out)), 0);

  /* Unknown prefix. */

  assert_int_not_equal(
      proto_adapter_invoke("nope.weather", NULL, out, sizeof(out)), 0);
  assert_int_equal(g_tr.calls, 0);
}

static void test_invoke_transport_error(void **state)
{
  (void)state;
  proto_endpoint_t ep = make_ep(PROTO_A2A, "agent1", "h:1", NULL);
  assert_int_equal(proto_adapter_add(&ep), 0);
  g_tr.fail_status = 503;

  char out[64];
  assert_int_not_equal(
      proto_adapter_invoke("agent1.skillx", NULL, out, sizeof(out)), 0);
}

static void test_discover_aggregates_both_protocols(void **state)
{
  (void)state;
  proto_endpoint_t m = make_ep(PROTO_MCP, "amap", "http://h:3000/mcp", NULL);
  proto_endpoint_t a = make_ep(PROTO_A2A, "agent1", "10.0.0.2:8080", NULL);
  assert_int_equal(proto_adapter_add(&m), 0);
  assert_int_equal(proto_adapter_add(&a), 0);

  char *tools = proto_adapter_discover_tools();
  assert_non_null(tools);
  assert_non_null(strstr(tools, "\"name\":\"amap.weather\""));
  assert_non_null(strstr(tools, "\"name\":\"agent1.skillx\""));
  assert_non_null(strstr(tools, "\"input_schema\""));
  free(tools);
}

static void test_discover_skips_failing_endpoint(void **state)
{
  (void)state;
  proto_endpoint_t a = make_ep(PROTO_A2A, "agent1", "h:1", NULL);
  assert_int_equal(proto_adapter_add(&a), 0);
  g_tr.fail_status = 500;

  char *tools = proto_adapter_discover_tools();
  assert_non_null(tools);
  assert_string_equal(tools, "[]");
  free(tools);
}

static void test_health(void **state)
{
  (void)state;
  proto_endpoint_t a = make_ep(PROTO_A2A, "agent1", "h:1", NULL);
  proto_endpoint_t m = make_ep(PROTO_MCP, "amap", "http://h/mcp", NULL);
  assert_int_equal(proto_adapter_add(&a), 0);
  assert_int_equal(proto_adapter_add(&m), 0);

  assert_int_equal(proto_adapter_health("agent1"), 0);
  assert_string_equal(g_tr.last_path, "/a2a/health");
  assert_int_equal(proto_adapter_health("amap"), 0);
  assert_false(g_tr.last_tls); /* http:// endpoint */
  assert_int_not_equal(proto_adapter_health("missing"), 0);

  g_tr.fail_status = 500;
  assert_int_not_equal(proto_adapter_health("agent1"), 0);
}

/****************************************************************************
 * Private Types
 ****************************************************************************/

#ifdef CONFIG_PROTO_ADAPTER_SERVER
typedef struct
{
  int calls;
  char last_name[128];
  char last_args[256];
  bool fail;
} mock_handler_t;

/****************************************************************************
 * Private Data
 ****************************************************************************/

static mock_handler_t g_hd;

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static char *h_on_invoke(const char *name, const char *args, int timeout,
                         void *user)
{
  mock_handler_t *m = (mock_handler_t *)user;
  (void)timeout;
  m->calls++;
  snprintf(m->last_name, sizeof(m->last_name), "%s", name ? name : "");
  snprintf(m->last_args, sizeof(m->last_args), "%s", args ? args : "");
  return m->fail ? NULL : strdup("handled-ok");
}

static char *h_caps(void *user)
{
  (void)user;
  return strdup("[{\"name\":\"turn_on\",\"description\":\"light on\","
                "\"input_schema\":{\"type\":\"object\"}}]");
}

static char *h_res_list(void *user)
{
  (void)user;
  return strdup("[{\"uri\":\"mem://a\",\"name\":\"a\"},"
                "{\"uri\":\"mem://b\",\"name\":\"b\"},"
                "{\"uri\":\"mem://c\",\"name\":\"c\"}]");
}

static char *h_res_read(const char *uri, char *mime, size_t mime_sz,
                        void *user)
{
  (void)user;
  if (strcmp(uri, "mem://a") != 0)
    {
      return NULL;
    }

  snprintf(mime, mime_sz, "text/markdown");
  return strdup("res-a-text");
}

static char *h_prompt_list(void *user)
{
  (void)user;
  return strdup("[{\"name\":\"greet\",\"description\":\"hi\"}]");
}

static char *h_prompt_get(const char *name, const char *args, void *user)
{
  (void)user;
  if (strcmp(name, "greet") != 0)
    {
      return NULL;
    }

  snprintf(g_hd.last_args, sizeof(g_hd.last_args), "%s", args);
  return strdup("{\"messages\":[{\"role\":\"user\",\"content\":"
                "{\"type\":\"text\",\"text\":\"hello\"}}]}");
}

static char *h_complete(const char *type, const char *ref, const char *an,
                        const char *av, void *user)
{
  (void)user;
  (void)ref;
  (void)an;
  snprintf(g_hd.last_name, sizeof(g_hd.last_name), "%s|%s", type, av);
  return strdup("[\"alpha\",\"alps\"]");
}

static char *h_slow_invoke(const char *name, const char *args, int timeout,
                           void *user)
{
  (void)args;
  (void)timeout;
  (void)user;
  agent_os_sleep_ms(150);
  return strcmp(name, "fail") == 0 ? NULL : strdup("slow-done");
}

/****************************************************************************
 * Private Data
 ****************************************************************************/

static proto_server_handler_t g_handler =
{
  .on_invoke = h_on_invoke,
  .get_capabilities = h_caps,
  .agent_name = "watch-agent",
  .device_id = "dev-42",
  .handler_user = &g_hd,
};

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static int server_setup(void **state)
{
  (void)state;
  memset(&g_hd, 0, sizeof(g_hd));
  return proto_server_init(&g_handler);
}

static int server_teardown(void **state)
{
  (void)state;
  proto_server_deinit();
  return 0;
}

/* Feed one request through try_handle; returns handled flag and copies the
 * response written to the "client" end of the socketpair into resp.
 */

static bool serve(const char *request, char *resp, size_t resp_sz)
{
  int sv[2];
  assert_int_equal(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);

  bool handled =
      proto_server_try_handle(sv[0], request, (int)strlen(request));
  close(sv[0]);

  size_t got = 0;
  ssize_t n;
  while (got + 1 < resp_sz &&
         (n = read(sv[1], resp + got, resp_sz - 1 - got)) > 0)
    {
      got += (size_t)n;
    }

  resp[got] = '\0';
  close(sv[1]);
  return handled;
}

static char *make_post(const char *path, const char *body)
{
  static char buf[2048];
  snprintf(buf, sizeof(buf),
           "POST %s HTTP/1.1\r\nHost: x\r\n"
           "Content-Type: application/json\r\n"
           "Content-Length: %zu\r\n\r\n%s",
           path, strlen(body), body);
  return buf;
}

static char *make_req(const char *method, const char *headers,
                      const char *body)
{
  static char buf[2048];
  snprintf(buf, sizeof(buf),
           "%s /mcp HTTP/1.1\r\nHost: x\r\n%s"
           "Content-Length: %zu\r\n\r\n%s",
           method, headers ? headers : "", body ? strlen(body) : 0,
           body ? body : "");
  return buf;
}

/* Pull the Mcp-Session-Id of an initialize response into sid. */

static void init_session(char *sid, size_t sid_sz, const char *params)
{
  char resp[2048];
  char body[256];

  snprintf(body, sizeof(body),
           "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
           "\"params\":%s}",
           params ? params : "{}");
  assert_true(serve(make_post("/mcp", body), resp, sizeof(resp)));
  const char *h = strstr(resp, "Mcp-Session-Id: ");
  assert_non_null(h);
  h += 16;
  size_t n = strcspn(h, "\r\n");
  assert_true(n > 0 && n < sid_sz);
  memcpy(sid, h, n);
  sid[n] = '\0';
}

static char *with_sid(const char *sid, const char *body)
{
  char hdr[160];
  snprintf(hdr, sizeof(hdr), "Mcp-Session-Id: %s\r\n", sid);
  return make_req("POST", hdr, body);
}

static void test_server_requires_init(void **state)
{
  (void)state;
  proto_server_deinit();
  char resp[256];
  assert_false(
      serve("GET /a2a/health HTTP/1.1\r\n\r\n", resp, sizeof(resp)));
  proto_server_handler_t no_invoke;

  memset(&no_invoke, 0, sizeof(no_invoke));
  assert_int_not_equal(proto_server_init(&no_invoke), 0);
  assert_int_not_equal(proto_server_init(NULL), 0);
}

static void test_server_agent_card(void **state)
{
  (void)state;
  char resp[2048];
  assert_true(serve("GET /.well-known/agent.json HTTP/1.1\r\n\r\n", resp,
                    sizeof(resp)));
  assert_non_null(strstr(resp, "HTTP/1.1 200 OK"));
  assert_non_null(strstr(resp, "\"name\":\"watch-agent\""));
  assert_non_null(strstr(resp, "\"id\":\"turn_on\""));
}

static void test_server_a2a_health(void **state)
{
  (void)state;
  char resp[512];
  assert_true(serve("GET /a2a/health HTTP/1.1\r\n\r\n", resp, sizeof(resp)));
  assert_non_null(strstr(resp, "{\"status\":\"ok\"}"));
}

static void test_server_a2a_rest_invoke(void **state)
{
  (void)state;
  char resp[1024];
  const char *req = make_post(
      "/a2a/invoke", "{\"skill_id\":\"turn_on\",\"args\":{\"lv\":3}}");
  assert_true(serve(req, resp, sizeof(resp)));
  assert_int_equal(g_hd.calls, 1);
  assert_string_equal(g_hd.last_name, "turn_on");
  assert_non_null(strstr(g_hd.last_args, "\"lv\":3"));
  assert_non_null(strstr(resp, "HTTP/1.1 200 OK"));
  assert_non_null(strstr(resp, "handled-ok"));
}

static void test_server_a2a_jsonrpc_message_stream(void **state)
{
  (void)state;
  char resp[1024];
  const char *req = make_post(
      "/a2a", "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"message/stream\","
              "\"params\":{\"message\":{\"parts\":[{\"kind\":\"text\","
              "\"text\":\"open the light\"}]}}}");
  assert_true(serve(req, resp, sizeof(resp)));
  assert_int_equal(g_hd.calls, 1);
  assert_string_equal(g_hd.last_name, "open the light");
  assert_non_null(strstr(resp, "artifact-update"));
  assert_non_null(strstr(resp, "handled-ok"));
  assert_non_null(strstr(resp, "\"workerDeviceId\":\"dev-42\""));
  assert_non_null(strstr(resp, "\"finalState\":\"completed\""));
  assert_non_null(strstr(resp, "\"method\":\"ssedata\""));
  assert_non_null(strstr(resp, "\"name\":\"task-result\""));
  assert_non_null(strstr(resp, "\"artifactId\":\"a2a-"));
  assert_non_null(strstr(resp, "\"append\":false"));
  assert_non_null(strstr(resp, "\"lastChunk\":true"));
}

static void test_server_a2a_handler_failure(void **state)
{
  (void)state;
  g_hd.fail = true;
  char resp[512];
  const char *req = make_post("/a2a/invoke", "{\"skill_id\":\"turn_on\"}");
  assert_true(serve(req, resp, sizeof(resp)));
  assert_non_null(strstr(resp, "504"));
}

static void test_server_a2a_bad_body(void **state)
{
  (void)state;
  char resp[512];
  assert_true(
      serve(make_post("/a2a/invoke", "{not json"), resp, sizeof(resp)));
  assert_non_null(strstr(resp, "400"));
  assert_int_equal(g_hd.calls, 0);
}

static void test_server_mcp_tools_list(void **state)
{
  (void)state;
  char resp[1024];
  const char *req = make_post(
      "/mcp", "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}");
  assert_true(serve(req, resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"name\":\"turn_on\""));
  assert_non_null(strstr(resp, "\"inputSchema\""));
  assert_non_null(strstr(resp, "\"id\":1"));
}

static void test_server_mcp_tools_call(void **state)
{
  (void)state;
  char resp[1024];
  const char *req = make_post(
      "/mcp", "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"tools/call\","
              "\"params\":{\"name\":\"turn_on\",\"arguments\":{\"lv\":1}}}");
  assert_true(serve(req, resp, sizeof(resp)));
  assert_int_equal(g_hd.calls, 1);
  assert_string_equal(g_hd.last_name, "turn_on");
  assert_non_null(strstr(resp, "\"text\":\"handled-ok\""));
  assert_non_null(strstr(resp, "\"id\":9"));
}

static void test_server_mcp_unknown_method(void **state)
{
  (void)state;
  char resp[512];
  const char *req = make_post(
      "/mcp",
      "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"resources/list\"}");
  assert_true(serve(req, resp, sizeof(resp)));
  assert_non_null(strstr(resp, "-32601"));
}

static void test_server_ignores_foreign_requests(void **state)
{
  (void)state;
  char resp[256];
  assert_false(
      serve("GET /index.html HTTP/1.1\r\n\r\n", resp, sizeof(resp)));
  assert_string_equal(resp, "");
  assert_false(serve("GET /a2a/health HTTP/1.1\r\n"
                     "Upgrade: websocket\r\n\r\n",
                     resp, sizeof(resp)));
  assert_false(serve("garbage", resp, sizeof(resp)));
  assert_int_equal(g_hd.calls, 0);
}

static void test_server_jsonrpc_echoes_id_and_task(void **state)
{
  (void)state;
  char resp[1536];
  const char *req = make_post(
      "/a2a",
      "{\"jsonrpc\":\"2.0\",\"id\":42,\"method\":\"message/stream\","
      "\"params\":{\"message\":{\"taskId\":\"ctx9/sub-1\",\"parts\":["
      "{\"kind\":\"text\",\"text\":\"line1\"},"
      "{\"kind\":\"file\",\"text\":\"ignored\"},"
      "{\"text\":\"line2\"}]}}}");
  assert_true(serve(req, resp, sizeof(resp)));
  assert_string_equal(g_hd.last_name, "line1\nline2");
  assert_non_null(strstr(resp, "\"jsonrpc\":\"2.0\""));
  assert_non_null(strstr(resp, "\"id\":42"));
  assert_non_null(strstr(resp, "\"taskId\":\"ctx9/sub-1\""));
  assert_non_null(strstr(resp, "\"contextId\":\"ctx9\""));
}

static void test_server_jsonrpc_handler_failure(void **state)
{
  (void)state;
  g_hd.fail = true;
  char resp[1024];
  const char *req = make_post(
      "/a2a", "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"message/stream\","
              "\"params\":{\"message\":{\"parts\":[{\"text\":\"x\"}]}}}");
  assert_true(serve(req, resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"finalState\":\"failed\""));
}

static void test_server_jsonrpc_bad_input_and_cancel(void **state)
{
  (void)state;
  char resp[1024];
  assert_true(serve(
      make_post(
          "/a2a",
          "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"message/stream\","
          "\"params\":{\"message\":{\"parts\":[]}}}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "HTTP/1.1 200 OK"));
  assert_non_null(strstr(resp, "\"kind\":\"status-update\""));
  assert_non_null(strstr(resp, "\"state\":\"failed\""));
  assert_non_null(strstr(resp, "\"id\":5"));
  assert_int_equal(g_hd.calls, 0);

  assert_true(serve(
      make_post("/a2a",
                "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tasks/cancel\","
                "\"params\":{\"taskId\":\"t\"}}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "-32601"));
  assert_non_null(strstr(resp, "\"id\":6"));

  assert_true(serve(
      make_post("/a2a",
                "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"foo/bar\"}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"result\":{}"));
}

static void test_json_api_invoke_formats(void **state)
{
  (void)state;
  char *r = proto_server_a2a_invoke_json("{\"message\":\"hello\"}", 5);
  assert_non_null(r);
  assert_non_null(strstr(r, "\"status\":\"completed\""));
  assert_non_null(strstr(r, "handled-ok"));
  assert_string_equal(g_hd.last_name, "hello");
  free(r);

  r = proto_server_a2a_invoke_json(
      "{\"message\":{\"parts\":[{\"type\":\"text\",\"text\":\"p\"}]}}", 5);
  assert_non_null(r);
  assert_string_equal(g_hd.last_name, "p");
  free(r);

  r = proto_server_a2a_invoke_json(
      "{\"skill_id\":\"turn_on\",\"args\":{\"lv\":2}}", 5);
  assert_non_null(r);
  assert_string_equal(g_hd.last_name, "turn_on");
  assert_non_null(strstr(g_hd.last_args, "\"lv\":2"));
  free(r);
  assert_int_equal(g_hd.calls, 3);
}

static void test_json_api_errors(void **state)
{
  (void)state;
  char *r = proto_server_a2a_invoke_json("{oops", 5);
  assert_non_null(strstr(r, "invalid JSON"));
  free(r);
  r = proto_server_a2a_invoke_json("{\"other\":1}", 5);
  assert_non_null(strstr(r, "missing message or skill_id"));
  free(r);
  g_hd.fail = true;
  r = proto_server_a2a_invoke_json("{\"message\":\"x\"}", 5);
  assert_non_null(strstr(r, "agent timeout"));
  free(r);
  r = proto_server_a2a_invoke_json(NULL, 5);
  assert_non_null(strstr(r, "invalid JSON"));
  free(r);
}

static void test_json_api_agent_card(void **state)
{
  (void)state;
  char *card = proto_server_agent_card_json();
  assert_non_null(card);
  assert_non_null(strstr(card, "\"name\":\"watch-agent\""));
  assert_non_null(strstr(card, "\"id\":\"turn_on\""));
  free(card);
}

static void test_json_api_requires_init(void **state)
{
  (void)state;
  proto_server_deinit();
  assert_null(proto_server_a2a_invoke_json("{\"message\":\"x\"}", 5));
  assert_null(proto_server_agent_card_json());
}

static char *h_tool_call(const char *tool, const char *args, bool *is_error,
                         void *user)
{
  mock_handler_t *m = (mock_handler_t *)user;
  m->calls++;
  snprintf(m->last_name, sizeof(m->last_name), "tool:%s", tool);
  snprintf(m->last_args, sizeof(m->last_args), "%s", args ? args : "");
  *is_error = m->fail;
  return strdup(m->fail ? "boom" : "tool-ok");
}

static char *h_caps_noschema(void *user)
{
  (void)user;
  return strdup("[{\"name\":\"bare\"}]");
}

static void test_server_skill_without_args_gets_empty_object(void **state)
{
  (void)state;
  char resp[1024];
  assert_true(serve(make_post("/a2a/invoke", "{\"skill_id\":\"turn_on\"}"),
                    resp, sizeof(resp)));
  assert_string_equal(g_hd.last_name, "turn_on");
  assert_string_equal(g_hd.last_args, "{}");

  /* Free text keeps args NULL (mock stores ""). */

  assert_true(serve(make_post("/a2a/invoke", "{\"message\":\"hi\"}"), resp,
                    sizeof(resp)));
  assert_string_equal(g_hd.last_args, "");
}

static void test_server_mcp_uses_tool_call_handler(void **state)
{
  (void)state;
  proto_server_handler_t h = g_handler;
  h.on_tool_call = h_tool_call;
  assert_int_equal(proto_server_init(&h), 0);

  char resp[1024];
  const char *req = make_post(
      "/mcp", "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\","
              "\"params\":{\"name\":\"turn_on\"}}");
  assert_true(serve(req, resp, sizeof(resp)));
  assert_string_equal(g_hd.last_name, "tool:turn_on");
  assert_string_equal(g_hd.last_args, "{}");
  assert_non_null(strstr(resp, "\"text\":\"tool-ok\""));
  assert_null(strstr(resp, "isError"));

  g_hd.fail = true;
  assert_true(serve(req, resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"text\":\"boom\""));
  assert_non_null(strstr(resp, "\"isError\":true"));
  assert_null(strstr(resp, "\"error\""));
}

static void test_server_mcp_handler_null_is_error(void **state)
{
  (void)state;
  g_hd.fail = true; /* on_invoke fallback returns NULL */
  char resp[1024];
  const char *req = make_post(
      "/mcp", "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\","
              "\"params\":{\"name\":\"x\",\"arguments\":{}}}");
  assert_true(serve(req, resp, sizeof(resp)));
  assert_non_null(strstr(resp, "tool execution failed"));
  assert_non_null(strstr(resp, "\"isError\":true"));
}

static void test_server_mcp_notification_and_initialize(void **state)
{
  (void)state;
  char resp[1024];
  assert_true(serve(
      make_post(
          "/mcp",
          "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "HTTP/1.1 202 Accepted"));
  assert_non_null(strstr(resp, "Content-Length: 0"));

  assert_true(serve(
      make_post("/mcp",
                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"tools\":{\"listChanged\":true}"));
  assert_non_null(strstr(resp, "\"name\":\"watch-agent\""));
}

static void test_server_mcp_default_schema_and_description(void **state)
{
  (void)state;
  proto_server_handler_t h = g_handler;
  h.get_capabilities = h_caps_noschema;
  h.description = "my desc";
  assert_int_equal(proto_server_init(&h), 0);

  char resp[1024];
  assert_true(serve(
      make_post("/mcp",
                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(
      resp, "\"inputSchema\":{\"type\":\"object\",\"properties\":{}}"));

  char *card = proto_server_agent_card_json();
  assert_non_null(strstr(card, "\"description\":\"my desc\""));
  free(card);
}

static void test_server_mcp_version_negotiation(void **state)
{
  (void)state;
  char resp[2048];
  assert_true(serve(
      make_post("/mcp",
                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                "\"params\":{\"protocolVersion\":\"2024-11-05\"}}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"protocolVersion\":\"2024-11-05\""));

  /* An unknown version is answered with the newest one we speak. */

  assert_true(serve(
      make_post("/mcp",
                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                "\"params\":{\"protocolVersion\":\"1999-01-01\"}}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"protocolVersion\":\"2025-11-25\""));

  assert_true(
      serve(make_req("POST", "MCP-Protocol-Version: 1999-01-01\r\n",
                     "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}"),
            resp, sizeof(resp)));
  assert_non_null(strstr(resp, "400"));
}

static void test_server_mcp_capabilities_follow_handler(void **state)
{
  (void)state;
  char resp[2048];
  assert_true(serve(
      make_post("/mcp",
                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}"),
      resp, sizeof(resp)));
  assert_null(strstr(resp, "\"resources\""));
  assert_null(strstr(resp, "\"prompts\""));
  assert_null(strstr(resp, "\"completions\""));
  assert_non_null(strstr(resp, "\"logging\""));
  assert_non_null(strstr(resp, "\"tasks\""));

  proto_server_handler_t h = g_handler;
  h.list_resources = h_res_list;
  h.read_resource = h_res_read;
  h.list_prompts = h_prompt_list;
  h.get_prompt = h_prompt_get;
  h.complete = h_complete;
  assert_int_equal(proto_server_init(&h), 0);
  assert_true(serve(
      make_post("/mcp",
                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"resources\""));
  assert_non_null(strstr(resp, "\"prompts\""));
  assert_non_null(strstr(resp, "\"completions\""));
}

static void test_server_mcp_ping(void **state)
{
  (void)state;
  char resp[512];
  assert_true(
      serve(make_post("/mcp",
                      "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"ping\"}"),
            resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"result\":{}"));
  assert_non_null(strstr(resp, "\"id\":5"));
}

static void test_server_mcp_session_lifecycle(void **state)
{
  (void)state;
  char sid[64];
  char resp[1024];
  init_session(sid, sizeof(sid), "{}");
  assert_int_equal((int)strlen(sid), 32);

  assert_true(serve(
      with_sid(sid, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "200 OK"));

  assert_true(
      serve(with_sid("nosuchsession",
                     "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}"),
            resp, sizeof(resp)));
  assert_non_null(strstr(resp, "404"));

  char hdr[160];
  snprintf(hdr, sizeof(hdr), "Mcp-Session-Id: %s\r\n", sid);
  assert_true(serve(make_req("DELETE", hdr, NULL), resp, sizeof(resp)));
  assert_non_null(strstr(resp, "200 OK"));
  assert_true(serve(make_req("DELETE", hdr, NULL), resp, sizeof(resp)));
  assert_non_null(strstr(resp, "404"));
  assert_true(serve(
      with_sid(sid, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"ping\"}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "404"));
}

static void test_server_mcp_session_table_recycles(void **state)
{
  (void)state;
  char first[64];
  char sid[64];
  char resp[512];
  init_session(first, sizeof(first), "{}");
  for (int i = 0; i < 6; i++)
    {
      init_session(sid, sizeof(sid), "{}");
    }

  /* More sessions than slots: the oldest one was recycled. */

  assert_true(serve(
      with_sid(first, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "404"));
  assert_true(serve(
      with_sid(sid, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "200 OK"));
}

static void test_server_mcp_pagination(void **state)
{
  (void)state;
  proto_server_handler_t h = g_handler;
  h.list_resources = h_res_list;
  h.read_resource = h_res_read;
  h.page_size = 2;
  assert_int_equal(proto_server_init(&h), 0);

  char resp[1024];
  assert_true(serve(
      make_post(
          "/mcp",
          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"resources/list\"}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "mem://a"));
  assert_non_null(strstr(resp, "mem://b"));
  assert_null(strstr(resp, "mem://c"));
  assert_non_null(strstr(resp, "\"nextCursor\":\"2\""));

  assert_true(serve(
      make_post(
          "/mcp",
          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"resources/list\","
          "\"params\":{\"cursor\":\"2\"}}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "mem://c"));
  assert_null(strstr(resp, "nextCursor"));

  assert_true(serve(
      make_post(
          "/mcp",
          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"resources/list\","
          "\"params\":{\"cursor\":\"zz\"}}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "-32602"));
  assert_true(serve(
      make_post(
          "/mcp",
          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"resources/list\","
          "\"params\":{\"cursor\":\"99\"}}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "-32602"));
}

static void test_server_mcp_resources_read(void **state)
{
  (void)state;
  proto_server_handler_t h = g_handler;
  h.list_resources = h_res_list;
  h.read_resource = h_res_read;
  assert_int_equal(proto_server_init(&h), 0);

  char resp[1024];
  assert_true(serve(
      make_post(
          "/mcp",
          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"resources/read\","
          "\"params\":{\"uri\":\"mem://a\"}}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"text\":\"res-a-text\""));
  assert_non_null(strstr(resp, "\"mimeType\":\"text/markdown\""));

  assert_true(serve(
      make_post(
          "/mcp",
          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"resources/read\","
          "\"params\":{\"uri\":\"mem://zzz\"}}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "-32002"));
  assert_true(serve(
      make_post(
          "/mcp",
          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"resources/read\","
          "\"params\":{}}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "-32602"));
  assert_true(
      serve(make_post("/mcp", "{\"jsonrpc\":\"2.0\",\"id\":1,"
                              "\"method\":\"resources/templates/list\"}"),
            resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"resourceTemplates\":[]"));
}

static void test_server_mcp_prompts(void **state)
{
  (void)state;
  proto_server_handler_t h = g_handler;
  h.list_prompts = h_prompt_list;
  h.get_prompt = h_prompt_get;
  assert_int_equal(proto_server_init(&h), 0);

  char resp[1024];
  assert_true(serve(
      make_post(
          "/mcp",
          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"prompts/list\"}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"name\":\"greet\""));

  assert_true(serve(
      make_post(
          "/mcp",
          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"prompts/get\","
          "\"params\":{\"name\":\"greet\",\"arguments\":{\"who\":\"me\"}}}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"text\":\"hello\""));
  assert_non_null(strstr(g_hd.last_args, "\"who\":\"me\""));

  assert_true(serve(
      make_post("/mcp",
                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"prompts/get\","
                "\"params\":{\"name\":\"nope\"}}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "-32602"));
}

static void test_server_mcp_unsupported_without_callbacks(void **state)
{
  (void)state;
  char resp[512];
  assert_true(serve(
      make_post(
          "/mcp",
          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"prompts/list\"}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "-32601"));
  assert_true(serve(make_post("/mcp", "{\"jsonrpc\":\"2.0\",\"id\":1,"
                                      "\"method\":\"completion/complete\"}"),
                    resp, sizeof(resp)));
  assert_non_null(strstr(resp, "-32601"));
}

static void test_server_mcp_completion(void **state)
{
  (void)state;
  proto_server_handler_t h = g_handler;
  h.complete = h_complete;
  assert_int_equal(proto_server_init(&h), 0);

  char resp[1024];
  assert_true(serve(
      make_post(
          "/mcp",
          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"completion/complete\","
          "\"params\":{\"ref\":{\"type\":\"ref/prompt\",\"name\":\"greet\"},"
          "\"argument\":{\"name\":\"who\",\"value\":\"al\"}}}"),
      resp, sizeof(resp)));
  assert_string_equal(g_hd.last_name, "ref/prompt|al");
  assert_non_null(strstr(resp, "\"values\":[\"alpha\",\"alps\"]"));
  assert_non_null(strstr(resp, "\"total\":2"));
  assert_non_null(strstr(resp, "\"hasMore\":false"));

  assert_true(serve(
      make_post(
          "/mcp",
          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"completion/complete\","
          "\"params\":{\"ref\":{}}}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "-32602"));
}

static void test_server_mcp_logging_level(void **state)
{
  (void)state;
  char resp[512];
  assert_true(serve(
      make_post(
          "/mcp",
          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"logging/setLevel\","
          "\"params\":{\"level\":\"warning\"}}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"result\":{}"));
  assert_true(serve(
      make_post(
          "/mcp",
          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"logging/setLevel\","
          "\"params\":{\"level\":\"loud\"}}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "-32602"));
}

/* Run a GET /mcp stream until it ends on its own after sse_max_sec. */

static void test_server_mcp_event_stream(void **state)
{
  (void)state;
  proto_server_handler_t h = g_handler;
  h.sse_max_sec = 1;
  assert_int_equal(proto_server_init(&h), 0);

  char sid[64];
  char resp[2048];
  init_session(sid, sizeof(sid), "{}");

  assert_true(serve(
      with_sid(
          sid,
          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"logging/setLevel\","
          "\"params\":{\"level\":\"info\"}}"),
      resp, sizeof(resp)));

  proto_server_mcp_log(PROTO_MCP_LEVEL_DEBUG, "t", "too-quiet");
  proto_server_mcp_log(PROTO_MCP_LEVEL_ERROR, "disk", "full");
  proto_server_mcp_list_changed(PROTO_MCP_LIST_TOOLS);

  char hdr[256];
  snprintf(hdr, sizeof(hdr),
           "Accept: text/event-stream\r\nMcp-Session-Id: %s\r\n", sid);
  assert_true(serve(make_req("GET", hdr, NULL), resp, sizeof(resp)));
  assert_non_null(strstr(resp, "text/event-stream"));
  assert_non_null(strstr(resp, "event: message"));
  assert_non_null(strstr(resp, "notifications/message"));
  assert_non_null(strstr(resp, "\"level\":\"error\""));
  assert_non_null(strstr(resp, "\"data\":\"full\""));
  assert_null(strstr(resp, "too-quiet"));
  assert_non_null(strstr(resp, "notifications/tools/list_changed"));
}

static void test_server_mcp_event_stream_rejections(void **state)
{
  (void)state;
  char sid[64];
  char resp[1024];
  init_session(sid, sizeof(sid), "{}");

  assert_true(serve(make_req("GET", "Accept: text/event-stream\r\n", NULL),
                    resp, sizeof(resp)));
  assert_non_null(strstr(resp, "405"));

  char hdr[256];
  snprintf(hdr, sizeof(hdr), "Mcp-Session-Id: %s\r\n", sid);
  assert_true(serve(make_req("GET", hdr, NULL), resp, sizeof(resp)));
  assert_non_null(strstr(resp, "406"));

  assert_true(serve(
      make_req("GET",
               "Accept: text/event-stream\r\nMcp-Session-Id: ghost\r\n",
               NULL),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "404"));
}

static void test_server_mcp_bearer_auth(void **state)
{
  (void)state;
  proto_server_handler_t h = g_handler;
  h.auth_token = "s3cret";
  assert_int_equal(proto_server_init(&h), 0);

  const char *body = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}";
  char resp[512];
  assert_true(serve(make_post("/mcp", body), resp, sizeof(resp)));
  assert_non_null(strstr(resp, "401"));
  assert_non_null(strstr(resp, "WWW-Authenticate: Bearer"));

  assert_true(
      serve(make_req("POST", "Authorization: Bearer wrong\r\n", body), resp,
            sizeof(resp)));
  assert_non_null(strstr(resp, "401"));
  assert_true(
      serve(make_req("POST", "Authorization: Bearer s3cre\r\n", body), resp,
            sizeof(resp)));
  assert_non_null(strstr(resp, "401"));
  assert_true(
      serve(make_req("POST", "Authorization: Basic czNjcmV0\r\n", body),
            resp, sizeof(resp)));
  assert_non_null(strstr(resp, "401"));

  assert_true(
      serve(make_req("POST", "authorization:   Bearer s3cret  \r\n", body),
            resp, sizeof(resp)));
  assert_non_null(strstr(resp, "200 OK"));
  assert_int_equal(g_hd.calls, 0);

  /* A2A routes are not covered by the MCP token. */

  assert_true(serve("GET /a2a/health HTTP/1.1\r\n\r\n", resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"status\":\"ok\""));
}

static void test_server_mcp_method_not_allowed(void **state)
{
  (void)state;
  char resp[512];
  assert_true(serve(make_req("PUT", NULL, "{}"), resp, sizeof(resp)));
  assert_non_null(strstr(resp, "405"));
  assert_non_null(strstr(resp, "Allow: POST, GET, DELETE"));
}

static void test_server_mcp_client_response_is_accepted(void **state)
{
  (void)state;
  char resp[512];
  assert_true(serve(
      make_post("/mcp", "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "202"));
  assert_true(serve(make_post("/mcp", "{\"foo\":1}"), resp, sizeof(resp)));
  assert_non_null(strstr(resp, "-32600"));
}

static void test_server_mcp_tools_list_marks_task_support(void **state)
{
  (void)state;
  proto_server_handler_t h = g_handler;
  h.page_size = 1;
  assert_int_equal(proto_server_init(&h), 0);
  char resp[1024];
  assert_true(serve(
      make_post("/mcp",
                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"taskSupport\":\"optional\""));
  assert_null(strstr(resp, "nextCursor")); /* one tool, one page */
}

static const char *json_str(cJSON *root, const char *path1,
                            const char *path2, const char *path3)
{
  cJSON *n = cJSON_GetObjectItem(root, path1);
  if (n && path2)
    {
      n = cJSON_GetObjectItem(n, path2);
    }

  if (n && path3)
    {
      n = cJSON_GetObjectItem(n, path3);
    }

  return cJSON_IsString(n) ? n->valuestring : NULL;
}

/* The body of an HTTP response, parsed as JSON. */

static cJSON *resp_json(const char *resp)
{
  const char *b = strstr(resp, "\r\n\r\n");
  assert_non_null(b);
  return cJSON_Parse(b + 4);
}

static void test_server_mcp_task_flow(void **state)
{
  (void)state;
  proto_server_handler_t h = g_handler;
  h.on_invoke = h_slow_invoke;
  assert_int_equal(proto_server_init(&h), 0);

  char resp[2048];
  assert_true(serve(
      make_post("/mcp",
                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
                "\"params\":{\"name\":\"turn_on\",\"arguments\":{},"
                "\"task\":{\"ttl\":60000}}}"),
      resp, sizeof(resp)));
  cJSON *r = resp_json(resp);
  assert_non_null(r);
  const char *st = json_str(r, "result", "task", "status");
  assert_non_null(st);
  assert_string_equal(st, "working");
  char tid[64];
  snprintf(tid, sizeof(tid), "%s", json_str(r, "result", "task", "taskId"));
  cJSON_Delete(r);
  assert_int_equal((int)strlen(tid), 32);

  char body[256];
  snprintf(body, sizeof(body),
           "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tasks/get\","
           "\"params\":{\"taskId\":\"%s\"}}",
           tid);
  assert_true(serve(make_post("/mcp", body), resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"status\":\"working\""));

  assert_true(serve(
      make_post("/mcp",
                "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tasks/list\"}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, tid));

  /* tasks/result blocks until the worker finishes. */

  snprintf(body, sizeof(body),
           "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tasks/result\","
           "\"params\":{\"taskId\":\"%s\"}}",
           tid);
  assert_true(serve(make_post("/mcp", body), resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"text\":\"slow-done\""));
  assert_non_null(strstr(resp, "related-task"));

  snprintf(body, sizeof(body),
           "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tasks/get\","
           "\"params\":{\"taskId\":\"%s\"}}",
           tid);
  assert_true(serve(make_post("/mcp", body), resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"status\":\"completed\""));

  snprintf(body, sizeof(body),
           "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tasks/cancel\","
           "\"params\":{\"taskId\":\"%s\"}}",
           tid);
  assert_true(serve(make_post("/mcp", body), resp, sizeof(resp)));
  assert_non_null(strstr(resp, "already finished"));
}

static void test_server_mcp_task_failure_and_cancel(void **state)
{
  (void)state;
  proto_server_handler_t h = g_handler;
  h.on_invoke = h_slow_invoke;
  assert_int_equal(proto_server_init(&h), 0);

  char resp[2048];
  assert_true(serve(
      make_post("/mcp",
                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
                "\"params\":{\"name\":\"fail\",\"task\":{}}}"),
      resp, sizeof(resp)));
  cJSON *r = resp_json(resp);
  char t1[64];
  snprintf(t1, sizeof(t1), "%s", json_str(r, "result", "task", "taskId"));
  cJSON_Delete(r);

  char body[256];
  snprintf(body, sizeof(body),
           "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tasks/result\","
           "\"params\":{\"taskId\":\"%s\"}}",
           t1);
  assert_true(serve(make_post("/mcp", body), resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"isError\":true"));
  snprintf(body, sizeof(body),
           "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tasks/get\","
           "\"params\":{\"taskId\":\"%s\"}}",
           t1);
  assert_true(serve(make_post("/mcp", body), resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"status\":\"failed\""));

  /* Cancel while the worker still runs. */

  assert_true(serve(
      make_post("/mcp",
                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
                "\"params\":{\"name\":\"turn_on\",\"task\":{}}}"),
      resp, sizeof(resp)));
  r = resp_json(resp);
  char t2[64];
  snprintf(t2, sizeof(t2), "%s", json_str(r, "result", "task", "taskId"));
  cJSON_Delete(r);
  snprintf(body, sizeof(body),
           "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tasks/cancel\","
           "\"params\":{\"taskId\":\"%s\"}}",
           t2);
  assert_true(serve(make_post("/mcp", body), resp, sizeof(resp)));
  assert_non_null(strstr(resp, "\"status\":\"cancelled\""));
  snprintf(body, sizeof(body),
           "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tasks/result\","
           "\"params\":{\"taskId\":\"%s\"}}",
           t2);
  assert_true(serve(make_post("/mcp", body), resp, sizeof(resp)));
  assert_non_null(strstr(resp, "task cancelled"));
}

static void test_server_mcp_task_errors_and_limit(void **state)
{
  (void)state;
  proto_server_handler_t h = g_handler;
  h.on_invoke = h_slow_invoke;
  assert_int_equal(proto_server_init(&h), 0);

  char resp[1024];
  assert_true(serve(
      make_post("/mcp",
                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tasks/get\","
                "\"params\":{\"taskId\":\"nope\"}}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "task not found"));
  assert_true(serve(
      make_post("/mcp",
                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tasks/result\","
                "\"params\":{}}"),
      resp, sizeof(resp)));
  assert_non_null(strstr(resp, "missing taskId"));

  /* More concurrent tasks than slots are refused. */

  int refused = 0;
  for (int i = 0; i < 8; i++)
    {
      assert_true(serve(
          make_post(
              "/mcp",
              "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
              "\"params\":{\"name\":\"turn_on\",\"task\":{}}}"),
          resp, sizeof(resp)));
      if (strstr(resp, "too many tasks"))
        {
          refused++;
        }
    }

  assert_true(refused > 0);
}

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#endif /* CONFIG_PROTO_ADAPTER_SERVER */
#define CLIENT_TEST(fn) \
  cmocka_unit_test_setup_teardown(fn, client_setup, client_teardown)
#define SERVER_TEST(fn) \
  cmocka_unit_test_setup_teardown(fn, server_setup, server_teardown)

/****************************************************************************
 * Public Functions
 ****************************************************************************/

int main(int argc, char *argv[])
{
  (void)argc;
  (void)argv;

  const struct CMUnitTest tests[] =
  {
    cmocka_unit_test(test_init_rejects_missing_transport),
    CLIENT_TEST(test_registry_add_remove),
    CLIENT_TEST(test_registry_rejects_invalid),
    CLIENT_TEST(test_registry_limit),
    CLIENT_TEST(test_split_host_port),
    CLIENT_TEST(test_invoke_routes_to_mcp),
    CLIENT_TEST(test_mcp_handshake_and_session),
    CLIENT_TEST(test_mcp_stateless_server),
    CLIENT_TEST(test_mcp_session_expired_reinitializes),
    CLIENT_TEST(test_mcp_health_uses_ping),
    CLIENT_TEST(test_mcp_health_without_ping),
    CLIENT_TEST(test_mcp_discover_follows_pagination),
    CLIENT_TEST(test_mcp_resources_and_prompts),
    CLIENT_TEST(test_invoke_routes_to_a2a),
    CLIENT_TEST(test_mcp_sse_responses),
    CLIENT_TEST(test_mcp_truncated_tool_result),
    CLIENT_TEST(test_invoke_single_endpoint_without_prefix),
    CLIENT_TEST(test_invoke_unroutable),
    CLIENT_TEST(test_invoke_transport_error),
    CLIENT_TEST(test_discover_aggregates_both_protocols),
    CLIENT_TEST(test_discover_skips_failing_endpoint),
    CLIENT_TEST(test_health),
#ifdef CONFIG_PROTO_ADAPTER_SERVER
    SERVER_TEST(test_server_requires_init),
    SERVER_TEST(test_server_agent_card),
    SERVER_TEST(test_server_a2a_health),
    SERVER_TEST(test_server_a2a_rest_invoke),
    SERVER_TEST(test_server_a2a_jsonrpc_message_stream),
    SERVER_TEST(test_server_a2a_handler_failure),
    SERVER_TEST(test_server_a2a_bad_body),
    SERVER_TEST(test_server_mcp_tools_list),
    SERVER_TEST(test_server_mcp_tools_call),
    SERVER_TEST(test_server_mcp_unknown_method),
    SERVER_TEST(test_server_ignores_foreign_requests),
    SERVER_TEST(test_server_jsonrpc_echoes_id_and_task),
    SERVER_TEST(test_server_jsonrpc_handler_failure),
    SERVER_TEST(test_server_jsonrpc_bad_input_and_cancel),
    SERVER_TEST(test_json_api_invoke_formats),
    SERVER_TEST(test_json_api_errors),
    SERVER_TEST(test_json_api_agent_card),
    SERVER_TEST(test_json_api_requires_init),
    SERVER_TEST(test_server_skill_without_args_gets_empty_object),
    SERVER_TEST(test_server_mcp_uses_tool_call_handler),
    SERVER_TEST(test_server_mcp_handler_null_is_error),
    SERVER_TEST(test_server_mcp_notification_and_initialize),
    SERVER_TEST(test_server_mcp_default_schema_and_description),
    SERVER_TEST(test_server_mcp_version_negotiation),
    SERVER_TEST(test_server_mcp_capabilities_follow_handler),
    SERVER_TEST(test_server_mcp_ping),
    SERVER_TEST(test_server_mcp_session_lifecycle),
    SERVER_TEST(test_server_mcp_session_table_recycles),
    SERVER_TEST(test_server_mcp_pagination),
    SERVER_TEST(test_server_mcp_resources_read),
    SERVER_TEST(test_server_mcp_prompts),
    SERVER_TEST(test_server_mcp_unsupported_without_callbacks),
    SERVER_TEST(test_server_mcp_completion),
    SERVER_TEST(test_server_mcp_logging_level),
    SERVER_TEST(test_server_mcp_event_stream),
    SERVER_TEST(test_server_mcp_event_stream_rejections),
    SERVER_TEST(test_server_mcp_bearer_auth),
    SERVER_TEST(test_server_mcp_method_not_allowed),
    SERVER_TEST(test_server_mcp_client_response_is_accepted),
    SERVER_TEST(test_server_mcp_tools_list_marks_task_support),
    SERVER_TEST(test_server_mcp_task_flow),
    SERVER_TEST(test_server_mcp_task_failure_and_cancel),
    SERVER_TEST(test_server_mcp_task_errors_and_limit),
#endif
  };

  return cmocka_run_group_tests(tests, NULL, NULL);
}
