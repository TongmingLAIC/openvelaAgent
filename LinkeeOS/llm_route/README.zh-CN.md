# llm_route

[English](README.md) | 简体中文

面向嵌入式 Agent 的大模型路由与推理组件。宿主注入后端配置和 HTTP(S) 传输；
组件负责构建兼容 OpenAI 接口的请求，解析响应（工具调用、XML 兜底、推理内容），
处理图片、429 重试、故障切换，以及在高效档和强能力档之间按轮路由。

依赖：C11、cJSON 和 `agent_os`（`../../agent_os` 中的操作系统层）。
不包含 TLS、socket 和文件系统：传输由宿主通过回调提供。

## 平台

| 平台 | OS 后端 | 构建方式 | 验证情况 |
|---|---|---|---|
| NuttX / openvela | `agent_os_posix.c` | 在 apps 树中用 Kconfig + CMake（或 Makefile） | Cortex-M33 开发板，cmocka 57/57 |
| Linux / macOS | `agent_os_posix.c` | 本目录的独立 CMake | 主机，ASan/UBSan + TSan |
| FreeRTOS | `agent_os_freertos.c`（只用内核 API） | 独立 CMake，或把源文件加入固件工程 | FreeRTOS V11 POSIX 模拟器，57/57 |

### NuttX

打开 `CONFIG_LLM_ROUTE`（会选上 `CONFIG_AGENT_OS`）。选项位于
*Agent → llm_route*；`CONFIG_LLM_ROUTE_TEST` 会增加 NSH 命令 `cmocka_llm_route`。

### Linux

```
cmake -S frameworks/agent/LinkeeOS/llm_route -B build \
      -DLLM_ROUTE_CJSON_DIR=<cJSON 源码> \
      -DLLM_ROUTE_BUILD_TESTS=ON -DLLM_ROUTE_CMOCKA_DIR=<cmocka 源码>
cmake --build build && ctest --test-dir build --output-on-failure
```

`-DLLM_ROUTE_SANITIZE=ON` 开启 ASan/UBSan。如果应用同时使用 `proto_adapter`，
先加入 `proto_adapter`：这样 `llm_route` 会复用它的 OS 层和 cJSON 目标，不再
重复构建一份。

### FreeRTOS

可以用独立 CMake，加上 `-DLLM_ROUTE_OS=freertos
-DLLM_ROUTE_FREERTOS_INCLUDES="<内核 include>;<port>;<FreeRTOSConfig.h 所在目录>"`；
也可以把以下文件直接加入固件构建：

- `agent_os/src/agent_os_common.c`、`agent_os/src/agent_os_freertos.c`
- `LinkeeOS/llm_route/src/*.c`、cJSON
- 定义 `AGENT_OS_FREERTOS`；包含 `agent_os/include` 和 `LinkeeOS/llm_route/include`

FreeRTOSConfig.h 需要打开 `configUSE_MUTEXES`、`configUSE_COUNTING_SEMAPHORES`、
`INCLUDE_vTaskDelete`、`INCLUDE_uxTaskPriorityGet`。不需要 FreeRTOS-Plus-POSIX。
工作任务以创建者任务的优先级运行。

宿主还需提供：
- 传输回调（`llm_transport_t.request`），例如基于 mbedTLS + lwIP 或
  `esp_http_client`；
- 获得时间后（如 SNTP）调用 `agent_os_set_wall_ms()`，前提是宿主需要墙上时间；
  路由本身只用 tick 计数；
- 可选的 `agent_os_set_log_hook()`；默认日志输出到 `vprintf`。

在 `frameworks/agent/agent_os/tests/freertos_sim` 下做模拟器检查：

```
FREERTOS_KERNEL=<FreeRTOS-Kernel 源码> ./build.sh
EXTRA_CFLAGS=-DCONFIG_LLM_ROUTE_WORKER_POOL FREERTOS_KERNEL=... ./build.sh /tmp/pool
```

如果任何组件目标文件引用了 pthread 或 POSIX 信号量符号，脚本会报错。

## 配置

下表是 Kconfig 名称；独立 CMake 中去掉 `CONFIG_` 前缀；其他构建方式在编译命令行
中定义。所有选项都有默认值。

| 选项 | 默认值 | 作用 |
|---|---|---|
| `LLM_ROUTE_MAX_BACKENDS` | 4 | 后端槽位数（Cortex-M 上每个 672 B） |
| `LLM_ROUTE_MAX_INFLIGHT` | 2 | 并发推理数，即工作线程数 |
| `LLM_ROUTE_WORKER_STACKSIZE` | 8192 | 每个工作线程的栈大小（字节） |
| `LLM_ROUTE_WORKER_POOL` | n | 使用常驻工作线程，而不是每次调用创建一个线程 |
| `LLM_ROUTE_MAX_RESP_SIZE` | 131072 | 响应体上限（超过时报 "response too large"） |
| `LLM_ROUTE_MAX_TOOL_CALLS` | 4 | 每个响应保留的工具调用数 |
| `LLM_ROUTE_RATE_LIMIT_RETRIES` / `_RETRY_BASE_MS` | 3 / 2000 | 429 重试 |
| `LLM_ROUTE_MAX_SESSIONS` | 4 | 保存路由状态（hold、judge 结论）的会话数 |
| `LLM_ROUTE_CONFIDENCE_PCT` | 50 | 工具信号单独触发换档所需的置信度 |
| `LLM_ROUTE_CAPABLE_HOLD_TURNS` | 2 | 升档后保持在强能力档的调用次数（-1 表示一直保持） |
| `LLM_ROUTE_JUDGE_THRESHOLD_PCT` / `_JUDGE_TIMEOUT_MS` | 50 / 6000 | judge；运行时用 `llm_route_set_policy()` 打开 |

### 工作线程池

不用线程池时，每次推理都会创建一个线程，`join` 时销毁。打开
`LLM_ROUTE_WORKER_POOL` 后，`llm_route_init()` 创建 `MAX_INFLIGHT` 个等待任务的
工作线程，`llm_route_deinit()` 停止它们。这样栈会一直占用，但每次调用不再创建和
删除任务，也没有反复的栈分配。小型 RTOS 目标建议使用；NuttX/Linux 上两种方式都可以。

## 内存

Cortex-M33，`-Os` 级别构建：

| | text | data | bss |
|---|---|---|---|
| llm_route | 14.1 KB | 3.3 KB（路由表，含 4 个后端） | 1.5 KB |
| agent_os | 0.9 KB | 0 | 4 B |

运行时，每个进行中的推理占用：
- 工作线程栈（`WORKER_STACKSIZE`）；
- system prompt、消息和工具 JSON 的副本，以及据此构建的请求体（cJSON 树是临时的）；
- 响应体，从 4 KB 增长到最多 `MAX_RESP_SIZE`，以及解析时的解析树。

因此堆峰值约为请求大小的 3 倍加上响应大小的 2-3 倍。其中大部分是 Agent 的对话
历史和工具列表，由宿主控制。

小型 MCU 的建议最小配置（未在硬件上实测）：
`MAX_BACKENDS=2 MAX_INFLIGHT=1 WORKER_POOL=y MAX_RESP_SIZE=32768
MAX_TOOL_CALLS=2 MAX_SESSIONS=1`，关闭 judge。8 KB 工作线程栈是唯一在设备上验证过
的值，调小之前先确认栈使用量。
