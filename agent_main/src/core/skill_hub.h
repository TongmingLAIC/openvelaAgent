/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0.
 */

#ifndef WATCH_AGENT_CORE_SKILL_HUB_H
#define WATCH_AGENT_CORE_SKILL_HUB_H

#include <stdbool.h>

/* True when at least one hub skill is enabled for this session. */
bool skill_hub_any_enabled(void);

/* True when an enabled hub skill has `word` in its title. */
bool skill_hub_title_enabled(const char* word);

/* Removes every skill enabled from the hub (skills/hub-*.md). */
void skill_hub_reset(void);

/* Handles /hub_list, /hub_enable, /music_state and /music_stop; returns malloc'd JSON or NULL if not a hub command. */
char* skill_hub_command(const char* content);

#endif /* WATCH_AGENT_CORE_SKILL_HUB_H */
