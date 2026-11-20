/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    AGENT_ROUTE_DIRECT_ANSWER = 0,
    AGENT_ROUTE_PLANNER_EXECUTE = 1,
} agent_route_t;

typedef struct {
    agent_route_t route;
    /* Pointer into a static reason string table; do not free. */
    const char *reason;
} agent_route_result_t;

/**
 * Classify the user input into one of the supported routes.
 *
 * Pure function: no daemon state, no I/O, no allocations beyond stack.
 * Returns AGENT_ROUTE_PLANNER_EXECUTE for NULL/empty input or any
 * internal classification failure (default-safe path).
 */
agent_route_result_t agent_route_classify(const char *user_text);

/**
 * Stable string name for the route, suitable for syslog and trace
 * output. Returns either "direct_answer" or "planner_execute".
 */
const char *agent_route_name(agent_route_t route);

#ifdef __cplusplus
}
#endif
