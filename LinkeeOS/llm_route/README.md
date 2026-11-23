# llm_route

English | [简体中文](README.zh-CN.md)

LLM routing and inference for embedded agents. The host injects backends
and an HTTP(S) transport; the component builds OpenAI-compatible requests,
parses responses (tool calls, XML fallback, reasoning), handles images,
429 retry, failover, and per-turn routing between an efficient and a
capable tier.

Depends on: C11, cJSON, and `agent_os` (OS layer in `../../agent_os`).
No TLS, sockets or file system: the transport is a host callback.

## Platforms

| Platform | OS backend | Build | Verified |
|---|---|---|---|
| NuttX / openvela | `agent_os_posix.c` | Kconfig + CMake (or Makefile) from the apps tree | Cortex-M33 board, cmocka 57/57 |
| Linux / macOS | `agent_os_posix.c` | standalone CMake (this directory) | host, ASan/UBSan + TSan |
| FreeRTOS | `agent_os_freertos.c` (kernel API only) | standalone CMake, or add the sources to the firmware project | FreeRTOS V11 POSIX simulator, 57/57 |

### NuttX

Enable `CONFIG_LLM_ROUTE` (selects `CONFIG_AGENT_OS`). Options are under
*Agent → llm_route*; `CONFIG_LLM_ROUTE_TEST` adds the `cmocka_llm_route`
NSH command.

### Linux

```
cmake -S frameworks/agent/LinkeeOS/llm_route -B build \
      -DLLM_ROUTE_CJSON_DIR=<cJSON sources> \
      -DLLM_ROUTE_BUILD_TESTS=ON -DLLM_ROUTE_CMOCKA_DIR=<cmocka sources>
cmake --build build && ctest --test-dir build --output-on-failure
```

`-DLLM_ROUTE_SANITIZE=ON` builds with ASan/UBSan. In an application that
also uses `proto_adapter`, add `proto_adapter` first: `llm_route` then
reuses its OS layer and cJSON targets instead of building a second copy.

### FreeRTOS

Either use the standalone CMake with `-DLLM_ROUTE_OS=freertos
-DLLM_ROUTE_FREERTOS_INCLUDES="<kernel include>;<port>;<dir of
FreeRTOSConfig.h>"`, or add these files to the firmware build:

- `agent_os/src/agent_os_common.c`, `agent_os/src/agent_os_freertos.c`
- `LinkeeOS/llm_route/src/*.c`, cJSON
- define `AGENT_OS_FREERTOS`; include `agent_os/include`,
  `LinkeeOS/llm_route/include`

FreeRTOSConfig.h needs `configUSE_MUTEXES`, `configUSE_COUNTING_SEMAPHORES`,
`INCLUDE_vTaskDelete`, `INCLUDE_uxTaskPriorityGet`. No FreeRTOS-Plus-POSIX
is needed. Worker tasks run at the creating task's priority.

The host also provides:
- the transport (`llm_transport_t.request`), e.g. over mbedTLS + lwIP or
  `esp_http_client`;
- `agent_os_set_wall_ms()` once the time is known (SNTP), if wall-clock
  time matters to the host; routing itself only uses the tick count;
- optionally `agent_os_set_log_hook()`; logs go to `vprintf` by default.

Simulator check, from `frameworks/agent/agent_os/tests/freertos_sim`:

```
FREERTOS_KERNEL=<FreeRTOS-Kernel checkout> ./build.sh
EXTRA_CFLAGS=-DCONFIG_LLM_ROUTE_WORKER_POOL FREERTOS_KERNEL=... ./build.sh /tmp/pool
```

The script fails if any component object references pthread or POSIX
semaphore symbols.

## Configuration

Kconfig names; in standalone CMake drop the `CONFIG_` prefix; elsewhere
define them on the compiler command line. All have defaults.

| Option | Default | Effect |
|---|---|---|
| `LLM_ROUTE_MAX_BACKENDS` | 4 | backend slots (672 B each on Cortex-M) |
| `LLM_ROUTE_MAX_INFLIGHT` | 2 | concurrent inferences = worker threads |
| `LLM_ROUTE_WORKER_STACKSIZE` | 8192 | bytes per worker |
| `LLM_ROUTE_WORKER_POOL` | n | resident workers instead of one thread per call |
| `LLM_ROUTE_MAX_RESP_SIZE` | 131072 | response body cap ("response too large" above it) |
| `LLM_ROUTE_MAX_TOOL_CALLS` | 4 | tool calls kept per response |
| `LLM_ROUTE_RATE_LIMIT_RETRIES` / `_RETRY_BASE_MS` | 3 / 2000 | 429 retry |
| `LLM_ROUTE_MAX_SESSIONS` | 4 | conversations with routing state (hold, judge verdict) |
| `LLM_ROUTE_CONFIDENCE_PCT` | 50 | tool-signal confidence to switch tier alone |
| `LLM_ROUTE_CAPABLE_HOLD_TURNS` | 2 | calls kept on capable after escalating (-1 pins) |
| `LLM_ROUTE_JUDGE_THRESHOLD_PCT` / `_JUDGE_TIMEOUT_MS` | 50 / 6000 | judge; enabled at runtime with `llm_route_set_policy()` |

### Worker pool

Without the pool every inference creates a thread and `join` destroys it.
With `LLM_ROUTE_WORKER_POOL`, `llm_route_init()` creates
`MAX_INFLIGHT` workers that wait for work and `llm_route_deinit()` stops
them. The stacks are then allocated permanently, but there is no task
create/delete per call and no stack allocation churn. Use it on small
RTOS targets; on NuttX/Linux either works.

## Memory

Cortex-M33, `-Os`-class build:

| | text | data | bss |
|---|---|---|---|
| llm_route | 14.1 KB | 3.3 KB (router table incl. 4 backends) | 1.5 KB |
| agent_os | 0.9 KB | 0 | 4 B |

Runtime, per inference in flight:
- worker stack (`WORKER_STACKSIZE`);
- copies of system prompt, messages and tools JSON, plus the request
  body built from them (cJSON tree is transient);
- the response body, grown from 4 KB up to `MAX_RESP_SIZE`, and its
  parse tree while parsing.

Peak heap is therefore roughly 3x the request size plus 2-3x the response
size. Most of it is the agent's conversation history and tool list, which
the host controls.

Suggested minimum for a small MCU (not measured on hardware):
`MAX_BACKENDS=2 MAX_INFLIGHT=1 WORKER_POOL=y MAX_RESP_SIZE=32768
MAX_TOOL_CALLS=2 MAX_SESSIONS=1`, judge off. The 8 KB worker stack is the
only value verified on a device; check stack use before lowering it.
