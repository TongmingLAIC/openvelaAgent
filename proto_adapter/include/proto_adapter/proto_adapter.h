/****************************************************************************
 * apps/frameworks/agent/proto_adapter/include/proto_adapter/proto_adapter.h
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

#ifndef __PROTO_ADAPTER_H__
#define __PROTO_ADAPTER_H__

/****************************************************************************
 * Included Files
 ****************************************************************************/

/* proto_adapter - unified multi-protocol adapter for MCP and A2A.
 *
 * Collapses the two divergent client interfaces (MCP's
 * execute(name,input,out,size) and A2A's invoke(host,port,skill,args))
 * into one facade: discover_tools / invoke / health, dispatched to the
 * right protocol by endpoint kind.
 *
 * HTTP(S) transport is injected by the host (see proto_transport_t); the
 * component never links vela_tls directly. Server-side request transport
 * (the listening socket) stays owned by the host.
 *
 * Client side  : CONFIG_PROTO_ADAPTER_CLIENT
 * Server side  : CONFIG_PROTO_ADAPTER_SERVER (see proto_server.h)
 */

#include <stdbool.h>
#include <stddef.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#ifdef __cplusplus
extern "C"
{
#endif

#ifdef CONFIG_PROTO_ADAPTER_MAX_ENDPOINTS
#define PROTO_ADAPTER_MAX_ENDPOINTS CONFIG_PROTO_ADAPTER_MAX_ENDPOINTS
#else
#define PROTO_ADAPTER_MAX_ENDPOINTS 8

/****************************************************************************
 * Public Types
 ****************************************************************************/

#endif

/* Supported protocols - exactly MCP and A2A. */

typedef enum
{
  PROTO_MCP = 0,
  PROTO_A2A,
} proto_kind_t;

/* Remote endpoint descriptor. Absorbs MCP url/token and A2A host:port. */

typedef struct
{
  proto_kind_t kind;
  char name[64];      /* Unique logical name; used as invoke() prefix */
  char endpoint[256]; /* MCP: http(s) URL; A2A: [http(s)://]host[:port],
                         * TLS unless http:// is given */
  char token[128];    /* Optional bearer token; "" if none */
} proto_endpoint_t;

/* Response-body fragment callback. */

typedef void (*proto_body_chunk_fn)(const char *data, size_t len, void *ctx);

/* Response-header callback; name and value are NUL-terminated. */

typedef void (*proto_header_fn)(const char *name, const char *value,
                                void *ctx);

/* The host owns TLS/socket; the adapter hands it a fully-built request.
 * use_tls comes from the endpoint scheme, not the port.
 * request(): returns HTTP status code, or <0 on transport failure.
 */

typedef struct
{
  int (*request)(const char *host, const char *port, bool use_tls,
                 const char *path, const char *method, const char *headers,
                 const char *body, size_t body_len,
                 proto_body_chunk_fn on_body_chunk, void *ctx,
                 void *transport_user);
  void *transport_user;

  /* Optional. Same as request() and additionally reports every response
   * header. When set, MCP uses it to learn the Mcp-Session-Id of a
   * stateful server; without it MCP works only against servers that do
   * not hand out a session id.
   */

  int (*request_ex)(const char *host, const char *port, bool use_tls,
                    const char *path, const char *method,
                    const char *headers, const char *body, size_t body_len,
                    proto_body_chunk_fn on_body_chunk, void *ctx,
                    proto_header_fn on_header, void *header_ctx,
                    void *transport_user);
} proto_transport_t;

/****************************************************************************
 * Public Function Prototypes
 ****************************************************************************/

/* Initialize the client-side adapter with an injected transport. */

int proto_adapter_init(const proto_transport_t *transport);

void proto_adapter_deinit(void);

int proto_adapter_add(const proto_endpoint_t *ep);

int proto_adapter_remove(const char *name);

int proto_adapter_count(void);

/* Aggregate tools/skills from all endpoints into AI-Agent-style JSON:
 *   [{"name","description","input_schema"}, ...]
 * Caller frees the returned string. NULL if none / on error.
 */

char *proto_adapter_discover_tools(void);

/* Invoke a tool/skill. name may be "endpoint.tool" (MCP style) or resolve
 * via the registry. The adapter dispatches to MCP or A2A internally.
 * Writes result JSON into out. Returns 0 on success, <0 on error.
 */

int proto_adapter_invoke(const char *name, const char *args_json, char *out,
                         size_t out_size);

/* Health check of a named endpoint. 0 = healthy, <0 = error. MCP sends
 * a ping; A2A reads its health route.
 */

int proto_adapter_health(const char *name);

/* MCP-only operations *
 * name must be a registered MCP endpoint; A2A endpoints return NULL / <0.
 */

/* All resources of the endpoint (every page), as a JSON array of the
 * server's resource objects. Caller frees.
 */

char *proto_adapter_list_resources(const char *name);

/* resources/read result object (with "contents") written into out. */

int proto_adapter_read_resource(const char *name, const char *uri, char *out,
                                size_t out_size);

/* All prompts of the endpoint, as a JSON array. Caller frees. */

char *proto_adapter_list_prompts(const char *name);

/* prompts/get result object (with "messages") written into out. args_json
 * is an object of string arguments, or NULL.
 */

int proto_adapter_get_prompt(const char *name, const char *prompt,
                             const char *args_json, char *out,
                             size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* __PROTO_ADAPTER_H__ */
