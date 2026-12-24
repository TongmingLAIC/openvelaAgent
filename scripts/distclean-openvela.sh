#!/usr/bin/env bash
# Remove the repo-local openvela tree created by setup.
# Refuses to remove a tree outside build/ (e.g. an OPENVELA_DIR override).
set -euo pipefail

AGENT_REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
OPENVELA_DIR="${OPENVELA_DIR:-$AGENT_REPO/build/openvela}"

case "$OPENVELA_DIR/" in
    "$AGENT_REPO/build/"*)
        echo "[distclean] removing $OPENVELA_DIR"
        rm -rf "$OPENVELA_DIR"
        rmdir "$AGENT_REPO/build" 2>/dev/null || true
        ;;
    *)
        echo "[distclean] refusing to remove non-repo tree: $OPENVELA_DIR" >&2
        echo "[distclean] remove it manually if intended" >&2
        exit 1
        ;;
esac
