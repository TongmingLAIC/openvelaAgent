# agent_main

English | [简体中文](README.zh-CN.md)

The device AI agent. LLM calls go through `llm_route`, MCP and A2A through
`proto_adapter`; both sit on `agent_os`.

## Platforms

The core is plain C on POSIX threads, files and sockets. Everything that
differs per platform is a static plugin (`include/agent_plugin.h`) listed in
a table generated at build time (`cmake/agent_plugins.cmake`). Device tools
stay in the core and call the device service (`include/agent_device.h`);
each platform plugin fills in the operations it has, and a tool whose
operation is NULL reports "not available".

| Platform | Build | Platform plugin |
|---|---|---|
| NuttX / Vela | Kconfig + `nuttx_add_application` | `vela_device` (uORB, vibrator, media player, recorder, V4L2) |
| Linux | `cmake/standalone.cmake` | `linux_device` (sysfs battery; mock data with `AGENT_DEVICE_MOCK=1`) |

On NuttX `nuttx/config.h` supplies the `CONFIG_*` macros. On Linux the
standalone build writes `generated/agent_build_config.h` from its
`AGENT_MAIN_*` options and force-includes it in every source.

## Linux build

```
cmake -S frameworks/agent/agent_main -B build/agent_main
cmake --build build/agent_main -j
AGENT_DEVICE_MOCK=1 build/agent_main/agent_main
```

Dependencies: cJSON and mbedTLS 3.x sources, plus `llm_route`,
`proto_adapter` and `agent_os` from this repository. Inside an openvela
tree the defaults point at `apps/netutils/cjson` and `apps/crypto/mbedtls`;
elsewhere pass `-DAGENT_MAIN_CJSON_DIR=<dir with cJSON.c>` and
`-DAGENT_MAIN_MBEDTLS_DIR=<mbedtls source tree>`.

| Option | Default | Meaning |
|---|---|---|
| `AGENT_MAIN_WS` | ON | HTTP/WebSocket server; also serves `/mcp` and `/a2a` |
| `AGENT_MAIN_MCP` | ON | MCP client and server |
| `AGENT_MAIN_A2A` | ON | A2A server |
| `AGENT_MAIN_HEALTH_TOOLS` | ON | `get_heartrate`, `get_steps`, `get_stress` |
| `AGENT_MAIN_DEBUG_COMMANDS` | ON | `router_*`, `set_llm` and other debug CLI commands |
| `AGENT_MAIN_WEIXIN` | OFF | Weixin channel |
| `AGENT_MAIN_WS_PORT` | 38789 | Server port; the device's 28789 is often an adb forward on a host |
| `AGENT_MAIN_DATA_DIR` | `<build>/data` | Config, memory, sessions, skills |
| `AGENT_MAIN_SANITIZE` | OFF | ASan + UBSan |

First run, in the agent console:

```
router_set mimo <api_key>
router_model 0 mimo-v2.6-flash
router_tier 0 0
router_dup 0 mimo-v2.6-pro 1
ask hi
```

Not on Linux yet: voice (no audio back end), music playback (no media back
end), camera, watch_hal and quick apps. The tools that need a
missing back end are still listed and answer "not available".
