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

#include "channels/local/nsh_commands.h"
#include "agent_host.h"
#include "agent_plugin.h"
#ifdef CONFIG_AGENT_MAIN_DEBUG_COMMANDS
#include "channels/debug/cmd_channel.h"
#include "channels/debug/cmd_llm.h"
#endif
#include "core/message_bus.h"
#include "infra/config_store.h"
#include "infra/cron_service.h"
#include "infra/heartbeat.h"
#include "llm/llm_proxy.h"
#include "llm/llm_router.h"
#ifdef CONFIG_AGENT_MAIN_MCP
#include "tools/mcp_client.h"
#endif
#include "core/agent_route.h"
#include "core/agent_mem.h"
#include "core/memory_store.h"
#include "core/session_mgr.h"
#include "infra/network_manager.h"
#include "infra/power_monitor.h"
#include "infra/http_proxy.h"
#include "infra/vela_tls.h"
#include "tools/tool_get_time.h"
#include "tools/tool_registry.h"
#include "tools/tool_web_search.h"
#include "agent_compat.h"
#include "agent_config.h"


#include <malloc.h>
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef CONFIG_BOARDCTL_RESET
#include <sys/boardctl.h>
#endif

static const char* TAG = "cli";

#define MAX_ARGS 8
#define LINE_LEN 256

/* ── Helpers ──────────────────────────────────────────────────── */

static int tokenise(char* line, char** argv, int max_argc)
{
    int argc = 0;
    char* tok = strtok(line, " \t\r\n");
    while (tok && argc < max_argc) {
        argv[argc++] = tok;
        tok = strtok(NULL, " \t\r\n");
    }
    return argc;
}

static void cmd_help(void)
{
    printf(
        "Available commands:\n"
        "  net_status           - Show network connection status\n"
        "  net_test             - Test HTTPS connection to Baidu\n"
#ifdef CONFIG_AGENT_MAIN_DEBUG_COMMANDS
        "  set_feishu_app <app_id> <app_secret>  - Set Feishu app credentials\n"
        "  set_feishu_user_token <token>  - Set Feishu user_access_token for doc APIs\n"
        "  set_llm <preset|host> [model] [key] - Switch LLM backend (kimi/qwen/deepseek/glm/openai)\n"
        "  set_vision_llm <preset|host> [model] [key] - Set independent vision model\n"
        "  list_models [--free] [keyword] - List available models (openrouter)\n"
#endif
        "  memory_read          - Read MEMORY.md\n"
        "  memory_write <text>  - Write MEMORY.md (quote text)\n"
        "  session_list         - List sessions\n"
        "  session_clear <id>   - Clear a session\n"
        "  session_clear_all    - Clear all sessions\n"
        "  heap_info            - Show memory usage\n"
        "  pm_status            - Show NuttX PM current state\n"
        "  set_proxy <host> <port> - Set HTTP proxy\n"
        "  clear_proxy          - Remove proxy config\n"
#ifdef CONFIG_AGENT_MAIN_WIFI
        "  set_wifi <ssid> <pw> - Connect to WiFi (real hardware; saved for reboot)\n"
        "  wifi_reconnect       - Re-join WiFi using saved credentials\n"
#endif
        "  set_search_key <key> - Set SerpAPI (Google) key\n"
        "  set_exa_key <key>    - Set Exa AI search key\n"
        "  set_tavily_key <key> - Set Tavily search key\n"
        "  set_news_key <key>   - Set NewsAPI key\n"
        "  config_show          - Show current configuration\n"
        "  config_reset         - Clear all runtime config\n"
        "  ask <text>           - Chat with AI Agent\n"
        "  heartbeat_trigger    - Manually trigger heartbeat check\n"
        "  cron_start           - Start cron scheduler\n"
        "  restart              - Restart the device\n"
        "  quit                 - Exit agent\n"
#ifdef CONFIG_AGENT_MAIN_DEBUG_COMMANDS
        "  set_mqtt <broker> [client_id] - Set MQTT broker (host:port)\n"
        "  set_weixin_token <tok> - Set WeChat bot token\n"
        "  weixin_login           - QR code login to WeChat\n"
#endif
#ifdef CONFIG_AGENT_MAIN_DEBUG_COMMANDS
        "  router_status          - Show LLM router status\n"
        "  router_set <preset> <key> - Add LLM backend (deepseek/kimi/qwen/openai...)\n"
        "  router_model <idx> <model> - Change model for a backend\n"
        "  router_dup <idx> <model> [tier] - Copy a backend with another model\n"
        "  router_tier <idx> <tier> - Set capability tier (higher = stronger)\n"
        "  router_policy [k v ...] - Show/set conf, hold, judge, judge_pct, judge_ms\n"
        "  router_profile <p>     - Set routing profile (eco/auto/premium)\n"
        "  router_clear [idx]     - Clear router backends\n"
#endif
        "  install_skill <name> <url|-> - Install skill from URL or stdin\n"
#ifdef CONFIG_AGENT_MAIN_MCP
        "  mcp_add <name> <url> [token] - Add remote MCP server\n"
        "  mcp_remove <name>     - Remove remote MCP server\n"
        "  mcp_discover          - Discover tools from remote servers\n"
        "  mcp_status            - Show MCP client status\n"
        "  mcp_tools             - List remote MCP tools\n"
#endif
#ifdef CONFIG_AGENT_MAIN_NET_RPMSG
        "  net_diag [ping|http] <target>  Network diagnostics\n"
        "  net_reconnect                  Reconnect network\n"
        "  set_netproxy <mode> [cpu]      Set network proxy mode\n"
        "  set_dns <primary> [secondary]  Set DNS servers\n"
#endif
#ifdef CONFIG_UORB
        "  fake_wear [on|off|hr|stress|profile|status] - Fake wear/health data\n"
#endif
        "  help                 - This message\n");
}

/* ── Command implementations ──────────────────────────────────── */

static void cmd_net_test(void)
{
    char resp[1024];
    printf("Testing HTTPS to www.baidu.com...\n");
    int status = vela_https_get("www.baidu.com", "443", "/", resp, sizeof(resp));
    if (status > 0) {
        printf("SUCCESS! HTTP Status: %d\n", status);
    } else {
        printf("FAILED! TLS Error: 0x%x\n", -status);
    }
}

static void cmd_net_status(void)
{
    printf("Network connected: %s\n", network_is_connected() ? "yes" : "no");
    printf("IP: %s\n", network_get_ip());
#ifdef CONFIG_AGENT_MAIN_NET_RPMSG
    printf("State: %s\n",
        network_get_state() == NET_STATE_CONNECTED ? "CONNECTED" : "DISCONNECTED");
    printf("Active TCP conns: %d/%d\n",
        network_get_active_conns(), NET_MAX_TCP_CONNS);
    printf("IOB usage: %d%%\n", network_get_iob_usage());
    printf("Proxy mode: %s\n", network_get_proxy_mode());
    printf("RPMSG CPU: %s\n", network_get_rpmsg_cpu());
    /* Show DNS from resolv.conf */
    {
        FILE* fp = fopen("/tmp/resolv.conf", "r");
        if (fp) {
            char line[128];
            while (fgets(line, sizeof(line), fp)) {
                line[strcspn(line, "\n")] = '\0';
                printf("DNS: %s\n", line);
            }
            fclose(fp);
        }
    }
#endif
}

#ifdef CONFIG_AGENT_MAIN_NET_RPMSG
static void cmd_net_diag(int argc, char** argv)
{
    if (argc < 2) {
        /* Basic diagnostics */
        printf("=== Network Diagnostics ===\n");
        printf("Interface: %s\n",
            network_is_connected() ? "UP" : "DOWN");
        printf("IP: %s\n", network_get_ip());
        printf("State: %s\n",
            network_get_state() == NET_STATE_CONNECTED
                ? "CONNECTED"
                : "DISCONNECTED");
        printf("IOB: %d%%\n", network_get_iob_usage());
        printf("===========================\n");
        return;
    }

    if (strcmp(argv[1], "ping") == 0 && argc >= 3) {
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "ping -c 3 %s", argv[2]);
        system(cmd);
    } else if (strcmp(argv[1], "http") == 0 && argc >= 3) {
        printf("HTTP HEAD %s ...\n", argv[2]);
        /* Simple connectivity test using existing TLS layer */
        char resp[256] = { 0 };
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        int status = vela_https_get(argv[2], "443", "/",
            resp, sizeof(resp));
        clock_gettime(CLOCK_MONOTONIC, &t1);
        long ms = (t1.tv_sec - t0.tv_sec) * 1000L
            + (t1.tv_nsec - t0.tv_nsec) / 1000000L;
        printf("Status: %d, Latency: %ldms\n", status, ms);
    } else {
        printf("Usage: net_diag [ping <host> | http <host>]\n");
    }
}
#endif

static void cmd_memory_read(void)
{
    char* buf = malloc(4096);
    if (!buf) {
        printf("Out of memory.\n");
        return;
    }
    if (memory_read_long_term(buf, 4096) == OK && buf[0]) {
        printf("=== MEMORY.md ===\n%s\n=================\n", buf);
    } else {
        printf("MEMORY.md is empty or not found.\n");
    }
    free(buf);
}

static void cmd_memory_write(int argc, char** argv)
{
    if (argc < 2) {
        printf("Usage: memory_write <content>\n");
        return;
    }
    memory_write_long_term(argv[1]);
    printf("MEMORY.md updated.\n");
}

static void cmd_session_list(void)
{
    printf("Sessions:\n");
    session_list();
}

static void cmd_session_clear(int argc, char** argv)
{
    if (argc < 2) {
        printf("Usage: session_clear <chat_id> | session_clear_all\n");
        return;
    }
    if (session_clear(argv[1]) == OK) {
        printf("Session cleared.\n");
    } else {
        printf("Session not found.\n");
    }
}

static void cmd_session_clear_all(void)
{
    session_clear_all();
    llm_route_session_end(NULL);
    printf("All sessions cleared.\n");
}

static void cmd_heap_info(void)
{
    agent_mallinfo_t mi = agent_mallinfo();
    printf("Heap: arena=%lu fordblks(free)=%lu uordblks(used)=%lu\n",
        (unsigned long)mi.arena, (unsigned long)mi.fordblks,
        (unsigned long)mi.uordblks);
}

static void cmd_pm_status(void)
{
    if (!power_monitor_pm_enabled()) {
        printf("PM disabled (CONFIG_PM is not enabled).\n");
        return;
    }

    int state = power_monitor_get_pm_state();
    printf("PM domain=0 cached_state=%d (%s)\n",
        state, power_monitor_pm_state_name(state));
}

static void cmd_set_proxy(int argc, char** argv)
{
    if (argc < 3) {
        printf("Usage: set_proxy <host> <port>\n");
        return;
    }
    uint16_t port = (uint16_t)atoi(argv[2]);
    http_proxy_set(argv[1], port);
    printf("Proxy set to %s:%d.\n", argv[1], port);
}

static void cmd_clear_proxy(void)
{
    http_proxy_clear();
    printf("Proxy cleared. Restart to apply.\n");
}

#ifdef CONFIG_AGENT_MAIN_WIFI
static void cmd_set_wifi(int argc, char** argv)
{
    if (argc < 3) {
        printf("Usage: set_wifi <ssid> <password>\n");
        return;
    }
    printf("Connecting to '%s' ...\n", argv[1]);
    int err = network_wifi_connect(NULL, argv[1], argv[2]);
    if (err == OK)
        printf("WiFi connected: %s\n", network_get_ip());
    else
        printf("WiFi failed. Check SSID/password or run net_status.\n");
}

static void cmd_wifi_reconnect(void)
{
    printf("Reconnecting WiFi ...\n");
    int err = network_wifi_reconnect();
    if (err == OK)
        printf("Reconnected: %s\n", network_get_ip());
    else if (err == ERROR)
        printf("No saved credentials. Use: set_wifi <ssid> <pass>\n");
    else
        printf("WiFi reconnect failed.\n");
}
#endif /* CONFIG_AGENT_MAIN_WIFI */

#ifdef CONFIG_AGENT_MAIN_NET_RPMSG
static void cmd_net_reconnect(void)
{
    printf("Reconnecting...\n");
    int ret = network_reconnect();
    printf("Reconnect %s\n", ret == OK ? "triggered" : "failed");
}
#endif

#ifdef CONFIG_AGENT_MAIN_NET_RPMSG
static void cmd_set_netproxy(int argc, char** argv)
{
    if (argc < 2) {
        printf("Usage: set_netproxy <usrsock|tun> [cpu_name]\n");
        return;
    }
    const char* cpu = (argc >= 3) ? argv[2] : NULL;
    int ret = network_save_proxy_config(argv[1], cpu);
    if (ret == OK) {
        printf("Proxy config saved: mode=%s cpu=%s\n",
            argv[1], cpu ? cpu : "(default)");
    } else {
        printf("Failed to save proxy config: %d\n", ret);
    }
}
#endif

#ifdef CONFIG_AGENT_MAIN_NET_RPMSG
static void cmd_set_dns(int argc, char** argv)
{
    if (argc < 2) {
        printf("Usage: set_dns <primary> [secondary]\n");
        return;
    }
    const char* secondary = (argc >= 3) ? argv[2] : NULL;
    int ret = network_set_dns(argv[1], secondary);
    if (ret == OK) {
        printf("DNS configured: %s %s\n",
            argv[1], secondary ? secondary : "");
    } else {
        printf("Failed to set DNS: %d\n", ret);
    }
}
#endif

static void cmd_set_search_key(int argc, char** argv)
{
    if (argc < 2) {
        printf("Usage: set_search_key <key>\n");
        return;
    }
    tool_web_search_set_serp_key(argv[1]);
    printf("SerpAPI (Google) key saved.\n");
}

static void cmd_set_exa_key(int argc, char** argv)
{
    if (argc < 2) {
        printf("Usage: set_exa_key <key>\n");
        return;
    }
    tool_web_search_set_exa_key(argv[1]);
    printf("Exa AI key saved.\n");
}

static void cmd_set_tavily_key(int argc, char** argv)
{
    if (argc < 2) {
        printf("Usage: set_tavily_key <key>\n");
        return;
    }
    tool_web_search_set_tavily_key(argv[1]);
    printf("Tavily key saved.\n");
}

static void cmd_set_news_key(int argc, char** argv)
{
    if (argc < 2) {
        printf("Usage: set_news_key <key>\n");
        return;
    }
    tool_web_search_set_news_key(argv[1]);
    printf("NewsAPI key saved.\n");
}


static void cmd_config_show(void)
{
    char val[128] = { 0 };

    printf("=== Current Configuration ===\n");

#define SHOW_CFG(label, key, mask)                                        \
    do {                                                                  \
        memset(val, 0, sizeof(val));                                      \
        if (claw_config_get((key), val, sizeof(val)) != OK || !val[0])    \
            strcpy(val, "(not set)");                                     \
        if ((mask) && strlen(val) > 6 && strcmp(val, "(not set)") != 0) { \
            char masked[128];                                             \
            snprintf(masked, sizeof(masked), "%.4s****", val);            \
            printf("  %-14s: %s\n", (label), masked);                     \
        } else {                                                          \
            printf("  %-14s: %s\n", (label), val);                        \
        }                                                                 \
    } while (0)

    SHOW_CFG("Feishu AppID", AGENT_CFG_KEY_FEISHU_APP_ID, false);
    SHOW_CFG("Feishu Secret", AGENT_CFG_KEY_FEISHU_APP_SECRET, true);
    SHOW_CFG("API Key", AGENT_CFG_KEY_API_KEY, true);
    SHOW_CFG("Model", AGENT_CFG_KEY_MODEL, false);
    SHOW_CFG("LLM Host", AGENT_CFG_KEY_LLM_HOST, false);
    SHOW_CFG("LLM Path", AGENT_CFG_KEY_LLM_PATH, false);
    SHOW_CFG("Vision Model", AGENT_CFG_KEY_VISION_MODEL, false);
    SHOW_CFG("Vision Host", AGENT_CFG_KEY_VISION_HOST, false);
    SHOW_CFG("Vision Key", AGENT_CFG_KEY_VISION_API_KEY, true);
    SHOW_CFG("Proxy Host", AGENT_CFG_KEY_PROXY_HOST, false);
    SHOW_CFG("Proxy Port", AGENT_CFG_KEY_PROXY_PORT, false);
    SHOW_CFG("SerpAPI Key", AGENT_CFG_KEY_SERP_KEY, true);
    SHOW_CFG("Exa Key", AGENT_CFG_KEY_EXA_KEY, true);
    SHOW_CFG("Tavily Key", AGENT_CFG_KEY_TAVILY_KEY, true);
    SHOW_CFG("News Key", AGENT_CFG_KEY_NEWS_KEY, true);
    SHOW_CFG("Gateway", AGENT_CFG_KEY_GATEWAY_HOST, false);
    SHOW_CFG("GW Port", AGENT_CFG_KEY_GATEWAY_PORT, false);
    SHOW_CFG("GW Token", AGENT_CFG_KEY_GATEWAY_TOKEN, true);
    SHOW_CFG("MQTT Broker", AGENT_CFG_KEY_MQTT_BROKER, false);
    SHOW_CFG("Volc AppKey", AGENT_CFG_KEY_VOLC_APPKEY, true);
    SHOW_CFG("Volc Token", AGENT_CFG_KEY_VOLC_TOKEN, true);
    SHOW_CFG("Volc API Key", AGENT_CFG_KEY_VOLC_API_KEY, true);
    SHOW_CFG("Volc Speaker", AGENT_CFG_KEY_VOLC_SPEAKER, false);

#undef SHOW_CFG

    printf("Network: %s / %s\n",
        network_is_connected() ? "connected" : "disconnected",
        network_get_ip());
#ifdef CONFIG_AGENT_MAIN_NET_RPMSG
    printf("Net Proxy: %s (CPU: %s)\n",
        network_get_proxy_mode(), network_get_rpmsg_cpu());
    printf("Net Timeout: connect=%ds read=%ds\n",
        network_get_connect_timeout(), network_get_read_timeout());
    printf("Net Retry: max=%d base=%ds\n",
        network_get_retry_max(), network_get_retry_base_sec());
#endif
    printf("=============================\n");
}

static void cmd_config_reset(void)
{
    config_erase_all();
    printf("All runtime config cleared. Build-time defaults will be used on restart.\n");
}

static void cmd_restart(void)
{
    printf("Restarting...\n");
    fflush(stdout);
#ifdef CONFIG_BOARDCTL_RESET
    boardctl(BOARDIOC_RESET, 0);
#else
    /* Last resort: just loop forever (caller should call reboot()) */
    while (1)
        sleep(1);
#endif
}

static void cmd_heartbeat_trigger(void)
{
    if (heartbeat_trigger()) {
        printf("Heartbeat: triggered agent check.\n");
    } else {
        printf("Heartbeat: no actionable tasks found.\n");
    }
}

static void cmd_ask(int argc, char** argv)
{
    if (argc < 2) {
        printf("Usage: ask <message>\n");
        return;
    }

    /* Concatenate all arguments as the message */
    char content[256] = { 0 };
    for (int i = 1; i < argc; i++) {
        strncat(content, argv[i], sizeof(content) - strlen(content) - 1);
        if (i < argc - 1)
            strncat(content, " ", sizeof(content) - strlen(content) - 1);
    }

    agent_msg_t msg = { 0 };
    strncpy(msg.channel, "cli", sizeof(msg.channel) - 1);
    strncpy(msg.chat_id, "console", sizeof(msg.chat_id) - 1);
    msg.content = strdup(content);
    if (msg.content)
        message_bus_push_inbound(&msg);
    printf("Sent to agent: %s\n", content);
    syslog(LOG_INFO, "[agent] ask: %s\n", content);
}


static void cmd_cron_start(void)
{
    if (cron_service_start() == OK) {
        printf("Cron scheduler started.\n");
    } else {
        printf("Cron scheduler already running or failed to start.\n");
    }
}


/* ── list_models helpers ──────────────────────────────────────── */


static void cmd_quit(void)
{
    printf("Exiting agent...\n");
    fflush(stdout);
    agent_request_shutdown();
}

#ifdef CONFIG_AGENT_MAIN_MCP
static void cmd_mcp_add(int argc, char** argv)
{
    if (argc < 3) {
        printf("Usage: mcp_add <name> <url> [token]\n"
               "  name:  server name (e.g. amap)\n"
               "  url:   MCP endpoint (e.g. http://192.168.1.100:3000/mcp)\n"
               "  token: optional bearer token\n");
        return;
    }

    const char* token = (argc >= 4) ? argv[3] : NULL;
    int ret = mcp_client_add_server(argv[1], argv[2], token);
    if (ret == OK) {
        printf("Added MCP server: %s → %s\n", argv[1], argv[2]);
    } else {
        printf("Failed to add MCP server\n");
    }
}

/* ── mcp_remove: remove a remote MCP server ───────────────── */

static void cmd_mcp_remove(int argc, char** argv)
{
    if (argc < 2) {
        printf("Usage: mcp_remove <name>\n");
        return;
    }

    int ret = mcp_client_remove_server(argv[1]);
    if (ret == OK) {
        printf("Removed MCP server: %s\n", argv[1]);
    } else {
        printf("Server not found: %s\n", argv[1]);
    }
}

/* ── mcp_discover: discover tools from all servers ────────── */

static void cmd_mcp_discover(void)
{
    printf("Discovering remote MCP tools...\n");
    int n = mcp_client_discover();
    if (n >= 0) {
        printf("Discovered %d remote tools\n", n);
        /* Rebuild tools JSON so agent sees new tools */
        tool_registry_invalidate();
    } else {
        printf("Discovery failed\n");
    }
}

/* ── mcp_status: show MCP client status ───────────────────── */

static void cmd_mcp_status(void)
{
    char* json = mcp_client_status_json();
    if (json) {
        printf("%s\n", json);
        free(json);
    } else {
        printf("No MCP client data\n");
    }
}

/* ── mcp_tools: list remote tools ─────────────────────────── */

static void cmd_mcp_tools(void)
{
    char* json = mcp_client_get_tools_json();
    if (json) {
        printf("%s\n", json);
        free(json);
    } else {
        printf("No remote tools (run mcp_discover first)\n");
    }
}
#endif /* CONFIG_AGENT_MAIN_MCP */

/* ── install_skill: install a skill from URL ──────────────── */

static void cmd_install_skill(int argc, char** argv)
{
    if (argc < 3) {
        printf("Usage: install_skill <name> <url>\n"
               "  name: skill filename (without .md)\n"
               "  url:  HTTPS URL to download skill markdown\n");
        return;
    }

    const char* name = argv[1];
    const char* url = argv[2];

    /* Validate name (lowercase + digits + hyphens) */
    for (const char* p = name; *p; p++) {
        if (!(*p >= 'a' && *p <= 'z') && !(*p >= '0' && *p <= '9')
            && *p != '-' && *p != '_') {
            printf("Invalid skill name: use a-z, 0-9, hyphens\n");
            return;
        }
    }

    /* Validate URL starts with https:// */
    if (strncmp(url, "https://", 8) != 0) {
        printf("Only HTTPS URLs are allowed\n");
        return;
    }

    char path[128];
    int n = snprintf(path, sizeof(path), "%s%s.md",
        AGENT_SKILLS_DIR, name);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        printf("Skill name too long\n");
        return;
    }

    char* buf = malloc(8192);
    if (!buf) {
        printf("OOM\n");
        return;
    }

    memset(buf, 0, 8192);
    int rc = vela_https_get(url, "443", NULL, buf, 8192);
    if (rc < 200 || rc >= 300) {
        printf("Download failed: HTTP %d\n", rc);
        free(buf);
        return;
    }

    /* Validate content looks like a markdown skill file */
    if (buf[0] == '\0') {
        printf("Downloaded content is empty\n");
        free(buf);
        return;
    }

    /* Basic content validation: must start with # or --- (frontmatter) */
    const char* p = buf;
    while (*p == ' ' || *p == '\n' || *p == '\r')
        p++;
    if (*p != '#' && strncmp(p, "---", 3) != 0) {
        printf("Invalid skill format: must start with # or ---\n");
        free(buf);
        return;
    }

    /* Size sanity check */
    size_t content_len = strlen(buf);
    if (content_len < 10) {
        printf("Downloaded content too small (%zu bytes)\n", content_len);
        free(buf);
        return;
    }

    FILE* f = fopen(path, "w");
    if (!f) {
        printf("Cannot write: %s\n", path);
        free(buf);
        return;
    }

    fputs(buf, f);
    fclose(f);
    free(buf);
    printf("Skill installed: %s (%zu bytes)\n", path, content_len);
}


/* ── CLI thread ───────────────────────────────────────────────── */

/* ── fake_wear: debug command to fake wear state / health data ── */

#ifdef CONFIG_UORB
#include <uORB/uORB.h>
#include <topics/algo_off_body.h>
#include "tools/tool_health.h"

/* algo_off_body still published via uORB for sensor core to see */

static int g_fake_ob_fd = -1; /* advertise fd for algo_off_body */

static void cmd_fake_wear(int argc, char** argv)
{
    if (argc < 2) {
        printf("Usage:\n"
               "  fake_wear on             - Simulate on-wrist\n"
               "  fake_wear off            - Simulate off-wrist\n"
               "  fake_wear hr <bpm>       - Inject fake heart rate\n"
               "  fake_wear stress <0-100> - Inject fake stress level\n"
               "  fake_wear profile <weight_kg> <height_cm> <gender:m/f> <age>\n"
               "                           - Set user profile (e.g. 50 160 m 28)\n"
               "  fake_wear clear          - Clear all fake data\n"
               "  fake_wear status         - Show current fake state\n");
        return;
    }

    if (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0) {
        bool on_wrist = (strcmp(argv[1], "on") == 0);

        /* Set fake worn state for AI Agent tools */
        tool_health_set_fake_worn(on_wrist ? 1 : 0);

        /* Also publish algo_off_body so sensor core algorithms respond */
        struct algo_off_body ob;
        memset(&ob, 0, sizeof(ob));
        ob.is_wrist = on_wrist;

        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ob.timestamp = (uint64_t)ts.tv_sec * 1000ULL
            + (uint64_t)ts.tv_nsec / 1000000ULL;

        if (g_fake_ob_fd < 0) {
            g_fake_ob_fd = orb_advertise(ORB_ID(algo_off_body), &ob);
        } else {
            orb_publish(ORB_ID(algo_off_body), g_fake_ob_fd, &ob);
        }

        printf("[fake_wear] %s\n", on_wrist ? "ON-WRIST" : "OFF-WRIST");

    } else if (strcmp(argv[1], "hr") == 0) {
        if (argc < 3) {
            printf("Usage: fake_wear hr <bpm>\n");
            return;
        }
        int bpm = atoi(argv[2]);
        if (bpm <= 0 || bpm > 250) {
            printf("Invalid bpm: %d (range 1-250)\n", bpm);
            return;
        }

        tool_health_set_fake_hr(bpm);
        printf("[fake_wear] Heart rate set to %d bpm\n", bpm);

    } else if (strcmp(argv[1], "stress") == 0) {
        if (argc < 3) {
            printf("Usage: fake_wear stress <0-100>\n");
            return;
        }
        int val = atoi(argv[2]);
        if (val < 0 || val > 100) {
            printf("Invalid stress: %d (range 0-100)\n", val);
            return;
        }

        tool_health_set_fake_stress(val);
        printf("[fake_wear] Stress set to %d\n", val);

    } else if (strcmp(argv[1], "profile") == 0) {
        if (argc < 6) {
            printf("Usage: fake_wear profile <weight_kg> <height_cm> <m/f> <age>\n");
            printf("  e.g. fake_wear profile 62 157 m 37\n");
            return;
        }
        struct fake_user_profile p;
        p.weight_kg = (float)atof(argv[2]);
        p.height_cm = atoi(argv[3]);
        p.gender = (argv[4][0] == 'm' || argv[4][0] == 'M') ? 1 : 0;
        p.age = atoi(argv[5]);

        if (p.weight_kg <= 0.0f || p.weight_kg > 300.0f) {
            printf("Invalid weight: %.1f (range 0.1-300.0 kg)\n", (double)p.weight_kg);
            return;
        }
        if (p.height_cm <= 0 || p.height_cm > 250) {
            printf("Invalid height: %d (range 1-250 cm)\n", p.height_cm);
            return;
        }
        if (p.age <= 0 || p.age > 150) {
            printf("Invalid age: %d (range 1-150)\n", p.age);
            return;
        }

        tool_health_set_fake_profile(&p);
        printf("[fake_wear] Profile: %.1fkg, %dcm, %s, %d years\n",
            (double)p.weight_kg, p.height_cm,
            p.gender ? "male" : "female", p.age);

    } else if (strcmp(argv[1], "clear") == 0) {
        tool_health_set_fake_hr(-1);
        tool_health_set_fake_stress(-1);
        tool_health_set_fake_worn(-1);
        struct fake_user_profile empty = { -1.0f, -1, -1, -1 };
        tool_health_set_fake_profile(&empty);
        printf("[fake_wear] All fake data cleared\n");

    } else if (strcmp(argv[1], "status") == 0) {
        int worn = tool_health_get_fake_worn();
        const struct fake_user_profile* p = tool_health_get_fake_profile();
        printf("[fake_wear] worn=%s  hr=fake  stress=fake\n",
            worn < 0 ? "real" : (worn ? "on-wrist" : "off-wrist"));
        printf("  profile: %.1fkg, %dcm, %s, %d yrs\n",
            p->weight_kg >= 0 ? (double)p->weight_kg : 0.0,
            p->height_cm >= 0 ? p->height_cm : 0,
            p->gender < 0 ? "n/a" : (p->gender ? "male" : "female"),
            p->age >= 0 ? p->age : 0);
        printf("  (use 'ask 我的基本信息' to test actual tool output)\n");

    } else {
        printf("Unknown subcommand: %s\n", argv[1]);
    }
}
#endif /* CONFIG_UORB */


static void* cli_thread(void* arg)
{
    (void)arg;
    char line[LINE_LEN];
    char* argv[MAX_ARGS];

    syslog(LOG_INFO, "[%s] NSH CLI started. Type 'help' for commands.\n", TAG);
    pthread_mutex_lock(&g_stdout_lock);
    printf("vela> ");
    fflush(stdout);
    pthread_mutex_unlock(&g_stdout_lock);

    while (fgets(line, sizeof(line), stdin) != NULL) {
        /* Strip trailing newline */
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';

        if (len == 0) {
            pthread_mutex_lock(&g_stdout_lock);
            printf("vela> ");
            fflush(stdout);
            pthread_mutex_unlock(&g_stdout_lock);
            continue;
        }

        int argc = tokenise(line, argv, MAX_ARGS);
        if (argc == 0) {
            pthread_mutex_lock(&g_stdout_lock);
            printf("vela> ");
            fflush(stdout);
            pthread_mutex_unlock(&g_stdout_lock);
            continue;
        }

        const char* cmd = argv[0];

        if (strcmp(cmd, "help") == 0) {
            cmd_help();
            agent_command_help();
        }
        else if (strcmp(cmd, "net_status") == 0)
            cmd_net_status();
        else if (strcmp(cmd, "net_test") == 0)
            cmd_net_test();
#ifdef CONFIG_AGENT_MAIN_DEBUG_COMMANDS
        else if (strcmp(cmd, "set_feishu_app") == 0)
            cmd_set_feishu_app(argc, argv);
        else if (strcmp(cmd, "set_feishu_user_token") == 0)
            cmd_set_feishu_user_token(argc, argv);
        else if (strcmp(cmd, "set_llm") == 0)
            cmd_set_llm(argc, argv);
        else if (strcmp(cmd, "set_vision_llm") == 0)
            cmd_set_vision_llm(argc, argv);
        else if (strcmp(cmd, "list_models") == 0)
            cmd_list_models(argc, argv);
#endif
        else if (strcmp(cmd, "memory_read") == 0)
            cmd_memory_read();
        else if (strcmp(cmd, "memory_write") == 0)
            cmd_memory_write(argc, argv);
        else if (strcmp(cmd, "session_list") == 0)
            cmd_session_list();
        else if (strcmp(cmd, "session_clear") == 0)
            cmd_session_clear(argc, argv);
        else if (strcmp(cmd, "session_clear_all") == 0)
            cmd_session_clear_all();
        else if (strcmp(cmd, "heap_info") == 0)
            cmd_heap_info();
        else if (strcmp(cmd, "pm_status") == 0)
            cmd_pm_status();
        else if (strcmp(cmd, "set_proxy") == 0)
            cmd_set_proxy(argc, argv);
        else if (strcmp(cmd, "clear_proxy") == 0)
            cmd_clear_proxy();
#ifdef CONFIG_AGENT_MAIN_WIFI
        else if (strcmp(cmd, "set_wifi") == 0)
            cmd_set_wifi(argc, argv);
        else if (strcmp(cmd, "wifi_reconnect") == 0)
            cmd_wifi_reconnect();
#endif
#ifdef CONFIG_AGENT_MAIN_NET_RPMSG
        else if (strcmp(cmd, "net_diag") == 0)
            cmd_net_diag(argc, argv);
        else if (strcmp(cmd, "net_reconnect") == 0)
            cmd_net_reconnect();
        else if (strcmp(cmd, "set_netproxy") == 0)
            cmd_set_netproxy(argc, argv);
        else if (strcmp(cmd, "set_dns") == 0)
            cmd_set_dns(argc, argv);
#endif
        else if (strcmp(cmd, "set_search_key") == 0)
            cmd_set_search_key(argc, argv);
        else if (strcmp(cmd, "set_exa_key") == 0)
            cmd_set_exa_key(argc, argv);
        else if (strcmp(cmd, "set_news_key") == 0)
            cmd_set_news_key(argc, argv);
        else if (strcmp(cmd, "set_tavily_key") == 0)
            cmd_set_tavily_key(argc, argv);
        else if (strcmp(cmd, "config_show") == 0)
            cmd_config_show();
        else if (strcmp(cmd, "config_reset") == 0)
            cmd_config_reset();
        else if (strcmp(cmd, "heartbeat_trigger") == 0)
            cmd_heartbeat_trigger();
        else if (strcmp(cmd, "ask") == 0)
            cmd_ask(argc, argv);
        else if (strcmp(cmd, "cron_start") == 0)
            cmd_cron_start();
        else if (strcmp(cmd, "quit") == 0) {
            cmd_quit();
            break;
        }
#ifdef CONFIG_AGENT_MAIN_DEBUG_COMMANDS
        else if (strcmp(cmd, "set_mqtt") == 0)
            cmd_set_mqtt(argc, argv);
        else if (strcmp(cmd, "set_weixin_token") == 0)
            cmd_set_weixin_token(argc, argv);
        else if (strcmp(cmd, "weixin_login") == 0)
            cmd_weixin_login();
#endif
        else if (strcmp(cmd, "install_skill") == 0)
            cmd_install_skill(argc, argv);
#ifdef CONFIG_AGENT_MAIN_MCP
        else if (strcmp(cmd, "mcp_add") == 0)
            cmd_mcp_add(argc, argv);
        else if (strcmp(cmd, "mcp_remove") == 0)
            cmd_mcp_remove(argc, argv);
        else if (strcmp(cmd, "mcp_discover") == 0)
            cmd_mcp_discover();
        else if (strcmp(cmd, "mcp_status") == 0)
            cmd_mcp_status();
        else if (strcmp(cmd, "mcp_tools") == 0)
            cmd_mcp_tools();
#endif
#ifdef CONFIG_UORB
        else if (strcmp(cmd, "fake_wear") == 0)
            cmd_fake_wear(argc, argv);
#endif
#ifdef CONFIG_AGENT_MAIN_DEBUG_COMMANDS
        else if (strcmp(cmd, "router_status") == 0)
            cmd_router_status();
        else if (strcmp(cmd, "router_set") == 0)
            cmd_router_set(argc, argv);
        else if (strcmp(cmd, "router_dup") == 0)
            cmd_router_dup(argc, argv);
        else if (strcmp(cmd, "router_tier") == 0)
            cmd_router_tier(argc, argv);
        else if (strcmp(cmd, "router_policy") == 0)
            cmd_router_policy(argc, argv);
        else if (strcmp(cmd, "router_model") == 0)
            cmd_router_model(argc, argv);
        else if (strcmp(cmd, "router_profile") == 0)
            cmd_router_profile(argc, argv);
        else if (strcmp(cmd, "router_clear") == 0)
            cmd_router_clear(argc, argv);
#endif
        else if (strcmp(cmd, "restart") == 0)
            cmd_restart();
        else if (agent_command_run(argc, argv) != 0)
            printf("Unknown command: %s (type 'help')\n", cmd);

        pthread_mutex_lock(&g_stdout_lock);
        printf("vela> ");
        fflush(stdout);
        pthread_mutex_unlock(&g_stdout_lock);
    }

    syslog(LOG_INFO, "[%s] CLI thread exiting\n", TAG);
    return NULL;
}

/* ── Init / Start ─────────────────────────────────────────────── */

int nsh_commands_init(void)
{
    syslog(LOG_INFO, "NSH commands registered");
    return OK;
}

int nsh_commands_start(void)
{
    return agent_task_create(cli_thread, "agent_cli", AGENT_CLI_STACK, NULL, AGENT_CLI_PRIO);
}

/* ── Plugin: console channel ──────────────────────────────────── */

static int cli_send(const char* chat_id, const char* text, void* user)
{
    (void)chat_id;
    (void)user;
    pthread_mutex_lock(&g_stdout_lock);
    printf("\n[Agent]: %s\nvela> ", text);
    fflush(stdout);
    pthread_mutex_unlock(&g_stdout_lock);
    syslog(LOG_INFO, "[agent] [Agent]: %s\n", text);
    return 0;
}

static int cli_plugin_init(const agent_host_t* host)
{
    static const agent_channel_t ch = { .name = "cli", .send = cli_send };
    int rc = host->register_channel(&ch);
    return rc != 0 ? rc : nsh_commands_init();
}

static int cli_plugin_start(void)
{
    return nsh_commands_start() == OK ? 0 : -1;
}

AGENT_PLUGIN(cli,
             .order = AGENT_ORDER_CHANNEL,
             .needs = AGENT_NEED_STORAGE,
             .init = cli_plugin_init,
             .start = cli_plugin_start);
