/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

int power_monitor_init(void);
void power_monitor_stop(void);
bool power_monitor_pm_enabled(void);
int power_monitor_get_pm_state(void);
const char *power_monitor_pm_state_name(int state);
uint32_t power_monitor_scale_interval_ms(uint32_t base_ms,
                                         uint32_t idle_scale,
                                         uint32_t deep_scale);
