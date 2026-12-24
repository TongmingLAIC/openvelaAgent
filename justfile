# openvelaAgent + openvela build entry point.
# Run `just` to list recipes, or `just <recipe>` to run one.
set shell := ["bash", "-cu"]

openvela_dir := env("OPENVELA_DIR", justfile_directory() / "build" / "openvela")

# 列出所有 recipe
default:
    @just --list

# 克隆 openvela 源码树、把 frameworks/agent 软链接到本仓库、启用 agent 配置
setup:
    @OPENVELA_DIR="{{openvela_dir}}" ./scripts/setup-openvela.sh

# 编译 goldfish-arm64-v8a-ap 固件
build: setup
    @OPENVELA_DIR="{{openvela_dir}}" ./scripts/build-openvela.sh

# 启动 goldfish 模拟器
run: build
    @OPENVELA_DIR="{{openvela_dir}}" ./scripts/run-emulator.sh

# 删除构建产物（保留源码）
clean:
    @rm -rf "{{openvela_dir}}/cmake_out"

# 删除仓库内的 openvela 源码树（仅限 build/openvela）
distclean:
    @OPENVELA_DIR="{{openvela_dir}}" ./scripts/distclean-openvela.sh
