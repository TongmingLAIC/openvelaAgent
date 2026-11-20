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

#pragma once

/* HTTP(S) transports injected into llm_route and proto_adapter, built on
 * the existing vela_tls connection code and http_proxy CONNECT tunnel. */

#include "llm_route/llm_route_types.h"
#include "proto_adapter/proto_adapter.h"

#ifdef __cplusplus
extern "C" {
#endif

const llm_transport_t*   agent_llm_transport(void);
const proto_transport_t* agent_proto_transport(void);

/* Initialize the proto_adapter client once (shared by MCP users).
 * Returns 0 on success. */
int agent_proto_client_init(void);

#ifdef __cplusplus
}
#endif
