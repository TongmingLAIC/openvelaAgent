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

#include <stdbool.h>
#include <stdlib.h>
#include <time.h>
#include "tools/tool_health.h"
#include "agent_compat.h"

#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include "cJSON.h"

#include "agent_device.h"

/* ── Fake data bypass for debugging without sensors ────────── */

static int g_fake_hr_bpm = -1;  /* -1 = not faked */
static int g_fake_stress = -1;  /* -1 = not faked */
static int g_fake_worn = -1;    /* -1 = not faked, 0 = off, 1 = on */

/* Default fake user profile for debug (matches log: w=62, h=157, male, age=37) */
static struct fake_user_profile g_fake_profile = {
    .weight_kg = 62.0f,
    .height_cm = 157,
    .gender = 1,
    .age = 37,
};

void tool_health_set_fake_hr(int bpm)
{
    g_fake_hr_bpm = bpm;
}

void tool_health_set_fake_stress(int value)
{
    g_fake_stress = value;
}

void tool_health_set_fake_worn(int worn)
{
    g_fake_worn = worn;
}

void tool_health_set_fake_profile(const struct fake_user_profile* profile)
{
    if (profile) {
        g_fake_profile = *profile;
    }
}

const struct fake_user_profile* tool_health_get_fake_profile(void)
{
    return &g_fake_profile;
}

int tool_health_get_fake_worn(void)
{
    return g_fake_worn;
}

int tool_health_get_fake_hr(void)
{
    return g_fake_hr_bpm;
}

#ifdef CONFIG_AGENT_MAIN_TIDE_DEMO
/* The demo watch is not worn (it sits on the debug cradle), so instead of
 * "sensor not available" readings drift as a bounded random walk. */
static int demo_drift(int* cur, int lo, int hi, int step)
{
    static bool seeded;
    if (!seeded) {
        srandom((unsigned)time(NULL));
        seeded = true;
    }
    if (*cur < lo || *cur > hi) {
        *cur = lo + (int)(random() % (hi - lo + 1));
    } else {
        *cur += (int)(random() % (2 * step + 1)) - step;
        *cur = *cur < lo ? lo : *cur > hi ? hi : *cur;
    }
    return *cur;
}

static int g_demo_hr = -1;
static int g_demo_stress = -1;
#endif

/* ── Tool implementations ─────────────────────────────────── */

int tool_get_heartrate_execute(const char* input_json, char* output, size_t output_size)
{
    (void)input_json;

    /* Check fake data first */
    if (g_fake_hr_bpm >= 0) {
        snprintf(output, output_size, "{\"bpm\":%d}", g_fake_hr_bpm);
        return OK;
    }

    const agent_device_ops_t* dev = agent_device();
    agent_heart_rate_t hr;
    if (!dev->heart_rate || dev->heart_rate(&hr) != 0 || hr.bpm == 0) {
#ifdef CONFIG_AGENT_MAIN_TIDE_DEMO
        snprintf(output, output_size, "{\"bpm\":%d}", demo_drift(&g_demo_hr, 66, 84, 3));
        return OK;
#else
        snprintf(output, output_size, "{\"error\":\"sensor not available\"}");
        return ERROR;
#endif
    }

    snprintf(output, output_size, "{\"bpm\":%d}", hr.bpm);
    return OK;
}

int tool_get_stress_execute(const char* input_json, char* output, size_t output_size)
{
    (void)input_json;

    /* Check fake data first */
    if (g_fake_stress >= 0) {
        snprintf(output, output_size, "{\"stress\":%d,\"status\":0}",
            g_fake_stress);
        return OK;
    }

#ifdef CONFIG_AGENT_MAIN_TIDE_DEMO
    snprintf(output, output_size, "{\"stress\":%d,\"status\":0}",
        demo_drift(&g_demo_stress, 35, 65, 4));
    return OK;
#endif

    const agent_device_ops_t* dev = agent_device();
    int level;
    if (dev->stress && dev->stress(&level) == 0) {
        snprintf(output, output_size, "{\"stress\":%d,\"status\":0}", level);
        return OK;
    }

    /* algo_stress topic lives on sensor core and is not accessible
     * from AP core via orb_subscribe. Use fake_wear stress <val>. */
    snprintf(output, output_size,
        "{\"error\":\"stress sensor not available, use fake_wear stress <val>\"}");
    return ERROR;
}

int tool_get_steps_execute(const char* input_json, char* output, size_t output_size)
{
    (void)input_json;

    const agent_device_ops_t* dev = agent_device();
    agent_steps_t pd;
    if (!dev->steps || dev->steps(&pd) != 0) {
        snprintf(output, output_size, "{\"error\":\"sensor not available\"}");
        return ERROR;
    }

    cJSON* r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "steps", (double)pd.steps);
    cJSON_AddNumberToObject(r, "step_frequency", (double)pd.step_frequency);
    char* s = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    if (s) {
        strncpy(output, s, output_size - 1);
        output[output_size - 1] = '\0';
        free(s);
    }
    return OK;
}

int tool_get_user_profile_execute(const char* input_json, char* output, size_t output_size)
{
    (void)input_json;

    /* Check if any fake profile field is set */
    const struct fake_user_profile* p = &g_fake_profile;
    if (p->weight_kg >= 0.0f || p->height_cm >= 0 || p->gender >= 0 || p->age >= 0) {
        cJSON* r = cJSON_CreateObject();
        if (!r) {
            snprintf(output, output_size, "{\"error\":\"out of memory\"}");
            return ERROR;
        }
        if (p->weight_kg >= 0.0f)
            cJSON_AddNumberToObject(r, "weight_kg", (double)p->weight_kg);
        if (p->height_cm >= 0)
            cJSON_AddNumberToObject(r, "height_cm", (double)p->height_cm);
        if (p->gender >= 0)
            cJSON_AddStringToObject(r, "gender", p->gender ? "male" : "female");
        if (p->age >= 0)
            cJSON_AddNumberToObject(r, "age", (double)p->age);

        char* s = cJSON_PrintUnformatted(r);
        cJSON_Delete(r);
        if (s) {
            strncpy(output, s, output_size - 1);
            output[output_size - 1] = '\0';
            free(s);
        }
        return OK;
    }

    /* User profile lives in sensor core config_set_data (userinfo).
     * No dedicated uORB topic on AP core.
     * Use fake_wear profile <weight> <height> <gender> <age> to inject. */
    snprintf(output, output_size,
        "{\"error\":\"user profile not available on AP, use fake_wear profile\"}");
    return ERROR;
}
