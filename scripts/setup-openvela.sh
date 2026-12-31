#!/usr/bin/env bash
# Clone the openvela tree into build/openvela, link frameworks/agent to this
# repository, and configure the board for the agent plus the quick app demo
# (demo/agent_ui) in its defconfig and init script.
#
# Environment:
#   BRANCH            openvela branch (default: dev)
#   OPENVELA_SOURCE   mirror used for new clones: github | gitee | gitcode
#                     (default: github)
set -euo pipefail

AGENT_REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
OPENVELA_DIR="$AGENT_REPO/build/openvela"
BRANCH="${BRANCH:-dev}"
BOARD_CONFIG="vendor/openvela/boards/vela/configs/goldfish-arm64-v8a-ap"

case "${OPENVELA_SOURCE:-github}" in
    github)   GIT_BASE="https://github.com/open-vela" ;;
    gitee)    GIT_BASE="https://gitee.com/open-vela" ;;
    gitcode)  GIT_BASE="https://gitcode.com/open-vela" ;;
    *) echo "[error] unsupported OPENVELA_SOURCE: ${OPENVELA_SOURCE} (expected github | gitee | gitcode)" >&2
       exit 1 ;;
esac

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

# clone <repo> <path>: same as clone() with the configured mirror and branch
clone_repo() {
    clone "$GIT_BASE/$1" "$2" "$BRANCH"
}

# ── top-level projects ───────────────────────────────────────────────────────
clone_repo nuttx       nuttx
clone_repo nuttx-apps  apps
clone_repo frameworks  frameworks
clone_repo external    external
clone_repo vendor      vendor
clone_repo build       build

# ── nuttx nested projects used by this config ────────────────────────────────
clone_repo nuttx_fs_fatfs                    nuttx/fs/fatfs/fatfs
clone_repo nuttx_fs_littlefs_littlefs        nuttx/fs/littlefs/littlefs
clone_repo nuttx_openamp_libmetal            nuttx/openamp/libmetal
clone_repo nuttx_openamp_open-amp            nuttx/openamp/open-amp
clone_repo nuttx_libs_libxx_libcxx           nuttx/libs/libxx/libcxx/libcxx
clone_repo nuttx_libs_libxx_libcxxabi        nuttx/libs/libxx/libcxxabi/libcxxabi
clone_repo nuttx_libs_libc_fdt_dtc           nuttx/libs/libc/fdt/dtc
clone_repo nuttx_libs_libc_gnssutils_minmea  nuttx/libs/libc/gnssutils/minmea

# ── apps nested projects ─────────────────────────────────────────────────────
clone_repo apps_crypto_mbedtls        apps/crypto/mbedtls/mbedtls
clone_repo apps_crypto_libsodium      apps/crypto/libsodium/libsodium
clone_repo apps_graphics_lvgl         apps/graphics/lvgl/lvgl
clone_repo apps_netutils_cjson_cJSON  apps/netutils/cjson/cJSON
clone_repo apps_system_zlib           apps/system/zlib/zlib
clone_repo apps_system_libuv          apps/system/libuv/libuv
clone_repo apps_system_adb_microADB   apps/system/adb/microADB

# ── frameworks nested projects (parents before children) ─────────────────────
clone_repo frameworks_system            frameworks/system
clone_repo frameworks_system_topics     frameworks/system/topics
clone_repo frameworks_system_vibrator   frameworks/system/vibrator
clone_repo frameworks_multimedia        frameworks/multimedia
clone_repo frameworks_multimedia_media  frameworks/multimedia/media
clone_repo frameworks_security          frameworks/security
clone_repo frameworks_graphics          frameworks/graphics
clone_repo frameworks_graphics_uikit    frameworks/graphics/uikit
clone_repo frameworks_system_binder     frameworks/system/binder
clone_repo frameworks_system_utils      frameworks/system/utils
clone_repo frameworks_system_utils_uv   frameworks/system/utils/uv

# ── external nested projects (only the ones linked into the firmware) ────────
clone_repo external_curl                                 external/curl/curl
clone_repo external_freetype                             external/freetype/freetype
clone_repo external_googletest                           external/googletest/googletest
clone_repo external_libjpeg-turbo                        external/libjpeg-turbo/libjpeg-turbo
clone_repo external_libpng                               external/libpng/libpng
clone_repo external_unqlite                              external/unqlite/unqlite
clone_repo external_android_frameworks_native            external/android/frameworks/native
clone_repo external_android_system_chre                  external/android/system/chre/chre
clone_repo external_android_system_chre_chre_host_nuttx  external/android/system/chre/chre/host/nuttx
clone_repo external_android_system_core                  external/android/system/core
clone_repo external_android_system_libbase               external/android/system/libbase
clone_repo external_android_system_logging               external/android/system/logging
clone_repo external_fmtlib                               external/fmtlib/fmtlib

# ── vendor: only openvela board support ──────────────────────────────────────
clone_repo vendor_openvela  vendor/openvela

# ── prebuilts: one toolchain + build tools + emulator ───────────────────────
clone_repo prebuilts_gcc_linux-x86_64_aarch64-none-elf  prebuilts/gcc/linux-x86_64/aarch64-none-elf
clone_repo prebuilts_tools                              prebuilts/tools
clone_repo prebuilts_build-tools_linux-x86_64           prebuilts/build-tools/linux-x86_64
clone_repo prebuilts_emulator_linux-x86_64              prebuilts/emulator/linux-x86_64
clone_repo prebuilts_emulator_skins                     prebuilts/emulator/skins
clone_repo prebuilts_emulator_tools                     prebuilts/emulator/tools

# ── quick app runtime ────────────────────────────────────────────────────────
# frameworks/runtimes/quickapp is the QuickApp container. Its core (quickapp,
# gui_wrapper, quickappfeatures, feature framework) is only published as
# prebuilt static libraries in vendor/openvela/boards/vela/libs, with the two
# big ones stored in Git LFS. The board CMakeLists links
# libs/${CONFIG_ARCH_BOARD_CUSTOM_NAME}/*.a, i.e. libs/ap/ for the goldfish
# *-ap boards, while the libs repo names the directory ap_cmake/, so bridge
# the two with a symlink.
clone_repo frameworks_runtimes          frameworks/runtimes
clone_repo frameworks_runtimes_ash      frameworks/runtimes/ash
clone_repo frameworks_runtimes_feature  frameworks/runtimes/feature
clone_repo frameworks_runtimes_quickapp frameworks/runtimes/quickapp
clone_repo apps_interpreters_quickjs    apps/interpreters/quickjs/quickjs
clone_repo external_protobuf-c          external/protobuf-c/protobuf-c
clone_repo external_rapidjson           external/rapidjson/rapidjson
clone_repo external_yoga                external/yoga/yoga

command -v git-lfs >/dev/null 2>&1 || {
    echo "[error] the quick app prebuilt libs need Git LFS;" \
         "install it (e.g. 'apt install git-lfs') and retry" >&2
    exit 1
}
libs="$OPENVELA_DIR/vendor/openvela/boards/vela/libs"
clone_repo libs_openvela_vela vendor/openvela/boards/vela/libs
# A clone made before git-lfs was set up leaves LFS pointers behind (~130 bytes)
if [ "$(stat -c %s "$libs/ap_cmake/libquickapp.a")" -lt 1000000 ]; then
    echo "[lfs] pulling prebuilt libraries"
    git -C "$libs" lfs pull
fi
ln -sfn ap_cmake "$libs/ap"
echo "[link] $libs/ap -> ap_cmake"

# ── link frameworks/agent to this repo ───────────────────────────────────────
link="$OPENVELA_DIR/frameworks/agent"
if [ -L "$link" ]; then
    :
elif [ -e "$link" ]; then
    echo "[error] $link exists and is not a symlink; remove it, or run 'just distclean' for a fresh tree" >&2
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

# ── start agent_main and the quick app demo from rcS ────────────────────────
# The init script belongs to vendor/openvela, so patch it in place. A block is
# only inserted when its marker line is missing, which keeps the patch
# idempotent and lets later edits add further blocks.
patch_rcs() {
    local rcs="$OPENVELA_DIR/vendor/openvela/boards/vela/src/etc/init.d/rcS"
    [ -f "$rcs" ] || { echo "[rcS] not found: $rcs" >&2; return 1; }
    local block
    block="$(mktemp)"

    # rcs_insert <marker regex> <anchor regex>: insert "$block" before the
    # first line matching the anchor, unless the marker is already present
    rcs_insert() {
        if grep -q "$1" "$rcs"; then
            return 1
        fi
        awk -v blockfile="$block" -v anchor="$2" '
            $0 ~ anchor && !done {
                while ((getline line < blockfile) > 0) print line
                print ""
                done = 1
            }
            { print }
        ' "$rcs" > "$rcs.tmp" && cat "$rcs.tmp" > "$rcs" && rm -f "$rcs.tmp"
    }

    printf '%s\n' '#ifdef CONFIG_AGENT_MAIN' 'agent_main &' '#endif' \
        '#ifdef CONFIG_AGENT_LVGL' 'agent_lvgl &' '#endif' > "$block"
    rcs_insert '^agent_main &' '^#include "rcS.last"' && echo "[rcS] agent_main autostart added"

    # the media server was only needed with CONFIG_MEDIA; drop a stale block
    if grep -q '^mediad &' "$rcs"; then
        awk '
            /^#ifdef CONFIG_MEDIA_SERVER$/ { skip = 1; next }
            skip && /^#endif$/ { skip = 0; blank = 1; next }
            skip { next }
            blank && /^$/ { blank = 0; next }
            { blank = 0; print }
        ' "$rcs" > "$rcs.tmp" && cat "$rcs.tmp" > "$rcs" && rm -f "$rcs.tmp"
        echo "[rcS] mediad autostart removed"
    fi

    # rcS runs through the C preprocessor, so the "hap://app/" form would be
    # cut at "//"; vapp also takes the bare package name.
    if grep -q '^vapp hap:' "$rcs"; then
        awk '
            /^#ifdef CONFIG_QUICKAPP_VAPP$/ { skip = 1; next }
            skip && /^#endif$/ { skip = 0; blank = 1; next }
            skip { next }
            blank && /^$/ { blank = 0; next }
            { blank = 0; print }
        ' "$rcs" > "$rcs.tmp" && cat "$rcs.tmp" > "$rcs" && rm -f "$rcs.tmp"
        echo "[rcS] stale vapp hap:// line removed"
    fi

    printf '%s\n' '#ifdef CONFIG_QUICKAPP_VAPP' \
        'vapp org.openvela.agentui &' '#endif' > "$block"
    rcs_insert '^vapp org.openvela.agentui &' '^#include "rcS.last"' \
        && echo "[rcS] quick app demo autostart added"

    rm -f "$block"
    return 0
}
patch_rcs

# ── board defconfig ──────────────────────────────────────────────────────────
enable_board_config() {
    local defconfig="$OPENVELA_DIR/$BOARD_CONFIG/defconfig"
    [ -f "$defconfig" ] || { echo "[enable] defconfig not found: $defconfig" >&2; return 1; }

    # QUICKAPP pulls in QUICKJS/PROTOBUF_C/LIB_YOGA/LIBUV_EXTENSION/UTILS_CURL/
    # FEATURE_FRAMEWORK/LIBASH through its dependencies; list them so the intent
    # is visible. VAPP is the standalone mode (vapp <hap-uri>) that needs no XMS
    # services. The feature list matches demo/agent_ui's manifest.json;
    # watch_agent and internal.messagecenter are platform features that are not
    # part of openvela. The prebuilt gui_wrapper was linked against an LVGL
    # build with the QR code widget and the vector graphic API (canvas 2D);
    # without them the final link fails on lv_qrcode_* / lv_vector_*.
    local set_syms=(
        "CONFIG_AGENT_MAIN=y"
        # slash commands (/hub_list, /music_state) answered by skill_hub.c
        # without the LLM; demo/agent_ui's skills page relies on it
        "CONFIG_AGENT_MAIN_TIDE_DEMO=y"
        "CONFIG_LLM_ROUTE=y"
        "CONFIG_PROTO_ADAPTER=y"
        "CONFIG_PROTO_ADAPTER_CLIENT=y"
        "CONFIG_PROTO_ADAPTER_SERVER=y"
        "CONFIG_SYSTEM_POPEN=y"
        "CONFIG_MQ_MAXMSGSIZE=4096"
        "CONFIG_LLM_ROUTE_WORKER_STACKSIZE=32768"
        'CONFIG_SYSLOG_DEVPATH="/dev/console"'
        "CONFIG_QUICKAPP=y"
        "CONFIG_QUICKAPP_VAPP=y"
        "CONFIG_INTERPRETERS_QUICKJS=y"
        "CONFIG_PROTOBUF_C=y"
        "CONFIG_LIB_YOGA=y"
        "CONFIG_LIBUV_EXTENSION=y"
        "CONFIG_UTILS_CURL=y"
        "CONFIG_FEATURE_FRAMEWORK=y"
        "CONFIG_LIBASH=y"
        "CONFIG_FEATURE_SYSTEM_APP=y"
        "CONFIG_FEATURE_SYSTEM_ROUTER=y"
        "CONFIG_FEATURE_SYSTEM_DEVICE=y"
        "CONFIG_FEATURE_SYSTEM_FETCH=y"
        "CONFIG_FEATURE_SYSTEM_FILE=y"
        "CONFIG_FEATURE_SYSTEM_STORAGE=y"
        "CONFIG_FEATURE_SYSTEM_PROMPT=y"
        "CONFIG_LV_USE_QRCODE=y"
        "CONFIG_LV_USE_VECTOR_GRAPHIC=y"
    )
    # The public quickapp repo has no proprietary libraries, and vapp and
    # agent_lvgl both own the LVGL screen, so only one of them can run.
    # system.brightness defaults to y once LIBUV_EXTENSION is on, but without
    # SYSTEM_BRIGHTNESS_SERVICE its setKeepScreenOn() dereferences a NULL
    # handle and takes the whole board down (brightness_impl.c); the demo
    # ships its own service-free implementation instead.
    local unset_syms=(
        "CONFIG_DRIVERS_IEEE80211"
        "CONFIG_WIRELESS_WAPI"
        "CONFIG_WIRELESS_WAPI_CMDTOOL"
        "CONFIG_RAMLOG_SYSLOG"
        "CONFIG_NETINIT_NETLOCAL"
        "CONFIG_QUICKAPP_PROPRIETARY"
        "CONFIG_AGENT_LVGL"
        "CONFIG_FEATURE_SYSTEM_BRIGHTNESS"
        # The media framework registers its own file based system.record, which
        # would collide with the streaming one in demo/agent_ui/platform; the
        # microphone is read from the NuttX audio device directly instead.
        "CONFIG_MEDIA"
        "CONFIG_MEDIA_SERVER"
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
enable_board_config

echo
echo "Done. Build with: just build"
