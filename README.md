# openvelaAgent

English | [简体中文](README.zh-CN.md)

An on-device AI agent for openvela (NuttX) and Linux, split into portable
components.

| Directory | Contents |
|---|---|
| `agent_os/` | OS abstraction (POSIX, FreeRTOS) used by the components |
| `LinkeeOS/llm_route/` | OpenAI-compatible LLM client with per-turn routing and failover |
| `LinkeeOS/proto_adapter/` | MCP and A2A client and server |
| `agent_main/` | The agent: loop, tools, skills, channels, platform plugins |
| `demo/agent_ui/` | Watch quick app front end (reference) |

Each directory has its own README (English and Chinese) with build and
configuration details.

## Quick start (openvela)

This repository can bootstrap a openvela tree inside `build/openvela`
and build the `agent_main` firmware with [just](https://github.com/casey/just):

```
just build     # build the goldfish-arm64-v8a-ap firmware
just run       # start the openvela emulator
CONFIG_SKIN=xiaomi_watch_s1 just run   # start the openvela emulator with gui xiaomi_watch_s1
```

`OPENVELA_DIR` defaults to `build/openvela`.
`CONFIG_SKIN` picks an emulator skin.

## Build

In an openvela tree, place this directory at `frameworks/agent` and enable
`AGENT_MAIN` (it selects the components) in menuconfig.

On Linux:

```
cmake -S agent_main -B build \
      -DAGENT_MAIN_CJSON_DIR=<cJSON source> \
      -DAGENT_MAIN_MBEDTLS_DIR=<mbedTLS 3.x source>
cmake --build build -j
AGENT_DEVICE_MOCK=1 build/agent_main
```

Component tests:

```
cmake -S LinkeeOS/llm_route -B build/llm_route -DLLM_ROUTE_BUILD_TESTS=ON \
      -DLLM_ROUTE_CJSON_DIR=<cJSON> -DLLM_ROUTE_CMOCKA_DIR=<cmocka source>
cmake --build build/llm_route && ctest --test-dir build/llm_route
```

`proto_adapter` takes the same options with the `PROTO_ADAPTER_` prefix.

## Credentials

No keys are built in. Set LLM and service keys at runtime from the agent
console (`router_set`, `set_tavily_key`, ...), or copy
`agent_main/include/agent_secrets.h.example` to `agent_secrets.h`, which git
ignores.

## License

Apache License 2.0, see `LICENSE`. Parts of `agent_main` are derived from
MimiClaw under the MIT License; see `NOTICE`.

openvelaAgent is an open source project of Xiaomi Corporation. It is supported
by the "LinkeeOS" Agent Common Infrastructure Project, which is led by the
Beijing Tongminghu Information Technology Application Innovation Center
(TLAIC).
