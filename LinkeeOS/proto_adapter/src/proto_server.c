/****************************************************************************
 * apps/frameworks/agent/proto_adapter/src/proto_server.c
 *
 * proto_adapter server side: protocol identification + framing only.
 * Business is delegated to the host-injected handler. The listening socket
 * is owned by the host, which calls proto_server_try_handle() per request.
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
#define _GNU_SOURCE /* strcasestr */

/****************************************************************************
 * Included Files
 ****************************************************************************/

#endif
#include "proto_adapter_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#define TAG "proto_server"

/****************************************************************************
 * Private Data
 ****************************************************************************/

static const proto_server_handler_t *g_handler;

/****************************************************************************
 * Public Functions
 ****************************************************************************/

const proto_server_handler_t *proto_server_handler(void)
{
  return g_handler;
}

int proto_server_init(const proto_server_handler_t *handler)
{
  if (!handler || !handler->on_invoke)
    {
      return -1;
    }

#ifdef CONFIG_PROTO_ADAPTER_SERVER
  mcp_session_reset();
#endif

  g_handler = handler;
  return 0;
}

void proto_server_deinit(void)
{
  g_handler = NULL;
  mcp_task_shutdown();
  mcp_session_reset();
}

void proto_http_respond_ex(int fd, int status, const char *status_text,
                           const char *content_type,
                           const char *extra_headers, const char *body)
{
  int body_len = body ? (int)strlen(body) : 0;
  char hdr[512];
  int hlen = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 %d %s\r\n"
                      "Content-Type: %s\r\n"
                      "Content-Length: %d\r\n"
                      "Connection: close\r\n"
                      "Access-Control-Allow-Origin: *\r\n"
                      "%s\r\n",
                      status, status_text, content_type, body_len,
                      extra_headers ? extra_headers : "");
  if (hlen >= (int)sizeof(hdr))
    {
      hlen = (int)sizeof(hdr) - 1;
    }

  agent_os_send(fd, hdr, hlen);
  if (body && body_len > 0)
    {
      agent_os_send(fd, body, body_len);
    }
}

void proto_http_respond(int fd, int status, const char *status_text,
                        const char *content_type, const char *body)
{
  proto_http_respond_ex(fd, status, status_text, content_type, NULL, body);
}

int proto_http_send_all(int fd, const char *data, size_t len)
{
  size_t sent = 0;
  while (sent < len)
    {
      ssize_t n = agent_os_send(fd, data + sent, len - sent);
      if (n <= 0)
        {
          return -1;
        }

      sent += (size_t)n;
    }

  return 0;
}

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static bool ci_prefix(const char *s, const char *prefix, size_t n)
{
  for (size_t i = 0; i < n; i++)
    {
      char a = s[i];
      char b = prefix[i];
      if (a >= 'A' && a <= 'Z')
        {
          a = (char)(a - 'A' + 'a');
        }

      if (b >= 'A' && b <= 'Z')
        {
          b = (char)(b - 'A' + 'a');
        }

      if (a != b)
        {
          return false;
        }
    }

  return true;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

int proto_http_header(const char *buf, const char *name, char *out,
                      size_t out_sz)
{
  if (!buf || !name || !out || out_sz == 0)
    {
      return -1;
    }

  size_t nlen = strlen(name);
  const char *hdr_end = strstr(buf, "\r\n\r\n");
  const char *line = strstr(buf, "\r\n");
  if (!line)
    {
      return -1;
    }

  line += 2;
  while (*line && (!hdr_end || line < hdr_end + 2))
    {
      const char *eol = strstr(line, "\r\n");
      size_t llen = eol ? (size_t)(eol - line) : strlen(line);
      if (llen == 0)
        {
          break;
        }

      if (llen > nlen && line[nlen] == ':' && ci_prefix(line, name, nlen))
        {
          const char *v = line + nlen + 1;
          const char *e = line + llen;
          while (v < e && (*v == ' ' || *v == '\t'))
            {
              v++;
            }
          while (e > v && (*(e - 1) == ' ' || *(e - 1) == '\t'))
            {
              e--;
            }

          size_t vlen = (size_t)(e - v);
          if (vlen >= out_sz)
            {
              vlen = out_sz - 1;
            }

          memcpy(out, v, vlen);
          out[vlen] = '\0';
          return 0;
        }

      if (!eol)
        {
          break;
        }

      line = eol + 2;
    }

  return -1;
}

void proto_http_respond_json(int fd, int status, const char *status_text,
                             const char *body)
{
  proto_http_respond(fd, status, status_text, "application/json", body);
}

int proto_http_read_body(int fd, const char *buf, int buf_len, char *body,
                         int body_size)
{
  const char *body_start = strstr(buf, "\r\n\r\n");
  if (!body_start)
    {
      return -1;
    }

  body_start += 4;

  int body_in_buf = buf_len - (int)(body_start - buf);
  if (body_in_buf > body_size - 1)
    {
      return -2;
    }

  if (body_in_buf > 0)
    {
      memcpy(body, body_start, body_in_buf);
    }
  else
    {
      body_in_buf = 0;
    }

  const char *cl = agent_os_strcasestr(buf, "\r\nContent-Length: ");
  int content_len = 0;
  if (cl)
    {
      char *endp;
      long val = strtol(cl + 18, &endp, 10);
      if (val > 0 && val < body_size)
        {
          content_len = (int)val;
        }
      else if (val >= body_size)
        {
          return -2;
        }
    }

  while (body_in_buf < content_len)
    {
      int n =
          agent_os_recv(fd, body + body_in_buf, content_len - body_in_buf);
      if (n <= 0)
        {
          break;
        }

      body_in_buf += n;
    }

  body[body_in_buf] = '\0';
  return body_in_buf;
}

int proto_http_parse_request_line(const char *buf, char *method,
                                  size_t method_sz, char *path,
                                  size_t path_sz)
{
  const char *method_end = strchr(buf, ' ');
  if (!method_end)
    {
      return -1;
    }

  const char *path_start = method_end + 1;
  const char *path_end = strchr(path_start, ' ');
  if (!path_end)
    {
      return -1;
    }

  size_t mlen = (size_t)(method_end - buf);
  if (mlen >= method_sz)
    {
      mlen = method_sz - 1;
    }

  memcpy(method, buf, mlen);
  method[mlen] = '\0';

  size_t plen = (size_t)(path_end - path_start);
  if (plen >= path_sz)
    {
      plen = path_sz - 1;
    }

  memcpy(path, path_start, plen);
  path[plen] = '\0';
  return 0;
}

bool proto_server_try_handle(int fd, const char *buf, int buf_len)
{
  if (!g_handler || !buf)
    {
      return false;
    }

  /* Never hijack websocket upgrades. */

  if (agent_os_strcasestr(buf, "Upgrade: websocket"))
    {
      return false;
    }

  char method[8];
  char path[128];
  if (proto_http_parse_request_line(buf, method, sizeof(method), path,
                                    sizeof(path)) != 0)
    {
      return false;
    }

  /* MCP owns exactly /mcp; A2A owns its well-known routes. Try MCP first
   * (narrow match), then A2A.
   */

  if (mcp_server_try_handle(fd, buf, buf_len, method, path))
    {
      return true;
    }

  if (a2a_server_try_handle(fd, buf, buf_len, method, path))
    {
      return true;
    }

  return false;
}
