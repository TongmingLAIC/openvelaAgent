/*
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
 */

#ifndef __A2A_HANDLER_H__
#define __A2A_HANDLER_H__

#include <stdbool.h>
#include <stddef.h>

/**
 * a2a_handler.h — A2A protocol handler (Server + Client).
 *
 * Server role: handles incoming HTTP requests on the ws_server port.
 *   GET  /.well-known/agent.json  → AgentCard (device capabilities)
 *   POST /a2a                     → JSON-RPC 2.0 (phone_agent A2A protocol)
 *   POST /a2a/invoke              → Legacy REST invoke (backward compat)
 *   GET  /a2a/health              → Health check
 *
 * Supported JSON-RPC 2.0 methods (phone_agent-a2a/2):
 *   message/stream    → task-assign or P2P message
 *   tasks/cancel       → returns unsupported until cancellation exists
 *
 * Response formats:
 *   status-update      → ACK / heartbeat / state change
 *   artifact-update    → task result with parts
 *
 * Client role: discovers and invokes remote A2A agents.
 */

/* ── Server (called from ws_server.c) ─────────────────────── */

/**
 * Try to handle an HTTP request as A2A.
 * Called from ws_server client_thread after reading HTTP headers.
 *
 * @param fd       Client socket fd
 * @param buf      Already-read HTTP headers (NUL-terminated)
 * @param buf_len  Length of data in buf
 * @return true if handled (caller should close fd), false if not A2A
 */
bool a2a_try_handle(int fd, const char *buf, int buf_len);

/* ── Client (call from agent code / tools) ────────────────── */

/**
 * Discover a remote A2A agent's capabilities.
 * @return AgentCard JSON string (caller must free), or NULL on error
 */
char *a2a_client_discover(const char *host, const char *port);

/**
 * Invoke a skill on a remote A2A agent.
 * @return Result JSON string (caller must free), or NULL on error
 */
char *a2a_client_invoke(const char *host, const char *port,
                        const char *skill_id, const char *args_json);

/**
 * Check health of a remote A2A agent.
 * @return 0 if healthy, <0 on error
 */
int a2a_client_health(const char *host, const char *port);

/* ── Transport-agnostic JSON functions ────────────────────── */

/**
 * Process an A2A invoke request from JSON, returning JSON response.
 * Transport-agnostic: works for both HTTP and Lyra.
 *
 * Handles all request formats:
 *   {"message":"text"}
 *   {"message":{"parts":[{"text":"..."}]}}
 *   {"skill_id":"...", "args":{...}}
 *
 * @param request_json  A2A request JSON string
 * @param timeout_sec   Timeout in seconds for agent_loop response
 * @return Heap-allocated A2A response JSON string (caller must free),
 *         or NULL on OOM/timeout
 */
char *a2a_handle_invoke_json(const char *request_json, int timeout_sec);

/**
 * Generate the AgentCard JSON string.
 * Transport-agnostic: works for both HTTP and Lyra.
 *
 * @return Heap-allocated AgentCard JSON string (caller must free),
 *         or NULL on OOM
 */
char *a2a_get_agent_card_json(void);

#endif /* __A2A_HANDLER_H__ */
