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


/* FreeRTOS backend: kernel API only, no FreeRTOS-Plus-POSIX needed.
 * Requires INCLUDE_vTaskDelete, INCLUDE_uxTaskPriorityGet and
 * configUSE_COUNTING_SEMAPHORES; allocation is static when
 * configSUPPORT_STATIC_ALLOCATION is set, else dynamic. */

#include "agent_os/agent_os.h"

#include <stdlib.h>

#if defined(AGENT_OS_LWIP)
#include "lwip/sockets.h"
#elif defined(AGENT_OS_BSD_SOCKETS)
#include <sys/socket.h>
#endif

/* ── Mutex ──────────────────────────────────────────────────── */

static void mutex_create(agent_os_mutex_t* m)
{
#if configSUPPORT_STATIC_ALLOCATION
    m->h = xSemaphoreCreateMutexStatic(&m->buf);
#else
    m->h = xSemaphoreCreateMutex();
#endif
    m->ready = 1;
}

void agent_os_mutex_init(agent_os_mutex_t* m)
{
    mutex_create(m);
}

void agent_os_mutex_destroy(agent_os_mutex_t* m)
{
    if (m->ready) {
        vSemaphoreDelete(m->h);
        m->ready = 0;
    }
}

void agent_os_mutex_lock(agent_os_mutex_t* m)
{
    if (!m->ready) {
        /* First use of a statically initialized mutex. */
        taskENTER_CRITICAL();
        if (!m->ready) {
            mutex_create(m);
        }
        taskEXIT_CRITICAL();
    }
    xSemaphoreTake(m->h, portMAX_DELAY);
}

void agent_os_mutex_unlock(agent_os_mutex_t* m)
{
    xSemaphoreGive(m->h);
}

/* ── Semaphore ──────────────────────────────────────────────── */

#define SEM_MAX 0x7fff

int agent_os_sem_init(agent_os_sem_t* s, unsigned int count)
{
#if configSUPPORT_STATIC_ALLOCATION
    s->h = xSemaphoreCreateCountingStatic(SEM_MAX, count, &s->buf);
#else
    s->h = xSemaphoreCreateCounting(SEM_MAX, count);
#endif
    return s->h ? 0 : -1;
}

void agent_os_sem_destroy(agent_os_sem_t* s)
{
    vSemaphoreDelete(s->h);
}

void agent_os_sem_post(agent_os_sem_t* s)
{
    xSemaphoreGive(s->h);
}

void agent_os_sem_wait(agent_os_sem_t* s)
{
    xSemaphoreTake(s->h, portMAX_DELAY);
}

static TickType_t ms_to_ticks(uint32_t ms)
{
    TickType_t t = pdMS_TO_TICKS(ms);
    return (ms > 0 && t == 0) ? 1 : t;
}

int agent_os_sem_timedwait(agent_os_sem_t* s, uint32_t timeout_ms)
{
    return xSemaphoreTake(s->h, ms_to_ticks(timeout_ms)) == pdTRUE ? 0 : -1;
}

/* ── Threads ────────────────────────────────────────────────── */

/* Joining needs an exit signal the task gives before deleting itself.
 * The control block outlives the task until join or detach releases it. */
struct agent_os_thread_ctl {
    agent_os_thread_fn fn;
    void*              arg;
    SemaphoreHandle_t  done;
    bool               finished;
    bool               detached;
};

static void ctl_free(struct agent_os_thread_ctl* c)
{
    vSemaphoreDelete(c->done);
    vPortFree(c);
}

static void trampoline(void* p)
{
    struct agent_os_thread_ctl* c = (struct agent_os_thread_ctl*)p;
    c->fn(c->arg);

    taskENTER_CRITICAL();
    c->finished = true;
    bool detached = c->detached;
    taskEXIT_CRITICAL();

    if (detached) {
        ctl_free(c);
    } else {
        xSemaphoreGive(c->done);
    }
    vTaskDelete(NULL);
}

int agent_os_thread_create(agent_os_thread_t* t, const char* name,
                           size_t stack_bytes, agent_os_thread_fn fn,
                           void* arg)
{
    struct agent_os_thread_ctl* c = pvPortMalloc(sizeof(*c));
    if (!c) {
        return -1;
    }
    c->fn = fn;
    c->arg = arg;
    c->finished = false;
    c->detached = false;
    c->done = xSemaphoreCreateBinary();
    if (!c->done) {
        vPortFree(c);
        return -1;
    }

    configSTACK_DEPTH_TYPE depth = (configSTACK_DEPTH_TYPE)(
        stack_bytes / sizeof(StackType_t));
    if (depth < configMINIMAL_STACK_SIZE) {
        depth = configMINIMAL_STACK_SIZE;
    }
    if (xTaskCreate(trampoline, name ? name : "agent", depth, c,
                    uxTaskPriorityGet(NULL), NULL) != pdPASS) {
        ctl_free(c);
        return -1;
    }
    *t = c;
    return 0;
}

int agent_os_thread_join(agent_os_thread_t t)
{
    if (!t) {
        return -1;
    }
    xSemaphoreTake(t->done, portMAX_DELAY);
    ctl_free(t);
    return 0;
}

int agent_os_thread_detach(agent_os_thread_t t)
{
    if (!t) {
        return -1;
    }
    taskENTER_CRITICAL();
    bool finished = t->finished;
    t->detached = true;
    taskEXIT_CRITICAL();
    if (finished) {
        ctl_free(t);
    }
    return 0;
}

/* ── Time ───────────────────────────────────────────────────── */

static volatile uint64_t s_wall_offset_ms;

static uint64_t uptime_ms(void)
{
    return (uint64_t)xTaskGetTickCount() * 1000u / configTICK_RATE_HZ;
}

uint32_t agent_os_ms(void)
{
    return (uint32_t)uptime_ms();
}

uint32_t agent_os_sec(void)
{
    return (uint32_t)(uptime_ms() / 1000u);
}

uint64_t agent_os_wall_ms(void)
{
    return s_wall_offset_ms + uptime_ms();
}

void agent_os_set_wall_ms(uint64_t now_ms)
{
    s_wall_offset_ms = now_ms - uptime_ms();
}

void agent_os_sleep_ms(uint32_t ms)
{
    vTaskDelay(ms_to_ticks(ms));
}

/* ── Sockets ────────────────────────────────────────────────── */

ssize_t agent_os_send(int fd, const void* buf, size_t len)
{
#if defined(AGENT_OS_LWIP)
    return lwip_send(fd, buf, len, 0);
#elif defined(AGENT_OS_BSD_SOCKETS)
    return send(fd, buf, len, 0);
#else
    (void)fd;
    (void)buf;
    (void)len;
    return -1;
#endif
}

ssize_t agent_os_recv(int fd, void* buf, size_t len)
{
#if defined(AGENT_OS_LWIP)
    return lwip_recv(fd, buf, len, 0);
#elif defined(AGENT_OS_BSD_SOCKETS)
    return recv(fd, buf, len, 0);
#else
    (void)fd;
    (void)buf;
    (void)len;
    return -1;
#endif
}
