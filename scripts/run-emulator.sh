#!/usr/bin/env bash
# Run the goldfish emulator with the built firmware.
# OPENVELA_DIR defaults to the sibling "openvela" directory.
# SKIN selects a skin directory under prebuilts/emulator/skins; empty uses the
# board default skin and runs headless.
set -euo pipefail

AGENT_REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
OPENVELA_DIR="${OPENVELA_DIR:-$AGENT_REPO/build/openvela}"
OUT="cmake_out/vela_goldfish-arm64-v8a-ap"
SKIN="${SKIN:-}"
SKINS_DIR="$OPENVELA_DIR/prebuilts/emulator/skins"

[ -f "$OPENVELA_DIR/$OUT/nuttx" ] || {
    echo "[error] $OPENVELA_DIR/$OUT/nuttx not found; run 'just build' first" >&2
    exit 1
}

args=(-no-window)
if [ -n "$SKIN" ]; then
    if [ ! -f "$SKINS_DIR/$SKIN/layout" ]; then
        echo "[error] unknown skin '$SKIN'; available skins:" >&2
        find "$SKINS_DIR" -mindepth 1 -maxdepth 1 -type d ! -name '.*' -printf '  %f\n' | sort >&2
        exit 1
    fi
    # The lcd size comes from the skin's layout, and a skin is only visible
    # with a window, so selecting one drops -no-window.
    args=(-skindir "$SKINS_DIR" -skin "$SKIN")
fi

cd "$OPENVELA_DIR"
./emulator.sh "$OUT" "${args[@]}"
