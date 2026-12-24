# openvelaAgent + openvela build entry point.
# Run `just` to list recipes, or `just <recipe>` to run one.
set shell := ["bash", "-cu"]

os := env("TARGET_OS", "openvela")
with_window := env("CONFIG_WITH_WINDOW", "n")

openvela_dir := env("OPENVELA_DIR", justfile_directory() / "build" / "openvela")

# 列出所有 recipe
default:
    @just --list

# 克隆 openvela 源码树、把 frameworks/agent 软链接到本仓库、启用 agent 配置
setup:
    @OPENVELA_DIR="{{openvela_dir}}" ./scripts/setup-openvela.sh

# 按 TARGET_OS 编译：openvela（默认）| linux | freertos
build:
    @case "{{os}}" in \
        openvela) just _build-openvela ;; \
        linux) just _build-linux ;; \
        freertos) just _build-freertos ;; \
        *) echo "unsupported TARGET_OS: {{os}}" >&2; \
           echo "expected: openvela | linux | freertos" >&2; exit 1 ;; \
    esac

_build-openvela: setup
    @OPENVELA_DIR="{{openvela_dir}}" ./scripts/build-openvela.sh

_build-linux:
    @./scripts/build-linux.sh

_build-freertos:
    @./scripts/build-freertos.sh

# 启动：openvela 模拟器 / Linux agent
run: build
    @case "{{os}}" in \
        openvela) OPENVELA_DIR="{{openvela_dir}}" WITH_WINDOW="{{with_window}}" ./scripts/run-emulator.sh ;; \
        linux) cd build/am && AGENT_DEVICE_MOCK=1 ./agent_main ;; \
        freertos) echo "FreeRTOS target is build-only" >&2; \
                  echo "see agent_os/tests/freertos_sim" >&2; exit 1 ;; \
    esac

# 删除构建产物（保留源码）
clean:
    @rm -rf build/am build/pa-freertos build/lr-freertos "{{openvela_dir}}/cmake_out"

# 删除仓库内的生成内容（openvela 源码树 + 依赖 + 构建产物）
distclean:
    @OPENVELA_DIR="{{openvela_dir}}" ./scripts/distclean-openvela.sh
