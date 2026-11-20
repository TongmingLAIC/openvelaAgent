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

/* Device service for Linux hosts. The battery comes from
 * /sys/class/power_supply. A desktop has no wearable sensors, so with
 * AGENT_DEVICE_MOCK=1 in the environment the remaining operations return
 * fixed values, which lets the device tools be exercised end to end;
 * without it they stay NULL and the tools report "not available". */

#include "agent_host.h"
#include "agent_plugin.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>

#define PSU_DIR "/sys/class/power_supply"

static int read_sysfs(const char* dir, const char* attr, char* buf,
                      size_t size)
{
    char path[320];
    snprintf(path, sizeof(path), PSU_DIR "/%s/%s", dir, attr);
    FILE* fp = fopen(path, "r");
    if (!fp) {
        return -errno;
    }
    char* s = fgets(buf, (int)size, fp);
    fclose(fp);
    if (!s) {
        return -EIO;
    }
    buf[strcspn(buf, "\n")] = '\0';
    return 0;
}

static bool find_battery(char* name, size_t size)
{
    DIR* d = opendir(PSU_DIR);
    if (!d) {
        return false;
    }
    bool found = false;
    struct dirent* e;
    while (!found && (e = readdir(d)) != NULL) {
        char type[32];
        if (e->d_name[0] != '.' &&
            read_sysfs(e->d_name, "type", type, sizeof(type)) == 0 &&
            strcmp(type, "Battery") == 0) {
            snprintf(name, size, "%s", e->d_name);
            found = true;
        }
    }
    closedir(d);
    return found;
}

static char s_battery[64];

static int sysfs_battery(agent_battery_t* out)
{
    char v[32];
    memset(out, 0, sizeof(*out));
    if (read_sysfs(s_battery, "capacity", v, sizeof(v)) != 0) {
        return -ENODEV;
    }
    out->level_pct = atoi(v);
    if (read_sysfs(s_battery, "status", v, sizeof(v)) == 0) {
        out->charging = strcmp(v, "Charging") == 0 || strcmp(v, "Full") == 0;
    }
    if (read_sysfs(s_battery, "voltage_now", v, sizeof(v)) == 0) {
        out->voltage_mv = atoi(v) / 1000;
    }
    if (read_sysfs(s_battery, "temp", v, sizeof(v)) == 0) {
        out->temp_dc = atoi(v);
    }
    return 0;
}

static int mock_battery(agent_battery_t* out)
{
    out->level_pct = 80;
    out->charging = false;
    out->voltage_mv = 3900;
    out->temp_dc = 250;
    return 0;
}

static int mock_wear_state(bool* worn)
{
    *worn = true;
    return 0;
}

static int mock_screen_state(bool* on)
{
    *on = true;
    return 0;
}

static int mock_heart_rate(agent_heart_rate_t* out)
{
    out->bpm = 72;
    out->timestamp_ms = (uint64_t)time(NULL) * 1000;
    return 0;
}

static int mock_steps(agent_steps_t* out)
{
    out->steps = 4321;
    out->step_frequency = 0;
    return 0;
}

static int mock_stress(int* level)
{
    *level = 30;
    return 0;
}

static int mock_vibrate(uint32_t duration_ms, uint8_t amplitude)
{
    syslog(LOG_INFO, "[linux_device] vibrate %ums amplitude %u\n",
           (unsigned)duration_ms, (unsigned)amplitude);
    return 0;
}

static agent_device_ops_t s_ops = { .name = "linux" };

static int linux_device_init(const agent_host_t* host)
{
    const char* mock = getenv("AGENT_DEVICE_MOCK");
    bool use_mock = mock && strcmp(mock, "0") != 0;

    if (find_battery(s_battery, sizeof(s_battery))) {
        s_ops.battery = sysfs_battery;
    } else if (use_mock) {
        s_ops.battery = mock_battery;
    }
    if (use_mock) {
        s_ops.name = "linux-mock";
        s_ops.wear_state = mock_wear_state;
        s_ops.screen_state = mock_screen_state;
        s_ops.heart_rate = mock_heart_rate;
        s_ops.steps = mock_steps;
        s_ops.stress = mock_stress;
        s_ops.vibrate = mock_vibrate;
    }
    syslog(LOG_INFO, "[linux_device] battery=%s mock=%d\n",
           s_battery[0] ? s_battery : "none", use_mock);
    return host->register_device(&s_ops);
}

AGENT_PLUGIN(linux_device,
             .order = AGENT_ORDER_PLATFORM,
             .init = linux_device_init);
