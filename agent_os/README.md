# agent_os

English | [简体中文](README.zh-CN.md)

Thin OS layer shared by `llm_route` and `proto_adapter`, so the components
contain no direct pthread, semaphore, clock or socket calls.

| Backend | File | Used by |
|---|---|---|
| POSIX (default) | `src/agent_os_posix.c` | NuttX, Linux, macOS |
| FreeRTOS (`AGENT_OS_FREERTOS`) | `src/agent_os_freertos.c` | FreeRTOS kernel API, no POSIX layer |

`src/agent_os_common.c` (strcasestr, log dispatch) is needed by both.

API (`include/agent_os/agent_os.h`):
- mutex: `agent_os_mutex_*`, `AGENT_OS_MUTEX_INITIALIZER` (on FreeRTOS the
  mutex is created on first lock);
- counting semaphore with timeout: `agent_os_sem_*`;
- threads: `agent_os_thread_create/join/detach` (each thread joined or
  detached exactly once; FreeRTOS join uses an exit signal);
- time: `agent_os_ms()` / `agent_os_sec()` monotonic,
  `agent_os_wall_ms()` epoch, `agent_os_sleep_ms()`,
  `agent_os_set_wall_ms()` for targets without an RTC;
- `agent_os_send/recv` for the proto_adapter server side (FreeRTOS:
  `AGENT_OS_LWIP` or `AGENT_OS_BSD_SOCKETS`, otherwise they return -1);
- `agent_os_strcasestr`;
- logging: component code calls `syslog()`; on FreeRTOS that maps to
  `agent_os_log()`, routed by `agent_os_set_log_hook()` or `vprintf`.

To add another RTOS, implement the functions of `agent_os.h` in a new
`agent_os_<rtos>.c` and add the type definitions to the header.

`tests/freertos_sim/` builds both components and their cmocka suites on
the FreeRTOS POSIX simulator port; see `LinkeeOS/llm_route/README.md`.
