#!/bin/bash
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

# Build and run the agent component tests on the FreeRTOS POSIX simulator.
# Usage: FREERTOS_KERNEL=/path/to/FreeRTOS-Kernel ./build.sh [out_dir]
# EXTRA_CFLAGS adds component options, e.g. -DCONFIG_LLM_ROUTE_WORKER_POOL.
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
AGENT="$(cd "$HERE/../../.." && pwd)"
ROOT="$(cd "$AGENT/../.." && pwd)"
K="${FREERTOS_KERNEL:?set FREERTOS_KERNEL to a FreeRTOS-Kernel checkout}"
OUT="${1:-/tmp/agent_freertos_sim}"
CJ="$ROOT/apps/netutils/cjson/cJSON"
CM="$ROOT/apps/testing/cmocka/cmocka"
mkdir -p "$OUT"

CFLAGS="-std=gnu11 -g -O1 -Wall -Werror -Wno-unused-parameter ${EXTRA_CFLAGS:-} \
  -DAGENT_OS_FREERTOS -DAGENT_OS_BSD_SOCKETS -DCONFIG_PROTO_ADAPTER_SERVER \
  -I$HERE -I$K/include -I$K/portable/ThirdParty/GCC/Posix \
  -I$K/portable/ThirdParty/GCC/Posix/utils -I$AGENT/agent_os/include \
  -I$CJ -I$CM/include"
KSRC="$K/tasks.c $K/queue.c $K/list.c $K/timers.c $K/event_groups.c \
  $K/portable/MemMang/heap_3.c $K/portable/ThirdParty/GCC/Posix/port.c \
  $K/portable/ThirdParty/GCC/Posix/utils/wait_for_event.c"

cc() { gcc $CFLAGS "$@"; }
objs=()
for f in $KSRC; do o="$OUT/k_$(basename "$f" .c).o"; gcc -std=gnu11 -g -O1 \
  -I$HERE -I$K/include -I$K/portable/ThirdParty/GCC/Posix \
  -I$K/portable/ThirdParty/GCC/Posix/utils -c "$f" -o "$o"; objs+=("$o"); done
# cmocka is third-party host code: its own feature macros, no -Werror.
gcc -std=gnu11 -g -O1 -DHAVE_SIGNAL_H -DHAVE_INTTYPES_H -DHAVE_STDINT_H \
  -DHAVE_STRINGS_H -DHAVE_UNISTD_H -DHAVE_SETJMP_H -DHAVE_STDARG_H \
  -DHAVE_MALLOC_H -DHAVE_SIGLONGJMP -DHAVE_CLOCK_GETTIME \
  -DHAVE_STRUCT_TIMESPEC -DHAVE_GCC_THREAD_LOCAL_STORAGE -I"$CM/include" \
  -c "$CM/src/cmocka.c" -o "$OUT/cmocka.o"
objs+=("$OUT/cmocka.o")
for f in "$AGENT"/agent_os/src/agent_os_common.c \
         "$AGENT"/agent_os/src/agent_os_freertos.c "$CJ/cJSON.c" \
         "$HERE/main.c"; do
  o="$OUT/$(basename "$f" .c).o"; cc -c "$f" -o "$o"; objs+=("$o"); done
for f in "$AGENT"/LinkeeOS/llm_route/src/*.c; do o="$OUT/lr_$(basename "$f" .c).o"
  cc -I"$AGENT/LinkeeOS/llm_route/include" -I"$AGENT/LinkeeOS/llm_route/src" -c "$f" -o "$o"
  objs+=("$o"); done
for f in "$AGENT"/LinkeeOS/proto_adapter/src/*.c; do o="$OUT/pa_$(basename "$f" .c).o"
  cc -I"$AGENT/LinkeeOS/proto_adapter/include" -I"$AGENT/LinkeeOS/proto_adapter/src" -c "$f" -o "$o"
  objs+=("$o"); done
cc -I"$AGENT/LinkeeOS/llm_route/include" -I"$AGENT/LinkeeOS/llm_route/src" \
  -Dmain=llm_route_test_main -c "$AGENT/LinkeeOS/llm_route/tests/test_llm_route.c" \
  -o "$OUT/t_llm.o"
cc -I"$AGENT/LinkeeOS/proto_adapter/include" -I"$AGENT/LinkeeOS/proto_adapter/src" \
  -Dmain=proto_adapter_test_main \
  -c "$AGENT/LinkeeOS/proto_adapter/tests/test_proto_adapter.c" -o "$OUT/t_proto.o"
gcc "${objs[@]}" "$OUT/t_llm.o" "$OUT/t_proto.o" -lpthread -o "$OUT/agent_tests"

# The sim must not see pthread symbols from the components: everything
# above the kernel goes through agent_os_freertos.c.
if nm "$OUT"/lr_*.o "$OUT"/pa_*.o "$OUT"/agent_os_*.o | grep -E " U (pthread_|sem_)"; then
  echo "component objects reference POSIX threads" >&2; exit 2
fi
"$OUT/agent_tests"
