#!/usr/bin/env bash
# Build proto_adapter with the FreeRTOS backend. cJSON comes from the open-vela
# tree or the open-vela repository, the FreeRTOS kernel is the only external
# dependency.
set -euo pipefail

AGENT_REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
OPENVELA_DIR="${OPENVELA_DIR:-$AGENT_REPO/build/openvela}"
DEPS="$AGENT_REPO/build/deps"
BRANCH="${BRANCH:-dev}"
FREERTOS_REF="${FREERTOS_REF:-V11.3.3}"

cjson="$OPENVELA_DIR/apps/netutils/cjson/cJSON"
if [ ! -f "$cjson/cJSON.c" ]; then
    cjson="$DEPS/cJSON"
    if [ ! -d "$cjson/.git" ]; then
        echo "[deps] clone open-vela cJSON ($BRANCH)"
        mkdir -p "$DEPS"
        git clone --depth 1 --branch "$BRANCH" \
            https://github.com/open-vela/apps_netutils_cjson_cJSON.git "$cjson"
    fi
fi

kernel="$DEPS/FreeRTOS-Kernel"
if [ ! -d "$kernel/.git" ]; then
    echo "[deps] clone FreeRTOS-Kernel $FREERTOS_REF"
    mkdir -p "$DEPS"
    git clone --depth 1 --branch "$FREERTOS_REF" https://github.com/FreeRTOS/FreeRTOS-Kernel.git "$kernel"
fi

includes="$kernel/include;$kernel/portable/ThirdParty/GCC/Posix;$AGENT_REPO/agent_os/tests/freertos_sim"
cmake -S "$AGENT_REPO/LinkeeOS/proto_adapter" -B "$AGENT_REPO/build/pa-freertos" \
      -DPROTO_ADAPTER_CJSON_DIR="$cjson" \
      -DPROTO_ADAPTER_OS=freertos \
      -DPROTO_ADAPTER_FREERTOS_INCLUDES="$includes" \
      -DPROTO_ADAPTER_EXTRA_DEFINITIONS="AGENT_OS_BSD_SOCKETS" "$@"
cmake --build "$AGENT_REPO/build/pa-freertos" -j"$(nproc)"
