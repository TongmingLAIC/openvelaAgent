#!/usr/bin/env bash
# Build agent_main for the host (Linux). cJSON/mbedTLS always come from the
# open-vela tree, or from the open-vela repositories when the tree is absent.
set -euo pipefail

AGENT_REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
OPENVELA_DIR="${OPENVELA_DIR:-$AGENT_REPO/build/openvela}"
DEPS="$AGENT_REPO/build/deps"
BRANCH="${BRANCH:-dev}"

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

mbedtls="$OPENVELA_DIR/apps/crypto/mbedtls/mbedtls"
if [ ! -f "$mbedtls/CMakeLists.txt" ]; then
    mbedtls="$DEPS/mbedtls"
    if [ ! -d "$mbedtls/.git" ]; then
        echo "[deps] clone open-vela mbedTLS ($BRANCH)"
        mkdir -p "$DEPS"
        git clone --depth 1 --branch "$BRANCH" \
            https://github.com/open-vela/apps_crypto_mbedtls.git "$mbedtls"
        if [ -f "$mbedtls/.gitmodules" ]; then
            git -C "$mbedtls" submodule update --init --depth 1
        fi
    fi
fi

cmake -S "$AGENT_REPO/agent_main" -B "$AGENT_REPO/build/am" \
      -DAGENT_MAIN_CJSON_DIR="$cjson" \
      -DAGENT_MAIN_MBEDTLS_DIR="$mbedtls" "$@"
cmake --build "$AGENT_REPO/build/am" -j"$(nproc)"
