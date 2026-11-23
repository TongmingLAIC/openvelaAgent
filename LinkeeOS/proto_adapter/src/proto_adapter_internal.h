/****************************************************************************
 * apps/frameworks/agent/proto_adapter/src/proto_adapter_internal.h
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

#ifndef __PROTO_ADAPTER_INTERNAL_H__
#define __PROTO_ADAPTER_INTERNAL_H__

/****************************************************************************
 * Included Files
 ****************************************************************************/

/* Internal to frameworks/agent/proto_adapter/src. Not a public header. */

#include "proto_adapter/proto_adapter.h"

#include "agent_os/agent_os.h"

/****************************************************************************
 * Public Types
 ****************************************************************************/

/* Shared adapter state (defined in proto_adapter.c). */

typedef struct
{
  proto_endpoint_t endpoints[PROTO_ADAPTER_MAX_ENDPOINTS];
  int count;
  proto_transport_t transport;
  agent_os_mutex_t lock;
  bool inited;
} proto_adapter_state_t;

/****************************************************************************
 * Public Function Prototypes
 ****************************************************************************/

proto_adapter_state_t *proto_adapter_state(void);

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/* MCP protocol revisions this component speaks, newest first. */

#define PROTO_MCP_LATEST_VERSION "2025-11-25"

/****************************************************************************
 * Public Function Prototypes
 ****************************************************************************/

bool proto_mcp_version_supported(const char *version);

/* Resolve an endpoint by name; returns index or -1 (caller holds lock). */

int proto_adapter_find(const char *name);

/* Split [scheme://]host[:port] from an A2A endpoint. The port defaults
 * to 443 for TLS and 80 otherwise. *use_tls (may be NULL) is false only
 * for http://. Returns 0 on success.
 */

int proto_split_host_port(const char *endpoint, char *host, size_t host_sz,
                          char *port, size_t port_sz, bool *use_tls);

/* MCP: endpoint.endpoint is a full URL. */

char *mcp_adapter_discover(const proto_endpoint_t *ep,
                           const proto_transport_t *tr);

int mcp_adapter_invoke(const proto_endpoint_t *ep,
                       const proto_transport_t *tr, const char *tool,
                       const char *args_json, char *out, size_t out_size);

int mcp_adapter_health(const proto_endpoint_t *ep,
                       const proto_transport_t *tr);

/* Drop cached session state of one endpoint; NULL drops all. */

void mcp_adapter_forget(const char *name);

char *mcp_adapter_list_resources(const proto_endpoint_t *ep,
                                 const proto_transport_t *tr);

int mcp_adapter_read_resource(const proto_endpoint_t *ep,
                              const proto_transport_t *tr, const char *uri,
                              char *out, size_t out_size);

char *mcp_adapter_list_prompts(const proto_endpoint_t *ep,
                               const proto_transport_t *tr);

int mcp_adapter_get_prompt(const proto_endpoint_t *ep,
                           const proto_transport_t *tr, const char *prompt,
                           const char *args_json, char *out,
                           size_t out_size);

/* A2A: endpoint.endpoint is "host:port". */

char *a2a_adapter_discover(const proto_endpoint_t *ep,
                           const proto_transport_t *tr);

int a2a_adapter_invoke(const proto_endpoint_t *ep,
                       const proto_transport_t *tr, const char *skill,
                       const char *args_json, char *out, size_t out_size);

int a2a_adapter_health(const proto_endpoint_t *ep,
                       const proto_transport_t *tr);

/****************************************************************************
 * Included Files
 ****************************************************************************/

#ifdef CONFIG_PROTO_ADAPTER_SERVER
#include "proto_adapter/proto_server.h"

/****************************************************************************
 * Public Function Prototypes
 ****************************************************************************/

/* The injected handler (set by proto_server_init; read by sub-adapters). */

const proto_server_handler_t *proto_server_handler(void);

/* Shared HTTP helpers (defined in proto_server.c). */

void proto_http_respond(int fd, int status, const char *status_text,
                        const char *content_type, const char *body);

void proto_http_respond_json(int fd, int status, const char *status_text,
                             const char *body);

/* Read POST body after already-peeked headers into buf. Returns body len,
 * -1 no body, -2 too large.
 */

int proto_http_read_body(int fd, const char *buf, int buf_len, char *body,
                         int body_size);

/* Extract "METHOD /path" from request line. Returns 0 on success. */

int proto_http_parse_request_line(const char *buf, char *method,
                                  size_t method_sz, char *path,
                                  size_t path_sz);

/* Like proto_http_respond() with extra header lines (each ending in
 * "\r\n", may be NULL). body NULL sends Content-Length: 0.
 */

void proto_http_respond_ex(int fd, int status, const char *status_text,
                           const char *content_type,
                           const char *extra_headers, const char *body);

/* Copy the value of request header name (case-insensitive, trimmed) into
 * out. Returns 0 when found, -1 otherwise. Only the header block of buf
 * is searched.
 */

int proto_http_header(const char *buf, const char *name, char *out,
                      size_t out_sz);

/* Send all len bytes; returns 0 or -1 once the peer is gone. */

int proto_http_send_all(int fd, const char *data, size_t len);

/* Per-protocol server adapters: try to handle; return true if handled. */

bool a2a_server_try_handle(int fd, const char *buf, int buf_len,
                           const char *method, const char *path);

bool mcp_server_try_handle(int fd, const char *buf, int buf_len,
                           const char *method, const char *path);

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#ifdef CONFIG_PROTO_ADAPTER_MCP_MAX_SESSIONS
#define MCP_MAX_SESSIONS CONFIG_PROTO_ADAPTER_MCP_MAX_SESSIONS
#else
#define MCP_MAX_SESSIONS 4
#endif

#ifdef CONFIG_PROTO_ADAPTER_MCP_MAX_TASKS
#define MCP_MAX_TASKS CONFIG_PROTO_ADAPTER_MCP_MAX_TASKS
#else
#define MCP_MAX_TASKS 4
#endif
#define MCP_QUEUE_DEPTH 8
#define MCP_ID_LEN 33    /* 32 hex chars + NUL */
#define MCP_LEVEL_OFF 99 /* session never asked for log messages */
#define MCP_SSE_DEFAULT_SEC 300
#define MCP_TASK_STACK 16384
#define MCP_TASK_DEFAULT_TTL 60000u
#define MCP_TASK_MAX_TTL 3600000u
#define MCP_TASK_POLL_MS 1000
#define MCP_TASK_WAIT_MS 30000

/****************************************************************************
 * Public Function Prototypes
 ****************************************************************************/

/* ISO 8601 UTC timestamp of a Unix-epoch millisecond value. */

void mcp_iso_time(uint64_t ms, char *buf, size_t size);

/* Fill out with 2*nbytes hex chars + NUL, from handler->fill_random or a
 * non-cryptographic fallback.
 */

void mcp_random_hex(const proto_server_handler_t *h, char *out,
                    size_t nbytes);

/* Level name -> PROTO_MCP_LEVEL_*, or -1 when unknown. */

int mcp_level_from_name(const char *name);

int mcp_session_create(const proto_server_handler_t *h, const char *version,
                       char *id_out);

/* 0 and refresh the idle clock, or -1 when unknown. */

int mcp_session_touch(const char *id);

int mcp_session_info(const char *id, char *version, size_t version_sz,
                     bool *initialized);

int mcp_session_mark_initialized(const char *id);

int mcp_session_set_level(const char *id, int level);

int mcp_session_delete(const char *id);

/* 1 = *msg holds a queued notification (caller frees), 0 = none queued,
 * -1 = session gone.
 */

int mcp_session_pop(const char *id, char **msg);

/* 0 ok, -1 session gone, -2 a stream is already attached. */

int mcp_session_stream_begin(const char *id);

void mcp_session_stream_end(const char *id);

void mcp_session_reset(void);

/****************************************************************************
 * Public Types
 ****************************************************************************/

typedef enum
{
  MCP_TASK_WORKING = 1,
  MCP_TASK_COMPLETED,
  MCP_TASK_FAILED,
  MCP_TASK_CANCELLED,
} mcp_task_state_t;

typedef struct
{
  char id[MCP_ID_LEN];
  int state;           /* mcp_task_state_t */
  uint64_t created_ms; /* Unix epoch */
  uint64_t updated_ms;
  uint32_t ttl_ms; /* 0 = never expires */
  int poll_ms;
} mcp_task_info_t;

/****************************************************************************
 * Public Function Prototypes
 ****************************************************************************/

const char *mcp_task_state_name(int state);

/* 0, -1 no free slot, -2 worker thread could not start. */

int mcp_task_start(const proto_server_handler_t *h, const char *tool,
                   const char *args_json, uint32_t ttl_ms,
                   mcp_task_info_t *out);

int mcp_task_get(const char *id, mcp_task_info_t *out);

/* 0 with *json = CallToolResult string (caller frees); -1 unknown task;
 * -2 still working after wait_ms; -3 cancelled.
 */

int mcp_task_result(const char *id, char **json, int wait_ms);

/* 0, -1 unknown task, -2 already finished. */

int mcp_task_cancel(const char *id, mcp_task_info_t *out);

int mcp_task_list(mcp_task_info_t *out, int max);

void mcp_task_shutdown(void);

/* Defined in mcp_server_adapter.c, shared with the task worker. */

char *mcp_run_tool(const proto_server_handler_t *h, const char *tool,
                   const char *args_json, bool *is_error);

char *mcp_tool_result_string(const char *out, bool is_error);

#endif /* CONFIG_PROTO_ADAPTER_SERVER */

#endif /* __PROTO_ADAPTER_INTERNAL_H__ */
