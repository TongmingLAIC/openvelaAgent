############################################################################
# frameworks/agent/LinkeeOS/llm_route/Makefile
#
# Copyright (C) 2026 Xiaomi Corporation
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
############################################################################

include $(APPDIR)/Make.defs

CFLAGS += ${INCDIR_PREFIX}$(APPDIR)/frameworks/agent/LinkeeOS/llm_route/include
CFLAGS += ${INCDIR_PREFIX}$(APPDIR)/frameworks/agent/LinkeeOS/llm_route/src
CFLAGS += ${INCDIR_PREFIX}$(APPDIR)/netutils/cjson/cJSON
CFLAGS += ${INCDIR_PREFIX}$(APPDIR)/frameworks/agent/agent_os/include

CSRCS += src/llm_route.c
CSRCS += src/llm_router_core.c
CSRCS += src/llm_parse.c
CSRCS += src/llm_route_policy.c

ifneq ($(CONFIG_LLM_ROUTE_TEST),)
PROGNAME  = cmocka_llm_route
PRIORITY  = SCHED_PRIORITY_DEFAULT
STACKSIZE = 16384
MODULE    = $(CONFIG_LLM_ROUTE_TEST)
MAINSRC   = tests/test_llm_route.c
endif

include $(APPDIR)/Application.mk
