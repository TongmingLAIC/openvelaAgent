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

#pragma once
#include <stddef.h>

int tool_get_heartrate_execute(const char *input_json, char *output, size_t output_size);
int tool_get_steps_execute(const char *input_json, char *output, size_t output_size);
int tool_get_stress_execute(const char *input_json, char *output, size_t output_size);

int tool_get_user_profile_execute(const char *input_json, char *output, size_t output_size);

/* Fake user profile for debugging without sensor core */
struct fake_user_profile {
    float   weight_kg;  /* body weight in kg, <0 = not set */
    int     height_cm;  /* body height in cm, <0 = not set */
    int     gender;     /* 0=female, 1=male, -1=not set */
    int     age;        /* age in years, <0 = not set */
};

/* Fake data injection for debugging without sensors */
void tool_health_set_fake_hr(int bpm);       /* -1 to clear */
void tool_health_set_fake_stress(int value);  /* -1 to clear */
void tool_health_set_fake_worn(int worn);     /* -1=clear, 0=off, 1=on */
void tool_health_set_fake_profile(const struct fake_user_profile *profile);
const struct fake_user_profile *tool_health_get_fake_profile(void);
int  tool_health_get_fake_worn(void);
int  tool_health_get_fake_hr(void);     /* -1 = not faked */
