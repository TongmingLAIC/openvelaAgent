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

# Build the routing evaluation harness for the host (Linux).
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
AGENT="$(cd "$HERE/../../.." && pwd)"
ROOT="$(cd "$AGENT/../.." && pwd)"
CJ="${CJSON_DIR:-$ROOT/apps/netutils/cjson/cJSON}"
OUT="${1:-$HERE/build}"
mkdir -p "$OUT"
gcc -std=gnu11 -O1 -g -Wall -Werror -Wno-unused-parameter \
  -I"$AGENT/LinkeeOS/llm_route/include" -I"$AGENT/agent_os/include" -I"$CJ" \
  "$HERE/eval.c" "$AGENT"/LinkeeOS/llm_route/src/*.c \
  "$AGENT/agent_os/src/agent_os_common.c" "$AGENT/agent_os/src/agent_os_posix.c" \
  "$CJ/cJSON.c" -lpthread -lm -o "$OUT/llm_route_eval"
echo "$OUT/llm_route_eval"
