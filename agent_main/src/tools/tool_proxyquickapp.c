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

#include "tools/tool_proxyquickapp.h"
#include "agent_compat.h"
#include "agent_host.h"
#include "agent_plugin.h"
#include "tools/tool_registry.h"

#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "cJSON.h"

#include "agent_device.h"

static const char *TAG = "tool_proxyquickapp";


/* ── Tool execute wrapper ─────────────────────────────────────── */
int tool_launch_quickapp_execute(const char *input_json, char *output, size_t output_size)
{
    syslog(LOG_INFO, "[%s] launch_quickapp_execute\n", TAG);

    const agent_device_ops_t *dev = agent_device();
    if (!dev->app_launch) {
        snprintf(output, output_size, "{\"error\":\"activity manager not supported\"}");
        return ERROR;
    }

    cJSON *root = cJSON_Parse(input_json);
    if (!root) {
        snprintf(output, output_size, "{\"error\":\"invalid JSON\"}");
        return ERROR;
    }

    cJSON *pkg = cJSON_GetObjectItem(root, "package_name");
    if (!pkg || !cJSON_IsString(pkg) || !pkg->valuestring[0]) {
        snprintf(output, output_size, "{\"error\":\"missing package_name\"}");
        cJSON_Delete(root);
        return ERROR;
    }

    const char *test_pkg = pkg->valuestring;
    int ret = dev->app_launch(test_pkg) == 0 ? OK : ERROR;
    syslog(LOG_INFO, "[%s] package_name: %s\n", TAG, test_pkg);

    if (ret == OK) {
        snprintf(output, output_size,
                 "{\"status\":\"launched\",\"package\":\"%s\"}", test_pkg);
    } else {
        snprintf(output, output_size, "{\"error\":\"launch failed\"}");
    }

    cJSON_Delete(root);
    return ret;
}


/* ── Tool exit execute wrapper ────────────────────────────────── */
int tool_exit_quickapp_execute(const char *input_json, char *output, size_t output_size)
{
    (void)input_json;
    syslog(LOG_INFO, "[%s] exit_quickapp_execute\n", TAG);

    const agent_device_ops_t *dev = agent_device();
    if (!dev->app_home) {
        snprintf(output, output_size, "{\"error\":\"activity manager not supported\"}");
        return ERROR;
    }
    int ret = dev->app_home() == 0 ? OK : ERROR;

    if (ret == OK) {
        snprintf(output, output_size, "{\"status\":\"exited\"}");
    } else {
        snprintf(output, output_size, "{\"error\":\"exit failed\"}");
    }

    return ret;
}

/* ══════════════════════════════════════════════════════════════════
 * AppFunction execution via POSIX mqueue
 *
 * Protocol: Agent sends a JSON-RPC request to /appfunc_request,
 * then blocks on /appfunc_response for the result.
 *
 * Request format:
 *   {"jsonrpc":"2.0","method":"appfunction.execute","id":<N>,
 *    "params":{"package":"...","functionId":"...","arguments":{...}}}
 *
 * Response format:
 *   {"jsonrpc":"2.0","id":<N>,"result":{...}}
 *   or {"jsonrpc":"2.0","id":<N>,"error":{"code":-32001,"message":"..."}}
 * ══════════════════════════════════════════════════════════════════ */

#define APPFUNC_MQ_REQUEST   "/appfunc_request"
#define APPFUNC_MQ_RESPONSE  "/appfunc_response"
#define APPFUNC_MQ_MSG_SIZE  4096
#define APPFUNC_MQ_MAX_MSGS  4
#define APPFUNC_TIMEOUT_SEC  15

static int g_appfunc_req_id = 1;

int tool_appfunction_execute(const char *input_json, char *output, size_t output_size)
{
    syslog(LOG_INFO, "[%s] appfunction_execute input: %s\n", TAG, input_json);

    /* ── Parse input ── */
    cJSON *root = cJSON_Parse(input_json);
    if (!root) {
        snprintf(output, output_size, "{\"error\":\"invalid JSON input\"}");
        return -1;
    }

    cJSON *j_pkg = cJSON_GetObjectItem(root, "package");
    cJSON *j_fid = cJSON_GetObjectItem(root, "function_id");
    cJSON *j_args = cJSON_GetObjectItem(root, "arguments");

    if (!j_pkg || !cJSON_IsString(j_pkg) || !j_pkg->valuestring[0]) {
        snprintf(output, output_size, "{\"error\":\"missing 'package'\"}");
        cJSON_Delete(root);
        return -1;
    }
    if (!j_fid || !cJSON_IsString(j_fid) || !j_fid->valuestring[0]) {
        snprintf(output, output_size, "{\"error\":\"missing 'function_id'\"}");
        cJSON_Delete(root);
        return -1;
    }

    const char *package = j_pkg->valuestring;
    const char *function_id = j_fid->valuestring;
    int req_id = g_appfunc_req_id++;

    /* ── Build JSON-RPC request ── */
    cJSON *req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "jsonrpc", "2.0");
    cJSON_AddStringToObject(req, "method", "appfunction.execute");
    cJSON_AddNumberToObject(req, "id", req_id);

    cJSON *params = cJSON_CreateObject();
    cJSON_AddStringToObject(params, "package", package);
    cJSON_AddStringToObject(params, "functionId", function_id);

    /* arguments can be either a JSON object or a JSON string that needs parsing */
    if (j_args && cJSON_IsObject(j_args)) {
        cJSON_AddItemToObject(params, "arguments", cJSON_Duplicate(j_args, 1));
    } else if (j_args && cJSON_IsString(j_args) && j_args->valuestring[0]) {
        /* Parse the JSON string into an object */
        cJSON *parsed_args = cJSON_Parse(j_args->valuestring);
        if (parsed_args) {
            cJSON_AddItemToObject(params, "arguments", parsed_args);
        } else {
            cJSON_AddItemToObject(params, "arguments", cJSON_CreateObject());
            syslog(LOG_WARNING, "[%s] failed to parse arguments string, using empty\n", TAG);
        }
    } else {
        cJSON_AddItemToObject(params, "arguments", cJSON_CreateObject());
    }
    cJSON_AddItemToObject(req, "params", params);

    char *req_str = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    cJSON_Delete(root);

    if (!req_str) {
        snprintf(output, output_size, "{\"error\":\"failed to serialize request\"}");
        return -1;
    }

    syslog(LOG_INFO, "[%s] sending to %s: %s\n", TAG, APPFUNC_MQ_REQUEST, req_str);

    /* ── Send request via mqueue ── */
    struct mq_attr attr = {
        .mq_maxmsg = APPFUNC_MQ_MAX_MSGS,
        .mq_msgsize = APPFUNC_MQ_MSG_SIZE,
    };

    mqd_t mq_req = mq_open(APPFUNC_MQ_REQUEST, O_WRONLY | O_CREAT, 0666, &attr);
    if (mq_req == (mqd_t)-1) {
        syslog(LOG_ERR, "[%s] mq_open(%s) failed: %d\n", TAG, APPFUNC_MQ_REQUEST, errno);
        snprintf(output, output_size,
                 "{\"error\":\"cannot open request queue: %s\"}", strerror(errno));
        free(req_str);
        return -1;
    }

    int send_ret = mq_send(mq_req, req_str, strlen(req_str) + 1, 0);
    mq_close(mq_req);
    free(req_str);

    if (send_ret != 0) {
        syslog(LOG_ERR, "[%s] mq_send failed: %d\n", TAG, errno);
        snprintf(output, output_size,
                 "{\"error\":\"mq_send failed: %s\"}", strerror(errno));
        return -1;
    }

    /* ── Wait for response with timeout ── */
    mqd_t mq_resp = mq_open(APPFUNC_MQ_RESPONSE, O_RDONLY | O_CREAT, 0666, &attr);
    if (mq_resp == (mqd_t)-1) {
        syslog(LOG_ERR, "[%s] mq_open(%s) failed: %d\n", TAG, APPFUNC_MQ_RESPONSE, errno);
        snprintf(output, output_size,
                 "{\"error\":\"cannot open response queue: %s\"}", strerror(errno));
        return -1;
    }

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += APPFUNC_TIMEOUT_SEC;

    char resp_buf[APPFUNC_MQ_MSG_SIZE];
    ssize_t n = mq_timedreceive(mq_resp, resp_buf, sizeof(resp_buf), NULL, &ts);
    mq_close(mq_resp);

    if (n <= 0) {
        if (errno == ETIMEDOUT) {
            syslog(LOG_ERR, "[%s] response timeout (%ds)\n", TAG, APPFUNC_TIMEOUT_SEC);
            snprintf(output, output_size,
                     "{\"error\":\"appfunction timeout after %d seconds\","
                     "\"code\":-32007}", APPFUNC_TIMEOUT_SEC);
        } else {
            syslog(LOG_ERR, "[%s] mq_timedreceive failed: %d\n", TAG, errno);
            snprintf(output, output_size,
                     "{\"error\":\"mq_receive failed: %s\"}", strerror(errno));
        }
        return -1;
    }
    resp_buf[n < (ssize_t)sizeof(resp_buf) ? n : sizeof(resp_buf) - 1] = '\0';

    syslog(LOG_INFO, "[%s] response: %s\n", TAG, resp_buf);

    /* ── Parse response and extract result ── */
    cJSON *resp = cJSON_Parse(resp_buf);
    if (!resp) {
        snprintf(output, output_size, "%s", resp_buf);
        return 0;
    }

    /* Check for error */
    cJSON *j_error = cJSON_GetObjectItem(resp, "error");
    if (j_error && cJSON_IsObject(j_error)) {
        char *err_str = cJSON_PrintUnformatted(j_error);
        snprintf(output, output_size, "%s", err_str ? err_str : "{\"error\":\"unknown\"}");
        free(err_str);
        cJSON_Delete(resp);
        return -1;
    }

    /* Extract result */
    cJSON *j_result = cJSON_GetObjectItem(resp, "result");
    if (j_result) {
        char *result_str = cJSON_PrintUnformatted(j_result);
        snprintf(output, output_size, "%s", result_str ? result_str : "null");
        free(result_str);
    } else {
        /* Fallback: return the whole response */
        snprintf(output, output_size, "%s", resp_buf);
    }

    cJSON_Delete(resp);
    return 0;
}

/* ── Plugin ──────────────────────────────────────────────────── */

static void cmd_launch_app(int argc, char** argv)
{
    if (argc < 2) {
        printf("Usage: launch_app <package_name>\n");
        return;
    }

    char input[256];
    snprintf(input, sizeof(input), "{\"package_name\":\"%s\"}", argv[1]);

    char output[512];
    int ret = tool_launch_quickapp_execute(input, output, sizeof(output));
    printf("Result(%d): %s\n", ret, output);
}

static void cmd_exit_app(int argc, char** argv)
{
    (void)argc;
    (void)argv;
    char output[512];
    int ret = tool_exit_quickapp_execute("{}", output, sizeof(output));
    printf("Result(%d): %s\n", ret, output);
}

static int quickapp_plugin_init(const agent_host_t* host)
{
    int rc = host->register_tool("launch_quickapp", "Launch a QuickApp.",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("package_name", "Package name")
        TOOL_SCHEMA_END_REQUIRED("\"package_name\""),
        tool_launch_quickapp_execute);
    rc |= host->register_tool("exit_quickapp", "Exit QuickApp, back to home.",
                              TOOL_NO_PARAMS, tool_exit_quickapp_execute);
    rc |= host->register_command("launch_app",
        "launch_app <pkg>     - Test launch a QuickApp by package name",
        cmd_launch_app);
    rc |= host->register_command("exit_app",
        "exit_app             - Exit current QuickApp and go home",
        cmd_exit_app);
    return rc;
}

AGENT_PLUGIN(quickapp,
             .order = AGENT_ORDER_TOOLS,
             .init = quickapp_plugin_init);
