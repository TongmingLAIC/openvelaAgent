/****************************************************************************
 * apps/frameworks/agent/proto_adapter/include/proto_adapter/proto_server.h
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

#ifndef __PROTO_SERVER_H__
#define __PROTO_SERVER_H__

/****************************************************************************
 * Included Files
 ****************************************************************************/

/* proto_adapter server side (CONFIG_PROTO_ADAPTER_SERVER).
 *
 * The component only identifies the protocol, decodes the request, and
 * calls the host-injected handler. The listening socket (request transport)
 * stays owned by the host: the host's HTTP server passes each accepted,
 * header-read request into proto_server_try_handle().
 *
 * This keeps the component free of host business: it never links agent_loop,
 * message_bus, or tool_registry - those sit behind the injected handler.
 */

#include <stdbool.h>
#include <stddef.h>

/****************************************************************************
 * Public Types
 ****************************************************************************/

#ifdef __cplusplus
extern "C"
{
#endif

/* Host-injected request handler. */

typedef struct
{
  /* A2A request (message/stream, /a2a/invoke, invoke_json). The host runs
   * its agent and returns a heap result string that the component frees;
   * NULL means failure or timeout.
   *   args_json == NULL : skill_or_tool is free text from the caller
   *   args_json != NULL : a skill_id call; args_json is a JSON object
   *                       string ("{}" when the caller sent no args)
   */

  char *(*on_invoke)(const char *skill_or_tool, const char *args_json,
                     int timeout_sec, void *handler_user);

  /* MCP tools/call: run one tool directly. args_json is always a JSON
   * object string. Return the tool output (heap, freed by the component)
   * and set *is_error on failure. NULL counts as an error with no text.
   * When unset, tools/call falls back to on_invoke.
   */

  char *(*on_tool_call)(const char *tool, const char *args_json,
                        bool *is_error, void *handler_user);

  /* Return this device's capability list as an AI-Agent-style tools JSON
   * array string (caller frees). Used to build AgentCard (A2A) and
   * tools/list (MCP). May return NULL to use an empty list.
   */

  char *(*get_capabilities)(void *handler_user);

  /* AgentCard name/description and MCP serverInfo name; NULL -> default. */

  const char *agent_name;
  const char *description;

  /* Worker/device id echoed in A2A artifact metadata; NULL -> "". */

  const char *device_id;

  void *handler_user;

  /* MCP optional extensions
   * Every member below is optional. A feature is advertised in the
   * initialize capabilities only when its callbacks are set.
   */

  /* resources/list source: heap JSON array of
   * {"uri","name","description","mimeType"}. Needs read_resource.
   */

  char *(*list_resources)(void *handler_user);

  /* resources/read: return the text content of uri (heap), or NULL when
   * the resource does not exist. May write the MIME type into mime.
   */

  char *(*read_resource)(const char *uri, char *mime, size_t mime_sz,
                         void *handler_user);

  /* prompts/list source: heap JSON array of
   * {"name","description","arguments":[{"name","required"}]}.
   */

  char *(*list_prompts)(void *handler_user);

  /* prompts/get: return a heap JSON object {"description","messages":[]}
   * or NULL for an unknown prompt. args_json is an object string.
   */

  char *(*get_prompt)(const char *name, const char *args_json,
                      void *handler_user);

  /* completion/complete: ref_type is "ref/prompt" or "ref/resource",
   * ref_value the prompt name or resource uri. Return a heap JSON array
   * of candidate strings, or NULL for none.
   */

  char *(*complete)(const char *ref_type, const char *ref_value,
                    const char *arg_name, const char *arg_value,
                    void *handler_user);

  /* Bearer token required on /mcp; NULL disables authorization. */

  const char *auth_token;

  /* Entropy source for session and task ids. NULL falls back to a
   * non-cryptographic PRNG, so set this on any exposed device.
   */

  void (*fill_random)(void *buf, size_t len, void *handler_user);

  /* Items per list page for tools/resources/prompts/tasks; 0 = all in
   * one reply, which keeps clients that ignore nextCursor working.
   */

  int page_size;

  /* Upper bound for one GET /mcp event stream; 0 = build default. */

  int sse_max_sec;
} proto_server_handler_t;

/****************************************************************************
 * Public Function Prototypes
 ****************************************************************************/

/* Lifecycle. */

int proto_server_init(const proto_server_handler_t *handler);

void proto_server_deinit(void);

/* Called by the host's HTTP server thread with an already-read request.
 * Returns true if the component recognized and handled it (it has written
 * the HTTP response to fd), false if the request is not A2A/MCP.
 */

bool proto_server_try_handle(int fd, const char *buf, int buf_len);

/* Transport-agnostic A2A entry points, for bridges that carry A2A JSON over
 * something other than HTTP (e.g. Lyra).
 *
 * proto_server_a2a_invoke_json() accepts {"message":"text"},
 * {"message":{"parts":[...]}} or {"skill_id":"...","args":{...}} and
 * returns {"status":"completed","message":{"role":"agent","parts":[...]}}
 * or {"error":"..."}. Both return heap strings (caller frees), or NULL when
 * the server is not initialized or memory runs out.
 */

char *proto_server_a2a_invoke_json(const char *request_json,
                                   int timeout_sec);

char *proto_server_agent_card_json(void);

/****************************************************************************
 * Public Types
 ****************************************************************************/

/* MCP server push
 * Notifications are queued per session and delivered on the session's
 * GET /mcp event stream. A GET stream occupies the host thread that called
 * proto_server_try_handle() until the client disconnects or the stream
 * reaches sse_max_sec, so run it on a per-connection thread.
 */

/* RFC 5424 severities, in MCP ascending order. */

typedef enum
{
  PROTO_MCP_LEVEL_DEBUG = 0,
  PROTO_MCP_LEVEL_INFO,
  PROTO_MCP_LEVEL_NOTICE,
  PROTO_MCP_LEVEL_WARNING,
  PROTO_MCP_LEVEL_ERROR,
  PROTO_MCP_LEVEL_CRITICAL,
  PROTO_MCP_LEVEL_ALERT,
  PROTO_MCP_LEVEL_EMERGENCY,
} proto_mcp_level_t;

typedef enum
{
  PROTO_MCP_LIST_TOOLS = 0,
  PROTO_MCP_LIST_RESOURCES,
  PROTO_MCP_LIST_PROMPTS,
} proto_mcp_list_t;

/****************************************************************************
 * Public Function Prototypes
 ****************************************************************************/

/* notifications/message to every session whose logging/setLevel allows it.
 */

void proto_server_mcp_log(proto_mcp_level_t level, const char *logger,
                          const char *message);

/* notifications/{tools,resources,prompts}/list_changed to every session. */

void proto_server_mcp_list_changed(proto_mcp_list_t kind);

#ifdef __cplusplus
}
#endif

#endif /* __PROTO_SERVER_H__ */
