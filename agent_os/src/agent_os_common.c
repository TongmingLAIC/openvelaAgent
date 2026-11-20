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


/* Backend-independent pieces of the OSAL. */

#include "agent_os/agent_os.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

char* agent_os_strcasestr(const char* haystack, const char* needle)
{
    if (!haystack || !needle) {
        return NULL;
    }
    size_t n = strlen(needle);
    if (n == 0) {
        return (char*)haystack;
    }
    for (const char* p = haystack; *p; p++) {
        size_t i = 0;
        while (i < n && p[i]
               && tolower((unsigned char)p[i])
                      == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == n) {
            return (char*)p;
        }
    }
    return NULL;
}

static agent_os_log_fn s_log_hook;

void agent_os_set_log_hook(agent_os_log_fn fn)
{
    s_log_hook = fn;
}

void agent_os_log(int prio, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (s_log_hook) {
        s_log_hook(prio, fmt, ap);
    } else {
        vprintf(fmt, ap);
    }
    va_end(ap);
}
