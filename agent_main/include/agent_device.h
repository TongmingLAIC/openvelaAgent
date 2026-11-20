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

/* Device services behind the core's device tools (get_battery, get_steps,
 * vibrate, ...). The tools and their JSON live in the core; a platform
 * plugin fills in the operations its hardware has. NULL means not
 * available, and the tool reports that instead of failing.
 *
 * Operations return 0, or a negative errno (-ENODEV when the sensor is
 * absent right now, -EAGAIN when it has no sample yet). */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int  level_pct;
    bool charging;
    int  voltage_mv;
    int  temp_dc;       /* 0.1 degree Celsius */
} agent_battery_t;

typedef struct {
    int      bpm;
    uint64_t timestamp_ms;   /* 0 = unknown */
} agent_heart_rate_t;

typedef struct {
    uint32_t steps;
    float    step_frequency;
} agent_steps_t;

typedef struct {
    double   latitude;
    double   longitude;
    double   altitude;
    double   ground_speed;
    double   course;
    uint32_t satellites_used;
    uint64_t timestamp_us;
} agent_location_t;

typedef enum {
    AGENT_SENSOR_ACCEL,
    AGENT_SENSOR_GYRO,
    AGENT_SENSOR_BARO,
    AGENT_SENSOR_MAG,
} agent_sensor_t;

/* v[] is x/y/z for accel, gyro and mag; baro uses pressure and
 * temperature. */
typedef struct {
    float    v[3];
    float    pressure;
    float    temperature;
    uint64_t timestamp_us;
} agent_sensor_sample_t;

/* Media player events. The values match the Vela media framework so the
 * Vela plugin can pass them through. NOP is a keep-alive; consumers
 * ignore it. */
enum {
    AGENT_MEDIA_EV_NOP = 0,
    AGENT_MEDIA_EV_PREPARED = 1,
    AGENT_MEDIA_EV_STARTED = 2,
    AGENT_MEDIA_EV_PAUSED = 3,
    AGENT_MEDIA_EV_STOPPED = 4,
    AGENT_MEDIA_EV_SEEKED = 5,
    AGENT_MEDIA_EV_COMPLETED = 6,
};

typedef void (*agent_media_event_cb)(void* cookie, int event, int result,
                                     const char* extra);

/* Asynchronous music player: commands return once sent, completion comes
 * as an event. One handle per playback session. */
typedef struct {
    void* (*open)(void);
    int (*close)(void* h);
    int (*set_event_cb)(void* h, void* cookie, agent_media_event_cb cb);
    int (*prepare)(void* h, const char* url, const char* options);
    int (*start)(void* h);
    int (*pause)(void* h);
    int (*stop)(void* h);
    int (*seek)(void* h, unsigned int position_ms);
    int (*get_position)(void* h, unsigned int* position_ms);
    int (*get_duration)(void* h, unsigned int* duration_ms);
    int (*set_volume)(int percent);   /* 0..100 */
} agent_media_ops_t;

/* PCM streams for the voice channel. dev is a platform hint (a device
 * path on Vela) and may be NULL for the default device. */
typedef struct {
    void* (*capture_open)(const char* dev, unsigned int rate,
                          unsigned int channels, unsigned int bits);
    int (*capture_start)(void* h);
    int (*capture_read)(void* h, void* buf, size_t len);
    void (*capture_close)(void* h);

    void* (*playback_open)(const char* dev, unsigned int rate,
                           unsigned int channels, unsigned int bits);
    int (*playback_write)(void* h, const void* buf, size_t len);
    void (*playback_stop)(void* h);
    void (*playback_close)(void* h);
} agent_audio_ops_t;

/* In-place processing of captured PCM (noise suppression, gain) before it
 * goes to speech recognition. */
typedef struct {
    void* (*open)(unsigned int rate, unsigned int channels);
    void (*process)(void* h, void* pcm, size_t len);
    void (*close)(void* h);
} agent_audio_preproc_ops_t;

typedef struct {
    const char* name;   /* for logs, e.g. "vela", "linux" */

    int (*battery)(agent_battery_t* out);
    int (*wear_state)(bool* worn);
    int (*screen_state)(bool* on);
    int (*heart_rate)(agent_heart_rate_t* out);
    int (*steps)(agent_steps_t* out);
    int (*stress)(int* level);
    int (*vibrate)(uint32_t duration_ms, uint8_t amplitude);

    int (*location)(agent_location_t* out);
    int (*sensor_read)(agent_sensor_t sensor, agent_sensor_sample_t* out);
    bool (*sensor_present)(agent_sensor_t sensor);

    /* One still frame, malloc'd; the caller frees it. JPEG when the
     * hardware encodes, otherwise raw Bayer BGGR of width x height. */
    int (*camera_capture)(int width, int height, uint8_t** data,
                          size_t* size);

    const agent_media_ops_t* media;
    const agent_audio_ops_t* audio;
    const agent_audio_preproc_ops_t* audio_preproc;

    /* Open an installed app by its package or URL, and return to the
     * home screen. Both run asynchronously on the UI thread. */
    int (*app_launch)(const char* package);
    int (*app_home)(void);
} agent_device_ops_t;

/* Merged view of all registered providers; never NULL. */
const agent_device_ops_t* agent_device(void);

#ifdef __cplusplus
}
#endif
