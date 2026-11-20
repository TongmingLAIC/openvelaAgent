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

#include "channels/debug/cmd_channel.h"
#include "infra/config_store.h"
#ifdef CONFIG_AGENT_MAIN_WEIXIN
#include "ui/qrcode_display.h"
#include "channels/network/weixin_channel.h"
#endif
#include "agent_compat.h"
#include "agent_config.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

void cmd_set_feishu_app(int argc, char** argv)
{
    printf("Feishu channel is disabled in this build.\n");
    return;
}

void cmd_set_feishu_user_token(int argc, char** argv)
{
    printf("Feishu channel is disabled in this build.\n");
    return;
}

void cmd_set_mqtt(int argc, char** argv)
{
    printf("MQTT channel is disabled in this build.\n");
    return;
}


void cmd_set_gateway(int argc, char** argv)
{
    if (argc < 2) {
        printf("Usage: set_gateway <host> [port] [token]\n");
        printf("       set_gateway clear   - Remove gateway config\n");
        printf("  e.g. set_gateway <host> 8080 my-token\n");
        return;
    }

    /* clear subcommand: delete keys and stop node client */
    if (strcmp(argv[1], "clear") == 0) {
        config_del(AGENT_CFG_KEY_GATEWAY_HOST);
        config_del(AGENT_CFG_KEY_GATEWAY_PORT);
        config_del(AGENT_CFG_KEY_GATEWAY_TOKEN);
        printf("Gateway config cleared. Node client stopped.\n");
        return;
    }

    claw_config_set(AGENT_CFG_KEY_GATEWAY_HOST, argv[1]);
    if (argc >= 3)
        claw_config_set(AGENT_CFG_KEY_GATEWAY_PORT, argv[2]);
    if (argc >= 4)
        claw_config_set(AGENT_CFG_KEY_GATEWAY_TOKEN, argv[3]);
    printf("Gateway set to %s:%s%s. Use 'node_start' to connect.\n",
        argv[1], argc >= 3 ? argv[2] : "8080",
        argc >= 4 ? " (token saved)" : "");
}


void cmd_set_weixin_token(int argc, char** argv)
{
#ifndef CONFIG_AGENT_MAIN_WEIXIN
    printf("WeChat channel is disabled in this build.\n");
    return;
#else
    if (argc < 2) {
        printf("Usage: set_weixin_token <bot_token>\n");
        return;
    }
    weixin_channel_set_token(argv[1], 0);
    printf("WeChat bot token saved.\n");
#endif
}

void cmd_weixin_login(void)
{
#ifndef CONFIG_AGENT_MAIN_WEIXIN
    printf("WeChat channel is disabled in this build.\n");
    return;
#else
    char qr_url[512] = "";
    char qrcode_id[128] = "";

    printf("Requesting QR code from iLink Bot API...\n");
    int rc = weixin_channel_login(qr_url, sizeof(qr_url),
        qrcode_id, sizeof(qrcode_id));
    if (rc != 0) {
        printf("Failed to get QR code (rc=%d). Check network.\n", rc);
        return;
    }

    printf("QR URL: %s\n", qr_url);
    claw_show_qrcode(qr_url);
    printf("Scan the QR code with WeChat, then waiting...\n");

    for (int i = 0; i < 60; i++) {
        sleep(2);
        int status = weixin_channel_poll_login(qrcode_id);
        if (status == 1) {
            printf("Login confirmed! Token saved.\n");
            return;
        } else if (status == 2) {
            printf("Scanned, waiting for confirm...\n");
        } else if (status == -3) {
            printf("QR code expired. Run weixin_login again.\n");
            return;
        } else if (status < 0) {
            printf("Poll error (rc=%d).\n", status);
            return;
        }
    }
    printf("Timeout waiting for scan.\n");
#endif
}
