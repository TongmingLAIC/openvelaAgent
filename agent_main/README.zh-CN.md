# agent_main

[English](README.md) | 简体中文

端侧 AI Agent 本体。大模型调用走 `llm_route`，MCP 和 A2A 走 `proto_adapter`，
两者都建立在 `agent_os` 之上。

## 平台

核心是基于 POSIX 线程、文件和 socket 的标准 C 代码。各平台不同的部分都做成
静态插件（`include/agent_plugin.h`），插件表在构建时生成
（`cmake/agent_plugins.cmake`）。设备类工具留在核心里，统一调用设备服务
（`include/agent_device.h`）；每个平台插件只填写自己支持的操作，某个操作为
NULL 时，对应工具返回"不可用"。

| 平台 | 构建方式 | 平台插件 |
|---|---|---|
| NuttX / Vela | Kconfig + `nuttx_add_application` | `vela_device`（uORB、振动、媒体播放、录音、V4L2） |
| Linux | `cmake/standalone.cmake` | `linux_device`（sysfs 电池；`AGENT_DEVICE_MOCK=1` 时返回模拟数据） |

在 NuttX 上，`CONFIG_*` 宏来自 `nuttx/config.h`。在 Linux 上，独立构建根据
`AGENT_MAIN_*` 选项生成 `generated/agent_build_config.h`，并强制包含到每个
源文件。

## Linux 构建

```
cmake -S frameworks/agent/agent_main -B build/agent_main
cmake --build build/agent_main -j
AGENT_DEVICE_MOCK=1 build/agent_main/agent_main
```

依赖：cJSON 和 mbedTLS 3.x 源码，以及本仓库中的 `llm_route`、`proto_adapter`
和 `agent_os`。在 openvela 源码树内，默认路径指向 `apps/netutils/cjson` 和
`apps/crypto/mbedtls`；在其他位置构建时，传入
`-DAGENT_MAIN_CJSON_DIR=<含 cJSON.c 的目录>` 和
`-DAGENT_MAIN_MBEDTLS_DIR=<mbedtls 源码目录>`。

| 选项 | 默认值 | 说明 |
|---|---|---|
| `AGENT_MAIN_WS` | ON | HTTP/WebSocket 服务，同时提供 `/mcp` 和 `/a2a` |
| `AGENT_MAIN_MCP` | ON | MCP 客户端和服务端 |
| `AGENT_MAIN_A2A` | ON | A2A 服务端 |
| `AGENT_MAIN_HEALTH_TOOLS` | ON | `get_heartrate`、`get_steps`、`get_stress` |
| `AGENT_MAIN_DEBUG_COMMANDS` | ON | `router_*`、`set_llm` 等调试命令 |
| `AGENT_MAIN_WEIXIN` | OFF | 微信通道 |
| `AGENT_MAIN_WS_PORT` | 38789 | 服务端口；设备默认的 28789 在主机上常被 adb forward 占用 |
| `AGENT_MAIN_DATA_DIR` | `<build>/data` | 配置、记忆、会话、技能的存放目录 |
| `AGENT_MAIN_SANITIZE` | OFF | 开启 ASan + UBSan |

首次运行时，在 Agent 控制台中执行：

```
router_set mimo <api_key>
router_model 0 mimo-v2.6-flash
router_tier 0 0
router_dup 0 mimo-v2.6-pro 1
ask hi
```

Linux 上暂不支持：语音（没有音频后端）、音乐播放（没有媒体后端）、摄像头、
watch_hal 和快应用。依赖这些后端的工具仍会列出，调用时返回"不可用"。
