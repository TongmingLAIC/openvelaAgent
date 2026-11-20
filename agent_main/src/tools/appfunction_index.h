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

#ifndef APPFUNCTION_INDEX_H
#define APPFUNCTION_INDEX_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Load /data/appfunction/index.json and register each AppFunction
 * as a tool provider in the tool registry.
 *
 * Call this during tool_registry_init() after builtin tools are registered.
 * @return number of functions loaded, or -1 on error
 */
int appfunction_index_load(void);

/**
 * Reload the index (e.g. after rpk install/uninstall).
 * Invalidates the tool registry to trigger rebuild.
 * @return number of functions loaded, or -1 on error
 */
int appfunction_index_reload(void);

#ifdef __cplusplus
}
#endif

#endif /* APPFUNCTION_INDEX_H */
