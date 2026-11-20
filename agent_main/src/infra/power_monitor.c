/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0.
 */

#include "infra/power_monitor.h"

#include "agent_compat.h"

#ifdef CONFIG_PM
#include <nuttx/atomic.h>
#include <nuttx/power/pm.h>

/* Older nuttx/atomic.h (e.g. rel-5.0) is a plain C11 wrapper without the
 * Linux-style atomic_t helpers.
 */
#ifndef atomic_read
typedef atomic_int atomic_t;
#  define atomic_read(obj)      atomic_load_explicit(obj, memory_order_relaxed)
#  define atomic_set(obj, val)  atomic_store_explicit(obj, val, memory_order_relaxed)
#endif
#endif

static const char *TAG = "power_mon";

#ifdef CONFIG_PM
static atomic_t s_pm_state;

static int power_monitor_prepare(struct pm_callback_s *cb,
                                 int domain,
                                 enum pm_state_e state)
{
    (void)cb;
    (void)domain;
    (void)state;
    return OK;
}

static void power_monitor_notify(struct pm_callback_s *cb,
                                 int domain,
                                 enum pm_state_e state)
{
    (void)cb;
    (void)domain;
    /* No logging here: this runs on every idle entry/exit, and on boards
     * where LOG_DEBUG is not masked the log output itself keeps waking the
     * CPU, flooding the console and starving other tasks.
     */
    atomic_set(&s_pm_state, (int32_t)state);
}

static struct pm_callback_s s_pm_cb = {
    .prepare = power_monitor_prepare,
    .notify = power_monitor_notify,
};
#endif

bool power_monitor_pm_enabled(void)
{
#ifdef CONFIG_PM
    return true;
#else
    return false;
#endif
}

int power_monitor_get_pm_state(void)
{
#ifdef CONFIG_PM
    return atomic_read(&s_pm_state);
#else
    return 0;
#endif
}

const char *power_monitor_pm_state_name(int state)
{
#ifdef CONFIG_PM
    switch ((enum pm_state_e)state) {
    case PM_RESTORE:
        return "PM_RESTORE";
    case PM_NORMAL:
        return "PM_NORMAL";
    case PM_IDLE:
        return "PM_IDLE";
    case PM_STANDBY:
        return "PM_STANDBY";
    case PM_SLEEP:
        return "PM_SLEEP";
    default:
        return "PM_UNKNOWN";
    }
#else
    (void)state;
    return "PM_DISABLED";
#endif
}

uint32_t power_monitor_scale_interval_ms(uint32_t base_ms,
                                         uint32_t idle_scale,
                                         uint32_t deep_scale)
{
    uint32_t scale = 1;

#ifdef CONFIG_PM
    switch ((enum pm_state_e)power_monitor_get_pm_state()) {
    case PM_IDLE:
        scale = idle_scale ? idle_scale : 1;
        break;
    case PM_STANDBY:
    case PM_SLEEP:
        scale = deep_scale ? deep_scale : 1;
        break;
    default:
        scale = 1;
        break;
    }
#else
    (void)idle_scale;
    (void)deep_scale;
#endif

    if (scale != 0 && base_ms > UINT32_MAX / scale) {
        return UINT32_MAX;
    }
    return base_ms * scale;
}

int power_monitor_init(void)
{
#ifdef CONFIG_PM
    enum pm_state_e state = pm_querystate(PM_IDLE_DOMAIN);
    atomic_set(&s_pm_state, (int32_t)state);
    syslog(LOG_INFO, "[%s] initial PM state: %s (%d)\n",
           TAG, power_monitor_pm_state_name((int)state), (int)state);

    if (pm_register(&s_pm_cb) != OK) {
        return ERROR;
    }
#else
    syslog(LOG_INFO, "[%s] CONFIG_PM disabled; PM monitor inactive\n", TAG);
#endif
    return OK;
}

void power_monitor_stop(void)
{
#ifdef CONFIG_PM
    pm_unregister(&s_pm_cb);
#endif
}
