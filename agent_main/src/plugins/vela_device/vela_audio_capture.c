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

/* audio_capture.c — Audio capture via Vela media_recorder API.
 *
 * Wraps media_recorder in buffer mode into the simple
 * open / start / read / close API defined in audio_capture.h.
 *
 * Device-specific behavior is controlled by AGENT_VOICE_CHANNELS
 * and AGENT_VOICE_SAMPLE_RATE in agent_config.h (Kconfig overridable):
 *
 *   1ch 16kHz: simple mono capture, no DMIC policy.
 *   4ch 48kHz: MicChannelMask policy, 4ch→1ch downmix,
 *              48k→16k decimation. */

#include "vela_audio.h"
#include "agent_config.h"

#include <errno.h>
#include <media_recorder.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

/* Multi-channel DMIC devices need media_policy + event-based stop */
#if AGENT_VOICE_CHANNELS >= 4
#include <media_defs.h>
#include <media_policy.h>
#include <semaphore.h>
#endif

static const char* TAG = "audio_cap";

#define CAP_OPTIONS_LEN 128

/* ── Multi-channel DMIC configuration ───────────────────────── */
#if AGENT_VOICE_CHANNELS >= 4

#define STOP_TIMEOUT_SEC 3

/* MicChannelMask policy value — controls which DMICs the codec enables.
 * Without this, the driver defaults to all 6 DMICs (chmap=0x3f00),
 * causing overflow when the app only consumes 4 channels.
 * Exclude the same mask in audio_capture_close to restore defaults. */
#define AGENT_MIC_MASK "mic1|mic2|mic3|mic4"

#endif /* AGENT_VOICE_CHANNELS >= 4 */

/* Audio gain multiplier to compensate for multi-channel DMIC mixing.
 * Configurable via CONFIG_AGENT_MAIN_AUDIO_CAPTURE_GAIN in Kconfig. */
#ifdef CONFIG_AGENT_MAIN_AUDIO_CAPTURE_GAIN
#define AGENT_AUDIO_CAPTURE_GAIN CONFIG_AGENT_MAIN_AUDIO_CAPTURE_GAIN
#else
#define AGENT_AUDIO_CAPTURE_GAIN 6
#endif

struct audio_capture {
    void* recorder;
#if AGENT_VOICE_CHANNELS >= 4
    sem_t stop_sem; /* signaled when MEDIA_EVENT_STOPPED arrives */
#endif
};

static void* s_active_recorder;

/* ── Event callback (multi-channel only) ────────────────────── */
#if AGENT_VOICE_CHANNELS >= 4

static void recorder_event_cb(void* cookie, int event,
    int result, const char* extra)
{
    vela_audio_capture_t* cap = (vela_audio_capture_t*)cookie;

    (void)result;
    (void)extra;

    if (event == MEDIA_EVENT_STOPPED) {
        syslog(LOG_INFO, "[%s] MEDIA_EVENT_STOPPED received\n", TAG);
        sem_post(&cap->stop_sem);
    }
}

#endif /* AGENT_VOICE_CHANNELS >= 4 */

vela_audio_capture_t* vela_audio_capture_open(const char* dev_path,
    unsigned int sample_rate, unsigned int channels,
    unsigned int bits_per_sample)
{
    (void)dev_path; /* media framework handles routing */

    /* Guard against stale recorder from a previous session that was
     * not fully closed.  media_recorder_close is asynchronous — the
     * underlying pcm0c stream may still be releasing when we get
     * here.  Force-close the stale recorder and give the audio
     * framework time to finish cleanup. */
    if (s_active_recorder) {
        syslog(LOG_WARNING, "[%s] force closing stale recorder\n", TAG);
        media_recorder_stop(s_active_recorder);
        media_recorder_close(s_active_recorder);
        s_active_recorder = NULL;
        usleep(100000); /* 100ms — let pcm0c stream fully release */
    }

    vela_audio_capture_t* cap = calloc(1, sizeof(*cap));

    if (!cap) {
        return NULL;
    }

#if AGENT_VOICE_CHANNELS >= 4
    sem_init(&cap->stop_sem, 0, 0);

    /* Set MicChannelMask BEFORE opening recorder — this tells the
     * codec driver exactly which DMICs to enable, matching the
     * lumitest-validated configuration.  Without this, the driver
     * defaults to all 6 DMICs causing channel_map mismatch.
     * Only needed on devices with multi-DMIC arrays. */
    int policy_ret = media_policy_include("MicChannelMask",
        AGENT_MIC_MASK, MEDIA_POLICY_APPLY);
    if (policy_ret < 0) {
        syslog(LOG_WARNING,
            "[%s] MicChannelMask include failed: %d\n",
            TAG, policy_ret);
    } else {
        syslog(LOG_INFO,
            "[%s] MicChannelMask set: %s\n", TAG, AGENT_MIC_MASK);
    }
#endif /* AGENT_VOICE_CHANNELS >= 4 */

    cap->recorder = media_recorder_open(MEDIA_SOURCE_MIC);
    if (!cap->recorder) {
        syslog(LOG_ERR, "[%s] media_recorder_open failed\n", TAG);
#if AGENT_VOICE_CHANNELS >= 4
        media_policy_exclude("MicChannelMask",
            AGENT_MIC_MASK, MEDIA_POLICY_APPLY);
        sem_destroy(&cap->stop_sem);
#endif
        free(cap);
        return NULL;
    }

#if AGENT_VOICE_CHANNELS >= 4
    /* Register event callback to get notified when stop completes */
    media_recorder_set_event_callback(cap->recorder, cap,
        recorder_event_cb);
#endif

    /* Build options string for raw PCM capture */
    char opts[CAP_OPTIONS_LEN];

    if (channels == 1) {
        snprintf(opts, sizeof(opts),
            "format=s%ule:sample_rate=%u:ch_layout=mono",
            bits_per_sample, sample_rate);
    } else if (channels == 2) {
        snprintf(opts, sizeof(opts),
            "format=s%ule:sample_rate=%u:ch_layout=stereo",
            bits_per_sample, sample_rate);
    } else {
        /* Multi-channel (e.g. 4ch DMIC): use N.0 surround layout.
         * This matches the lumitest-validated configuration. */
        snprintf(opts, sizeof(opts),
            "format=s%ule:sample_rate=%u:ch_layout=%u.0",
            bits_per_sample, sample_rate, channels);
    }

    /* Buffer mode: url = NULL, read via media_recorder_read_data */
    int ret = media_recorder_prepare(cap->recorder, NULL, opts);

    if (ret < 0) {
        syslog(LOG_ERR, "[%s] prepare failed: %d\n", TAG, ret);
        media_recorder_close(cap->recorder);
#if AGENT_VOICE_CHANNELS >= 4
        media_policy_exclude("MicChannelMask",
            AGENT_MIC_MASK, MEDIA_POLICY_APPLY);
        sem_destroy(&cap->stop_sem);
#endif
        free(cap);
        return NULL;
    }

    syslog(LOG_INFO,
        "[%s] opened (%uHz %uch %ubit)\n",
        TAG, sample_rate, channels, bits_per_sample);
    s_active_recorder = cap->recorder;
    return cap;
}

int vela_audio_capture_start(vela_audio_capture_t* cap)
{
    if (!cap || !cap->recorder) {
        return -EINVAL;
    }

    int ret = media_recorder_start(cap->recorder);

    if (ret < 0) {
        syslog(LOG_ERR, "[%s] start failed: %d\n", TAG, ret);
        return ret;
    }

    syslog(LOG_INFO, "[%s] capture started\n", TAG);
    return 0;
}

int vela_audio_capture_read(vela_audio_capture_t* cap, void* buf, size_t len)
{
    if (!cap || !cap->recorder || !buf || len == 0) {
        return -EINVAL;
    }

    ssize_t n = media_recorder_read_data(cap->recorder, buf, len);

    /* ── Multi-channel downmix (4ch→1ch) ───────────────────── */
#if AGENT_VOICE_CHANNELS > 1
    if (n > 0) {
        int16_t* samples = (int16_t*)buf;
        int total_samples = (int)n / 2;
        int ch = AGENT_VOICE_CHANNELS;
        int frames = total_samples / ch;

        for (int f = 0; f < frames; f++) {
            int32_t sum = 0;

            for (int c = 0; c < ch; c++) {
                sum += samples[f * ch + c];
            }

            samples[f] = (int16_t)(sum / ch);
        }

        /* Update byte count: mono output is 1/ch of multi-channel input */
        n = frames * 2;
    }
#endif /* AGENT_VOICE_CHANNELS > 1 */

    /* ── Gain compensation ──────────────────────────────────── */
#if AGENT_AUDIO_CAPTURE_GAIN > 1
    if (n > 0) {
        int16_t* samples = (int16_t*)buf;
        int sample_count = (int)n / 2;

        for (int i = 0; i < sample_count; i++) {
            int32_t amplified = (int32_t)samples[i] * AGENT_AUDIO_CAPTURE_GAIN;

            /* Clamp to 16-bit range to prevent overflow */
            if (amplified > 32767) {
                amplified = 32767;
            } else if (amplified < -32768) {
                amplified = -32768;
            }

            samples[i] = (int16_t)amplified;
        }
    }
#endif /* AGENT_AUDIO_CAPTURE_GAIN > 1 */

    /* ── 48kHz→16kHz decimation ─────────────────────────────── */
#if AGENT_VOICE_SAMPLE_RATE == 48000
    if (n > 0) {
        int16_t* samples = (int16_t*)buf;
        int sample_count = (int)n / 2;
        int out_count = sample_count / 3;

        for (int i = 0; i < out_count; i++) {
            samples[i] = samples[i * 3];
        }

        n = out_count * 2;
    }
#endif /* AGENT_VOICE_SAMPLE_RATE == 48000 */

    return (int)n;
}

void vela_audio_capture_close(vela_audio_capture_t* cap)
{
    if (!cap) {
        return;
    }

    if (cap->recorder) {
        int ret;

#if AGENT_VOICE_CHANNELS >= 4
        /* Drain any stale sem posts from previous stop attempts */
        while (sem_trywait(&cap->stop_sem) == 0)
            ;
#endif

        /* media_recorder_stop() internally closes the audio stream
         * (af_stream_stop + af_stream_close).  media_recorder_close()
         * then tries af_stream_close again, which logs a harmless
         * "ERROR: status = 1" because the stream is already closed. */
        ret = media_recorder_stop(cap->recorder);
        if (ret < 0) {
            syslog(LOG_WARNING, "[%s] media_recorder_stop: %d\n",
                TAG, ret);
        }

#if AGENT_VOICE_CHANNELS >= 4
        /* Wait for MEDIA_EVENT_STOPPED with timeout.  Multi-channel
         * DMIC devices need this to ensure pcm0c stream is fully
         * released before closing the recorder. */
        struct timespec ts;

        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += STOP_TIMEOUT_SEC;

        if (sem_timedwait(&cap->stop_sem, &ts) != 0) {
            syslog(LOG_ERR,
                "[%s] MEDIA_EVENT_STOPPED timeout (%ds), "
                "forcing close\n", TAG, STOP_TIMEOUT_SEC);
        } else {
            syslog(LOG_INFO, "[%s] stop confirmed by event\n", TAG);
        }
#else
        /* Brief delay to let media framework's internal thread
         * finish processing the stop command before we close.
         * Without this, af_stream_close races with the recorder
         * thread's own close, causing "status = 1" errors. */
        usleep(50 * 1000);
#endif /* AGENT_VOICE_CHANNELS >= 4 */

        ret = media_recorder_close(cap->recorder);
        if (ret < 0) {
            syslog(LOG_WARNING, "[%s] media_recorder_close: %d\n",
                TAG, ret);
        }

        cap->recorder = NULL;
        s_active_recorder = NULL;
    }

#if AGENT_VOICE_CHANNELS >= 4
    sem_destroy(&cap->stop_sem);
#endif

    free(cap);

#if AGENT_VOICE_CHANNELS >= 4
    /* Restore MicChannelMask to default so other apps are not affected */
    media_policy_exclude("MicChannelMask",
        AGENT_MIC_MASK, MEDIA_POLICY_APPLY);
    syslog(LOG_INFO, "[%s] MicChannelMask restored\n", TAG);
#endif
}
