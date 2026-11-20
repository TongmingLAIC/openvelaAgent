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

#include "tools/tool_generate_card.h"
#include "agent_compat.h"

#include "cJSON.h"
#include <string.h>

static const char *TAG = "tool_card";

/* ── Schema definitions ──────────────────────────────────────── */

static const char *s_weather_fields[] = {
    "location", "date", "temperature", "temperature_unit",
    "high", "low", "condition", "icon", "humidity", "wind",
    NULL
};

static const char *s_flight_fields[] = {
    "flight_no", "departure_city",
#ifndef CONFIG_QUICKAPP_APPFUNCTION
    "departure_airport",
#endif
    "arrival_city",
#ifndef CONFIG_QUICKAPP_APPFUNCTION
    "arrival_airport",
#endif
    "departure_time", "arrival_time", "status",
    NULL
};

/* Aliases: map camelCase field names to snake_case for flight cards */
#ifdef CONFIG_QUICKAPP_APPFUNCTION
static const struct { const char *alias; const char *canonical; } s_flight_aliases[] = {
    { "flightNo",  "flight_no" },
    { "departure", "departure_city" },
    { "arrival",   "arrival_city" },
    { "depTime",   "departure_time" },
    { "arrTime",   "arrival_time" },
    { NULL, NULL }
};
#endif

static const char *s_schedule_fields[] = {
    "items",
    NULL
};

static const char *s_stock_fields[] = {
    "name", "code", "current_price", "change_amount",
    "change_percent", "direction",
    NULL
};

typedef struct {
    const char *type;
    const char **required_fields;
} card_schema_t;

static const card_schema_t s_schemas[] = {
    { "weather",  s_weather_fields  },
    { "flight",   s_flight_fields   },
    { "schedule", s_schedule_fields },
    { "stock",    s_stock_fields    },
    { "aigc",     NULL              },
};

#define NUM_SCHEMAS (sizeof(s_schemas) / sizeof(s_schemas[0]))

/* ── Validation ──────────────────────────────────────────────── */

static const card_schema_t *find_schema(const char *type)
{
    for (size_t i = 0; i < NUM_SCHEMAS; i++) {
        if (strcmp(type, s_schemas[i].type) == 0) {
            return &s_schemas[i];
        }
    }

    return NULL;
}

/**
 * Validate card_data JSON against required fields for the given type.
 * Returns OK if valid, ERROR if not. On error, writes missing fields
 * list into `err_buf`.
 */
static int validate_card_data(const char *card_type, cJSON *data_obj,
                              char *err_buf, size_t err_size)
{
    const card_schema_t *schema = find_schema(card_type);
    if (!schema || !schema->required_fields) {
        return OK; /* aigc or unknown — no field validation */
    }

    /* For flight cards, normalize aliases before validation */
#ifdef CONFIG_QUICKAPP_APPFUNCTION
    if (strcmp(card_type, "flight") == 0) {
        for (int i = 0; s_flight_aliases[i].alias; i++) {
            cJSON *item = cJSON_GetObjectItem(data_obj, s_flight_aliases[i].alias);
            if (item && !cJSON_GetObjectItem(data_obj, s_flight_aliases[i].canonical)) {
                /* Add canonical name pointing to same value */
                cJSON_AddStringToObject(data_obj, s_flight_aliases[i].canonical,
                    cJSON_IsString(item) ? item->valuestring : "");
            }
        }
    }
#endif

    size_t off = 0;
    int missing = 0;

    for (const char **f = schema->required_fields; *f; f++) {
        cJSON *item = cJSON_GetObjectItem(data_obj, *f);
        if (!item || cJSON_IsNull(item)) {
            if (missing > 0) {
                off += snprintf(err_buf + off, err_size - off, ", ");
            }

            off += snprintf(err_buf + off, err_size - off, "%s", *f);
            missing++;
        }
    }

    if (missing > 0) {
        return ERROR;
    }

    return OK;
}

/* ── Tool execute ────────────────────────────────────────────── */

int tool_generate_card_execute(const char *input_json, char *output,
                               size_t output_size)
{
    cJSON *input = cJSON_Parse(input_json);
    if (!input) {
        snprintf(output, output_size, "Error: Invalid input JSON");
        return ERROR;
    }

    cJSON *type_item = cJSON_GetObjectItem(input, "card_type");
    if (!type_item || !cJSON_IsString(type_item) ||
        type_item->valuestring[0] == '\0') {
        cJSON_Delete(input);
        snprintf(output, output_size, "Error: Missing 'card_type' field");
        return ERROR;
    }

    cJSON *data_item = cJSON_GetObjectItem(input, "card_data");
    if (!data_item || !cJSON_IsString(data_item) ||
        data_item->valuestring[0] == '\0') {
        cJSON_Delete(input);
        snprintf(output, output_size, "Error: Missing 'card_data' field");
        return ERROR;
    }

    const char *card_type = type_item->valuestring;
    const char *card_data = data_item->valuestring;

    if (!find_schema(card_type)) {
        snprintf(output, output_size,
                 "Error: Invalid card_type '%s'. "
                 "Valid: weather, flight, schedule, stock, aigc",
                 card_type);
        cJSON_Delete(input);
        return ERROR;
    }

    /* Validate card_data fields for known types */
    if (strcmp(card_type, "aigc") != 0) {
        cJSON *data_obj = cJSON_Parse(card_data);
        if (!data_obj) {
            cJSON_Delete(input);
            snprintf(output, output_size,
                     "Error: card_data is not valid JSON. "
                     "Read generate-card skill for correct schema.");
            return ERROR;
        }

        char missing_buf[256];
        missing_buf[0] = '\0';

        if (validate_card_data(card_type, data_obj, missing_buf,
                               sizeof(missing_buf)) != OK) {
            /* Build full required fields list for the error message */
            char required_buf[256];
            size_t roff = 0;
            const card_schema_t *schema = find_schema(card_type);

            for (const char **f = schema->required_fields; *f; f++) {
                if (roff > 0) {
                    roff += snprintf(required_buf + roff,
                                     sizeof(required_buf) - roff, ", ");
                }

                roff += snprintf(required_buf + roff,
                                 sizeof(required_buf) - roff, "%s", *f);
            }

            snprintf(output, output_size,
                     "Error: %s card missing fields: %s. "
                     "Required fields: %s.",
                     card_type, missing_buf, required_buf);
            cJSON_Delete(data_obj);
            cJSON_Delete(input);
            return ERROR;
        }

        cJSON_Delete(data_obj);
    }

    syslog(LOG_INFO, "[%s] generate_card type=%s data_len=%d\n",
           TAG, card_type, (int)strlen(card_data));

    /* Build card response */
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "use_card", true);
    cJSON_AddStringToObject(resp, "card_type", card_type);
    cJSON_AddStringToObject(resp, "card_data", card_data);

    char *json_str = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);

    if (!json_str) {
        cJSON_Delete(input);
        snprintf(output, output_size, "Error: Failed to build card JSON");
        return ERROR;
    }

    strncpy(output, json_str, output_size - 1);
    output[output_size - 1] = '\0';
    free(json_str);

    syslog(LOG_INFO, "[%s] Card generated: type=%s %d bytes\n",
           TAG, card_type, (int)strlen(output));
    cJSON_Delete(input);
    return OK;
}
