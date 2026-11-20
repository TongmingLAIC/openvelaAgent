/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0.
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Returns a malloc'd reply when the request was handled without the LLM,
 * or NULL to fall through to the normal agent loop. */
char* tide_fast_path(const char* text);

#ifdef __cplusplus
}
#endif
