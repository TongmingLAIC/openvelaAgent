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

#include "vela_audio.h"

#include <math.h>

#include <media_defs.h>
#include <media_player.h>
#include <media_policy.h>

_Static_assert(AGENT_MEDIA_EV_NOP == MEDIA_EVENT_NOP &&
               AGENT_MEDIA_EV_PREPARED == MEDIA_EVENT_PREPARED &&
               AGENT_MEDIA_EV_STARTED == MEDIA_EVENT_STARTED &&
               AGENT_MEDIA_EV_PAUSED == MEDIA_EVENT_PAUSED &&
               AGENT_MEDIA_EV_STOPPED == MEDIA_EVENT_STOPPED &&
               AGENT_MEDIA_EV_SEEKED == MEDIA_EVENT_SEEKED &&
               AGENT_MEDIA_EV_COMPLETED == MEDIA_EVENT_COMPLETED,
               "media event codes are passed through unchanged");

/* Music stream volume index range of the media policy. */
#define VOL_MIN_IDX 0
#define VOL_MAX_IDX 15

static void* mp_open(void)
{
    return media_player_open(MEDIA_STREAM_MUSIC);
}

static int mp_close(void* h)
{
    return media_player_close(h, 0);
}

static int mp_set_event_cb(void* h, void* cookie, agent_media_event_cb cb)
{
    return media_player_set_event_callback(h, cookie, cb);
}

static int mp_seek(void* h, unsigned int position_ms)
{
    return media_player_seek(h, position_ms);
}

static int mp_set_volume(int percent)
{
    if (percent < 0) {
        percent = 0;
    } else if (percent > 100) {
        percent = 100;
    }
    int idx = VOL_MIN_IDX +
              (int)round((double)percent * (VOL_MAX_IDX - VOL_MIN_IDX) / 100.0);
    return media_policy_set_stream_volume(MEDIA_STREAM_MUSIC, idx);
}

const agent_media_ops_t g_vela_media_ops = {
    .open = mp_open,
    .close = mp_close,
    .set_event_cb = mp_set_event_cb,
    .prepare = media_player_prepare,
    .start = media_player_start,
    .pause = media_player_pause,
    .stop = media_player_stop,
    .seek = mp_seek,
    .get_position = media_player_get_position,
    .get_duration = media_player_get_duration,
    .set_volume = mp_set_volume,
};

static void* cap_open(const char* dev, unsigned int rate,
                      unsigned int channels, unsigned int bits)
{
    return vela_audio_capture_open(dev, rate, channels, bits);
}

static int cap_start(void* h)
{
    return vela_audio_capture_start(h);
}

static int cap_read(void* h, void* buf, size_t len)
{
    return vela_audio_capture_read(h, buf, len);
}

static void cap_close(void* h)
{
    vela_audio_capture_close(h);
}

static void* pb_open(const char* dev, unsigned int rate,
                     unsigned int channels, unsigned int bits)
{
    return vela_audio_playback_open(dev, rate, channels, bits);
}

static int pb_write(void* h, const void* buf, size_t len)
{
    return vela_audio_playback_write(h, buf, len);
}

static void pb_stop(void* h)
{
    vela_audio_playback_stop(h);
}

static void pb_close(void* h)
{
    vela_audio_playback_close(h);
}

const agent_audio_ops_t g_vela_audio_ops = {
    .capture_open = cap_open,
    .capture_start = cap_start,
    .capture_read = cap_read,
    .capture_close = cap_close,
    .playback_open = pb_open,
    .playback_write = pb_write,
    .playback_stop = pb_stop,
    .playback_close = pb_close,
};
