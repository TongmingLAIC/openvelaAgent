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

/*
 * This file contains code derived from MimiClaw (https://github.com/memovai/mimiclaw)
 * Copyright (c) 2026 Ziboyan Wang, licensed under the MIT License.
 * See NOTICE file for the original MIT License terms.
 */

/* Response buffer, request tool conversion and OpenAI-style response
 * parsing for llm_route. Tool conversion and the XML fallback follow
 * watch_agent llm_parse.c so model-visible behavior stays the same. */

#include "llm_route_internal.h"

#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "llm_route"

/* ── Growable response buffer ────────────────────────────────── */

int llm_route_resp_buf_init(resp_buf_t* rb, size_t initial_cap)
{
    if (!rb) {
        return -1;
    }
    if (initial_cap < 64) {
        initial_cap = 64;
    }
    rb->data = malloc(initial_cap);
    if (!rb->data) {
        return -1;
    }
    rb->data[0] = '\0';
    rb->len = 0;
    rb->cap = initial_cap;
    return 0;
}

int llm_route_resp_buf_append(resp_buf_t* rb, const char* data, size_t len)
{
    if (!rb || !data) {
        return -1;
    }
    if (rb->len + len + 1 > rb->cap) {
        size_t newcap = rb->cap * 2;
        while (rb->len + len + 1 > newcap) {
            newcap *= 2;
        }
        char* p = realloc(rb->data, newcap);
        if (!p) {
            return -1;
        }
        rb->data = p;
        rb->cap = newcap;
    }
    memcpy(rb->data + rb->len, data, len);
    rb->len += len;
    rb->data[rb->len] = '\0';
    return 0;
}

void llm_route_resp_buf_free(resp_buf_t* rb)
{
    if (!rb) {
        return;
    }
    free(rb->data);
    rb->data = NULL;
    rb->len = 0;
    rb->cap = 0;
}


/* ── Tools conversion ────────────────────────────────────────── */

/* OpenAI and DeepSeek require tool names to match ^[a-zA-Z0-9_-]+$. */
static void sanitize_tool_name(const char* src, char* dst, size_t dst_size)
{
    size_t i;
    for (i = 0; i < dst_size - 1 && src[i]; i++) {
        char c = src[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
            || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            dst[i] = c;
        } else {
            dst[i] = '_';
        }
    }
    dst[i] = '\0';
}

cJSON* llm_parse_build_tools(const char* tools_json, cJSON** name_map)
{
    if (name_map) {
        *name_map = NULL;
    }
    if (!tools_json || !tools_json[0]) {
        return NULL;
    }

    cJSON* spec = cJSON_Parse(tools_json);
    if (!cJSON_IsArray(spec)) {
        cJSON_Delete(spec);
        return NULL;
    }

    cJSON* out = cJSON_CreateArray();
    cJSON* map = NULL;
    cJSON* def = NULL;

    cJSON_ArrayForEach(def, spec) {
        cJSON* type = cJSON_GetObjectItem(def, "type");
        if (cJSON_IsString(type) && strcmp(type->valuestring, "function") == 0
            && cJSON_IsObject(cJSON_GetObjectItem(def, "function"))) {
            cJSON_AddItemToArray(out, cJSON_Duplicate(def, true));
            continue;
        }

        cJSON* name = cJSON_GetObjectItem(def, "name");
        cJSON* desc = cJSON_GetObjectItem(def, "description");
        cJSON* schema = cJSON_GetObjectItem(def, "input_schema");

        cJSON* wrapper = cJSON_CreateObject();
        cJSON_AddStringToObject(wrapper, "type", "function");
        cJSON* func = cJSON_AddObjectToObject(wrapper, "function");

        if (cJSON_IsString(name)) {
            char sanitized[128];
            sanitize_tool_name(name->valuestring, sanitized,
                               sizeof(sanitized));
            cJSON_AddStringToObject(func, "name", sanitized);
            if (strcmp(sanitized, name->valuestring) != 0) {
                if (!map) {
                    map = cJSON_CreateObject();
                }
                if (map && !cJSON_GetObjectItem(map, sanitized)) {
                    cJSON_AddStringToObject(map, sanitized,
                                            name->valuestring);
                }
            }
        }
        if (cJSON_IsString(desc)) {
            cJSON_AddStringToObject(func, "description", desc->valuestring);
        }
        if (schema) {
            cJSON_AddItemToObject(func, "parameters",
                                  cJSON_Duplicate(schema, true));
        } else {
            cJSON* empty = cJSON_AddObjectToObject(func, "parameters");
            cJSON_AddStringToObject(empty, "type", "object");
            cJSON_AddItemToObject(empty, "properties", cJSON_CreateObject());
        }
        cJSON_AddItemToArray(out, wrapper);
    }
    cJSON_Delete(spec);

    if (cJSON_GetArraySize(out) == 0) {
        cJSON_Delete(out);
        cJSON_Delete(map);
        return NULL;
    }
    if (name_map) {
        *name_map = map;
    } else {
        cJSON_Delete(map);
    }
    return out;
}

/* ── Response parsing ────────────────────────────────────────── */

static char* dup_n(const char* s, size_t n)
{
    char* p = malloc(n + 1);
    if (p) {
        memcpy(p, s, n);
        p[n] = '\0';
    }
    return p;
}

static void set_call_name(llm_route_tool_call_t* call, const char* name,
                          size_t len, const cJSON* name_map)
{
    if (len >= sizeof(call->name)) {
        len = sizeof(call->name) - 1;
    }
    memcpy(call->name, name, len);
    call->name[len] = '\0';

    const cJSON* orig = name_map
        ? cJSON_GetObjectItem((cJSON*)name_map, call->name) : NULL;
    if (cJSON_IsString(orig)) {
        snprintf(call->name, sizeof(call->name), "%s", orig->valuestring);
    }
}

static void set_call_args(llm_route_tool_call_t* call, cJSON* args)
{
    char* s = args ? cJSON_PrintUnformatted(args) : NULL;
    call->arguments = s ? s : dup_n("{}", 2);
}

/* Format 1: <tool_call><function=NAME><parameter=KEY>VAL</parameter>
 * </function></tool_call> */
static void parse_xml_tool_calls(llm_parsed_t* r, const cJSON* name_map)
{
    if (r->call_count > 0 || !r->text || !strstr(r->text, "<tool_call>")) {
        return;
    }

    const char* p = r->text;
    while (r->call_count < LLM_ROUTE_MAX_TOOL_CALLS) {
        const char* tc_start = strstr(p, "<tool_call>");
        const char* tc_end = strstr(p, "</tool_call>");
        if (!tc_start || !tc_end || tc_end <= tc_start) {
            break;
        }

        const char* fn_start = strstr(tc_start, "<function=");
        const char* fn_close = fn_start ? strchr(fn_start + 10, '>') : NULL;
        if (!fn_start || !fn_close || fn_start > tc_end) {
            p = tc_end + 12;
            continue;
        }

        llm_route_tool_call_t* call = &r->calls[r->call_count];
        set_call_name(call, fn_start + 10, (size_t)(fn_close - fn_start - 10),
                      name_map);
        snprintf(call->id, sizeof(call->id), "xml_%d", r->call_count);

        cJSON* args = cJSON_CreateObject();
        const char* pp = fn_close + 1;
        while (pp < tc_end) {
            const char* ps = strstr(pp, "<parameter=");
            if (!ps || ps >= tc_end) {
                break;
            }
            const char* ke = strchr(ps + 11, '>');
            if (!ke || ke >= tc_end) {
                break;
            }
            const char* vs = ke + 1;
            const char* ve = strstr(vs, "</parameter>");
            if (!ve || ve > tc_end) {
                break;
            }

            char key[64];
            size_t klen = (size_t)(ke - ps - 11);
            if (klen >= sizeof(key)) {
                klen = sizeof(key) - 1;
            }
            memcpy(key, ps + 11, klen);
            key[klen] = '\0';

            char* val = dup_n(vs, (size_t)(ve - vs));
            if (val) {
                cJSON_AddStringToObject(args, key, val);
                free(val);
            }
            pp = ve + 12;
        }
        set_call_args(call, args);
        cJSON_Delete(args);

        r->call_count++;
        p = tc_end + 12;
    }
}

/* Format 2: <PREFIX:tool_call><invoke name="NAME">
 * <parameter name="KEY">VAL</parameter></invoke></PREFIX:tool_call> */
static void parse_ns_xml_tool_calls(llm_parsed_t* r, const cJSON* name_map)
{
    if (r->call_count > 0 || !r->text || !strstr(r->text, ":tool_call>")) {
        return;
    }

    const char* p = r->text;
    while (r->call_count < LLM_ROUTE_MAX_TOOL_CALLS) {
        const char* colon = strstr(p, ":tool_call>");
        if (!colon) {
            break;
        }

        const char* tc_start = colon;
        while (tc_start > p && *(tc_start - 1) != '<') {
            tc_start--;
        }
        if (tc_start <= p || *(tc_start - 1) != '<') {
            break;
        }
        tc_start--;

        size_t prefix_len = (size_t)(colon - (tc_start + 1));
        if (prefix_len == 0 || prefix_len > 31) {
            p = colon + 11;
            continue;
        }

        char close_tag[64];
        snprintf(close_tag, sizeof(close_tag), "</%.*s:tool_call>",
                 (int)prefix_len, tc_start + 1);

        const char* tc_end = strstr(colon, close_tag);
        if (!tc_end || tc_end <= tc_start) {
            p = colon + 11;
            continue;
        }

        const char* inv = strstr(tc_start, "<invoke name=\"");
        const char* ns = inv ? inv + 14 : NULL;
        const char* ne = ns ? strchr(ns, '"') : NULL;
        if (!inv || inv > tc_end || !ne || ne > tc_end) {
            p = tc_end + strlen(close_tag);
            continue;
        }

        llm_route_tool_call_t* call = &r->calls[r->call_count];
        set_call_name(call, ns, (size_t)(ne - ns), name_map);
        snprintf(call->id, sizeof(call->id), "nsxml_%d", r->call_count);

        cJSON* args = cJSON_CreateObject();
        const char* pp = ne;
        while (pp < tc_end) {
            const char* ps = strstr(pp, "<parameter name=\"");
            if (!ps || ps >= tc_end) {
                break;
            }
            const char* ks = ps + 17;
            const char* ke = strchr(ks, '"');
            if (!ke || ke >= tc_end) {
                break;
            }
            const char* tc = strchr(ke, '>');
            if (!tc || tc >= tc_end) {
                break;
            }
            const char* vs = tc + 1;
            const char* ve = strstr(vs, "</parameter>");
            if (!ve || ve > tc_end) {
                break;
            }

            char key[64];
            size_t klen = (size_t)(ke - ks);
            if (klen >= sizeof(key)) {
                klen = sizeof(key) - 1;
            }
            memcpy(key, ks, klen);
            key[klen] = '\0';

            char* val = dup_n(vs, (size_t)(ve - vs));
            if (val) {
                cJSON_AddStringToObject(args, key, val);
                free(val);
            }
            pp = ve + 12;
        }
        set_call_args(call, args);
        cJSON_Delete(args);

        r->call_count++;
        p = tc_end + strlen(close_tag);
    }
}

static int map_stop_reason(const cJSON* finish)
{
    if (!cJSON_IsString(finish)) {
        return 0;
    }
    if (strcmp(finish->valuestring, "tool_calls") == 0
        || strcmp(finish->valuestring, "function_call") == 0) {
        return 1;
    }
    if (strcmp(finish->valuestring, "length") == 0) {
        return 2;
    }
    return 0;
}

int llm_parse_response(const char* json, const cJSON* name_map,
                       bool tools_sent, llm_parsed_t* out)
{
    memset(out, 0, sizeof(*out));
    if (!json) {
        return -1;
    }

    cJSON* root = cJSON_Parse(json);
    if (!root) {
        return -1;
    }

    cJSON* choices = cJSON_GetObjectItem(root, "choices");
    cJSON* choice = cJSON_IsArray(choices) ? cJSON_GetArrayItem(choices, 0)
                                           : NULL;
    if (!choice) {
        cJSON_Delete(root);
        return -1;
    }

    out->stop_reason = map_stop_reason(
        cJSON_GetObjectItem(choice, "finish_reason"));

    cJSON* message = cJSON_GetObjectItem(choice, "message");
    if (message) {
        cJSON* content = cJSON_GetObjectItem(message, "content");
        if (cJSON_IsString(content) && content->valuestring) {
            out->text = dup_n(content->valuestring,
                              strlen(content->valuestring));
        }

        cJSON* rc = cJSON_GetObjectItem(message, "reasoning_content");
        if (cJSON_IsString(rc) && rc->valuestring && rc->valuestring[0]) {
            out->reasoning = dup_n(rc->valuestring, strlen(rc->valuestring));
        }

        cJSON* calls = cJSON_GetObjectItem(message, "tool_calls");
        cJSON* tc = NULL;
        cJSON_ArrayForEach(tc, calls) {
            if (out->call_count >= LLM_ROUTE_MAX_TOOL_CALLS) {
                break;
            }
            llm_route_tool_call_t* call = &out->calls[out->call_count];
            cJSON* id = cJSON_GetObjectItem(tc, "id");
            if (cJSON_IsString(id)) {
                snprintf(call->id, sizeof(call->id), "%s", id->valuestring);
            }
            cJSON* fn = cJSON_GetObjectItem(tc, "function");
            cJSON* name = fn ? cJSON_GetObjectItem(fn, "name") : NULL;
            cJSON* args = fn ? cJSON_GetObjectItem(fn, "arguments") : NULL;
            if (cJSON_IsString(name)) {
                set_call_name(call, name->valuestring,
                              strlen(name->valuestring), name_map);
            }
            if (cJSON_IsString(args)) {
                call->arguments = dup_n(args->valuestring,
                                        strlen(args->valuestring));
            } else {
                /* Some models return arguments as an object. */
                set_call_args(call, cJSON_IsObject(args) ? args : NULL);
            }
            out->call_count++;
        }
    }

    cJSON* usage = cJSON_GetObjectItem(root, "usage");
    if (usage) {
        cJSON* pt = cJSON_GetObjectItem(usage, "prompt_tokens");
        cJSON* ct = cJSON_GetObjectItem(usage, "completion_tokens");
        cJSON* tt = cJSON_GetObjectItem(usage, "total_tokens");
        out->prompt_tokens = cJSON_IsNumber(pt) ? (int)pt->valuedouble : 0;
        out->completion_tokens = cJSON_IsNumber(ct) ? (int)ct->valuedouble : 0;
        out->total_tokens = cJSON_IsNumber(tt) ? (int)tt->valuedouble : 0;
    }
    cJSON_Delete(root);

    /* Fallback for models that emit tool calls as markup in the text.
     * The markup is the whole reply, so the text is dropped once parsed.
     * Without tools in the request the caller cannot run calls, so the
     * text is returned as is. */
    if (out->call_count == 0 && tools_sent) {
        parse_xml_tool_calls(out, name_map);
        parse_ns_xml_tool_calls(out, name_map);
        if (out->call_count > 0) {
            syslog(LOG_WARNING, "[%s] parsed %d tool call(s) from XML\n",
                   TAG, out->call_count);
            free(out->text);
            out->text = NULL;
        }
    }

    /* Some gateways report finish_reason=stop alongside tool calls. */
    if (out->call_count > 0) {
        out->stop_reason = 1;
    }
    return 0;
}

void llm_parsed_free(llm_parsed_t* p)
{
    if (!p) {
        return;
    }
    free(p->text);
    free(p->reasoning);
    for (int i = 0; i < p->call_count; i++) {
        free((char*)p->calls[i].arguments);
    }
    memset(p, 0, sizeof(*p));
}

/* ── Base64 ──────────────────────────────────────────────────── */

size_t llm_route_b64_encode(const unsigned char* in, size_t len, char* out)
{
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t olen = (len + 2) / 3 * 4;
    if (!out) {
        return olen;
    }

    size_t i = 0;
    size_t o = 0;
    for (; i + 2 < len; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8)
                     | in[i + 2];
        out[o++] = tbl[(v >> 18) & 0x3f];
        out[o++] = tbl[(v >> 12) & 0x3f];
        out[o++] = tbl[(v >> 6) & 0x3f];
        out[o++] = tbl[v & 0x3f];
    }
    if (i < len) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < len) {
            v |= (uint32_t)in[i + 1] << 8;
        }
        out[o++] = tbl[(v >> 18) & 0x3f];
        out[o++] = tbl[(v >> 12) & 0x3f];
        out[o++] = (i + 1 < len) ? tbl[(v >> 6) & 0x3f] : '=';
        out[o++] = '=';
    }
    return o;
}
