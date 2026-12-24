#!/usr/bin/env bash
# Clone the openvela tree, link frameworks/agent to this repository,
# and enable the agent in the board defconfig.
#
# Environment:
#   OPENVELA_DIR   target openvela tree (default: sibling "openvela" directory)
#   BRANCH         openvela branch (default: dev)
set -euo pipefail

AGENT_REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
OPENVELA_DIR="${OPENVELA_DIR:-$AGENT_REPO/build/openvela}"
BRANCH="${BRANCH:-dev}"
BOARD_CONFIG="vendor/openvela/boards/vela/configs/goldfish-arm64-v8a-ap"

clone() {
    local url="$1" path="$2" branch="$3"
    if [ -e "$OPENVELA_DIR/$path/.git" ]; then
        echo "[skip] $path"
        return
    fi
    echo "[clone] $path"
    mkdir -p "$OPENVELA_DIR/$(dirname "$path")"
    git clone --depth 1 --branch "$branch" "$url" "$OPENVELA_DIR/$path"
}

# ── top-level projects ───────────────────────────────────────────────────────
clone https://github.com/open-vela/nuttx        nuttx        "$BRANCH"
clone https://github.com/open-vela/nuttx-apps   apps         "$BRANCH"
clone https://github.com/open-vela/frameworks   frameworks   "$BRANCH"
clone https://github.com/open-vela/external     external     "$BRANCH"
clone https://github.com/open-vela/vendor       vendor       "$BRANCH"
clone https://github.com/open-vela/build        build        "$BRANCH"

# ── nuttx nested projects used by this config ────────────────────────────────
clone https://github.com/open-vela/nuttx_fs_fatfs                 nuttx/fs/fatfs/fatfs               "$BRANCH"
clone https://github.com/open-vela/nuttx_fs_littlefs_littlefs     nuttx/fs/littlefs/littlefs         "$BRANCH"
clone https://github.com/open-vela/nuttx_openamp_libmetal         nuttx/openamp/libmetal             "$BRANCH"
clone https://github.com/open-vela/nuttx_openamp_open-amp         nuttx/openamp/open-amp             "$BRANCH"
clone https://github.com/open-vela/nuttx_libs_libxx_libcxx        nuttx/libs/libxx/libcxx/libcxx     "$BRANCH"
clone https://github.com/open-vela/nuttx_libs_libxx_libcxxabi     nuttx/libs/libxx/libcxxabi/libcxxabi "$BRANCH"
clone https://github.com/open-vela/nuttx_libs_libc_fdt_dtc        nuttx/libs/libc/fdt/dtc            "$BRANCH"
clone https://github.com/open-vela/nuttx_libs_libc_gnssutils_minmea nuttx/libs/libc/gnssutils/minmea  "$BRANCH"

# ── apps nested projects ─────────────────────────────────────────────────────
clone https://github.com/open-vela/apps_crypto_mbedtls       apps/crypto/mbedtls/mbedtls "$BRANCH"
clone https://github.com/open-vela/apps_crypto_libsodium    apps/crypto/libsodium/libsodium "$BRANCH"
clone https://github.com/open-vela/apps_graphics_lvgl        apps/graphics/lvgl/lvgl     "$BRANCH"
clone https://github.com/open-vela/apps_netutils_cjson_cJSON apps/netutils/cjson/cJSON   "$BRANCH"
clone https://github.com/open-vela/apps_system_zlib          apps/system/zlib/zlib       "$BRANCH"
clone https://github.com/open-vela/apps_system_libuv         apps/system/libuv/libuv     "$BRANCH"
clone https://github.com/open-vela/apps_system_adb_microADB  apps/system/adb/microADB    "$BRANCH"

# ── frameworks nested projects (parents before children) ─────────────────────
clone https://github.com/open-vela/frameworks_system         frameworks/system         "$BRANCH"
clone https://github.com/open-vela/frameworks_system_topics  frameworks/system/topics  "$BRANCH"
clone https://github.com/open-vela/frameworks_system_vibrator frameworks/system/vibrator "$BRANCH"
clone https://github.com/open-vela/frameworks_multimedia     frameworks/multimedia     "$BRANCH"
clone https://github.com/open-vela/frameworks_multimedia_media frameworks/multimedia/media "$BRANCH"
clone https://github.com/open-vela/frameworks_security       frameworks/security       "$BRANCH"
clone https://github.com/open-vela/frameworks_graphics       frameworks/graphics       "$BRANCH"
clone https://github.com/open-vela/frameworks_graphics_uikit  frameworks/graphics/uikit "$BRANCH"
clone https://github.com/open-vela/frameworks_system_binder   frameworks/system/binder  "$BRANCH"
clone https://github.com/open-vela/frameworks_system_utils    frameworks/system/utils   "$BRANCH"
clone https://github.com/open-vela/frameworks_system_utils_uv frameworks/system/utils/uv "$BRANCH"

# ── external nested projects (only the ones linked into the firmware) ────────
clone https://github.com/open-vela/external_curl                        external/curl/curl                          "$BRANCH"
clone https://github.com/open-vela/external_freetype                    external/freetype/freetype                  "$BRANCH"
clone https://github.com/open-vela/external_googletest                  external/googletest/googletest              "$BRANCH"
clone https://github.com/open-vela/external_libjpeg-turbo               external/libjpeg-turbo/libjpeg-turbo        "$BRANCH"
clone https://github.com/open-vela/external_libpng                      external/libpng/libpng                      "$BRANCH"
clone https://github.com/open-vela/external_unqlite                     external/unqlite/unqlite                    "$BRANCH"
clone https://github.com/open-vela/external_android_frameworks_native   external/android/frameworks/native          "$BRANCH"
clone https://github.com/open-vela/external_android_system_chre        external/android/system/chre/chre           "$BRANCH"
clone https://github.com/open-vela/external_android_system_chre_chre_host_nuttx external/android/system/chre/chre/host/nuttx "$BRANCH"
clone https://github.com/open-vela/external_android_system_core        external/android/system/core                 "$BRANCH"
clone https://github.com/open-vela/external_android_system_libbase     external/android/system/libbase               "$BRANCH"
clone https://github.com/open-vela/external_android_system_logging    external/android/system/logging              "$BRANCH"
clone https://github.com/open-vela/external_fmtlib                     external/fmtlib/fmtlib                        "$BRANCH"

# ── vendor: only openvela board support ──────────────────────────────────────
clone https://github.com/open-vela/vendor_openvela vendor/openvela "$BRANCH"

# ── prebuilts: one toolchain + build tools + emulator ───────────────────────
clone https://github.com/open-vela/prebuilts_gcc_linux-x86_64_aarch64-none-elf prebuilts/gcc/linux-x86_64/aarch64-none-elf "$BRANCH"
clone https://github.com/open-vela/prebuilts_tools                  prebuilts/tools                  "$BRANCH"
clone https://github.com/open-vela/prebuilts_build-tools_linux-x86_64 prebuilts/build-tools/linux-x86_64 "$BRANCH"
clone https://github.com/open-vela/prebuilts_emulator_linux-x86_64  prebuilts/emulator/linux-x86_64  "$BRANCH"
clone https://github.com/open-vela/prebuilts_emulator_skins         prebuilts/emulator/skins         "$BRANCH"
clone https://github.com/open-vela/prebuilts_emulator_tools         prebuilts/emulator/tools         "$BRANCH"

# ── link frameworks/agent to this repo ───────────────────────────────────────
link="$OPENVELA_DIR/frameworks/agent"
if [ -L "$link" ]; then
    :
elif [ -e "$link" ]; then
    echo "[error] $link exists and is not a symlink; remove it or use a fresh OPENVELA_DIR" >&2
    exit 1
fi
rel="$(realpath --relative-to="$OPENVELA_DIR/frameworks" "$AGENT_REPO" 2>/dev/null || echo "$AGENT_REPO")"
ln -sfn "$rel" "$link"
echo "[link] $link -> $rel"

# ── symlinks normally created by the repo manifest ───────────────────────────
ln -sfn nuttx/tools/build.sh "$OPENVELA_DIR/build.sh"
ln -sfn prebuilts/emulator/tools/emulator.sh "$OPENVELA_DIR/emulator.sh"

# frameworks/.gitignore's /*/ ignores directories only; hide the symlink from
# git status via the local exclude. Works for both plain clones and repo trees.
exclude="$OPENVELA_DIR/frameworks/.git/info/exclude"
if mkdir -p "$(dirname "$exclude")" 2>/dev/null; then
    grep -qxF "/agent" "$exclude" 2>/dev/null || echo "/agent" >> "$exclude"
fi

# ── enable agent_main in the board defconfig ─────────────────────────────────
enable_agent_config() {
    local defconfig="$OPENVELA_DIR/$BOARD_CONFIG/defconfig"
    [ -f "$defconfig" ] || { echo "[enable] defconfig not found: $defconfig" >&2; return 1; }

    local set_syms=(
        "CONFIG_AGENT_MAIN=y"
        "CONFIG_LLM_ROUTE=y"
        "CONFIG_PROTO_ADAPTER=y"
        "CONFIG_PROTO_ADAPTER_CLIENT=y"
        "CONFIG_PROTO_ADAPTER_SERVER=y"
        "CONFIG_SYSTEM_POPEN=y"
        "CONFIG_MQ_MAXMSGSIZE=4096"
        "CONFIG_LLM_ROUTE_WORKER_STACKSIZE=32768"
        'CONFIG_SYSLOG_DEVPATH="/dev/console"'
    )
    local unset_syms=(
        "CONFIG_DRIVERS_IEEE80211"
        "CONFIG_WIRELESS_WAPI"
        "CONFIG_WIRELESS_WAPI_CMDTOOL"
        "CONFIG_RAMLOG_SYSLOG"
        "CONFIG_NETINIT_NETLOCAL"
    )

    drop_sym() {
        local s="$1"
        grep -v "^${s}=" "$defconfig" | grep -v "^# ${s} is not set$" > "${defconfig}.tmp" || true
        cat "${defconfig}.tmp" > "$defconfig"
        rm -f "${defconfig}.tmp"
    }

    local line sym changed=0
    for line in "${set_syms[@]}"; do
        sym="${line%%=*}"
        grep -q "^${line}\$" "$defconfig" && continue
        drop_sym "$sym"
        printf '%s\n' "$line" >> "$defconfig"
        echo "[enable] set $line"
        changed=1
    done
    for sym in "${unset_syms[@]}"; do
        if grep -q "^# ${sym} is not set\$" "$defconfig" && ! grep -q "^${sym}=" "$defconfig"; then
            continue
        fi
        drop_sym "$sym"
        printf '# %s is not set\n' "$sym" >> "$defconfig"
        echo "[enable] unset $sym"
        changed=1
    done
    [ "$changed" -eq 0 ] && echo "[enable] defconfig already up to date"
    return 0
}
enable_agent_config

echo
echo "Done. Build with: just build"
