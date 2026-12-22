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

#include "tools/tool_system.h"
#include "tools/tool_health.h"
#include "agent_compat.h"
#include "agent_config.h"
#include "core/agent_mem.h"

#include <malloc.h>
#include <string.h>
#include <sys/statfs.h>
#include <sys/utsname.h>
#include <syslog.h>

#include "cJSON.h"

#include "agent_device.h"

#include <errno.h>

/* ── Helpers ────────────────────────────────────────── */


/**
 * Serialize cJSON to output buffer. Returns OK on success, ERROR if
 * cJSON_PrintUnformatted fails (writes error JSON to output).
 */
static int emit_json(cJSON *obj, char *output, size_t output_size)
{
    char *s = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!s) {
        snprintf(output, output_size, "{\"error\":\"serialize failed\"}");
        return ERROR;
    }
    snprintf(output, output_size, "%s", s);
    free(s);
    return OK;
}

/**
 * Read first line from a /proc file into buf (NUL-terminated).
 * Returns bytes read (excluding NUL), or 0 on failure.
 */
static size_t read_proc_line(const char *path, char *buf, size_t size)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;

    size_t n = fread(buf, 1, size - 1, f);
    fclose(f);
    buf[n] = '\0';

    /* Strip trailing newline */
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
        buf[--n] = '\0';
    }
    return n;
}

/* ── Individual tools (kept for backward compat) ────── */

int tool_get_battery_execute(const char *input_json, char *output,
                             size_t output_size)
{
    (void)input_json;

    const agent_device_ops_t *dev = agent_device();
    agent_battery_t bs;
    if (!dev->battery || dev->battery(&bs) != 0) {
        snprintf(output, output_size,
                 "{\"error\":\"sensor not available\"}");
        return ERROR;
    }

    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "level",    bs.level_pct);
    cJSON_AddNumberToObject(r, "charging", bs.charging ? 1 : 0);
    cJSON_AddNumberToObject(r, "voltage",  bs.voltage_mv);
    cJSON_AddNumberToObject(r, "temp",     bs.temp_dc);
    return emit_json(r, output, output_size);
}

int tool_get_wear_state_execute(const char *input_json, char *output,
                                size_t output_size)
{
    (void)input_json;

    /* Check fake data first */
    int fake = tool_health_get_fake_worn();
    if (fake >= 0) {
        snprintf(output, output_size, "{\"worn\":%s}",
            fake ? "true" : "false");
        return OK;
    }

#ifdef CONFIG_AGENT_MAIN_TIDE_DEMO
    /* Matches the platform's forced on-wrist state in demo builds. */
    snprintf(output, output_size, "{\"worn\":true}");
    return OK;
#endif

    const agent_device_ops_t *dev = agent_device();
    bool worn;
    if (!dev->wear_state || dev->wear_state(&worn) != 0) {
        snprintf(output, output_size,
                 "{\"error\":\"sensor not available\"}");
        return ERROR;
    }

    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "worn", worn);
    return emit_json(r, output, output_size);
}

int tool_get_screen_state_execute(const char *input_json, char *output,
                                  size_t output_size)
{
    (void)input_json;

    const agent_device_ops_t *dev = agent_device();
    bool on;
    if (!dev->screen_state || dev->screen_state(&on) != 0) {
        snprintf(output, output_size,
                 "{\"error\":\"sensor not available\"}");
        return ERROR;
    }

    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "on", on);
    return emit_json(r, output, output_size);
}

/* ── Comprehensive system info (one-shot) ───────────── */

/**
 * get_system_info — all system information the LLM typically needs.
 *
 * Covers: device identity, OS/kernel version, CPU, uptime, heap memory,
 * storage, loaded modules, battery, screen, wear state.
 *
 * Designed to eliminate the 10-call run_shell pattern observed in logs
 * (uname, /proc/version, cpuinfo, free, df, meminfo, dmesg, modules...).
 */
int tool_get_system_info_execute(const char *input_json, char *output,
                                 size_t output_size)
{
    (void)input_json;

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        snprintf(output, output_size, "{\"error\":\"out of memory\"}");
        return ERROR;
    }

    /* ── Device identity (compile-time config) ──────── */

    cJSON *dev = cJSON_CreateObject();
    cJSON_AddStringToObject(dev, "id",   AGENT_NODE_ID);
    cJSON_AddStringToObject(dev, "name", AGENT_NODE_DISPLAY_NAME);
    cJSON_AddStringToObject(dev, "build", AGENT_BUILD_VERSION);
    cJSON_AddItemToObject(root, "device", dev);

    /* ── OS / uname ─────────────────────────────────── */

    struct utsname uts;
    if (uname(&uts) == 0) {
        cJSON *os = cJSON_CreateObject();
        cJSON_AddStringToObject(os, "sysname", uts.sysname);
        cJSON_AddStringToObject(os, "release", uts.release);
        cJSON_AddStringToObject(os, "version", uts.version);
        cJSON_AddStringToObject(os, "machine", uts.machine);
        cJSON_AddItemToObject(root, "os", os);
    }

    /* ── Kernel version (/proc/version) ─────────────── */

    {
        char ver[128];
        if (read_proc_line("/proc/version", ver, sizeof(ver)) > 0) {
            cJSON_AddStringToObject(root, "kernel_version", ver);
        }
    }

    /* ── CPU info (/proc/cpuinfo first line) ────────── */

    {
        char cpu[128];
        if (read_proc_line("/proc/cpuinfo", cpu, sizeof(cpu)) > 0) {
            cJSON_AddStringToObject(root, "cpu", cpu);
        }
    }

    /* ── Uptime (monotonic clock) ───────────────────── */

    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        cJSON_AddNumberToObject(root, "uptime_s", (double)ts.tv_sec);
    }

    /* ── Heap memory (mallinfo) ─────────────────────── */

    agent_mallinfo_t mi = agent_mallinfo();
    cJSON *mem = cJSON_CreateObject();
    cJSON_AddNumberToObject(mem, "total_bytes", (double)mi.arena);
    cJSON_AddNumberToObject(mem, "used_bytes",  (double)mi.uordblks);
    cJSON_AddNumberToObject(mem, "free_bytes",  (double)mi.fordblks);
    cJSON_AddItemToObject(root, "memory", mem);

    /* ── Storage (statfs on data partition) ─────────── */

    {
        struct statfs sfs;
        if (statfs("/data", &sfs) == 0) {
            cJSON *st = cJSON_CreateObject();
            double blk = (double)sfs.f_bsize;
            cJSON_AddNumberToObject(st, "total_bytes",
                                    blk * (double)sfs.f_blocks);
            cJSON_AddNumberToObject(st, "free_bytes",
                                    blk * (double)sfs.f_bfree);
            cJSON_AddItemToObject(root, "storage", st);
        }
    }

    /* ── Loaded modules (/proc/modules, first 256 chars) */

    {
        char mods[256];
        if (read_proc_line("/proc/modules", mods, sizeof(mods)) > 0) {
            cJSON_AddStringToObject(root, "modules", mods);
        }
    }

    /* ── Battery / screen / wear ────────────────────── */

    {
        const agent_device_ops_t *adev = agent_device();
        agent_battery_t bs;
        bool flag;
        if (adev->battery && adev->battery(&bs) == 0) {
            cJSON *bat = cJSON_CreateObject();
            cJSON_AddNumberToObject(bat, "level",    bs.level_pct);
            cJSON_AddBoolToObject(bat,   "charging", bs.charging);
            cJSON_AddNumberToObject(bat, "voltage",  bs.voltage_mv);
            cJSON_AddNumberToObject(bat, "temp",     bs.temp_dc);
            cJSON_AddItemToObject(root, "battery", bat);
        } else {
            cJSON_AddStringToObject(root, "battery_error",
                                    "sensor not available");
        }
        if (adev->screen_state && adev->screen_state(&flag) == 0) {
            cJSON_AddBoolToObject(root, "screen_on", flag);
        } else {
            cJSON_AddStringToObject(root, "screen_error",
                                    "sensor not available");
        }
        if (adev->wear_state && adev->wear_state(&flag) == 0) {
            cJSON_AddBoolToObject(root, "worn", flag);
        } else {
            cJSON_AddStringToObject(root, "wear_error",
                                    "sensor not available");
        }
    }

    /* ── Serialize ──────────────────────────────────── */

    return emit_json(root, output, output_size);
}
