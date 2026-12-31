#!/usr/bin/env bash
# Stage demo/agent_ui into the emulator's /data image. Runs after the build.
#
# The board's gen_images step recreates cmake_out/<board>/vela_data.bin (FAT,
# mounted as /data by rc.sysinit) on every build, so the quick app has to be
# copied in afterwards. vapp loads a package from an unpacked directory under
# CONFIG_HAP_APP_PATH/app, and uikit's font manager looks for the fonts named
# by FONT_DEFAULT_*_NAME under $(CONFIG_UIKIT_FONT_LIB_PATH)/font; both are
# rooted at /data on this board:
#
#   /data/app/org.openvela.agentui/   unpacked rpk, manifest.json at the top
#   /data/font/MiSans-*.ttf           MiSans-Regular / MiSans-Demibold
#   /data/agent_main/config/config.json  LLM backend from build/llm.conf, if present
#
# Environment:
#   QUICKAPP_JSC   y: compile *.js to *.jsc with the aiotjsc shipped in the
#                  demo's node_modules and drop the .js files, matching the
#                  layout of pre-installed apps (default y)
#                  n: keep the .js sources
set -euo pipefail

AGENT_REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
OPENVELA_DIR="$AGENT_REPO/build/openvela"
DEMO_DIR="$AGENT_REPO/demo/agent_ui"
IMG="$OPENVELA_DIR/cmake_out/vela_goldfish-arm64-v8a-ap/vela_data.bin"
FONT_DIR="$OPENVELA_DIR/vendor/openvela/boards/vela/resource/font"
JSC_TOOL="$DEMO_DIR/node_modules/@aiot-toolkit/jsc/lib/jsc/linux_aiotjsc"
JSC="${QUICKAPP_JSC:-y}"
# mcopy lives with the build tools that build.sh puts on PATH
export PATH="$OPENVELA_DIR/prebuilts/build-tools/linux-x86_64/bin:$PATH"

[ -f "$IMG" ] || { echo "[error] $IMG not found; run 'just build' first" >&2; exit 1; }

rpk="$(ls "$DEMO_DIR"/dist/*.rpk 2>/dev/null | head -n 1)"
[ -n "$rpk" ] || {
    echo "[error] no .rpk under $DEMO_DIR/dist; run 'npm install && npm run build' there first" >&2
    exit 1
}
pkg="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["package"])' "$DEMO_DIR/src/manifest.json")"

stage="$(mktemp -d)"
trap 'rm -rf "$stage"' EXIT
mkdir -p "$stage/app/$pkg"
unzip -q "$rpk" -d "$stage/app/$pkg"

if [ "$JSC" = y ]; then
    [ -x "$JSC_TOOL" ] || {
        echo "[error] $JSC_TOOL not found; run 'npm install' in $DEMO_DIR or set QUICKAPP_JSC=n" >&2
        exit 1
    }
    "$JSC_TOOL" -ms "$stage/app/$pkg"
    find "$stage/app/$pkg" -name '*.js' -delete
fi

echo "[quickapp] $(basename "$rpk") -> /data/app/$pkg ($([ "$JSC" = y ] && echo jsc || echo js))"
mcopy -i "$IMG" -s "$stage/app" ::/

echo "[quickapp] fonts -> /data/font"
mmd -i "$IMG" ::/font 2>/dev/null || true
mcopy -i "$IMG" "$FONT_DIR/MiSans-Regular.ttf" "$FONT_DIR/MiSans-Demibold.ttf" ::/font/

# LLM credentials: build/llm.conf (provider = <preset>, key = <api key>, see
# scripts/gen-agent-config.py) -> /data/agent_main/config/config.json, the
# file agent_main loads at boot. An existing config in the image is merged so
# settings the agent stored itself survive `just quickapp-install`.
LLM_CONF="$AGENT_REPO/build/llm.conf"
if [ -f "$LLM_CONF" ]; then
    existing=""
    if mdir -i "$IMG" ::/agent_main/config/config.json >/dev/null 2>&1; then
        existing="$stage/existing-config.json"
        mcopy -i "$IMG" ::/agent_main/config/config.json "$existing"
    fi
    python3 "$AGENT_REPO/scripts/gen-agent-config.py" "$LLM_CONF" "$stage/agent-config.json" $existing
    mmd -i "$IMG" ::/agent_main 2>/dev/null || true
    mmd -i "$IMG" ::/agent_main/config 2>/dev/null || true
    mcopy -i "$IMG" "$stage/agent-config.json" ::/agent_main/config/config.json
    echo "[quickapp] llm config -> /data/agent_main/config/config.json"
else
    echo "[quickapp] no build/llm.conf; agent_main starts without an LLM key"
fi
