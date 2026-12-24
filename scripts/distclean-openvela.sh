#!/usr/bin/env bash
# Remove repo-local generated content: openvela tree, cloned deps, build dirs.
# Refuses to remove an openvela tree outside build/ (OPENVELA_DIR override).
set -euo pipefail

AGENT_REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
OPENVELA_DIR="${OPENVELA_DIR:-$AGENT_REPO/build/openvela}"

rm -rf "$AGENT_REPO/build/deps" \
       "$AGENT_REPO/build/am" \
       "$AGENT_REPO/build/pa-freertos" \
       "$AGENT_REPO/build/lr-freertos"

case "$OPENVELA_DIR/" in
    "$AGENT_REPO/build/"*)
        echo "[distclean] removing $OPENVELA_DIR"
        rm -rf "$OPENVELA_DIR"
        ;;
    *)
        echo "[distclean] refusing to remove non-repo tree: $OPENVELA_DIR" >&2
        echo "[distclean] remove it manually if intended" >&2
        exit 1
        ;;
esac

rmdir "$AGENT_REPO/build" 2>/dev/null || true
