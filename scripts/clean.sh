#!/usr/bin/env bash
# Remove generated content under build/.
#   clean      build outputs only (am, pa-freertos, lr-freertos, cmake_out);
#              keeps the openvela tree and build/deps for a fast rebuild
#   distclean  the whole build/ directory
set -euo pipefail

AGENT_REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
[ -f "$AGENT_REPO/justfile" ] || {
    echo "[error] cannot locate repository root: $AGENT_REPO" >&2
    exit 1
}
BUILD_DIR="$AGENT_REPO/build"
OPENVELA_DIR="$BUILD_DIR/openvela"

[ $# -eq 1 ] || { echo "usage: $0 clean|distclean" >&2; exit 1; }

case "$1" in
    clean)
        rm -rf "$BUILD_DIR/am" "$BUILD_DIR/pa-freertos" "$BUILD_DIR/lr-freertos" \
               "$OPENVELA_DIR/cmake_out"
        echo "[clean] removed build outputs under $BUILD_DIR"
        ;;
    distclean)
        rm -rf "$BUILD_DIR"
        echo "[distclean] removed $BUILD_DIR"
        ;;
    *)
        echo "usage: $0 clean|distclean" >&2
        exit 1
        ;;
esac
