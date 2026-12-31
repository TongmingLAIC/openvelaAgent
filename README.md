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

This repository can bootstrap an openvela tree inside `build/openvela`
and build the `agent_main` firmware with [just](https://github.com/casey/just):

```
just build     # build the goldfish-arm64-v8a-ap firmware
just run       # start the openvela emulator headless
CONFIG_WINDOW=y just run   # open the emulator window with xiaomi_watch_s1
```

`OPENVELA_SOURCE=gitee` (or `gitcode`) makes `just setup` clone new
repositories from that mirror instead of GitHub.

### Quick app front end (demo/agent_ui)

The firmware also carries the openvela quick app runtime (`frameworks/runtimes`
plus its prebuilt libraries, about 1.7 GB, Git LFS required), the standalone
`vapp` launcher and the native features the demo needs. `demo/agent_ui`
(its `.rpk` from `dist/`, compiled to `.jsc`) and the MiSans fonts are staged
into the emulator's `/data` image, and `rcS` starts `agent_main` and the
app at boot, so `CONFIG_WINDOW=y just run` lands directly on the demo.
`agent_lvgl` is left out of the build because it would own the same screen.

To start it by hand instead, run `vapp hap://app/org.openvela.agentui &` in
the emulator console. `just quickapp-install` re-stages the app after
`npm run build` in `demo/agent_ui` without rebuilding the firmware.

### Platform features for demo/agent_ui

The demo imports four features that openvela does not ship; they live in
`demo/agent_ui/platform/` and are built into the firmware together with the
quick app runtime:

- `system.watch_agent`: `ask()` opens a WebSocket to `agent_main`
  (`CONFIG_AGENT_MAIN_WS_PORT`), sends the query and resolves with the final
  reply.
- `system.internal.messagecenter`: an in-process topic bus that also answers
  the Lyra discovery and connect handshake, so the chat page unlocks without a
  phone, and feeds the microphone frames to `agent_main`'s streaming ASR.
- `system.record`: streaming microphone capture from the NuttX audio device,
  delivering PCM frames to `onframerecorded`.
- `system.brightness`: a service-free build of the upstream jidl; the demo
  calls `setKeepScreenOn()` first thing on its chat page.

With these the app runs from the privacy pages to the chat page, tapping a
sample chip goes through `agent_main`, and holding the microphone button
records and transcribes.

### LLM backend

`just build` stages an LLM backend into the image when `build/llm.conf`
exists (the directory is git-ignored):

```
provider = deepseek
key = sk-...
```

`provider` is one of the presets the agent's `router_set` command knows
(deepseek, kimi, qwen, glm, openai, claude, mimo, openrouter);
`scripts/gen-agent-config.py` turns it into `/data/agent_main/config/config.json`
exactly as `router_set` would, so `agent_main` boots with a working backend
and the chat page answers. Without the file the agent replies
"抱歉，服务暂时不可用。". Slash commands such as `/music_state` are answered
by the agent's skill hub (`CONFIG_AGENT_MAIN_TIDE_DEMO`) without an LLM. The
skills page's `/hub_list` also takes that path and reaches `linkee.ac.cn`, but
the hub currently returns a 1.9 MB `{"items": [...]}` document (1404 skills)
while `skill_hub.c` parses a plain array into a 320 KB buffer, so the page
shows "hub unreachable" until that client is updated (tag filter or paging).

Speech recognition needs the agent's ASR backend to be configured; otherwise
the voice button ends on the "recognition failed" screen.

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
