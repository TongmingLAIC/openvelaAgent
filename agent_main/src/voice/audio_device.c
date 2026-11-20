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

/* audio_capture / audio_playback on top of the device service, so the
 * voice channel does not depend on a platform audio API. */

#include "voice/audio_capture.h"
#include "voice/audio_playback.h"

#include <errno.h>

#include "agent_device.h"

static const agent_audio_ops_t* audio(void)
{
    return agent_device()->audio;
}

audio_capture_t* audio_capture_open(const char* dev_path,
    unsigned int sample_rate, unsigned int channels,
    unsigned int bits_per_sample)
{
    const agent_audio_ops_t* a = audio();
    if (!a || !a->capture_open) {
        return NULL;
    }
    return a->capture_open(dev_path, sample_rate, channels, bits_per_sample);
}

int audio_capture_start(audio_capture_t* cap)
{
    const agent_audio_ops_t* a = audio();
    return a && a->capture_start ? a->capture_start(cap) : -ENOSYS;
}

int audio_capture_read(audio_capture_t* cap, void* buf, size_t len)
{
    const agent_audio_ops_t* a = audio();
    return a && a->capture_read ? a->capture_read(cap, buf, len) : -ENOSYS;
}

void audio_capture_close(audio_capture_t* cap)
{
    const agent_audio_ops_t* a = audio();
    if (cap && a && a->capture_close) {
        a->capture_close(cap);
    }
}

audio_playback_t* audio_playback_open(const char* dev_path,
    unsigned int sample_rate, unsigned int channels,
    unsigned int bits_per_sample)
{
    const agent_audio_ops_t* a = audio();
    if (!a || !a->playback_open) {
        return NULL;
    }
    return a->playback_open(dev_path, sample_rate, channels,
                            bits_per_sample);
}

int audio_playback_write(audio_playback_t* pb, const void* buf, size_t len)
{
    const agent_audio_ops_t* a = audio();
    return a && a->playback_write ? a->playback_write(pb, buf, len)
                                  : -ENOSYS;
}

void audio_playback_stop(audio_playback_t* pb)
{
    const agent_audio_ops_t* a = audio();
    if (pb && a && a->playback_stop) {
        a->playback_stop(pb);
    }
}

void audio_playback_close(audio_playback_t* pb)
{
    const agent_audio_ops_t* a = audio();
    if (pb && a && a->playback_close) {
        a->playback_close(pb);
    }
}
