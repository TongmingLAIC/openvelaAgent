# openvelaAgent + openvela build entry point.
# Run `just` to list recipes, or `just <recipe>` to run one.
#
# Environment (all optional, read by scripts/):
#   CONFIG_OS=openvela|linux|freertos      target (default openvela)
#   CONFIG_WINDOW=y|n                      emulator window with the xiaomi_watch_s1
#                                          watch skin instead of headless (default n)
#   OPENVELA_SOURCE=github|gitee|gitcode   mirror for new clones in setup (default github)
set shell := ["bash", "-cu"]

os := env("CONFIG_OS", "openvela")
window := env("CONFIG_WINDOW", "n")

# 列出所有 recipe
default:
    @just --list

# 克隆 openvela 源码树到 build/openvela、把 frameworks/agent 软链接到本仓库、写好板级 defconfig 和 rcS
setup:
    @./scripts/setup-openvela.sh

# 按 CONFIG_OS 编译：openvela（默认）| linux | freertos
build:
    @case "{{os}}" in \
        openvela) just _build-openvela ;; \
        linux) just _build-linux ;; \
        freertos) just _build-freertos ;; \
        *) echo "unsupported CONFIG_OS: {{os}}" >&2; \
           echo "expected: openvela | linux | freertos" >&2; exit 1 ;; \
    esac

_build-openvela: setup
    @./scripts/build-openvela.sh

_build-linux:
    @./scripts/build-linux.sh

_build-freertos:
    @./scripts/build-freertos.sh

# 启动 openvela 模拟器（固件开机自动拉起 demo/agent_ui 快应用）/ Linux agent
run: build
    @case "{{os}}" in \
        openvela) WINDOW="{{window}}" ./scripts/run-emulator.sh ;; \
        linux) cd build/am && AGENT_DEVICE_MOCK=1 ./agent_main ;; \
        freertos) echo "FreeRTOS target is build-only" >&2; \
                  echo "see agent_os/tests/freertos_sim" >&2; exit 1 ;; \
    esac

# 把 demo/agent_ui 的 rpk 和字体写进已编译固件的 /data 镜像
quickapp-install:
    @./scripts/install-quickapp.sh

# 删除构建产物（保留 openvela 源码树和 build/deps）
clean:
    @./scripts/clean.sh clean

# 删除 build/ 下全部生成内容（openvela 源码树 + 依赖 + 构建产物）
distclean:
    @./scripts/clean.sh distclean
