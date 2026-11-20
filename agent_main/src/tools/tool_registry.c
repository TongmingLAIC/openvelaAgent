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

#include "tools/tool_registry.h"
#ifdef CONFIG_AGENT_MAIN_MCP
#include "tools/mcp_bridge.h"
#include "tools/mcp_client.h"
#endif
#include "agent_compat.h"
#include "agent_config.h"
#include "tools/tool_camera.h"
#include "tools/tool_control.h"
#include "tools/tool_cron.h"
#include "tools/tool_fetch_url.h"
#ifdef CONFIG_AGENT_MAIN_TIDE_DEMO
#include "tools/tool_download.h"
#endif
#include "tools/tool_files.h"
#include "tools/tool_generate_card.h"
#include "tools/tool_get_time.h"
#include "tools/tool_guard.h"
#include "tools/tool_health.h"
#include "tools/tool_media.h"
#include "tools/tool_shell.h"
#include "tools/tool_system.h"
#include "tools/tool_vision.h"
#include "tools/tool_web_search.h"
#include "agent_compat.h"
#include "agent_config.h"

#include "cJSON.h"
#include <pthread.h>
#include <string.h>

static const char* TAG = "tools";

#define MAX_TOOLS 64
#define MAX_PROVIDERS 8

/* ── External tool provider registry ───────────────────────── */

typedef struct {
    const char* name;
    tool_provider_fn get_tools;
    tool_executor_fn execute;
} tool_provider_t;

static tool_provider_t s_providers[MAX_PROVIDERS];
static int s_provider_count = 0;

static agent_tool_t s_tools[MAX_TOOLS];
static int s_tool_count;
static char* s_tools_json;
static bool s_tools_dirty = true;
static pthread_mutex_t s_tools_mtx = PTHREAD_MUTEX_INITIALIZER;

int tool_registry_register_provider(const char* name,
    tool_provider_fn get_tools,
    tool_executor_fn execute)
{
    if (!name || !get_tools || !execute) {
        return ERROR;
    }
    /* Prevent duplicate registration (e.g. process-internal restart) */
    for (int i = 0; i < s_provider_count; i++) {
        if (s_providers[i].name && strcmp(s_providers[i].name, name) == 0) {
            s_providers[i].get_tools = get_tools;
            s_providers[i].execute = execute;
            syslog(LOG_INFO, "[%s] Updated tool provider: %s\n", TAG, name);
            return OK;
        }
    }


    if (s_provider_count >= MAX_PROVIDERS) {
        syslog(LOG_ERR, "[%s] Provider registry full, cannot add '%s'\n",
            TAG, name ? name : "(null)");
        return ERROR;
    }
    s_providers[s_provider_count].name = name;
    s_providers[s_provider_count].get_tools = get_tools;
    s_providers[s_provider_count].execute = execute;
    s_provider_count++;
    syslog(LOG_INFO, "[%s] Registered tool provider: %s\n", TAG, name);
    return OK;
}

#ifdef CONFIG_AGENT_MAIN_TIDE_DEMO
/* Every schema is resent on each LLM call; these are unused in the demo
 * and only made requests larger and tool loops longer. */
static const char* const s_demo_dropped[] = {
    "news_search", "list_dir", "analyze_image", "run_shell",
    "get_screen_state", "get_system_info", "music_seek", "generate_card",
    NULL,
};
#endif

static void register_tool(const agent_tool_t* tool)
{
#ifdef CONFIG_AGENT_MAIN_TIDE_DEMO
    for (int i = 0; s_demo_dropped[i]; i++) {
        if (strcmp(tool->name, s_demo_dropped[i]) == 0) {
            return;
        }
    }
#endif
    if (s_tool_count >= MAX_TOOLS) {
        syslog(LOG_ERR, "[%s] Tool registry full\n", TAG);
        return;
    }
    s_tools[s_tool_count++] = *tool;
    syslog(LOG_INFO, "[%s] Registered tool: %s\n", TAG, tool->name);
}

int tool_registry_add(const agent_tool_t* tool)
{
    if (!tool || !tool->name || !tool->execute) {
        return ERROR;
    }
    pthread_mutex_lock(&s_tools_mtx);
    int before = s_tool_count;
    register_tool(tool);
    bool added = s_tool_count > before;
    s_tools_dirty = true;
    pthread_mutex_unlock(&s_tools_mtx);
    return added ? OK : ERROR;
}

/* Rebuild tools JSON under lock. Only rebuilds when dirty flag is set. */
static void build_tools_json_locked(void)
{
    if (!s_tools_dirty) {
        return;
    }

    cJSON* arr = cJSON_CreateArray();

    for (int i = 0; i < s_tool_count; i++) {
        cJSON* tool = cJSON_CreateObject();
        cJSON_AddStringToObject(tool, "name", s_tools[i].name);
        cJSON_AddStringToObject(tool, "description", s_tools[i].description);
        cJSON* schema = cJSON_Parse(s_tools[i].input_schema_json);
        if (schema)
            cJSON_AddItemToObject(tool, "input_schema", schema);
        cJSON_AddItemToArray(arr, tool);
    }

#ifdef CONFIG_AGENT_MAIN_MCP
    char* mcp_json = mcp_bridge_get_tools_json();
    if (mcp_json) {
        cJSON* mcp_arr = cJSON_Parse(mcp_json);
        if (mcp_arr && cJSON_IsArray(mcp_arr)) {
            cJSON* item = NULL;
            cJSON_ArrayForEach(item, mcp_arr)
            {
                cJSON_AddItemToArray(arr, cJSON_Duplicate(item, 1));
            }
        }
        cJSON_Delete(mcp_arr);
        free(mcp_json);
    }
#endif

    /* Collect tools from all registered providers */
    for (int p = 0; p < s_provider_count; p++) {
        if (!s_providers[p].get_tools) {
            continue;
        }
        char* provider_json = s_providers[p].get_tools();
        if (provider_json) {
            cJSON* provider_arr = cJSON_Parse(provider_json);
            if (provider_arr && cJSON_IsArray(provider_arr)) {
                cJSON* item = NULL;
                cJSON_ArrayForEach(item, provider_arr)
                {
                    cJSON_AddItemToArray(arr, cJSON_Duplicate(item, 1));
                }
            }
            cJSON_Delete(provider_arr);
            free(provider_json);
        }
    }

    free(s_tools_json);
    s_tools_json = cJSON_PrintUnformatted(arr);
    s_tools_dirty = false;
    cJSON_Delete(arr);
    syslog(LOG_INFO, "[%s] Tools JSON built (%d builtin + %d providers)\n",
        TAG, s_tool_count, s_provider_count);
}

void tool_registry_rebuild_json(void)
{
    pthread_mutex_lock(&s_tools_mtx);
    s_tools_dirty = true;
    build_tools_json_locked();
    pthread_mutex_unlock(&s_tools_mtx);
}

int tool_registry_init(void)
{
    /* Reset builtin tool counter — static vars persist across quit/restart.
     * NOTE: s_provider_count is NOT reset here because providers
     * (e.g. node_manager) register themselves before tool_registry_init
     * is called. Resetting would lose those registrations. */
    s_tool_count = 0;
    free(s_tools_json);
    s_tools_json = NULL;
    s_tools_dirty = true;

#ifdef CONFIG_AGENT_MAIN_MCP
    if (mcp_bridge_init() != OK) {
        syslog(LOG_WARNING, "[%s] MCP bridge init failed; MCP tools disabled\n",
            TAG);
    }

    if (mcp_client_init() != OK) {
        syslog(LOG_WARNING, "[%s] MCP client init failed; remote tools disabled\n",
            TAG);
    }
#endif

    tool_web_search_init();

    /* Web / info tools */
    REGISTER_TOOL(
        "web_search",
        "Search the web for current info or news.",
        TOOL_SCHEMA_BEGIN() TOOL_PARAM_STR("query", "Search query")
            TOOL_SCHEMA_END_REQUIRED("\"query\""),
        tool_web_search_execute);

    REGISTER_TOOL(
        "news_search",
        "Search news. top_headlines=true for major stories.",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("query", "Query") "," TOOL_PARAM_BOOL(
                "top_headlines", "Top headlines only")
                TOOL_SCHEMA_END_REQUIRED("\"query\""),
        tool_news_search_execute);

    REGISTER_TOOL(
        "get_weather",
        "Get current weather.",
        TOOL_SCHEMA_BEGIN() TOOL_PARAM_STR("location", "City, e.g. 'Shanghai'")
            TOOL_SCHEMA_END_REQUIRED("\"location\""),
        tool_get_weather_execute);

    REGISTER_TOOL_NO_PARAMS(
        "get_current_time",
        "Get current date, time, and UNIX epoch.",
        tool_get_time_execute);

    /* File tools */
    REGISTER_TOOL("read_file",
        "Read a file under " AGENT_DATA_DIR "/.",
        TOOL_SCHEMA_BEGIN() TOOL_PARAM_STR("path", "Absolute path")
            TOOL_SCHEMA_END_REQUIRED("\"path\""),
        tool_read_file_execute);

    REGISTER_TOOL(
        "write_file",
        "Write a file under " AGENT_DATA_DIR "/.",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("path", "Absolute path") "," TOOL_PARAM_STR(
                "content", "File content")
                TOOL_SCHEMA_END_REQUIRED("\"path\",\"content\""),
        tool_write_file_execute);

    REGISTER_TOOL(
        "edit_file", "Find/replace text in a file.",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("path", "Absolute path") "," TOOL_PARAM_STR(
                "old_string", "Text to find") "," TOOL_PARAM_STR(
                "new_string", "Replacement")
                TOOL_SCHEMA_END_REQUIRED(
                    "\"path\",\"old_string\",\"new_string\""),
        tool_edit_file_execute);

    REGISTER_TOOL(
        "list_dir",
        "List files in data directory.",
        TOOL_SCHEMA_BEGIN() TOOL_PARAM_STR("prefix", "Path prefix")
            TOOL_SCHEMA_END(),
        tool_list_dir_execute);

    /* Cron tools */
    REGISTER_TOOL(
        "cron_add",
        "Schedule reminder. Call get_current_time first, then set "
        "at_epoch (integer UNIX ts). Recurring: schedule_type='every', "
        "interval_s. Optional: action=tool_name to auto-invoke a tool.",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("name", "Job name") ","
            TOOL_PARAM_ENUM("schedule_type", "repeat or one-shot",
                "\"every\",\"at\"") ","
            TOOL_PARAM_NUM("interval_s", "For 'every'") ","
            TOOL_PARAM_NUM("at_epoch", "UNIX ts") ","
            TOOL_PARAM_STR("message", "Reminder text") ","
            TOOL_PARAM_STR("channel", "Reply channel") ","
            TOOL_PARAM_STR("chat_id", "Reply chat_id") ","
            TOOL_PARAM_STR("action", "Optional tool to invoke") ","
            TOOL_PARAM_STR("action_args", "JSON args for action")
                TOOL_SCHEMA_END_REQUIRED("\"name\",\"schedule_type\",\"message\""),
        tool_cron_add_execute);

    REGISTER_TOOL_NO_PARAMS("cron_list", "List scheduled jobs.",
        tool_cron_list_execute);

    REGISTER_TOOL("cron_remove", "Remove a job by ID.",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("job_id", "8-char hex ID")
                TOOL_SCHEMA_END_REQUIRED("\"job_id\""),
        tool_cron_remove_execute);

    /* Fetch URL tool */
    REGISTER_TOOL(
        "fetch_url",
        "Fetch an HTTPS URL.",
        TOOL_SCHEMA_BEGIN() TOOL_PARAM_STR("url", "HTTPS URL")
            TOOL_SCHEMA_END_REQUIRED("\"url\""),
        tool_fetch_url_execute);

#ifdef CONFIG_AGENT_MAIN_TIDE_DEMO
    REGISTER_TOOL(
        "download_audio",
        "Download an https audio file (e.g. Tide preview) to the watch. "
        "Returns local path; then call music_play with that path.",
        TOOL_SCHEMA_BEGIN() TOOL_PARAM_STR("url", "HTTPS audio URL")
            TOOL_SCHEMA_END_REQUIRED("\"url\""),
        tool_download_audio_execute);
#endif

    /* Vision tool */
    REGISTER_TOOL(
        "analyze_image",
        "Analyze screenshot or image. No image_path = capture screen.",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("image_path", "File path (optional)") ","
            TOOL_PARAM_STR("prompt", "Question about the image")
                TOOL_SCHEMA_END(),
        tool_analyze_image_execute);

    /* Camera capture tool */
#ifdef CONFIG_AGENT_MAIN_CAMERA
    REGISTER_TOOL(
        "camera_capture",
        "Take a photo with camera and analyze.",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("prompt", "Question") ","
            TOOL_PARAM_ENUM("resolution", "low=320x180, high=1280x720",
                "\"low\",\"high\"")
                TOOL_SCHEMA_END(),
        tool_camera_capture_execute);
#endif

    /* Shell tool */
#if AGENT_SHELL_SECURITY == AGENT_SHELL_SECURITY_FULL
    REGISTER_TOOL(
        "run_shell",
        "Run a NuttX NSH command (FULL mode, pipes allowed). "
        "NuttX not Linux — no Linux flags.",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("command", "NSH command, e.g. 'free'")
                TOOL_SCHEMA_END_REQUIRED("\"command\""),
        tool_run_shell_execute);
#elif AGENT_SHELL_SECURITY == AGENT_SHELL_SECURITY_DENY
    /* Shell tool disabled in DENY mode */
#else
    REGISTER_TOOL(
        "run_shell",
        "Run a NuttX NSH command (allowlist, no pipes). "
        "Allowed: dmesg, free, ps, df, cat, ls, curl, lvctl, nxplayer.",
        TOOL_SCHEMA_BEGIN() TOOL_PARAM_STR("command", "NSH command")
            TOOL_SCHEMA_END_REQUIRED("\"command\""),
        tool_run_shell_execute);
#endif

    /* System state tools */
    REGISTER_TOOL_NO_PARAMS(
        "get_battery",
        "Battery level, charging, voltage, temperature.",
        tool_get_battery_execute);

    REGISTER_TOOL_NO_PARAMS(
        "get_wear_state",
        "Is device being worn.",
        tool_get_wear_state_execute);

    REGISTER_TOOL_NO_PARAMS(
        "get_screen_state",
        "Screen on or off.",
        tool_get_screen_state_execute);

    REGISTER_TOOL_NO_PARAMS(
        "get_system_info",
        "Get OS version, uptime, memory, battery, screen, wear state "
        "in one call. Prefer this over multiple run_shell commands.",
        tool_get_system_info_execute);

    /* Health / fitness tools — only register locally on devices
     * with onboard sensors.  Gateway devices (e.g. glasses)
     * should leave these unregistered so the agent routes
     * get_heartrate/get_steps to a connected node client. */
#ifdef CONFIG_AGENT_MAIN_HEALTH_TOOLS
    REGISTER_TOOL_NO_PARAMS(
        "get_heartrate",
        "Get heart rate in BPM.",
        tool_get_heartrate_execute);

    REGISTER_TOOL_NO_PARAMS("get_steps",
        "Get step count and step frequency.",
        tool_get_steps_execute);

    REGISTER_TOOL_NO_PARAMS("get_stress",
        "Get current stress level (0-100). Higher means more stressed.",
        tool_get_stress_execute);

    REGISTER_TOOL_NO_PARAMS("get_user_profile",
        "Get user basic info: weight(kg), height(cm), gender, age.",
        tool_get_user_profile_execute);
#endif

    /* Device control tools */
    REGISTER_TOOL(
        "vibrate",
        "Vibrate. duration_ms 1-5000, amplitude 1-255.",
        TOOL_SCHEMA_BEGIN() TOOL_PARAM_NUM("duration_ms", "1-5000 ms") ","
            TOOL_PARAM_NUM("amplitude", "1-255")
            TOOL_SCHEMA_END(),
        tool_vibrate_execute);


    /* Music search */
    REGISTER_TOOL("music_search",
        "Search songs. Returns name, artist, URL. Call music_play after.",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("keyword", "Song or artist")
                TOOL_SCHEMA_END_REQUIRED("\"keyword\""),
        tool_music_search_execute);

    /* Music playback tools (URL mode) */
    REGISTER_TOOL("music_play",
        "Play music from URL or local file. "
        "For raw PCM files, set format/sample_rate/channels.",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("url", "URL or file path") ","
            TOOL_PARAM_BOOL("autostart", "Default true") ","
            TOOL_PARAM_NUM("start_position_ms", "Seek before start") ","
            TOOL_PARAM_STR("options", "Media options (raw files)") ","
            TOOL_PARAM_STR("format", "PCM format: s16le, s32le, f32le") ","
            TOOL_PARAM_NUM("sample_rate", "Hz, e.g. 16000, 44100") ","
            TOOL_PARAM_NUM("channels", "1=mono, 2=stereo")
            TOOL_SCHEMA_END_REQUIRED("\"url\""),
        tool_music_play_execute);

    REGISTER_TOOL_NO_PARAMS("music_pause",
        "Pause music.",
        tool_music_pause_execute);

    REGISTER_TOOL_NO_PARAMS(
        "music_resume", "Resume music.",
        tool_music_resume_execute);

    REGISTER_TOOL_NO_PARAMS("music_stop",
        "Stop music.",
        tool_music_stop_execute);

    REGISTER_TOOL(
        "music_seek", "Seek to position.",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_NUM("position_ms", "Position in ms")
                TOOL_SCHEMA_END_REQUIRED("\"position_ms\""),
        tool_music_seek_execute);

    REGISTER_TOOL("music_set_volume",
        "Set volume 0-100.",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_NUM("volume", "0-100")
                TOOL_SCHEMA_END_REQUIRED("\"volume\""),
        tool_music_set_volume_execute);

    REGISTER_TOOL_NO_PARAMS("music_status",
        "Get music state, position, duration, volume, URL.",
        tool_music_status_execute);

    /* Card UI generation tool */
    REGISTER_TOOL("generate_card",
        "Render structured data as a card UI. "
        "card_type: weather, flight, schedule, stock, aigc. "
        "card_data: JSON string for known types, plain text for aigc.",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("card_type",
                "Card type: weather / flight / schedule / stock / aigc. "
                "Read generate-card skill for JSON schema of each type.") ","
            TOOL_PARAM_STR("card_data",
                "Structured JSON string for known types, "
                "or free-form text for aigc type")
            TOOL_SCHEMA_END_REQUIRED("\"card_type\",\"card_data\""),
        tool_generate_card_execute);

    build_tools_json_locked();
    syslog(LOG_INFO, "[%s] Tool registry initialized\n", TAG);
    return OK;
}

char* tool_registry_get_tools_json(void)
{
    char* copy;

    pthread_mutex_lock(&s_tools_mtx);
    build_tools_json_locked();
    copy = s_tools_json ? strdup(s_tools_json) : NULL;
    pthread_mutex_unlock(&s_tools_mtx);
    return copy;
}

void tool_registry_invalidate(void)
{
    pthread_mutex_lock(&s_tools_mtx);
    s_tools_dirty = true;
    pthread_mutex_unlock(&s_tools_mtx);
}

void tool_registry_cleanup(void)
{
    pthread_mutex_lock(&s_tools_mtx);
    free(s_tools_json);
    s_tools_json = NULL;
    s_tool_count = 0;
    s_provider_count = 0;
    s_tools_dirty = true;
    pthread_mutex_unlock(&s_tools_mtx);
}

int tool_registry_execute(const char* name, const char* input_json,
    char* output, size_t output_size)
{
    /* Security guard check before any tool execution */
    size_t input_len = input_json ? strlen(input_json) : 0;
    tool_guard_result_t guard = tool_guard_check(name, input_json, input_len);

    if (guard != GUARD_ALLOW) {
        const char* reason = "unknown";
        switch (guard) {
        case GUARD_DENY_DISABLED:
            reason = "tool disabled by config";
            break;
        case GUARD_DENY_RATE_LIMIT:
            reason = "rate limit exceeded";
            break;
        case GUARD_DENY_INPUT_SIZE:
            reason = "input too large";
            break;
        case GUARD_DENY_INPUT_INVALID:
            reason = "invalid input";
            break;
        default:
            break;
        }
        syslog(LOG_WARNING, "[%s] Tool '%s' blocked: %s\n",
            TAG, name ? name : "(null)", reason);
        snprintf(output, output_size,
            "Error: tool '%s' blocked — %s",
            name ? name : "(null)", reason);
        return ERROR;
    }

    /* Confirmation gate: control/sensitive/dangerous tools require user
     * approval. This runs for ALL callers — agent loop, RPC, MCP — so
     * there is exactly one confirmation checkpoint in the system. */

    /* Try builtin tools first */
    for (int i = 0; i < s_tool_count; i++) {
        if (strcmp(s_tools[i].name, name) == 0) {
            syslog(LOG_INFO, "[%s] Executing tool: %s\n", TAG, name);
            int ret = s_tools[i].execute(input_json, output, output_size);
            if (ret == OK) {
                tool_guard_record_call(name);
            }
            return ret;
        }
    }

    /* Try MCP bridge */
#ifdef CONFIG_AGENT_MAIN_MCP
    if (mcp_bridge_execute(name, input_json, output, output_size) == OK) {
        syslog(LOG_INFO, "[%s] Executed MCP tool: %s\n", TAG, name);
        tool_guard_record_call(name);
        return OK;
    }
    /* Clear residual output from failed MCP bridge attempt so it does not
     * pollute subsequent provider fallback checks. */
    if (output) {
        output[0] = '\0';
    }
#endif

    /* Try registered providers */
    for (int p = 0; p < s_provider_count; p++) {
        if (!s_providers[p].execute) {
            continue;
        }
        /* Clear before each attempt so a prior provider's residual output
         * cannot be mistaken for this provider's failure diagnostic. */
        if (output) {
            output[0] = '\0';
        }
        int ret = s_providers[p].execute(name, input_json, output, output_size);
        if (ret == OK) {
            syslog(LOG_INFO, "[%s] Executed %s tool: %s\n",
                TAG, s_providers[p].name, name);
            tool_guard_record_call(name);
            return OK;
        }
        /* Only treat as authoritative failure if the provider actually
         * claimed the tool (wrote diagnostic output). Otherwise clear
         * and continue to next provider. */
        if (output && output[0]) {
            syslog(LOG_WARNING, "[%s] %s tool failed: %s\n",
                TAG, s_providers[p].name, name);
            return ret;
        }
    }

    /* Fallback: LLM may return a sanitized name (dots replaced with
     * underscores) because the API requires ^[a-zA-Z0-9_-]+$.
     * Try restoring dots and re-dispatching to providers.
     * e.g. "watch_system_get_status" → try "watch.system.get_status" */
    if (strchr(name, '.') == NULL) {
        /* Only attempt if the name has no dots (i.e. was likely sanitized) */
        for (int p = 0; p < s_provider_count; p++) {
            if (!s_providers[p].execute || !s_providers[p].get_tools) {
                continue;
            }
            char* ptools = s_providers[p].get_tools();
            if (!ptools) continue;

            /* Search provider tools for a name that matches after sanitization */
            cJSON* parr = cJSON_Parse(ptools);
            free(ptools);
            if (!parr || !cJSON_IsArray(parr)) {
                cJSON_Delete(parr);
                continue;
            }

            cJSON* item;
            const char* matched_name = NULL;
            cJSON_ArrayForEach(item, parr)
            {
                cJSON* n = cJSON_GetObjectItem(item, "name");
                if (!n || !cJSON_IsString(n)) continue;

                /* Sanitize the provider tool name the same way and compare */
                const char* orig = n->valuestring;
                bool match = true;
                size_t i;
                for (i = 0; name[i] && orig[i]; i++) {
                    char expected = orig[i];
                    if (!((expected >= 'a' && expected <= 'z')
                            || (expected >= 'A' && expected <= 'Z')
                            || (expected >= '0' && expected <= '9')
                            || expected == '_' || expected == '-')) {
                        expected = '_';
                    }
                    if (name[i] != expected) {
                        match = false;
                        break;
                    }
                }
                if (match && name[i] == '\0' && orig[i] == '\0') {
                    matched_name = orig;
                    break;
                }
            }

            if (matched_name) {
                /* Found the original name — re-dispatch */
                syslog(LOG_INFO, "[%s] Fuzzy match: '%s' → '%s'\n",
                    TAG, name, matched_name);
                char orig_name[128];
                strncpy(orig_name, matched_name, sizeof(orig_name) - 1);
                orig_name[sizeof(orig_name) - 1] = '\0';
                cJSON_Delete(parr);

                if (output) output[0] = '\0';
                int ret = s_providers[p].execute(orig_name, input_json,
                    output, output_size);
                if (ret == OK) {
                    tool_guard_record_call(orig_name);
                }
                return ret;
            }
            cJSON_Delete(parr);
        }
    }

    syslog(LOG_WARNING, "[%s] Unknown tool: %s\n", TAG, name);
    snprintf(output, output_size, "Error: unknown tool '%s'", name);
    return ERROR;
}
