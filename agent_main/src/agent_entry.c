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

/* NSH entry. The build aliases main to <PROGNAME>_main in this file, so
 * the command name follows CONFIG_AGENT_MAIN_PROGNAME. */

#ifndef __NuttX__
#include <syslog.h>
#endif

int ai_agent_main(int argc, char* argv[]);

int main(int argc, char* argv[])
{
#ifndef __NuttX__
    /* Hosts send syslog to a daemon; mirror it to stderr as NuttX does
     * with its console. */
    openlog("agent_main", LOG_PERROR, LOG_USER);
#endif
    return ai_agent_main(argc, argv);
}
