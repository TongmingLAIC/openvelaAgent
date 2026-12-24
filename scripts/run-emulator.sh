#!/usr/bin/env bash
# Run the goldfish emulator with the built firmware.
# OPENVELA_DIR  defaults to the sibling "openvela" directory
# WITH_WINDOW   y: open a window with the xiaomi_watch_s1 skin (466x466, round)
#               n: run headless (-no-window) with the board default skin
set -euo pipefail

AGENT_REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
OPENVELA_DIR="${OPENVELA_DIR:-$AGENT_REPO/build/openvela}"
OUT="cmake_out/vela_goldfish-arm64-v8a-ap"
WITH_WINDOW="${WITH_WINDOW:-n}"
SKINS_DIR="$OPENVELA_DIR/prebuilts/emulator/skins"
cfg="$OPENVELA_DIR/$OUT/config.ini"

[ -f "$OPENVELA_DIR/$OUT/nuttx" ] || {
    echo "[error] $OPENVELA_DIR/$OUT/nuttx not found; run 'just build' first" >&2
    exit 1
}

[ -f "$cfg.board" ] || cp "$cfg" "$cfg.board"
if [ -n "$(tail -c1 "$cfg")" ]; then echo >> "$cfg"; fi   # generated file lacks a newline
set_cfg() {  # key value
    if grep -q "^$1 = " "$cfg"; then
        sed -i "s|^$1 = .*|$1 = $2|" "$cfg"
    else
        echo "$1 = $2" >> "$cfg"
    fi
}

args=()
case "$WITH_WINDOW" in
    y)
        set_cfg skin.name xiaomi_watch_s1
        set_cfg skin.path "$SKINS_DIR/xiaomi_watch_s1"
        set_cfg hw.lcd.width 466
        set_cfg hw.lcd.height 466
        ;;
    n)
        cp "$cfg.board" "$cfg"
        args=(-no-window)
        ;;
    *)
        echo "[error] WITH_WINDOW must be y or n, got '$WITH_WINDOW'" >&2
        exit 1
        ;;
esac

cd "$OPENVELA_DIR"
./emulator.sh "$OUT" "${args[@]}"
