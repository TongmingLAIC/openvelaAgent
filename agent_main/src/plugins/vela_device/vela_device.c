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

/* Device services on openvela: uORB topics and the vibrator API. */

#include <nuttx/config.h>

#include "agent_host.h"
#include "agent_plugin.h"
#include "vela_audio.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#ifdef CONFIG_UORB
#include <uORB/uORB.h>
#include <system/state.h>
#include <topics/algo_off_body.h>
#if __has_include(<fitness/algo_heartrate.h>)
#define HAS_HEARTRATE 1
#include <fitness/algo_heartrate.h>
#endif
#if __has_include(<fitness/algo_pedometer.h>)
#define HAS_PEDOMETER 1
#include <fitness/algo_pedometer.h>
#endif
#endif

#ifdef CONFIG_VIBRATOR
#include <vibrator_api.h>
#endif

#ifdef CONFIG_UORB
/* attempts > 1 rides out topics that start publishing after the agent;
 * health topics need it, system state topics do not. */
static int orb_read(const struct orb_metadata* meta, void* buf, int attempts)
{
    int fd = orb_subscribe(meta);
    if (fd < 0) {
        return -ENODEV;
    }
    int ret = -1;
    for (int i = 0; i < attempts; i++) {
        ret = orb_copy(meta, fd, buf);
        if (ret == 0) {
            break;
        }
        if (i + 1 < attempts) {
            usleep(100 * 1000);
        }
    }
    orb_unsubscribe(fd);
    return ret == 0 ? 0 : -EAGAIN;
}

static int dev_battery(agent_battery_t* out)
{
    struct battery_state bs;
    memset(&bs, 0, sizeof(bs));
    int rc = orb_read(ORB_ID(battery_state), &bs, 1);
    if (rc == 0) {
        out->level_pct = bs.level;
        out->charging = bs.state == 1;
        out->voltage_mv = bs.voltage;
        out->temp_dc = bs.temp;
    }
    return rc;
}

static int dev_wear_state(bool* worn)
{
    struct wear_state ws;
    memset(&ws, 0, sizeof(ws));
    int rc = orb_read(ORB_ID(wear_state), &ws, 1);
    if (rc == 0) {
        *worn = ws.wear == 1;
    }
    return rc;
}

static int dev_screen_state(bool* on)
{
    struct screen_onoff so;
    memset(&so, 0, sizeof(so));
    int rc = orb_read(ORB_ID(screen_onoff), &so, 1);
    if (rc == 0) {
        *on = so.onoff == 1;
    }
    return rc;
}

#ifdef HAS_HEARTRATE
static int dev_heart_rate(agent_heart_rate_t* out)
{
    struct algo_heartrate hr;
    memset(&hr, 0, sizeof(hr));
    int rc = orb_read(ORB_ID(algo_heartrate), &hr, 4);
    if (rc == 0) {
        out->bpm = (int)hr.bpm;
        out->timestamp_ms = 0;
    }
    return rc;
}
#endif

#ifdef HAS_PEDOMETER
static int dev_steps(agent_steps_t* out)
{
    struct algo_pedometer pd;
    memset(&pd, 0, sizeof(pd));
    int rc = orb_read(ORB_ID(algo_pedometer), &pd, 4);
    if (rc == 0) {
        out->steps = (uint32_t)pd.count;
        out->step_frequency = (float)pd.step_frequency;
    }
    return rc;
}
#endif

/* Sensor topics are opened by name and read once without blocking, so a
 * topic without a publisher reports absent instead of hanging. */
static int orb_read_named(const char* topic, void* buf, size_t size)
{
    int fd = orb_open(topic, 0, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        return -ENODEV;
    }
    ssize_t n = read(fd, buf, size);
    orb_close(fd);
    return n < (ssize_t)size ? -EAGAIN : 0;
}

static int dev_location(agent_location_t* out)
{
    struct sensor_gnss g;
    memset(&g, 0, sizeof(g));
    int rc = orb_read_named("sensor_gnss", &g, sizeof(g));
    if (rc == 0) {
        out->latitude = g.latitude;
        out->longitude = g.longitude;
        out->altitude = g.altitude;
        out->ground_speed = g.ground_speed;
        out->course = g.course;
        out->satellites_used = g.satellites_used;
        out->timestamp_us = g.timestamp;
    }
    return rc;
}

static int dev_sensor_read(agent_sensor_t sensor, agent_sensor_sample_t* out)
{
    union {
        struct sensor_accel accel;
        struct sensor_gyro gyro;
        struct sensor_baro baro;
        struct sensor_mag mag;
    } b;
    memset(&b, 0, sizeof(b));
    memset(out, 0, sizeof(*out));
    int rc;
    switch (sensor) {
    case AGENT_SENSOR_ACCEL:
        rc = orb_read_named("sensor_accel", &b.accel, sizeof(b.accel));
        out->v[0] = b.accel.x;
        out->v[1] = b.accel.y;
        out->v[2] = b.accel.z;
        out->timestamp_us = b.accel.timestamp;
        break;
    case AGENT_SENSOR_GYRO:
        rc = orb_read_named("sensor_gyro", &b.gyro, sizeof(b.gyro));
        out->v[0] = b.gyro.x;
        out->v[1] = b.gyro.y;
        out->v[2] = b.gyro.z;
        out->timestamp_us = b.gyro.timestamp;
        break;
    case AGENT_SENSOR_BARO:
        rc = orb_read_named("sensor_baro", &b.baro, sizeof(b.baro));
        out->pressure = b.baro.pressure;
        out->temperature = b.baro.temperature;
        out->timestamp_us = b.baro.timestamp;
        break;
    case AGENT_SENSOR_MAG:
        rc = orb_read_named("sensor_mag", &b.mag, sizeof(b.mag));
        out->v[0] = b.mag.x;
        out->v[1] = b.mag.y;
        out->v[2] = b.mag.z;
        out->timestamp_us = b.mag.timestamp;
        break;
    default:
        return -EINVAL;
    }
    return rc;
}
#endif /* CONFIG_UORB */

static bool dev_sensor_present(agent_sensor_t sensor)
{
    switch (sensor) {
    case AGENT_SENSOR_ACCEL:
        return access("/dev/accel0", F_OK) == 0;
    case AGENT_SENSOR_GYRO:
        return access("/dev/gyro0", F_OK) == 0;
    default:
        return false;
    }
}

#ifdef CONFIG_VIBRATOR
static int dev_vibrate(uint32_t duration_ms, uint8_t amplitude)
{
    return vibrator_play_oneshot(duration_ms, amplitude);
}
#endif

static const agent_device_ops_t s_ops = {
    .name = "vela",
#ifdef CONFIG_UORB
    .battery = dev_battery,
    .wear_state = dev_wear_state,
    .screen_state = dev_screen_state,
#ifdef HAS_HEARTRATE
    .heart_rate = dev_heart_rate,
#endif
#ifdef HAS_PEDOMETER
    .steps = dev_steps,
#endif
#endif
#ifdef CONFIG_VIBRATOR
    .vibrate = dev_vibrate,
#endif
#ifdef CONFIG_UORB
    .location = dev_location,
    .sensor_read = dev_sensor_read,
#endif
    .sensor_present = dev_sensor_present,
#ifdef CONFIG_AGENT_MAIN_CAMERA
    .camera_capture = vela_camera_capture,
#endif
    .media = &g_vela_media_ops,
    .audio = &g_vela_audio_ops,
};

static int vela_device_init(const agent_host_t* host)
{
    return host->register_device(&s_ops);
}

AGENT_PLUGIN(vela_device,
             .order = AGENT_ORDER_PLATFORM,
             .init = vela_device_init);
