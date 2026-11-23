# proto_adapter

[English](README.md) | 简体中文

面向嵌入式 Agent 的 MCP 与 A2A 组件，对外统一为一套接口。

- **客户端**（`include/proto_adapter/proto_adapter.h`）：注册远端端点（MCP 的 URL
  或 A2A 的 host:port），然后调用 `discover_tools`、`invoke`、`health`，以及 MCP 的
  资源和提示词接口。HTTP(S) 传输由宿主注入（`proto_transport_t`），组件本身不持有
  TLS 或 socket。
- **服务端**（`include/proto_adapter/proto_server.h`）：宿主的 HTTP 服务把每个请求
  交给 `proto_server_try_handle()`；组件负责解析 MCP（`/mcp` 上的 Streamable HTTP，
  协议版本 2025-11-25，可向下协商旧版本）和 A2A（`/a2a`、agent card、健康检查），
  并调用宿主的 `proto_server_handler_t` 完成工具调用、Agent 调用和能力列表。会话、
  任务、日志推送、资源、提示词和补全都是可选能力，只有设置了对应回调才会对外声明。

依赖：C11、cJSON 和 `agent_os`（`../../agent_os`）。

## 构建

NuttX：打开 `CONFIG_PROTO_ADAPTER`，并按需打开 `CONFIG_PROTO_ADAPTER_CLIENT` 和
`CONFIG_PROTO_ADAPTER_SERVER`；`CONFIG_PROTO_ADAPTER_TEST` 会加入 cmocka 测试。

独立构建（Linux、macOS、FreeRTOS）：

```
cmake -S LinkeeOS/proto_adapter -B build -DPROTO_ADAPTER_CJSON_DIR=<cJSON 源码> \
      -DPROTO_ADAPTER_BUILD_TESTS=ON -DPROTO_ADAPTER_CMOCKA_DIR=<cmocka 源码>
cmake --build build && ctest --test-dir build --output-on-failure
```

| 选项 | 默认值 | 说明 |
|---|---|---|
| `PROTO_ADAPTER_CLIENT` | ON | 客户端（必须打开） |
| `PROTO_ADAPTER_SERVER` | ON | 服务端 |
| `PROTO_ADAPTER_OS` | posix | `posix` 或 `freertos` |
| `PROTO_ADAPTER_MAX_ENDPOINTS` | 8 | 可注册的远端端点数 |
| `PROTO_ADAPTER_MCP_MAX_SESSIONS` | 4 | MCP 服务端会话数 |
| `PROTO_ADAPTER_MCP_MAX_TASKS` | 4 | MCP 服务端任务数 |
| `PROTO_ADAPTER_SANITIZE` | OFF | 开启 ASan + UBSan |
| `PROTO_ADAPTER_FREERTOS_INCLUDES` | | 内核、port 和 FreeRTOSConfig.h 所在目录 |
| `PROTO_ADAPTER_EXTRA_DEFINITIONS` | | 例如在 FreeRTOS 上启用服务端时用 `AGENT_OS_LWIP;AGENT_OS_BSD_SOCKETS` |

设备对外暴露服务时，务必在服务端 handler 中设置 `auth_token` 和 `fill_random`：
不设置时 `/mcp` 接受任何调用方，会话 id 也来自非密码学安全的随机数。
