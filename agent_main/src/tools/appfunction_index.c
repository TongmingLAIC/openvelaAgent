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

/**
 * @file appfunction_index.c
 * @brief Reads /data/appfunction/index.json written by the rpk installer
 * and registers each AppFunction as a tool provider so LLM sees
 * individual functions (e.g. com.app.notes.createNote) instead of
 * a single generic call_appfunction tool.
 */

#include "tools/appfunction_index.h"
#include "tools/tool_proxyquickapp.h"
#include "tools/tool_registry.h"
#include "agent_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

#include "cJSON.h"

static const char *TAG = "appfunc_idx";
#define APPFUNC_INDEX_PATH "/data/appfunction/index.json"
#define MAX_APPFUNC_TOOLS 32

/* ── Per-function tool state ── */

typedef struct {
    char name[128];         /* tool name: "pkg.functionId" */
    char package[128];
    char function_id[64];
    char description[256];
    char schema_json[512];  /* input_schema JSON */
} appfunc_tool_entry_t;

static appfunc_tool_entry_t s_entries[MAX_APPFUNC_TOOLS];
static int s_entry_count = 0;

/* ── Tool provider callbacks ── */

/**
 * Called by tool_registry to get the JSON array of appfunction tools.
 */
static char *appfunc_provider_get_tools(void)
{
    if (s_entry_count == 0) return NULL;

    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < s_entry_count; i++) {
        cJSON *tool = cJSON_CreateObject();
        cJSON_AddStringToObject(tool, "name", s_entries[i].name);
        cJSON_AddStringToObject(tool, "description", s_entries[i].description);
        cJSON *schema = cJSON_Parse(s_entries[i].schema_json);
        if (schema) {
            cJSON_AddItemToObject(tool, "input_schema", schema);
        }
        cJSON_AddItemToArray(arr, tool);
    }

    char *json = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    return json;
}

/**
 * Called by tool_registry to execute an appfunction tool by name.
 * Delegates to tool_appfunction_execute with the right package/function_id.
 */
static int appfunc_provider_execute(const char *name, const char *input_json,
                                     char *output, size_t output_size)
{
    /* Find matching entry */
    for (int i = 0; i < s_entry_count; i++) {
        if (strcmp(s_entries[i].name, name) == 0) {
            /* Build input for tool_appfunction_execute:
             * {"package":"...","function_id":"...","arguments":{...}} */
            cJSON *input = cJSON_CreateObject();
            cJSON_AddStringToObject(input, "package", s_entries[i].package);
            cJSON_AddStringToObject(input, "function_id", s_entries[i].function_id);

            /* Parse the incoming input_json to extract arguments */
            cJSON *user_input = cJSON_Parse(input_json);
            if (user_input) {
                /* Forward all user params as arguments */
                cJSON_AddItemToObject(input, "arguments",
                    cJSON_Duplicate(user_input, 1));
                cJSON_Delete(user_input);
            } else {
                cJSON_AddItemToObject(input, "arguments", cJSON_CreateObject());
            }

            char *req = cJSON_PrintUnformatted(input);
            cJSON_Delete(input);

            if (!req) {
                snprintf(output, output_size, "{\"error\":\"serialize failed\"}");
                return -1;
            }

            int ret = tool_appfunction_execute(req, output, output_size);
            free(req);
            return ret;
        }
    }

    return -1; /* not found — let registry try next provider */
}

/* ── Index loading ── */

static int load_index_file(void)
{
    FILE *f = fopen(APPFUNC_INDEX_PATH, "r");
    if (!f) {
        syslog(LOG_INFO, "[%s] No index file at %s\n", TAG, APPFUNC_INDEX_PATH);
        return 0;
    }

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    if (size <= 0 || size > 65536) {
        fclose(f);
        return 0;
    }

    char *buf = malloc(size + 1);
    if (!buf) {
        fclose(f);
        return -1;
    }

    fread(buf, 1, size, f);
    buf[size] = '\0';
    fclose(f);

    cJSON *index = cJSON_Parse(buf);
    free(buf);

    if (!index || !cJSON_IsObject(index)) {
        cJSON_Delete(index);
        return 0;
    }

    s_entry_count = 0;

    /* Iterate packages */
    cJSON *pkg_entry = NULL;
    cJSON_ArrayForEach(pkg_entry, index) {
        const char *package = pkg_entry->string;
        if (!package || !cJSON_IsArray(pkg_entry)) continue;

        /* Iterate functions in this package */
        cJSON *func = NULL;
        cJSON_ArrayForEach(func, pkg_entry) {
            if (s_entry_count >= MAX_APPFUNC_TOOLS) {
                syslog(LOG_WARNING, "[%s] Max tools reached (%d)\n",
                       TAG, MAX_APPFUNC_TOOLS);
                goto done;
            }

            const char *id = cJSON_GetStringValue(
                cJSON_GetObjectItem(func, "id"));
            const char *desc = cJSON_GetStringValue(
                cJSON_GetObjectItem(func, "description"));
            const char *op_type = cJSON_GetStringValue(
                cJSON_GetObjectItem(func, "operationType"));
            const char *params_schema = cJSON_GetStringValue(
                cJSON_GetObjectItem(func, "paramsSchema"));

            if (!id || !desc) continue;

            appfunc_tool_entry_t *e = &s_entries[s_entry_count];

            /* Tool name: package.functionId */
            snprintf(e->name, sizeof(e->name), "%s.%s", package, id);
            strncpy(e->package, package, sizeof(e->package) - 1);
            strncpy(e->function_id, id, sizeof(e->function_id) - 1);

            /* Description includes operation type hint */
            snprintf(e->description, sizeof(e->description),
                "[QuickApp %s] %s",
                op_type ? op_type : "action", desc);

            /* Build input_schema from paramsSchema.
             * paramsSchema from manifest has "required":true inside each property,
             * but OpenAI tool schema needs "required" as a top-level array.
             * We need to transform the schema. */
            if (params_schema && params_schema[0] == '{') {
                cJSON *ps = cJSON_Parse(params_schema);
                if (ps && cJSON_IsObject(ps)) {
                    /* Build proper schema with properties and required array */
                    cJSON *schema = cJSON_CreateObject();
                    cJSON_AddStringToObject(schema, "type", "object");

                    cJSON *props = cJSON_CreateObject();
                    cJSON *req_arr = cJSON_CreateArray();

                    cJSON *prop = NULL;
                    cJSON_ArrayForEach(prop, ps) {
                        if (!prop->string) continue;

                        /* Clone the property, removing "required" field */
                        cJSON *clean_prop = cJSON_Duplicate(prop, 1);
                        cJSON *req_field = cJSON_GetObjectItem(clean_prop, "required");
                        bool is_required = false;
                        if (req_field) {
                            if (cJSON_IsBool(req_field))
                                is_required = cJSON_IsTrue(req_field);
                            cJSON_DeleteItemFromObject(clean_prop, "required");
                        }

                        cJSON_AddItemToObject(props, prop->string, clean_prop);

                        if (is_required) {
                            cJSON_AddItemToArray(req_arr,
                                cJSON_CreateString(prop->string));
                        }
                    }

                    cJSON_AddItemToObject(schema, "properties", props);
                    if (cJSON_GetArraySize(req_arr) > 0) {
                        cJSON_AddItemToObject(schema, "required", req_arr);
                    } else {
                        cJSON_Delete(req_arr);
                    }

                    char *schema_str = cJSON_PrintUnformatted(schema);
                    if (schema_str) {
                        snprintf(e->schema_json, sizeof(e->schema_json),
                            "%s", schema_str);
                        free(schema_str);
                    }
                    cJSON_Delete(schema);
                }
                cJSON_Delete(ps);
            } else {
                snprintf(e->schema_json, sizeof(e->schema_json),
                    "{\"type\":\"object\",\"properties\":{}}");
            }

            syslog(LOG_INFO, "[%s] Loaded: %s — %s\n",
                   TAG, e->name, desc);
            s_entry_count++;
        }
    }

done:
    cJSON_Delete(index);
    syslog(LOG_INFO, "[%s] Loaded %d AppFunction tools from index\n",
           TAG, s_entry_count);
    return s_entry_count;
}

/* ── Public API ── */

int appfunction_index_load(void)
{
    int count = load_index_file();
    if (count > 0) {
        tool_registry_register_provider("appfunction",
            appfunc_provider_get_tools,
            appfunc_provider_execute);
    }
    return count;
}

int appfunction_index_reload(void)
{
    s_entry_count = 0;
    int count = load_index_file();
    tool_registry_invalidate();
    return count;
}
