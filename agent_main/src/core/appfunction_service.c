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
 * @file appfunction_service.c
 * @brief Minimal AppFunction Service embedded in the watch_agent process.
 *
 * Architecture:
 *
 *   tool_appfunction_execute()
 *     → mq_send /appfunc_request        (JSON-RPC request)
 *
 *   [this service thread]
 *     ← mq_receive /appfunc_request     (reads request)
 *     → mq_send /appfunc_invoke_{hash}  (forwards to quickapp)
 *     ← mq_receive /appfunc_result_{hash} (reads result)
 *     → mq_send /appfunc_response       (returns to tool)
 *
 *   [quickapp Runtime - AppFunctionHandler::startIPCListener]
 *     ← mq_receive /appfunc_invoke_{hash}
 *     → executes JS handler
 *     → mq_send /appfunc_result_{hash}
 */

#include "core/appfunction_service.h"
#include "agent_host.h"
#include "agent_plugin.h"
#include "tools/appfunction_index.h"
#include "tools/tool_proxyquickapp.h"
#include "tools/tool_registry.h"
#include "agent_compat.h"

#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>

#include "cJSON.h"

static const char *TAG = "appfunc_svc";

/* ── mqueue names and limits ── */
#define APPFUNC_MQ_REQUEST   "/appfunc_request"
#define APPFUNC_MQ_RESPONSE  "/appfunc_response"
#define APPFUNC_MQ_MSG_SIZE  4096
#define APPFUNC_MQ_MAX_MSGS  4
#define APPFUNC_INVOKE_TIMEOUT_SEC 12

static volatile bool s_running = false;
static pthread_t s_thread;

/* ── Simple string hash for mqueue naming ── */
static unsigned int hash_package(const char *s)
{
    unsigned int h = 5381;
    while (*s) {
        h = ((h << 5) + h) + (unsigned char)*s++;
    }
    return h;
}

/* ── Send a JSON-RPC error response back to the tool ── */
static void send_error(int req_id, int code, const char *message)
{
    struct mq_attr attr = {
        .mq_maxmsg = APPFUNC_MQ_MAX_MSGS,
        .mq_msgsize = APPFUNC_MQ_MSG_SIZE,
    };
    mqd_t mq = mq_open(APPFUNC_MQ_RESPONSE, O_WRONLY | O_CREAT, 0666, &attr);
    if (mq == (mqd_t)-1) return;

    char buf[512];
    snprintf(buf, sizeof(buf),
        "{\"jsonrpc\":\"2.0\",\"id\":%d,"
        "\"error\":{\"code\":%d,\"message\":\"%s\"}}",
        req_id, code, message);

    mq_send(mq, buf, strlen(buf) + 1, 0);
    mq_close(mq);
}

/* ── Send a JSON-RPC success response back to the tool ── */
static void send_result(int req_id, const char *result_json)
{
    struct mq_attr attr = {
        .mq_maxmsg = APPFUNC_MQ_MAX_MSGS,
        .mq_msgsize = APPFUNC_MQ_MSG_SIZE,
    };
    mqd_t mq = mq_open(APPFUNC_MQ_RESPONSE, O_WRONLY | O_CREAT, 0666, &attr);
    if (mq == (mqd_t)-1) return;

    char *buf = malloc(APPFUNC_MQ_MSG_SIZE);
    if (!buf) { mq_close(mq); return; }

    snprintf(buf, APPFUNC_MQ_MSG_SIZE,
        "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":%s}",
        req_id, result_json ? result_json : "null");

    mq_send(mq, buf, strlen(buf) + 1, 0);
    free(buf);
    mq_close(mq);
}

/* ── Forward invocation to quickapp and wait for result ── */
static void handle_execute(cJSON *req)
{
    cJSON *j_id = cJSON_GetObjectItem(req, "id");
    int req_id = j_id ? (int)j_id->valuedouble : 0;

    cJSON *params = cJSON_GetObjectItem(req, "params");
    if (!params) {
        send_error(req_id, -32009, "missing params");
        return;
    }

    const char *package = cJSON_GetStringValue(
        cJSON_GetObjectItem(params, "package"));
    const char *function_id = cJSON_GetStringValue(
        cJSON_GetObjectItem(params, "functionId"));
    cJSON *arguments = cJSON_GetObjectItem(params, "arguments");

    if (!package || !function_id) {
        send_error(req_id, -32009, "missing package or functionId");
        return;
    }

    syslog(LOG_INFO, "[%s] execute: %s.%s (req_id=%d)\n",
           TAG, package, function_id, req_id);

    /* Build invoke message for the quickapp process */
    cJSON *invoke = cJSON_CreateObject();
    cJSON_AddNumberToObject(invoke, "req_id", req_id);
    cJSON_AddStringToObject(invoke, "function_id", function_id);

    char *args_str = arguments ? cJSON_PrintUnformatted(arguments) : strdup("{}");
    cJSON_AddStringToObject(invoke, "params_json", args_str);
    free(args_str);

    cJSON_AddStringToObject(invoke, "caller_package", "com.watchagent.agent");
    cJSON_AddStringToObject(invoke, "caller_type", "agent");

    char *invoke_str = cJSON_PrintUnformatted(invoke);
    cJSON_Delete(invoke);

    if (!invoke_str) {
        send_error(req_id, -32099, "serialize failed");
        return;
    }

    /* Open invoke queue for the target package */
    char invoke_qname[64];
    snprintf(invoke_qname, sizeof(invoke_qname),
             "/appfunc_inv_%08x", hash_package(package));

    char result_qname[64];
    snprintf(result_qname, sizeof(result_qname),
             "/appfunc_res_%08x", hash_package(package));

    struct mq_attr attr = {
        .mq_maxmsg = APPFUNC_MQ_MAX_MSGS,
        .mq_msgsize = APPFUNC_MQ_MSG_SIZE,
    };

    /* Send invoke to quickapp */
    mqd_t mq_inv = mq_open(invoke_qname, O_WRONLY | O_CREAT, 0666, &attr);
    if (mq_inv == (mqd_t)-1) {
        syslog(LOG_ERR, "[%s] mq_open(%s) failed: %d\n", TAG, invoke_qname, errno);
        send_error(req_id, -32010, "cannot reach quickapp");
        free(invoke_str);
        return;
    }

    int ret = mq_send(mq_inv, invoke_str, strlen(invoke_str) + 1, 0);
    mq_close(mq_inv);
    free(invoke_str);

    if (ret != 0) {
        syslog(LOG_ERR, "[%s] mq_send to %s failed: %d\n", TAG, invoke_qname, errno);
        send_error(req_id, -32099, "mq_send failed");
        return;
    }

    syslog(LOG_INFO, "[%s] forwarded to %s, waiting on %s\n",
           TAG, invoke_qname, result_qname);

    /* Wait for result from quickapp */
    mqd_t mq_res = mq_open(result_qname, O_RDONLY | O_CREAT, 0666, &attr);
    if (mq_res == (mqd_t)-1) {
        syslog(LOG_ERR, "[%s] mq_open(%s) failed: %d\n", TAG, result_qname, errno);
        send_error(req_id, -32099, "cannot open result queue");
        return;
    }

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += APPFUNC_INVOKE_TIMEOUT_SEC;

    char *res_buf = malloc(APPFUNC_MQ_MSG_SIZE);
    if (!res_buf) {
        mq_close(mq_res);
        send_error(req_id, -32099, "out of memory");
        return;
    }

    ssize_t n;
    for (;;) {
        n = mq_timedreceive(mq_res, res_buf, APPFUNC_MQ_MSG_SIZE, NULL, &ts);
        if (n <= 0) {
            break;
        }
        res_buf[n < (ssize_t)APPFUNC_MQ_MSG_SIZE ? n : APPFUNC_MQ_MSG_SIZE - 1] = '\0';
        /* A result left over from an earlier timed-out call must not be
         * taken as the answer to this one. */
        cJSON *peek = cJSON_Parse(res_buf);
        cJSON *peek_id = peek ? cJSON_GetObjectItem(peek, "req_id") : NULL;
        bool match = !cJSON_IsNumber(peek_id) || (int)peek_id->valuedouble == req_id;
        cJSON_Delete(peek);
        if (match) {
            break;
        }
        syslog(LOG_WARNING, "[%s] drop stale result for req_id=%d\n", TAG,
               cJSON_IsNumber(peek_id) ? (int)peek_id->valuedouble : -1);
    }
    mq_close(mq_res);

    if (n <= 0) {
        free(res_buf);
        if (errno == ETIMEDOUT) {
            syslog(LOG_ERR, "[%s] timeout waiting for %s\n", TAG, result_qname);
            send_error(req_id, -32007, "quickapp execution timeout");
        } else {
            syslog(LOG_ERR, "[%s] mq_receive from %s failed: %d\n",
                   TAG, result_qname, errno);
            send_error(req_id, -32099, "mq_receive failed");
        }
        return;
    }
    res_buf[n < (ssize_t)APPFUNC_MQ_MSG_SIZE ? n : APPFUNC_MQ_MSG_SIZE - 1] = '\0';

    syslog(LOG_INFO, "[%s] result from quickapp: %.128s\n", TAG, res_buf);

    /* Parse quickapp result: { req_id, code, data } */
    cJSON *res_json = cJSON_Parse(res_buf);
    free(res_buf);

    if (!res_json) {
        send_error(req_id, -32099, "invalid result from quickapp");
        return;
    }

    int code = 0;
    cJSON *j_code = cJSON_GetObjectItem(res_json, "code");
    if (j_code) code = (int)j_code->valuedouble;

    cJSON *j_data = cJSON_GetObjectItem(res_json, "data");
    char *data_str = NULL;

    if (j_data) {
        if (cJSON_IsString(j_data)) {
            /* data is already a JSON string value - wrap it for send_result */
            data_str = cJSON_PrintUnformatted(j_data);
        } else {
            /* data is an object/array - serialize it */
            data_str = cJSON_PrintUnformatted(j_data);
        }
    }

    if (code == 0) {
        send_result(req_id, data_str ? data_str : "null");
    } else {
        /* Forward the error as-is */
        const char *err_msg = data_str ? data_str : "\"execution error\"";
        send_error(req_id, code, err_msg);
    }

    if (data_str) free(data_str);
    cJSON_Delete(res_json);
}

/* ── Service thread main loop ── */
static void *appfunction_service_thread(void *arg)
{
    (void)arg;
    syslog(LOG_INFO, "[%s] AppFunction service thread started\n", TAG);

    struct mq_attr attr = {
        .mq_maxmsg = APPFUNC_MQ_MAX_MSGS,
        .mq_msgsize = APPFUNC_MQ_MSG_SIZE,
    };
    mqd_t mq = mq_open(APPFUNC_MQ_REQUEST, O_RDONLY | O_CREAT, 0666, &attr);
    if (mq == (mqd_t)-1) {
        syslog(LOG_ERR, "[%s] mq_open(%s) failed: %d\n",
               TAG, APPFUNC_MQ_REQUEST, errno);
        return NULL;
    }

    char *buf = malloc(APPFUNC_MQ_MSG_SIZE);
    if (!buf) {
        mq_close(mq);
        return NULL;
    }

    while (s_running) {
        /* Use timedreceive so we can check s_running periodically */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 1;

        ssize_t n = mq_timedreceive(mq, buf, APPFUNC_MQ_MSG_SIZE, NULL, &ts);
        if (n <= 0) {
            if (errno == ETIMEDOUT || errno == EINTR)
                continue;
            syslog(LOG_ERR, "[%s] mq_receive failed: %d\n", TAG, errno);
            break;
        }
        buf[n < (ssize_t)APPFUNC_MQ_MSG_SIZE ? n : APPFUNC_MQ_MSG_SIZE - 1] = '\0';

        syslog(LOG_INFO, "[%s] request: %.128s\n", TAG, buf);

        cJSON *req = cJSON_Parse(buf);
        if (!req) {
            syslog(LOG_WARNING, "[%s] invalid JSON request\n", TAG);
            continue;
        }

        const char *method = cJSON_GetStringValue(
            cJSON_GetObjectItem(req, "method"));

        if (method && strcmp(method, "appfunction.execute") == 0) {
            handle_execute(req);
        } else {
            syslog(LOG_WARNING, "[%s] unknown method: %s\n",
                   TAG, method ? method : "(null)");
            cJSON *j_id = cJSON_GetObjectItem(req, "id");
            int rid = j_id ? (int)j_id->valuedouble : 0;
            send_error(rid, -32601, "method not found");
        }

        cJSON_Delete(req);
    }

    free(buf);
    mq_close(mq);
    syslog(LOG_INFO, "[%s] AppFunction service thread exiting\n", TAG);
    return NULL;
}

/* ── Public API ── */

int appfunction_service_init(void)
{
    syslog(LOG_INFO, "[%s] init\n", TAG);
    return 0;
}

int appfunction_service_start(void)
{
    if (s_running) return 0;
    s_running = true;

    pthread_attr_t tattr;
    pthread_attr_init(&tattr);
    pthread_attr_setstacksize(&tattr, 8192);

    int ret = pthread_create(&s_thread, &tattr,
                             appfunction_service_thread, NULL);
    pthread_attr_destroy(&tattr);

    if (ret != 0) {
        syslog(LOG_ERR, "[%s] failed to create thread: %d\n", TAG, ret);
        s_running = false;
        return -1;
    }

    syslog(LOG_INFO, "[%s] started\n", TAG);
    return 0;
}

void appfunction_service_stop(void)
{
    if (!s_running) return;
    s_running = false;
    pthread_join(s_thread, NULL);
    syslog(LOG_INFO, "[%s] stopped\n", TAG);
}

/* ── Plugin ──────────────────────────────────────────────────── */

static int appfunction_plugin_init(const agent_host_t* host)
{
    int rc = host->register_tool("call_appfunction",
        "Execute an AppFunction registered by a QuickApp. "
        "AppFunctions are tools exposed by quick apps for AI agents to call. "
        "Use this when you need to invoke a specific function in a quick app, "
        "such as creating a note, querying data, or performing an action. "
        "The function_id and arguments must match the AppFunction schema "
        "declared in the target app's manifest.",
        TOOL_SCHEMA_BEGIN()
            TOOL_PARAM_STR("package",
                "Target QuickApp package name, e.g. 'com.example.notes'") ","
            TOOL_PARAM_STR("function_id",
                "The AppFunction ID to call, e.g. 'createNote'") ","
            TOOL_PARAM_STR("arguments",
                "JSON string of function arguments, e.g. "
                "'{\"title\":\"Shopping list\",\"content\":\"eggs, milk\"}'")
        TOOL_SCHEMA_END_REQUIRED("\"package\",\"function_id\""),
        tool_appfunction_execute);
    if (rc != 0) {
        return rc;
    }

    /* Each indexed AppFunction becomes a tool of its own. */
    int af_count = appfunction_index_load();
    syslog(LOG_INFO, "[%s] AppFunction index: %d functions loaded\n",
           TAG, af_count);

    return appfunction_service_init() == OK ? 0 : -1;
}

static int appfunction_plugin_start(void)
{
    return appfunction_service_start() == OK ? 0 : -1;
}

AGENT_PLUGIN(appfunction,
             .order = AGENT_ORDER_SERVICE,
             .init = appfunction_plugin_init,
             .start = appfunction_plugin_start,
             .stop = appfunction_service_stop);
