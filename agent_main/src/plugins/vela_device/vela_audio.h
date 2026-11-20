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

/* Vela media framework back ends of the device service; private to the
 * vela_device plugin. */

#include <stddef.h>

#include "agent_device.h"

typedef struct audio_capture vela_audio_capture_t;
typedef struct audio_playback vela_audio_playback_t;

vela_audio_capture_t* vela_audio_capture_open(const char* dev_path,
    unsigned int sample_rate, unsigned int channels,
    unsigned int bits_per_sample);
int vela_audio_capture_start(vela_audio_capture_t* cap);
int vela_audio_capture_read(vela_audio_capture_t* cap, void* buf,
    size_t len);
void vela_audio_capture_close(vela_audio_capture_t* cap);

vela_audio_playback_t* vela_audio_playback_open(const char* dev_path,
    unsigned int sample_rate, unsigned int channels,
    unsigned int bits_per_sample);
int vela_audio_playback_write(vela_audio_playback_t* pb, const void* buf,
    size_t len);
void vela_audio_playback_stop(vela_audio_playback_t* pb);
void vela_audio_playback_close(vela_audio_playback_t* pb);

extern const agent_audio_ops_t g_vela_audio_ops;
extern const agent_media_ops_t g_vela_media_ops;

#ifdef CONFIG_AGENT_MAIN_CAMERA
int vela_camera_capture(int width, int height, uint8_t** data,
                        size_t* size);
#endif
