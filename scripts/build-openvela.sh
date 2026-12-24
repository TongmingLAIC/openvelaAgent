#!/usr/bin/env bash
# Build the openvela firmware for goldfish-arm64-v8a-ap.
# OPENVELA_DIR defaults to the sibling "openvela" directory.
set -euo pipefail

AGENT_REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
OPENVELA_DIR="${OPENVELA_DIR:-$AGENT_REPO/build/openvela}"
BOARD_CONFIG="vendor/openvela/boards/vela/configs/goldfish-arm64-v8a-ap"

[ -f "$OPENVELA_DIR/build.sh" ] || {
    echo "[error] $OPENVELA_DIR is not ready; run 'just setup' first" >&2
    exit 1
}

cd "$OPENVELA_DIR"
./build.sh "$BOARD_CONFIG/" --cmake -j"$(nproc)"
