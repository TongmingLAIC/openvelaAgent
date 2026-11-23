# proto_adapter

English | [简体中文](README.zh-CN.md)

MCP and A2A for embedded agents, behind one interface.

- **Client** (`include/proto_adapter/proto_adapter.h`): register remote
  endpoints (MCP URL or A2A host:port), then `discover_tools`, `invoke`,
  `health`, and MCP resources and prompts. The host injects the HTTP(S)
  transport (`proto_transport_t`); the component owns no TLS or socket.
- **Server** (`include/proto_adapter/proto_server.h`): the host's HTTP
  server passes each request to `proto_server_try_handle()`; the component
  decodes MCP (Streamable HTTP on `/mcp`, protocol 2025-11-25, older
  revisions negotiated down) and A2A (`/a2a`, agent card, health) and calls
  the host's `proto_server_handler_t` for tool calls, agent invocations and
  the capability list. Sessions, tasks, logging push, resources, prompts and
  completion are optional and advertised only when their callbacks are set.

Depends on: C11, cJSON, and `agent_os` (`../../agent_os`).

## Build

NuttX: enable `CONFIG_PROTO_ADAPTER` with `CONFIG_PROTO_ADAPTER_CLIENT`
and/or `CONFIG_PROTO_ADAPTER_SERVER`; `CONFIG_PROTO_ADAPTER_TEST` adds the
cmocka suite.

Standalone (Linux, macOS, FreeRTOS):

```
cmake -S LinkeeOS/proto_adapter -B build -DPROTO_ADAPTER_CJSON_DIR=<cJSON sources> \
      -DPROTO_ADAPTER_BUILD_TESTS=ON -DPROTO_ADAPTER_CMOCKA_DIR=<cmocka sources>
cmake --build build && ctest --test-dir build --output-on-failure
```

| Option | Default | Meaning |
|---|---|---|
| `PROTO_ADAPTER_CLIENT` | ON | client side (required) |
| `PROTO_ADAPTER_SERVER` | ON | server side |
| `PROTO_ADAPTER_OS` | posix | `posix` or `freertos` |
| `PROTO_ADAPTER_MAX_ENDPOINTS` | 8 | registered remote endpoints |
| `PROTO_ADAPTER_MCP_MAX_SESSIONS` | 4 | MCP server sessions |
| `PROTO_ADAPTER_MCP_MAX_TASKS` | 4 | MCP server tasks |
| `PROTO_ADAPTER_SANITIZE` | OFF | ASan + UBSan |
| `PROTO_ADAPTER_FREERTOS_INCLUDES` | | kernel, port and FreeRTOSConfig.h directories |
| `PROTO_ADAPTER_EXTRA_DEFINITIONS` | | e.g. `AGENT_OS_LWIP;AGENT_OS_BSD_SOCKETS` for the server on FreeRTOS |

On an exposed device set `auth_token` and `fill_random` in the server
handler: without them `/mcp` accepts any caller and session ids come from a
non-cryptographic generator.
