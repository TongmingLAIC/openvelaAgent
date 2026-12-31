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
just run       # 无窗口启动模拟器
CONFIG_WINDOW=y just run   # 带窗口启动，UI 为 xiaomi_watch_s1 手表
```

`OPENVELA_SOURCE=gitee`（或 `gitcode`）让 `just setup` 新克隆的仓库走对应镜像。

### 快应用前端（demo/agent_ui）

固件同时带上 openvela 快应用运行时（`frameworks/runtimes` 及其预编译库，约 1.7 GB，
需要 Git LFS）、独立启动器 `vapp`，以及 demo 需要的原生 feature。`demo/agent_ui`
（`dist/` 下的 `.rpk`，编译成 `.jsc`）和 MiSans 字体会写进模拟器的 `/data` 镜像，
`rcS` 开机依次拉起 `agent_main` 和快应用，所以 `CONFIG_WINDOW=y just run`
启动后直接就是 demo。`agent_lvgl` 不再编进固件，因为它会和快应用抢同一块屏幕。

想手动启动也可以，在模拟器控制台执行 `vapp hap://app/org.openvela.agentui &`。
在 `demo/agent_ui` 下重新 `npm run build` 后，用 `just quickapp-install` 只重新写入
应用，不必重编固件。

### demo/agent_ui 需要的平台 feature

demo 依赖的四个 feature 不在 openvela 开源范围内，放在 `demo/agent_ui/platform/`，
随快应用运行时一起编进固件：

- `system.watch_agent`：`ask()` 连 `agent_main` 的 WebSocket（`CONFIG_AGENT_MAIN_WS_PORT`），
  发送问题并把最终回复回调给页面。
- `system.internal.messagecenter`：进程内 topic 总线，同时扮演手机应答 Lyra 的设备发现和
  连接握手，对话页不需要手机也能解锁；麦克风帧也会经它交给 `agent_main` 的流式 ASR。
- `system.record`：直接从 NuttX 音频设备流式采集麦克风，把 PCM 帧回调给 `onframerecorded`。
- `system.brightness`：用上游 jidl 做的无服务实现，对话页一进来就调 `setKeepScreenOn()`。

有了这些，应用能从隐私页走到对话页，点示例卡片会经过 `agent_main`，按住说话会录音并转写。

### 大模型后端

只要 `build/llm.conf` 存在（`build/` 已被 git 忽略），`just build` 就会把大模型后端写进镜像：

```
provider = deepseek
key = sk-...
```

`provider` 取 Agent `router_set` 命令支持的预置名（deepseek、kimi、qwen、glm、openai、claude、mimo、openrouter），
`scripts/gen-agent-config.py` 按 `router_set` 的存储格式生成 `/data/agent_main/config/config.json`，
`agent_main` 开机即可用，对话页直接有回答。没有这个文件时 Agent 回复"抱歉，服务暂时不可用。"。
`/music_state` 这类斜杠命令由 Agent 的 skill hub（`CONFIG_AGENT_MAIN_TIDE_DEMO`）直接应答，不走大模型。
技能页的 `/hub_list` 也走这条路径并能连上 `linkee.ac.cn`，但 hub 现在返回的是 1.9 MB 的
`{"items": [...]}`（1404 个技能），而 `skill_hub.c` 按"纯数组 + 320 KB 缓冲"解析，所以页面会显示
"hub unreachable"，需要更新这个客户端（按 tag 过滤或分页）才能列出技能。

语音识别依赖 Agent 的 ASR 后端配置，没配的话按住说话会停在"识别失败"。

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
