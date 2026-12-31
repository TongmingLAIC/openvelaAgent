#!/usr/bin/env bash
# Build the openvela firmware for goldfish-arm64-v8a-ap from build/openvela and
# stage the quick app demo (demo/agent_ui) into the emulator's /data image.
set -euo pipefail

AGENT_REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
OPENVELA_DIR="$AGENT_REPO/build/openvela"
BOARD_CONFIG="vendor/openvela/boards/vela/configs/goldfish-arm64-v8a-ap"
OUT="cmake_out/vela_goldfish-arm64-v8a-ap"

[ -f "$OPENVELA_DIR/build.sh" ] || {
    echo "[error] $OPENVELA_DIR is not ready; run 'just setup' first" >&2
    exit 1
}

# NuttX only produces .config and the generated Kconfig tree for a fresh output
# directory: .config is rebuilt from the board defconfig only when it is
# missing, and the apps/Kconfig aggregators are written once and never
# refreshed (nuttx_generate_kconfig). Changes made by setup-openvela.sh, be it
# symbol values or whole modules such as frameworks/runtimes, would therefore
# be ignored, so rebuild from scratch whenever the defconfig is newer than the
# last configure.
out="$OPENVELA_DIR/$OUT"
defconfig="$OPENVELA_DIR/$BOARD_CONFIG/defconfig"
if [ -d "$out" ] && [ ! "$defconfig" -ot "$out/CMakeCache.txt" ]; then
    echo "[config] $BOARD_CONFIG/defconfig changed; rebuilding in a clean output directory"
    rm -rf "$out"
fi

cd "$OPENVELA_DIR"
./build.sh "$BOARD_CONFIG/" --cmake -j"$(nproc)"

# gen_images recreates the /data image during the build, so stage after it.
"$AGENT_REPO/scripts/install-quickapp.sh"
