############################################################################
# frameworks/agent/LinkeeOS/proto_adapter/Makefile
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

CFLAGS += ${INCDIR_PREFIX}$(APPDIR)/frameworks/agent/LinkeeOS/proto_adapter/include
CFLAGS += ${INCDIR_PREFIX}$(APPDIR)/frameworks/agent/LinkeeOS/proto_adapter/src
CFLAGS += ${INCDIR_PREFIX}$(APPDIR)/netutils/cjson/cJSON
CFLAGS += ${INCDIR_PREFIX}$(APPDIR)/frameworks/agent/agent_os/include

# Facade + registry (always built).
CSRCS += src/proto_adapter.c

ifneq ($(CONFIG_PROTO_ADAPTER_CLIENT),)
CSRCS += src/mcp_adapter.c
CSRCS += src/a2a_adapter.c
endif

ifneq ($(CONFIG_PROTO_ADAPTER_SERVER),)
CSRCS += src/proto_server.c
CSRCS += src/mcp_server_adapter.c
CSRCS += src/mcp_session.c
CSRCS += src/mcp_task.c
CSRCS += src/a2a_server_adapter.c
endif

ifneq ($(CONFIG_PROTO_ADAPTER_TEST),)
PROGNAME  = cmocka_proto_adapter
PRIORITY  = SCHED_PRIORITY_DEFAULT
STACKSIZE = 16384
MODULE    = $(CONFIG_PROTO_ADAPTER_TEST)
MAINSRC   = tests/test_proto_adapter.c
endif

include $(APPDIR)/Application.mk
