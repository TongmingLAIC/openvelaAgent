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

#include "agent_compat.h"
#include <stddef.h>

/**
 * Execute generate_card tool.
 *
 * Input params (JSON):
 *   card_type  (string) — weather / flight / schedule / stock / aigc
 *   card_data  (string) — structured JSON string (known types) or
 *                          free-form text (aigc type)
 *
 * Output (JSON):
 *   use_card   (bool)   — always true on success
 *   card_type  (string) — echoed back
 *   card_data  (string) — echoed back
 */
int tool_generate_card_execute(const char *input_json, char *output,
                               size_t output_size);
