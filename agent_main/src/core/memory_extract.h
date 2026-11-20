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

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Asynchronously extract memorable facts from a conversation turn
 * and merge them into long-term memory (MEMORY.md).
 *
 * This function spawns a detached thread so the caller (agent_loop)
 * returns to the user immediately.  The LLM call for extraction
 * happens entirely in the background.
 *
 * @param user_msg   The user's message (copied internally).
 * @param assistant_msg  The assistant's reply (copied internally).
 * @return OK if the background task was launched, ERROR otherwise.
 */
int memory_extract_async(const char* user_msg, const char* assistant_msg);

#ifdef __cplusplus
}
#endif
