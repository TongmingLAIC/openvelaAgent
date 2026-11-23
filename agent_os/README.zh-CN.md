# agent_os

[English](README.md) | 简体中文

`llm_route` 和 `proto_adapter` 共用的轻量操作系统层，使组件内部不直接调用
pthread、信号量、时钟或 socket。

| 后端 | 文件 | 适用于 |
|---|---|---|
| POSIX（默认） | `src/agent_os_posix.c` | NuttX、Linux、macOS |
| FreeRTOS（`AGENT_OS_FREERTOS`） | `src/agent_os_freertos.c` | 只用 FreeRTOS 内核 API，不需要 POSIX 层 |

两种后端都需要 `src/agent_os_common.c`（strcasestr、日志分发）。

接口（`include/agent_os/agent_os.h`）：
- 互斥锁：`agent_os_mutex_*`、`AGENT_OS_MUTEX_INITIALIZER`（FreeRTOS 上在第一次
  加锁时创建）；
- 带超时的计数信号量：`agent_os_sem_*`；
- 线程：`agent_os_thread_create/join/detach`（每个线程只能 join 或 detach 一次；
  FreeRTOS 上的 join 通过退出信号实现）；
- 时间：`agent_os_ms()` / `agent_os_sec()` 单调时钟，`agent_os_wall_ms()` 纪元
  时间，`agent_os_sleep_ms()`，以及给没有 RTC 的目标用的 `agent_os_set_wall_ms()`；
- `agent_os_send/recv`：供 proto_adapter 服务端使用（FreeRTOS 上需要
  `AGENT_OS_LWIP` 或 `AGENT_OS_BSD_SOCKETS`，否则返回 -1）；
- `agent_os_strcasestr`；
- 日志：组件代码调用 `syslog()`；在 FreeRTOS 上映射为 `agent_os_log()`，经由
  `agent_os_set_log_hook()` 输出，未设置时用 `vprintf`。

要支持新的 RTOS，在新文件 `agent_os_<rtos>.c` 中实现 `agent_os.h` 的全部函数，
并在头文件中补充对应的类型定义。

`tests/freertos_sim/` 在 FreeRTOS POSIX 模拟器上构建两个组件及其 cmocka 测试，
用法见 `LinkeeOS/llm_route/README.zh-CN.md`。
