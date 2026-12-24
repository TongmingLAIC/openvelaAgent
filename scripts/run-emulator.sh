#!/usr/bin/env bash
# Run the goldfish emulator with the built firmware.
# OPENVELA_DIR defaults to the sibling "openvela" directory.
set -euo pipefail

AGENT_REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
OPENVELA_DIR="${OPENVELA_DIR:-$AGENT_REPO/build/openvela}"
OUT="cmake_out/vela_goldfish-arm64-v8a-ap"

[ -f "$OPENVELA_DIR/$OUT/nuttx" ] || {
    echo "[error] $OPENVELA_DIR/$OUT/nuttx not found; run 'just build' first" >&2
    exit 1
}

cd "$OPENVELA_DIR"
./emulator.sh "$OUT" -no-window
