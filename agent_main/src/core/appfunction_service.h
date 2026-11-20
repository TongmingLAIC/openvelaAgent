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
 * @file appfunction_service.h
 * @brief Minimal AppFunction Service running inside the watch_agent process.
 *
 * Listens on /appfunc_request for JSON-RPC requests from the
 * call_appfunction tool, forwards them to the target quickapp
 * process via /appfunc_invoke_{hash}, and relays results back
 * to /appfunc_response.
 */

#ifndef APPFUNCTION_SERVICE_H
#define APPFUNCTION_SERVICE_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialize the AppFunction service (call once at startup).
 * @return 0 on success
 */
int appfunction_service_init(void);

/**
 * Start the service listener thread.
 * @return 0 on success
 */
int appfunction_service_start(void);

/**
 * Stop the service listener thread.
 */
void appfunction_service_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* APPFUNCTION_SERVICE_H */
