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


/* POSIX backend: NuttX, Linux, macOS. */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "agent_os/agent_os.h"

#include <errno.h>
#include <sys/socket.h>
#include <time.h>

void agent_os_mutex_init(agent_os_mutex_t* m)
{
    pthread_mutex_init(&m->m, NULL);
}

void agent_os_mutex_destroy(agent_os_mutex_t* m)
{
    pthread_mutex_destroy(&m->m);
}

void agent_os_mutex_lock(agent_os_mutex_t* m)
{
    pthread_mutex_lock(&m->m);
}

void agent_os_mutex_unlock(agent_os_mutex_t* m)
{
    pthread_mutex_unlock(&m->m);
}

int agent_os_sem_init(agent_os_sem_t* s, unsigned int count)
{
    return sem_init(&s->s, 0, count) == 0 ? 0 : -1;
}

void agent_os_sem_destroy(agent_os_sem_t* s)
{
    sem_destroy(&s->s);
}

void agent_os_sem_post(agent_os_sem_t* s)
{
    sem_post(&s->s);
}

void agent_os_sem_wait(agent_os_sem_t* s)
{
    while (sem_wait(&s->s) != 0 && errno == EINTR) {
    }
}

int agent_os_sem_timedwait(agent_os_sem_t* s, uint32_t timeout_ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    int rc;
    do {
        rc = sem_timedwait(&s->s, &ts);
    } while (rc != 0 && errno == EINTR);
    return rc == 0 ? 0 : -1;
}

int agent_os_thread_create(agent_os_thread_t* t, const char* name,
                           size_t stack_bytes, agent_os_thread_fn fn,
                           void* arg)
{
    (void)name;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
#ifndef __NuttX__
    /* Sizes are chosen for RTOS targets; host libc code (resolver, stdio,
     * TLS) needs more, and a host only reserves the range. */
    if (stack_bytes > 0 && stack_bytes < 256 * 1024) {
        stack_bytes = 256 * 1024;
    }
#endif
    if (stack_bytes > 0) {
        /* Below the libc minimum this fails and the default is kept. */
        pthread_attr_setstacksize(&attr, stack_bytes);
    }
    int rc = pthread_create(t, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return rc == 0 ? 0 : -1;
}

int agent_os_thread_join(agent_os_thread_t t)
{
    return pthread_join(t, NULL) == 0 ? 0 : -1;
}

int agent_os_thread_detach(agent_os_thread_t t)
{
    return pthread_detach(t) == 0 ? 0 : -1;
}

static uint64_t clock_ms(clockid_t id)
{
    struct timespec ts;
    clock_gettime(id, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

uint32_t agent_os_ms(void)
{
    return (uint32_t)clock_ms(CLOCK_MONOTONIC);
}

uint32_t agent_os_sec(void)
{
    return (uint32_t)(clock_ms(CLOCK_MONOTONIC) / 1000u);
}

uint64_t agent_os_wall_ms(void)
{
    return clock_ms(CLOCK_REALTIME);
}

void agent_os_set_wall_ms(uint64_t now_ms)
{
    (void)now_ms;
}

void agent_os_sleep_ms(uint32_t ms)
{
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

ssize_t agent_os_send(int fd, const void* buf, size_t len)
{
    return send(fd, buf, len, 0);
}

ssize_t agent_os_recv(int fd, void* buf, size_t len)
{
    return recv(fd, buf, len, 0);
}
