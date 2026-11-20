/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef __AGENT_OS_H__
#define __AGENT_OS_H__

/* Minimal OS abstraction for the agent components (llm_route,
 * proto_adapter).
 *
 * Backends:
 *   POSIX     (default)            NuttX, Linux, macOS
 *   FreeRTOS  (AGENT_OS_FREERTOS)   FreeRTOS kernel API, no POSIX layer
 *
 * Logging keeps the syslog() spelling on every backend so component code
 * does not change; on FreeRTOS it maps to agent_os_log(). */

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#if defined(AGENT_OS_FREERTOS)

#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"

typedef struct {
    SemaphoreHandle_t h;
#if configSUPPORT_STATIC_ALLOCATION
    StaticSemaphore_t buf;
#endif
    volatile uint8_t ready;
} agent_os_mutex_t;

/* Created on first lock, so static initialization needs no constructor. */
#define AGENT_OS_MUTEX_INITIALIZER { 0 }

typedef struct {
    SemaphoreHandle_t h;
#if configSUPPORT_STATIC_ALLOCATION
    StaticSemaphore_t buf;
#endif
} agent_os_sem_t;

typedef struct agent_os_thread_ctl* agent_os_thread_t;

#ifndef LOG_ERR
#define LOG_EMERG   0
#define LOG_ALERT   1
#define LOG_CRIT    2
#define LOG_ERR     3
#define LOG_WARNING 4
#define LOG_NOTICE  5
#define LOG_INFO    6
#define LOG_DEBUG   7
#endif

#define syslog agent_os_log

#else /* POSIX */

#include <pthread.h>
#include <semaphore.h>
#include <syslog.h>

typedef struct {
    pthread_mutex_t m;
} agent_os_mutex_t;

#define AGENT_OS_MUTEX_INITIALIZER { PTHREAD_MUTEX_INITIALIZER }

typedef struct {
    sem_t s;
} agent_os_sem_t;

typedef pthread_t agent_os_thread_t;

#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ── Mutex (non-recursive) ──────────────────────────────────── */

void agent_os_mutex_init(agent_os_mutex_t* m);
void agent_os_mutex_destroy(agent_os_mutex_t* m);
void agent_os_mutex_lock(agent_os_mutex_t* m);
void agent_os_mutex_unlock(agent_os_mutex_t* m);

/* ── Counting semaphore ─────────────────────────────────────── */

int  agent_os_sem_init(agent_os_sem_t* s, unsigned int count);
void agent_os_sem_destroy(agent_os_sem_t* s);
void agent_os_sem_post(agent_os_sem_t* s);
void agent_os_sem_wait(agent_os_sem_t* s);
/* 0 when taken, -1 on timeout. */
int  agent_os_sem_timedwait(agent_os_sem_t* s, uint32_t timeout_ms);

/* ── Threads ────────────────────────────────────────────────── *
 * A created thread must be either joined or detached exactly once.
 * stack_bytes 0 = backend default. The FreeRTOS backend runs the thread
 * at the creating task's priority. */

typedef void* (*agent_os_thread_fn)(void* arg);

int  agent_os_thread_create(agent_os_thread_t* t, const char* name,
                            size_t stack_bytes, agent_os_thread_fn fn,
                            void* arg);
int  agent_os_thread_join(agent_os_thread_t t);
int  agent_os_thread_detach(agent_os_thread_t t);

/* ── Time ───────────────────────────────────────────────────── */

uint32_t agent_os_ms(void);       /* monotonic, wraps after ~49 days */
uint32_t agent_os_sec(void);      /* monotonic */
uint64_t agent_os_wall_ms(void);  /* Unix epoch milliseconds */
void     agent_os_sleep_ms(uint32_t ms);

/* For backends without a real-time clock (FreeRTOS): tell the OSAL the
 * current Unix time once, e.g. after SNTP. Ignored on POSIX. */
void     agent_os_set_wall_ms(uint64_t now_ms);

/* ── Sockets (proto_adapter server side) ────────────────────── *
 * The host's accepted connection fd. FreeRTOS builds need lwIP
 * (AGENT_OS_LWIP) or BSD sockets (AGENT_OS_BSD_SOCKETS); otherwise these
 * return -1. */

ssize_t agent_os_send(int fd, const void* buf, size_t len);
ssize_t agent_os_recv(int fd, void* buf, size_t len);

/* ── Strings ────────────────────────────────────────────────── */

/* Case-insensitive strstr (ASCII); strcasestr is a GNU extension. */
char* agent_os_strcasestr(const char* haystack, const char* needle);

/* ── Logging (FreeRTOS backend) ─────────────────────────────── */

typedef void (*agent_os_log_fn)(int prio, const char* fmt, va_list ap);

void agent_os_log(int prio, const char* fmt, ...);
/* Route logs to the host's logger; NULL restores vprintf. */
void agent_os_set_log_hook(agent_os_log_fn fn);

#ifdef __cplusplus
}
#endif

#endif /* __AGENT_OS_H__ */
