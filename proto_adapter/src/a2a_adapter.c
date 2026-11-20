/****************************************************************************
 * apps/frameworks/agent/proto_adapter/src/a2a_adapter.c
 *
 * A2A client adapter over the injected HTTP transport.
 * Ported from watch_agent a2a_handler.c client role:
 *   discover -> GET /.well-known/agent.json -> skills[] mapped to tools
 *   invoke   -> POST /a2a/invoke {skill_id,args}
 *   health   -> GET /a2a/health {"status":"ok"}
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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#define TAG "a2a_adapter"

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
          return;
        }

      s->data = p;
      s->cap = newcap;
    }

  memcpy(s->data + s->len, data, len);
  s->len += len;
  s->data[s->len] = '\0';
}

/* One HTTP request over the injected transport; returns body or NULL. */

static char *a2a_http(const proto_endpoint_t *ep,
                      const proto_transport_t *tr, const char *method,
                      const char *path, const char *body, int *out_status)
{
  char host[128];
  char port[8];
  bool use_tls = true;
  if (proto_split_host_port(ep->endpoint, host, sizeof(host), port,
                            sizeof(port), &use_tls) != 0)
    {
      return NULL;
    }

  char headers[256];
  int hn = snprintf(headers, sizeof(headers),
                    "Content-Type: application/json\r\n");
  if (ep->token[0] && hn > 0 && hn < (int)sizeof(headers))
    {
      snprintf(headers + hn, sizeof(headers) - hn,
               "Authorization: Bearer %s\r\n", ep->token);
    }

  sink_t sink;

  memset(&sink, 0, sizeof(sink));
  int status = tr->request(host, port, use_tls, path, method, headers, body,
                           body ? strlen(body) : 0, sink_cb, &sink,
                           tr->transport_user);
  if (out_status)
    {
      *out_status = status;
    }

  if (status < 200 || status >= 300)
    {
      syslog(LOG_ERR, "[%s] %s %s%s failed: HTTP %d\n", TAG, ep->name, host,
             path, status);
      free(sink.data);
      return NULL;
    }

  return sink.data; /* caller frees */
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

char *a2a_adapter_discover(const proto_endpoint_t *ep,
                           const proto_transport_t *tr)
{
  char *card =
      a2a_http(ep, tr, "GET", "/.well-known/agent.json", NULL, NULL);
  if (!card)
    {
      return NULL;
    }

  cJSON *root = cJSON_Parse(card);
  free(card);
  if (!root)
    {
      return NULL;
    }

  cJSON *skills = cJSON_GetObjectItem(root, "skills");
  cJSON *out = cJSON_CreateArray();
  if (out && cJSON_IsArray(skills))
    {
      cJSON *sk = NULL;
      cJSON_ArrayForEach (sk, skills)
        {
          cJSON *id = cJSON_GetObjectItem(sk, "id");
          if (!cJSON_IsString(id))
            {
              id = cJSON_GetObjectItem(sk, "name");
            }

          if (!cJSON_IsString(id))
            {
              continue;
            }

          cJSON *desc = cJSON_GetObjectItem(sk, "description");

          cJSON *item = cJSON_CreateObject();
          if (!item)
            {
              continue;
            }

          char prefixed[192];
          snprintf(prefixed, sizeof(prefixed), "%s.%s", ep->name,
                   id->valuestring);
          cJSON_AddStringToObject(item, "name", prefixed);
          cJSON_AddStringToObject(item, "description",
                                  cJSON_IsString(desc) ? desc->valuestring :
                                                         "");
          cJSON *schema = cJSON_AddObjectToObject(item, "input_schema");
          if (schema)
            {
              cJSON_AddStringToObject(schema, "type", "object");
              cJSON_AddItemToObject(schema, "properties",
                                    cJSON_CreateObject());
            }

          cJSON_AddItemToArray(out, item);
        }
    }

  cJSON_Delete(root);

  char *json = out ? cJSON_PrintUnformatted(out) : NULL;
  cJSON_Delete(out);
  return json;
}

int a2a_adapter_invoke(const proto_endpoint_t *ep,
                       const proto_transport_t *tr, const char *skill,
                       const char *args_json, char *out, size_t out_size)
{
  cJSON *req = cJSON_CreateObject();
  if (!req)
    {
      return -1;
    }

  cJSON_AddStringToObject(req, "skill_id", skill);
  if (args_json && args_json[0])
    {
      cJSON *args = cJSON_Parse(args_json);
      if (args)
        {
          cJSON_AddItemToObject(req, "args", args);
        }
      else
        {
          cJSON_AddStringToObject(req, "args", args_json);
        }
    }

  char *body = cJSON_PrintUnformatted(req);
  cJSON_Delete(req);
  if (!body)
    {
      return -1;
    }

  char *resp = a2a_http(ep, tr, "POST", "/a2a/invoke", body, NULL);
  free(body);
  if (!resp)
    {
      return -1;
    }

  strncpy(out, resp, out_size - 1);
  out[out_size - 1] = '\0';
  free(resp);
  return 0;
}

int a2a_adapter_health(const proto_endpoint_t *ep,
                       const proto_transport_t *tr)
{
  char *resp = a2a_http(ep, tr, "GET", "/a2a/health", NULL, NULL);
  if (!resp)
    {
      return -1;
    }

  cJSON *root = cJSON_Parse(resp);
  free(resp);
  if (!root)
    {
      return -1;
    }

  cJSON *st = cJSON_GetObjectItem(root, "status");
  int ok =
      (cJSON_IsString(st) && strcmp(st->valuestring, "ok") == 0) ? 0 : -1;
  cJSON_Delete(root);
  return ok;
}
