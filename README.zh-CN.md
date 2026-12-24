# openvelaAgent

[English](README.md) | 简体中文

运行在 openvela（NuttX）和 Linux 上的端侧 AI Agent，拆分为可移植的组件。

| 目录 | 内容 |
|---|---|
| `agent_os/` | 组件使用的操作系统抽象层（POSIX、FreeRTOS） |
| `LinkeeOS/llm_route/` | 兼容 OpenAI 接口的大模型客户端，支持按轮路由和故障切换 |
| `LinkeeOS/proto_adapter/` | MCP 与 A2A 的客户端和服务端 |
| `agent_main/` | Agent 本体：对话循环、工具、技能、通道和平台插件 |
| `demo/agent_ui/` | 手表快应用前端（参考示例） |

各目录下有各自的中英文 README，说明构建和配置细节。

## 快速开始（openvela）

本仓库可以用 [just](https://github.com/casey/just) 在 `build/openvela` 下自动
搭建 openvela 源码树并编译 `agent_main` 固件：

```
just build     # 编译 goldfish-arm64-v8a-ap 固件
just run       # 启动模拟器
CONFIG_SKIN=xiaomi_watch_s1 just run   # 以 xiaomi_watch_s1 图形界面启动模拟器
```

`OPENVELA_DIR` 默认是 `build/openvela`。
`CONFIG_SKIN` 选择模拟器外框。

## 构建

在 openvela 源码树中，把本目录放到 `frameworks/agent`，然后在 menuconfig
中打开 `AGENT_MAIN`（会自动选上依赖的组件）。

在 Linux 上：

```
cmake -S agent_main -B build \
      -DAGENT_MAIN_CJSON_DIR=<cJSON 源码目录> \
      -DAGENT_MAIN_MBEDTLS_DIR=<mbedTLS 3.x 源码目录>
cmake --build build -j
AGENT_DEVICE_MOCK=1 build/agent_main
```

`AGENT_DEVICE_MOCK=1` 让设备类工具（电池、心率、计步等）返回固定的模拟数据，
便于在没有穿戴硬件的主机上调试。

组件测试：

```
cmake -S LinkeeOS/llm_route -B build/llm_route -DLLM_ROUTE_BUILD_TESTS=ON \
      -DLLM_ROUTE_CJSON_DIR=<cJSON> -DLLM_ROUTE_CMOCKA_DIR=<cmocka 源码目录>
cmake --build build/llm_route && ctest --test-dir build/llm_route
```

`proto_adapter` 的选项相同，前缀换成 `PROTO_ADAPTER_`。

## 首次运行

在 Agent 控制台中配置大模型后端，例如：

```
router_set mimo <api_key>
router_model 0 mimo-v2.6-flash
ask 你好
```

`help` 列出全部命令。

## 密钥

代码中不内置任何密钥。大模型和各类服务的 key 建议在运行时通过控制台设置
（`router_set`、`set_tavily_key` 等）；也可以把
`agent_main/include/agent_secrets.h.example` 复制为 `agent_secrets.h` 后填写，
该文件已被 git 忽略，不要提交。

## 许可证

Apache License 2.0，见 `LICENSE`。`agent_main` 的部分代码派生自 MimiClaw
（MIT 许可证），见 `NOTICE`。

openvelaAgent 是小米公司的开源项目。该项目由北京通明湖信息技术应用创新中心（TLAIC）牵头建设的“灵玑OS”智能体共性基础设施项目提供支持。
