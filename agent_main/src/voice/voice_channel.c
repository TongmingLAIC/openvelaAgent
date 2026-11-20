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

#include "voice/voice_channel.h"
#ifdef CONFIG_AGENT_MAIN_DEBUG_COMMANDS
#include "channels/debug/cmd_voice.h"
#endif
#include "agent_host.h"
#include "agent_plugin.h"
#include "agent_device.h"
#include "core/message_bus.h"
#include "infra/config_store.h"
#include "agent_compat.h"
#include "agent_config.h"
#include "voice/audio_capture.h"
#include "voice/audio_playback.h"
#include "voice/voice_asr.h"
#include "voice/voice_tts.h"
#include "voice/volc_asr.h"
#include "voice/volc_tts.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char* TAG = "voice";
static int s_backends_registered;


/* ── Recording state machine (PTT mode) ─────────────────── */

enum voice_state {
    VOICE_IDLE = 0,
    VOICE_RECORDING,
    VOICE_STOPPING
};

/* ── Lock-free ring buffer for capture→ASR decoupling ───── */

#define RING_SLOT_SIZE 640  /* ~20ms at 16kHz/mono/16bit = 640 bytes */
#define RING_SLOT_COUNT 128 /* 128 × 640 = 81920 bytes ≈ 2.5s buffer */

typedef struct {
    unsigned char data[RING_SLOT_COUNT][RING_SLOT_SIZE];
    int len[RING_SLOT_COUNT]; /* actual bytes in each slot */
    volatile int head; /* written by producer (capture thread) */
    volatile int tail; /* read by consumer (ASR send thread) */
    sem_t avail; /* posted when new data available */
    volatile int done; /* set to 1 when capture thread exits */
} audio_ring_t;

static void ring_init(audio_ring_t* r)
{
    r->head = 0;
    r->tail = 0;
    r->done = 0;
    sem_init(&r->avail, 0, 0);
}

static void ring_destroy(audio_ring_t* r)
{
    sem_destroy(&r->avail);
}

/* Returns 0 on success, -1 if full (drop oldest) */
static int ring_push(audio_ring_t* r, const unsigned char* buf, int n)
{
    int next = (r->head + 1) % RING_SLOT_COUNT;

    if (next == r->tail) {
        /* Ring full — drop oldest slot to make room.
         * This prevents capture thread from ever blocking. */
        r->tail = (r->tail + 1) % RING_SLOT_COUNT;
    }

    int copy = n > RING_SLOT_SIZE ? RING_SLOT_SIZE : n;
    memcpy(r->data[r->head], buf, copy);
    r->len[r->head] = copy;
    r->head = next;
    sem_post(&r->avail);
    return 0;
}

/* Returns bytes read, 0 if done, blocks if empty */
static int ring_pop(audio_ring_t* r, unsigned char* buf, int cap)
{
    while (r->tail == r->head) {
        if (r->done) {
            return 0; /* no more data */
        }

        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100000000; /* 100ms timeout */
        if (ts.tv_nsec >= 1000000000) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000;
        }

        sem_timedwait(&r->avail, &ts);
    }

    int n = r->len[r->tail];
    if (n > cap) {
        n = cap;
    }

    memcpy(buf, r->data[r->tail], n);
    r->tail = (r->tail + 1) % RING_SLOT_COUNT;
    return n;
}

static struct {
    enum voice_state state;
    pthread_mutex_t lock;
    audio_capture_t* cap;
    unsigned char* pcm_buf; /* accumulated PCM data */
    size_t pcm_len; /* bytes recorded so far */
    size_t pcm_cap; /* buffer capacity */
    pthread_t rec_thread;
    pthread_t asr_thread; /* ASR send thread */
    audio_ring_t* ring; /* capture→ASR ring buffer */
    voice_asr_stream_t* asr_stream; /* streaming ASR handle */
    sem_t rec_ready; /* posted by recording_thread when ready to consume */
    volatile int tts_abort; /* set to 1 to stop active TTS playback */
    audio_playback_t* tts_pb; /* active TTS playback handle (or NULL) */
    pthread_mutex_t speak_lock; /* serialize concurrent speak calls */
} s_voice = {
    .state = VOICE_IDLE,
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .speak_lock = PTHREAD_MUTEX_INITIALIZER,
};

/* ── File-based helpers (kept for QEMU test commands) ──── */

static int read_pcm_file(const char* path,
    unsigned char** out, size_t* out_len)
{
    int fd = open(path, O_RDONLY);

    if (fd < 0) {
        syslog(LOG_ERR, "[%s] Cannot open %s: %d\n",
            TAG, path, errno);
        return -errno;
    }

    off_t fsize = lseek(fd, 0, SEEK_END);

    if (fsize <= 0 || (size_t)fsize > AGENT_VOICE_PCM_BUF_SIZE) {
        syslog(LOG_ERR, "[%s] File too large or empty: %ld\n",
            TAG, (long)fsize);
        close(fd);
        return -EFBIG;
    }

    lseek(fd, 0, SEEK_SET);

    unsigned char* buf = malloc((size_t)fsize);

    if (!buf) {
        close(fd);
        return -ENOMEM;
    }

    ssize_t nread = read(fd, buf, (size_t)fsize);

    close(fd);

    if (nread != (ssize_t)fsize) {
        free(buf);
        return -EIO;
    }

    *out = buf;
    *out_len = (size_t)fsize;
    return 0;
}

static int write_pcm_file(const char* path,
    const unsigned char* data, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    if (fd < 0) {
        syslog(LOG_ERR, "[%s] Cannot create %s: %d\n",
            TAG, path, errno);
        return -errno;
    }

    ssize_t nw = write(fd, data, len);

    close(fd);
    return (nw == (ssize_t)len) ? 0 : -EIO;
}

/* ── Recording cleanup helper ────────────────────────────── */

static __attribute__((unused)) void recording_cleanup_locked(voice_asr_stream_t* stream)
{
    /* Abort streaming ASR if active */
    if (stream) {
        voice_asr_stream_abort(stream);
        s_voice.asr_stream = NULL;
    }

    /* Close capture device */
    if (s_voice.cap) {
        audio_capture_close(s_voice.cap);
        s_voice.cap = NULL;
    }

    /* Free PCM buffer */
    free(s_voice.pcm_buf);
    s_voice.pcm_buf = NULL;
    s_voice.pcm_len = 0;

    /* Reset state to IDLE */
    s_voice.state = VOICE_IDLE;
}

/* Allocate fallback PCM buffer (must hold lock) */
static __attribute__((unused)) int alloc_fallback_buffer_locked(void)
{
    if (s_voice.pcm_buf) {
        return 0;
    }

    s_voice.pcm_buf = malloc(s_voice.pcm_cap);
    if (!s_voice.pcm_buf) {
        syslog(LOG_ERR, "[%s] fallback buffer alloc failed\n", TAG);
        return -ENOMEM;
    }

    s_voice.pcm_len = 0;
    return 0;
}

/* Accumulate PCM chunk to fallback buffer (must hold lock) */
static void accumulate_pcm_locked(const unsigned char* chunk, size_t len)
{
    if (s_voice.pcm_buf && s_voice.pcm_len + len <= s_voice.pcm_cap) {
        memcpy(s_voice.pcm_buf + s_voice.pcm_len, chunk, len);
        s_voice.pcm_len += len;
    }
}

/* Process one audio chunk: accumulate to fallback buffer only.
 * ASR sending is now done by the separate asr_send_thread. */
static __attribute__((unused)) void accumulate_chunk(const unsigned char* chunk, size_t len)
{
    pthread_mutex_lock(&s_voice.lock);
    accumulate_pcm_locked(chunk, len);
    pthread_mutex_unlock(&s_voice.lock);
}

/* ── ASR send thread — reads from ring buffer, sends to ASR ── */

#define ASR_SEND_STACK (16 * 1024)

static void* asr_send_thread(void* arg)
{
    (void)arg;
    unsigned char buf[RING_SLOT_SIZE];
    size_t total_sent = 0;
    int chunks_sent = 0;

    /* Get the ASR stream handle */
    pthread_mutex_lock(&s_voice.lock);
    voice_asr_stream_t* stream = s_voice.asr_stream;
    s_voice.asr_stream = NULL; /* thread now owns it */
    pthread_mutex_unlock(&s_voice.lock);

    if (!stream) {
        stream = voice_asr_stream_open();
        if (!stream) {
            syslog(LOG_WARNING,
                "[%s] ASR send: no stream available\n", TAG);
            return NULL;
        }
    }

    syslog(LOG_INFO, "[%s] ASR send thread started\n", TAG);

    struct timespec send_t0;
    clock_gettime(CLOCK_MONOTONIC, &send_t0);

    while (1) {
        int n = ring_pop(s_voice.ring, buf, sizeof(buf));
        if (n <= 0) {
            break; /* ring done, capture thread exited */
        }

        int ret = voice_asr_stream_send(stream, buf, n);
        if (ret != 0) {
            syslog(LOG_ERR,
                "[%s] ASR stream send failed: %d\n", TAG, ret);
            /* Don't abort the stream here — the recv thread may
             * already have recognized text (server VAD detected
             * end of speech and closed the connection).  Keep the
             * stream so voice_channel_stop can call stream_finish
             * to retrieve the result. */
            break;
        }

        if (chunks_sent == 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            long first_ms = (now.tv_sec - send_t0.tv_sec) * 1000
                + (now.tv_nsec - send_t0.tv_nsec) / 1000000;
            syslog(LOG_INFO,
                "[%s] ASR first chunk sent: %ldms after thread start, %d bytes\n",
                TAG, first_ms, n);
        }

        total_sent += n;
        chunks_sent++;
    }

    syslog(LOG_INFO,
        "[%s] ASR send thread exit: %d chunks, %zu bytes\n",
        TAG, chunks_sent, total_sent);

    /* Store stream back for voice_channel_stop to finish */
    pthread_mutex_lock(&s_voice.lock);
    s_voice.asr_stream = stream;
    pthread_mutex_unlock(&s_voice.lock);

    return NULL;
}

/* ── Recording thread (PTT mode) — capture only, no network ── */

static void* recording_thread(void* arg)
{
    (void)arg;
    unsigned char chunk[AGENT_ASR_CHUNK_SIZE];
    size_t total_bytes_read = 0;
    int chunk_count = 0;
    int abnormal_exit = 0;

    const agent_audio_preproc_ops_t* preproc = agent_device()->audio_preproc;
    void* pp = preproc ? preproc->open(AGENT_VOICE_SAMPLE_RATE, 1) : NULL;

    /* Dump captured PCM to file for debugging.
     * Use /sdcard (SD card) instead of /data (internal flash) to avoid
     * slow flash I/O blocking the capture read loop and causing
     * AP-side buffer overflow.
     * Set to -1 to disable dump entirely for production. */
#ifdef CONFIG_AGENT_MAIN_AUDIO_DUMP
    int dump_fd = open("/sdcard/cap_dump.pcm", O_WRONLY | O_CREAT | O_TRUNC, 0644);
#else
    int dump_fd = -1;
#endif
    if (dump_fd < 0) {
        syslog(LOG_WARNING, "[%s] cannot open dump file: %d\n", TAG, errno);
    }

    syslog(LOG_INFO, "[%s] recording thread started (capture only)\n", TAG);

    /* Signal voice_channel_start() that we are ready to consume
     * audio frames. */
    sem_post(&s_voice.rec_ready);

    /* Accumulation buffer: batch small post-downsample chunks into
     * ring-buffer-sized pushes to avoid wasting ring slots on tiny
     * fragments (32-340 bytes each after 48k→16k decimation). */
    unsigned char accum[RING_SLOT_SIZE];
    int accum_len = 0;

    while (1) {
        pthread_mutex_lock(&s_voice.lock);
        enum voice_state st = s_voice.state;
        pthread_mutex_unlock(&s_voice.lock);

        if (st != VOICE_RECORDING) {
            break;
        }

        int n = audio_capture_read(s_voice.cap,
            chunk, sizeof(chunk));

        if (n <= 0) {
            syslog(LOG_WARNING,
                "[%s] capture read returned %d, stopping\n", TAG, n);
            abnormal_exit = 1;
            break;
        }

        total_bytes_read += (size_t)n;
        chunk_count++;

        /* Skip initial transient frames from DMIC power-on.
         * When the codec enables digital microphones, the first few
         * frames contain power-on transients (peak=32768 clipping)
         * that confuse the ASR engine.  Discard the first ~100ms
         * of audio (roughly 5 frames at 48kHz/4ch/7680B chunks,
         * which after downmix+decimate become ~20ms each). */
#define SKIP_INITIAL_FRAMES 5
        if (chunk_count <= SKIP_INITIAL_FRAMES) {
            if (chunk_count == SKIP_INITIAL_FRAMES) {
                syslog(LOG_INFO,
                    "[%s] skipped %d initial transient frames\n",
                    TAG, SKIP_INITIAL_FRAMES);
            }
            continue;
        }

        /* Log audio level periodically */
        if (chunk_count <= 3 || chunk_count % 50 == 0) {
            int16_t* samples = (int16_t*)chunk;
            int sample_count = n / 2;
            int32_t peak = 0;

            for (int i = 0; i < sample_count; i++) {
                int32_t v = samples[i] < 0 ? -samples[i] : samples[i];
                if (v > peak) {
                    peak = v;
                }
            }
            syslog(LOG_INFO,
                "[%s] chunk#%d: %d bytes, peak=%ld\n",
                TAG, chunk_count, n, (long)peak);
        }

        if (pp) {
            preproc->process(pp, chunk, (size_t)n);
        }

        /* Dump to file for debugging */
        if (dump_fd >= 0) {
            write(dump_fd, chunk, (size_t)n);
        }

        /* Accumulate into batch buffer, push to ring when full.
         * This prevents wasting ring slots on tiny chunks. */
        int remaining = n;
        const unsigned char* src = chunk;

        while (remaining > 0) {
            int space = RING_SLOT_SIZE - accum_len;
            int copy = (remaining < space) ? remaining : space;

            memcpy(accum + accum_len, src, copy);
            accum_len += copy;
            src += copy;
            remaining -= copy;

            if (accum_len >= RING_SLOT_SIZE) {
                ring_push(s_voice.ring, accum, accum_len);
                accum_len = 0;
            }
        }
    }

    if (pp) {
        preproc->close(pp);
    }

    /* Flush any remaining accumulated data */
    if (accum_len > 0) {
        ring_push(s_voice.ring, accum, accum_len);
        accum_len = 0;
    }

    /* Signal ASR send thread that capture is done */
    s_voice.ring->done = 1;
    sem_post(&s_voice.ring->avail);

    /* Close dump file */
    if (dump_fd >= 0) {
        close(dump_fd);
        syslog(LOG_INFO, "[%s] PCM dump saved to /sdcard/cap_dump.pcm\n", TAG);
    }

    if (abnormal_exit) {
        pthread_mutex_lock(&s_voice.lock);
        if (s_voice.state == VOICE_RECORDING) {
            syslog(LOG_WARNING, "[%s] abnormal exit, cleaning up\n", TAG);
            /* Don't call recording_cleanup_locked here — let stop handle it */
        }
        pthread_mutex_unlock(&s_voice.lock);
    }

    syslog(LOG_INFO,
        "[%s] recording thread exit: %d chunks, %zu bytes%s\n",
        TAG, chunk_count, total_bytes_read,
        abnormal_exit ? " (abnormal)" : "");
    return NULL;
}

/* ── ASR worker thread ──────────────────────────────────── */

#define ASR_THREAD_STACK (24 * 1024)

static void* asr_and_dispatch(void* arg)
{
    unsigned char* pcm = (unsigned char*)arg;
    size_t pcm_len;

    /* pcm_len is stored in the first sizeof(size_t) bytes */
    memcpy(&pcm_len, pcm, sizeof(size_t));
    const unsigned char* audio = pcm + sizeof(size_t);

    syslog(LOG_INFO, "[%s] ASR: recognizing %zu bytes\n",
        TAG, pcm_len);

    char text[512];
    int ret = voice_asr_recognize(audio, pcm_len,
        text, sizeof(text));

    if (ret == 0 && text[0] != '\0') {
        syslog(LOG_INFO, "[%s] ASR result: %s\n", TAG, text);
        printf("ASR: %s\n", text);

        agent_msg_t msg;

        memset(&msg, 0, sizeof(msg));
        strncpy(msg.channel, AGENT_CHAN_VOICE,
            sizeof(msg.channel) - 1);
        strncpy(msg.chat_id, "voice",
            sizeof(msg.chat_id) - 1);
        msg.content = strdup(text);
        if (msg.content) {
            message_bus_push_inbound(&msg);
        }
    } else {
        syslog(LOG_WARNING, "[%s] ASR failed or empty: %d\n",
            TAG, ret);
    }

    free(pcm);
    return NULL;
}

/* ── TTS streaming callback ──────────────────────────────── */

static struct timespec s_tts_start;
static int s_tts_first_chunk;
static struct timespec s_asr_done_ts;

/* Forward declaration for tts_cb_ctx used by tts_stream_cb */
struct tts_cb_ctx {
    audio_playback_t* pb;
    int open_failed;
};

static int tts_stream_cb(const unsigned char* pcm_data,
    size_t pcm_len, int is_last, void* user_data)
{
    struct tts_cb_ctx* ctx = (struct tts_cb_ctx*)user_data;

    /* Abort early if PTT recording started */
    if (s_voice.tts_abort) {
        return -ECANCELED;
    }

    if (pcm_data && pcm_len > 0) {
        /* Lazy-open playback on first audio chunk.  This avoids
         * the race where AP-side starts reading rpmsg before we
         * have any data to write. */
        if (!ctx->pb && !ctx->open_failed) {
            /* TTS output from Volcano is 24kHz mono PCM.
             * Must match the actual TTS data format, not capture config. */
            ctx->pb = audio_playback_open(
                AGENT_AUDIO_PLAYBACK_DEV,
                AGENT_TTS_WS_SAMPLE_RATE,
                1,
                AGENT_VOICE_BITS);
            if (!ctx->pb) {
                syslog(LOG_ERR, "[%s] playback open failed\n", TAG);
                ctx->open_failed = 1;
                return -EIO;
            }

            /* Register so voice_channel_start() can abort */
            pthread_mutex_lock(&s_voice.lock);
            s_voice.tts_pb = ctx->pb;
            pthread_mutex_unlock(&s_voice.lock);
        }

        if (!s_tts_first_chunk) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            long ms = (now.tv_sec - s_tts_start.tv_sec) * 1000
                + (now.tv_nsec - s_tts_start.tv_nsec) / 1000000;
            syslog(LOG_INFO, "[%s] TTS first chunk: %ldms\n",
                TAG, ms);
            s_tts_first_chunk = 1;
        }

        if (ctx->pb) {
            audio_playback_write(ctx->pb, pcm_data, pcm_len);
        }
    }

    (void)is_last;
    return 0;
}

/* ── Public API ──────────────────────────────────────────── */

int voice_channel_init(void)
{
    syslog(LOG_INFO, "[%s] Voice channel initializing\n", TAG);

    /* Reset state on init — static vars may persist across process restarts
     * in NuttX depending on how the binary is loaded. */
    s_voice.state = VOICE_IDLE;
    s_voice.cap = NULL;
    s_voice.pcm_buf = NULL;
    s_voice.pcm_len = 0;
    s_voice.asr_stream = NULL;
    s_voice.tts_abort = 0;
    s_voice.tts_pb = NULL;
    sem_init(&s_voice.rec_ready, 0, 0);

    /* Reset backend registration flag so backends are re-registered
     * on restart (quit → agent). Static vars persist in NuttX. */
    s_backends_registered = 0;

    if (!s_backends_registered) {
        volc_tts_register();
        volc_asr_register();
        s_backends_registered = 1;
    }

    return 0;
}

void voice_channel_cleanup(void)
{
    syslog(LOG_INFO, "[%s] Cleanup: releasing audio resources\n", TAG);

    /* 1. Abort active TTS playback (releases pcm2p rpmsg) */
    pthread_mutex_lock(&s_voice.lock);
    if (s_voice.tts_pb) {
        syslog(LOG_INFO, "[%s] Cleanup: aborting active TTS\n", TAG);
        s_voice.tts_abort = 1;
        audio_playback_stop(s_voice.tts_pb);
    }
    pthread_mutex_unlock(&s_voice.lock);

    /* Wait for any in-flight speak() to finish closing playback.
     * speak() holds speak_lock for its entire duration. */
    pthread_mutex_lock(&s_voice.speak_lock);
    pthread_mutex_unlock(&s_voice.speak_lock);

    /* 2. Stop active recording (releases pcm0c rpmsg) */
    pthread_mutex_lock(&s_voice.lock);
    if (s_voice.state == VOICE_RECORDING) {
        syslog(LOG_INFO, "[%s] Cleanup: stopping active recording\n", TAG);
        s_voice.state = VOICE_STOPPING;
        pthread_mutex_unlock(&s_voice.lock);

        /* Join threads — they check state and exit */
        pthread_join(s_voice.rec_thread, NULL);
        pthread_join(s_voice.asr_thread, NULL);

        /* Clean up ring buffer */
        if (s_voice.ring) {
            ring_destroy(s_voice.ring);
            free(s_voice.ring);
            s_voice.ring = NULL;
        }

        /* Close capture device */
        if (s_voice.cap) {
            audio_capture_close(s_voice.cap);
            s_voice.cap = NULL;
        }

        /* Abort streaming ASR */
        if (s_voice.asr_stream) {
            voice_asr_stream_abort(s_voice.asr_stream);
            s_voice.asr_stream = NULL;
        }

        free(s_voice.pcm_buf);
        s_voice.pcm_buf = NULL;
        s_voice.pcm_len = 0;
        s_voice.state = VOICE_IDLE;
    } else {
        /* Not recording, but capture device might be stale from
         * a previous abnormal exit (NuttX static var persistence) */
        if (s_voice.cap) {
            syslog(LOG_WARNING,
                "[%s] Cleanup: closing stale capture device\n", TAG);
            audio_capture_close(s_voice.cap);
            s_voice.cap = NULL;
        }
        pthread_mutex_unlock(&s_voice.lock);
    }

    sem_destroy(&s_voice.rec_ready);
    syslog(LOG_INFO, "[%s] Cleanup complete\n", TAG);
}

int voice_channel_start(void)
{
    pthread_mutex_lock(&s_voice.lock);
    if (s_voice.state != VOICE_IDLE) {
        pthread_mutex_unlock(&s_voice.lock);
        syslog(LOG_WARNING, "[%s] already recording\n", TAG);
        return -EBUSY;
    }

    /* Drain stale sem posts from previous sessions to prevent
     * sem_wait returning immediately before thread is ready. */
    while (sem_trywait(&s_voice.rec_ready) == 0)
        ;

    /* ── AEC workaround: stop active TTS to prevent echo ── */
    if (s_voice.tts_pb) {
        syslog(LOG_INFO,
            "[%s] PTT: stopping active TTS to prevent echo\n", TAG);
        s_voice.tts_abort = 1;
        audio_playback_stop(s_voice.tts_pb);

        /* Release lock so the speak thread can finish closing the
         * playback device.  Without this, we hold the lock through
         * the entire ASR pre-connect (300-800ms), blocking the speak
         * thread from calling audio_playback_close().  The playback
         * device stays open while we open the capture device, and on
         * some hardware the shared codec (ci2s) gets confused, causing
         * incomplete or corrupted recording. */
        pthread_mutex_unlock(&s_voice.lock);

        /* Wait for the speak thread to finish — speak_lock is held
         * for the entire duration of voice_channel_speak(). */
        pthread_mutex_lock(&s_voice.speak_lock);
        pthread_mutex_unlock(&s_voice.speak_lock);

        syslog(LOG_INFO,
            "[%s] PTT: TTS playback fully closed\n", TAG);

        /* Re-acquire state lock and re-check — another thread may
         * have started recording while we released the lock. */
        pthread_mutex_lock(&s_voice.lock);
        if (s_voice.state != VOICE_IDLE) {
            pthread_mutex_unlock(&s_voice.lock);
            syslog(LOG_WARNING, "[%s] state changed during TTS stop\n", TAG);
            return -EBUSY;
        }
    }

    /* PCM buffer — always allocated so batch fallback has complete
     * audio if streaming ASR disconnects mid-session. */
    s_voice.pcm_cap = AGENT_VOICE_PCM_BUF_SIZE;
    s_voice.pcm_buf = malloc(s_voice.pcm_cap);
    s_voice.pcm_len = 0;
    s_voice.asr_stream = NULL;

    if (!s_voice.pcm_buf) {
        syslog(LOG_ERR, "[%s] pcm_buf alloc failed\n", TAG);
        pthread_mutex_unlock(&s_voice.lock);
        return -ENOMEM;
    }

    /* Pre-open streaming ASR session HERE (before spawning the
     * recording thread) so that TLS handshake (~300-800ms) completes
     * before audio capture starts.  Without this, the handshake runs
     * inside recording_thread while audio is already flowing, causing
     * the first 300-800ms of speech to be lost.
     *
     * If the pre-open fails we fall back to batch mode as before. */
    voice_asr_stream_t* pre_stream = voice_asr_stream_open();
    if (!pre_stream) {
        syslog(LOG_WARNING,
            "[%s] pre-open ASR failed, will retry in thread\n", TAG);
    } else {
        syslog(LOG_INFO, "[%s] ASR pre-connected\n", TAG);
        s_voice.asr_stream = pre_stream;
    }

    /* Open capture device (but do NOT start yet — start after the
     * recording thread is spawned so the consumer is ready before
     * audio frames begin flowing, preventing media_recorder queue
     * overflow "data queue is more than max count(4)"). */
    s_voice.cap = audio_capture_open(
        AGENT_AUDIO_CAPTURE_DEV,
        AGENT_VOICE_SAMPLE_RATE,
        AGENT_VOICE_CHANNELS,
        AGENT_VOICE_BITS);

    if (!s_voice.cap) {
        if (pre_stream) {
            voice_asr_stream_abort(pre_stream);
            s_voice.asr_stream = NULL;
        }
        pthread_mutex_unlock(&s_voice.lock);
        syslog(LOG_ERR, "[%s] capture open failed\n", TAG);
        return -EIO;
    }

    s_voice.state = VOICE_RECORDING;

    /* Allocate ring buffer for capture→ASR decoupling */
    s_voice.ring = calloc(1, sizeof(audio_ring_t));
    if (!s_voice.ring) {
        syslog(LOG_ERR, "[%s] ring buffer alloc failed\n", TAG);
        if (pre_stream) {
            voice_asr_stream_abort(pre_stream);
            s_voice.asr_stream = NULL;
        }
        audio_capture_close(s_voice.cap);
        s_voice.cap = NULL;
        free(s_voice.pcm_buf);
        s_voice.pcm_buf = NULL;
        s_voice.state = VOICE_IDLE;
        pthread_mutex_unlock(&s_voice.lock);
        return -ENOMEM;
    }
    ring_init(s_voice.ring);

    pthread_mutex_unlock(&s_voice.lock);

    /* Spawn recording thread BEFORE starting capture */
    pthread_attr_t attr;

    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, AGENT_VOICE_STACK);

    /* Set high priority for recording thread to minimize capture
     * overflow.  The thread reads audio from AP-side pcm0c via rpmsg
     * and sends to ASR — if it gets preempted, AP-side buffers
     * overflow because the 6-channel DMIC produces data fast. */
    struct sched_param sched;
    sched.sched_priority = AGENT_VOICE_PRIO + 10;
    pthread_attr_setschedparam(&attr, &sched);
    pthread_attr_setschedpolicy(&attr, SCHED_FIFO);
    pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);

    int ret = pthread_create(&s_voice.rec_thread, &attr,
        recording_thread, NULL);

    pthread_attr_destroy(&attr);

    if (ret != 0) {
        pthread_mutex_lock(&s_voice.lock);
        s_voice.state = VOICE_IDLE;
        audio_capture_close(s_voice.cap);
        s_voice.cap = NULL;
        if (s_voice.asr_stream) {
            voice_asr_stream_abort(s_voice.asr_stream);
            s_voice.asr_stream = NULL;
        }
        free(s_voice.pcm_buf);
        s_voice.pcm_buf = NULL;
        ring_destroy(s_voice.ring);
        free(s_voice.ring);
        s_voice.ring = NULL;
        pthread_mutex_unlock(&s_voice.lock);
        return -ret;
    }

    /* Now start capture — wait for recording thread to be ready first */
    sem_wait(&s_voice.rec_ready);

    /* Spawn ASR send thread (normal priority, reads from ring buffer) */
    pthread_attr_t asr_attr;
    pthread_attr_init(&asr_attr);
    pthread_attr_setstacksize(&asr_attr, ASR_SEND_STACK);
    pthread_create(&s_voice.asr_thread, &asr_attr,
        asr_send_thread, NULL);
    pthread_attr_destroy(&asr_attr);

    if (audio_capture_start(s_voice.cap) < 0) {
        pthread_mutex_lock(&s_voice.lock);
        s_voice.state = VOICE_IDLE;
        if (s_voice.asr_stream) {
            voice_asr_stream_abort(s_voice.asr_stream);
            s_voice.asr_stream = NULL;
        }
        /* Signal ring buffer done so asr_send_thread exits */
        if (s_voice.ring) {
            s_voice.ring->done = 1;
            sem_post(&s_voice.ring->avail);
        }
        pthread_mutex_unlock(&s_voice.lock);
        pthread_join(s_voice.rec_thread, NULL);
        pthread_join(s_voice.asr_thread, NULL);
        audio_capture_close(s_voice.cap);
        s_voice.cap = NULL;
        ring_destroy(s_voice.ring);
        free(s_voice.ring);
        s_voice.ring = NULL;
        return -EIO;
    }

    syslog(LOG_INFO, "[%s] PTT recording started\n", TAG);
    printf("Voice: recording... (use voice_stop to finish)\n");
    return 0;
}

int voice_channel_stop(void)
{
    pthread_mutex_lock(&s_voice.lock);
    if (s_voice.state != VOICE_RECORDING) {
        pthread_mutex_unlock(&s_voice.lock);
        return -EINVAL;
    }
    s_voice.state = VOICE_STOPPING;
    pthread_mutex_unlock(&s_voice.lock);

    /* Wait for recording thread to finish (capture only, fast) */
    pthread_join(s_voice.rec_thread, NULL);

    /* Wait for ASR send thread to drain ring buffer and finish */
    pthread_join(s_voice.asr_thread, NULL);

    /* Clean up ring buffer */
    if (s_voice.ring) {
        ring_destroy(s_voice.ring);
        free(s_voice.ring);
        s_voice.ring = NULL;
    }

    /* Close capture device */
    audio_capture_close(s_voice.cap);

    pthread_mutex_lock(&s_voice.lock);
    s_voice.cap = NULL;
    size_t pcm_len = s_voice.pcm_len;
    voice_asr_stream_t* stream = s_voice.asr_stream;
    s_voice.asr_stream = NULL;
    s_voice.state = VOICE_IDLE;
    pthread_mutex_unlock(&s_voice.lock);

    syslog(LOG_INFO, "[%s] recorded %zu bytes (stream=%p)\n",
        TAG, pcm_len, (void*)stream);

    /* If streaming ASR was active, finish it to get result.
     * Note: in streaming mode pcm_len is always 0 because audio
     * goes directly to the ASR server, not to pcm_buf. */
    if (stream) {
        printf("Voice: streaming ASR active, finishing...\n");
        struct timespec asr_t0;
        clock_gettime(CLOCK_MONOTONIC, &asr_t0);
        char text[512];
        int ret = voice_asr_stream_finish(stream, text,
            sizeof(text));
        struct timespec asr_t1;
        clock_gettime(CLOCK_MONOTONIC, &asr_t1);
        long asr_ms = (asr_t1.tv_sec - asr_t0.tv_sec) * 1000
            + (asr_t1.tv_nsec - asr_t0.tv_nsec) / 1000000;
        syslog(LOG_INFO, "[%s] ASR finish: %ldms\n", TAG, asr_ms);

        free(s_voice.pcm_buf); /* may be NULL */
        s_voice.pcm_buf = NULL;

        if (ret == 0 && text[0] != '\0') {
            syslog(LOG_INFO, "[%s] stream ASR: %s\n", TAG, text);
            printf("ASR: %s\n", text);
            clock_gettime(CLOCK_MONOTONIC, &s_asr_done_ts);

            agent_msg_t msg;

            memset(&msg, 0, sizeof(msg));
            strncpy(msg.channel, AGENT_CHAN_VOICE,
                sizeof(msg.channel) - 1);
            strncpy(msg.chat_id, "voice",
                sizeof(msg.chat_id) - 1);
            msg.content = strdup(text);
            if (msg.content) {
                message_bus_push_inbound(&msg);
            }
        } else {
            syslog(LOG_WARNING,
                "[%s] stream ASR failed: %d\n", TAG, ret);
        }
        return 0;
    }

    /* Batch fallback: pcm_buf must exist if we reach here */
    if (!s_voice.pcm_buf || pcm_len == 0) {
        free(s_voice.pcm_buf);
        s_voice.pcm_buf = NULL;
        syslog(LOG_ERR, "[%s] no PCM data for batch ASR\n", TAG);
        return -ENODATA;
    }

    /* Batch fallback: pack pcm_len + audio for ASR thread */
    size_t total = sizeof(size_t) + pcm_len;
    unsigned char* pkg = malloc(total);

    if (!pkg) {
        free(s_voice.pcm_buf);
        s_voice.pcm_buf = NULL;
        return -ENOMEM;
    }

    memcpy(pkg, &pcm_len, sizeof(size_t));
    memcpy(pkg + sizeof(size_t), s_voice.pcm_buf, pcm_len);
    free(s_voice.pcm_buf);
    s_voice.pcm_buf = NULL;

    /* Spawn ASR worker thread */
    int ret = agent_task_create(asr_and_dispatch, "asr_worker",
        ASR_THREAD_STACK, pkg, AGENT_VOICE_PRIO);

    if (ret != OK) {
        free(pkg);
        return -EIO;
    }

    return 0;
}

int voice_channel_stop_with_text(char* text_out, size_t text_cap)
{
    if (!text_out || text_cap == 0) {
        return -EINVAL;
    }

    text_out[0] = '\0';

    pthread_mutex_lock(&s_voice.lock);
    if (s_voice.state != VOICE_RECORDING) {
        pthread_mutex_unlock(&s_voice.lock);
        return -EINVAL;
    }
    s_voice.state = VOICE_STOPPING;
    pthread_mutex_unlock(&s_voice.lock);

    /* Wait for recording thread to finish (capture only, fast) */
    pthread_join(s_voice.rec_thread, NULL);

    /* Wait for ASR send thread to drain ring buffer and finish */
    pthread_join(s_voice.asr_thread, NULL);

    /* Clean up ring buffer */
    if (s_voice.ring) {
        ring_destroy(s_voice.ring);
        free(s_voice.ring);
        s_voice.ring = NULL;
    }

    /* Close capture device */
    audio_capture_close(s_voice.cap);

    pthread_mutex_lock(&s_voice.lock);
    s_voice.cap = NULL;
    size_t pcm_len = s_voice.pcm_len;
    voice_asr_stream_t* stream = s_voice.asr_stream;
    s_voice.asr_stream = NULL;
    s_voice.state = VOICE_IDLE;
    pthread_mutex_unlock(&s_voice.lock);

    syslog(LOG_INFO, "[%s] recorded %zu bytes (with_text, stream=%p)\n",
        TAG, pcm_len, (void*)stream);

    /* Streaming ASR path: finish and copy text to caller.
     * In streaming mode audio goes directly to server, so
     * pcm_len may be 0 — that's OK, don't abort. */
    if (stream) {
        char text[512];
        int ret = voice_asr_stream_finish(stream, text,
            sizeof(text));

        free(s_voice.pcm_buf);
        s_voice.pcm_buf = NULL;

        if (ret == 0 && text[0] != '\0') {
            syslog(LOG_INFO, "[%s] stream ASR (with_text): %s\n",
                TAG, text);
            strncpy(text_out, text, text_cap - 1);
            text_out[text_cap - 1] = '\0';
        }
        return 0;
    }

    /* Batch fallback: synchronous ASR inline (no thread) */
    if (!s_voice.pcm_buf || pcm_len == 0) {
        free(s_voice.pcm_buf);
        s_voice.pcm_buf = NULL;
        syslog(LOG_ERR, "[%s] no PCM data for batch ASR\n", TAG);
        return -ENODATA;
    }

    syslog(LOG_INFO, "[%s] batch ASR (with_text): %zu bytes\n",
        TAG, pcm_len);

    char text[512];
    int ret = voice_asr_recognize(s_voice.pcm_buf, pcm_len,
        text, sizeof(text));

    free(s_voice.pcm_buf);
    s_voice.pcm_buf = NULL;

    if (ret == 0 && text[0] != '\0') {
        syslog(LOG_INFO, "[%s] batch ASR result: %s\n", TAG, text);
        strncpy(text_out, text, text_cap - 1);
        text_out[text_cap - 1] = '\0';
    } else if (ret != 0) {
        syslog(LOG_WARNING, "[%s] batch ASR failed: %d\n",
            TAG, ret);
    }

    return 0;
}

/* Strip Markdown formatting that TTS would read aloud.
 * Removes: **bold**, *italic*, # headings, - list bullets.
 * Operates in-place, result is always <= original length. */
static void tts_strip_markdown(char* s)
{
    char* r = s; /* read pointer */
    char* w = s; /* write pointer */

    while (*r) {
        /* Skip ** (bold markers) */
        if (r[0] == '*' && r[1] == '*') {
            r += 2;
            continue;
        }

        /* Skip lone * (italic markers) \xe2\x80\x94 but keep * in
         * contexts like "3*4" (digit before and after) */
        if (r[0] == '*') {
            if ((r == s || !isdigit((unsigned char)r[-1]))
                || !isdigit((unsigned char)r[1])) {
                r++;
                continue;
            }
        }

        /* Skip # at line start (headings) */
        if (r[0] == '#' && (r == s || r[-1] == '\n')) {
            while (*r == '#' || *r == ' ') {
                r++;
            }
            continue;
        }

        /* Skip "- " at line start (list bullets) */
        if (r[0] == '-' && r[1] == ' '
            && (r == s || r[-1] == '\n')) {
            r += 2;
            continue;
        }

        *w++ = *r++;
    }

    *w = '\0';
}

int voice_channel_speak(const char* text)
{
    if (!text || text[0] == '\0') {
        return -EINVAL;
    }

    /* ── Serialize concurrent speak calls ── */
    /* If another thread is already speaking, abort its TTS playback
     * so we don't overlap media_player sessions (which causes the
     * media framework to attempt a ~1.3GB allocation and crash). */
    pthread_mutex_lock(&s_voice.lock);
    if (s_voice.tts_pb) {
        syslog(LOG_INFO, "[%s] speak: aborting previous TTS\n", TAG);
        s_voice.tts_abort = 1;
        audio_playback_stop(s_voice.tts_pb);
    }
    pthread_mutex_unlock(&s_voice.lock);

    pthread_mutex_lock(&s_voice.speak_lock);

    /* ── AEC workaround: reject TTS while PTT is recording ── */
    pthread_mutex_lock(&s_voice.lock);
    if (s_voice.state != VOICE_IDLE) {
        pthread_mutex_unlock(&s_voice.lock);
        pthread_mutex_unlock(&s_voice.speak_lock);
        syslog(LOG_INFO,
            "[%s] speak: skipped, recording active\n", TAG);
        return -EBUSY;
    }
    pthread_mutex_unlock(&s_voice.lock);

    /* Work on a mutable copy so we can strip markdown in-place */
    size_t text_len = strlen(text);
    char* clean = malloc(text_len + 1);

    if (!clean) {
        pthread_mutex_unlock(&s_voice.speak_lock);
        return -ENOMEM;
    }

    memcpy(clean, text, text_len + 1);
    tts_strip_markdown(clean);

    /* If stripping left nothing, bail out */
    if (clean[0] == '\0') {
        free(clean);
        pthread_mutex_unlock(&s_voice.speak_lock);
        return 0;
    }

    syslog(LOG_INFO, "[%s] speak: \"%.*s\" (%zu bytes)\n",
        TAG, 60, clean, strlen(clean));

    clock_gettime(CLOCK_MONOTONIC, &s_tts_start);
    s_tts_first_chunk = 0;

    if (s_asr_done_ts.tv_sec > 0) {
        long llm_ms = (s_tts_start.tv_sec - s_asr_done_ts.tv_sec) * 1000
            + (s_tts_start.tv_nsec - s_asr_done_ts.tv_nsec) / 1000000;
        syslog(LOG_INFO, "[%s] LLM latency: %ldms\n", TAG, llm_ms);
    }

    /* Try streaming TTS first (callback per chunk).
     * NOTE: playback is opened lazily inside tts_stream_cb on the
     * first audio chunk.  This avoids the race where AP-side
     * amovie_async starts reading from rpmsg before CP has any
     * TTS audio to write — causing AP to see EOF immediately. */

    /* Register active playback state (pb will be set by callback) */
    pthread_mutex_lock(&s_voice.lock);
    s_voice.tts_abort = 0;
    s_voice.tts_pb = NULL;
    pthread_mutex_unlock(&s_voice.lock);

    /* Pass playback params via a small struct on the stack */
    struct tts_cb_ctx cb_ctx = { .pb = NULL, .open_failed = 0 };

    int ret = voice_tts_speak_stream(clean,
        tts_stream_cb, &cb_ctx);

    struct timespec tts_net;
    clock_gettime(CLOCK_MONOTONIC, &tts_net);
    long net_ms = (tts_net.tv_sec - s_tts_start.tv_sec) * 1000
        + (tts_net.tv_nsec - s_tts_start.tv_nsec) / 1000000;
    syslog(LOG_INFO, "[%s] TTS network done: %ldms\n", TAG, net_ms);

    /* Unregister active playback */
    pthread_mutex_lock(&s_voice.lock);
    s_voice.tts_pb = NULL;
    s_voice.tts_abort = 0;
    pthread_mutex_unlock(&s_voice.lock);

    if (cb_ctx.pb) {
        audio_playback_close(cb_ctx.pb);
    }
    free(clean);

    if (ret != 0) {
        syslog(LOG_ERR, "[%s] TTS stream failed: %d\n", TAG, ret);
        pthread_mutex_unlock(&s_voice.speak_lock);
        return ret;
    }

    struct timespec tend;
    clock_gettime(CLOCK_MONOTONIC, &tend);
    long total_ms = (tend.tv_sec - s_tts_start.tv_sec) * 1000
        + (tend.tv_nsec - s_tts_start.tv_nsec) / 1000000;
    syslog(LOG_INFO, "[%s] speak done: total %ldms (play wait %ldms)\n",
        TAG, total_ms, total_ms - net_ms);
    pthread_mutex_unlock(&s_voice.speak_lock);
    return 0;
}

/* ── Test commands (file-based, for QEMU) ───────────────── */

/* Context for test_tts streaming callback */
typedef struct {
    unsigned char* pcm;
    size_t pcm_len;
    size_t pcm_cap;
} test_tts_ctx_t;

static int test_tts_stream_cb(const unsigned char* pcm_data,
    size_t pcm_len, int is_last, void* user_data)
{
    (void)is_last;
    test_tts_ctx_t* ctx = (test_tts_ctx_t*)user_data;

    if (ctx->pcm_len + pcm_len > ctx->pcm_cap) {
        syslog(LOG_WARNING, "[%s] test_tts: PCM buffer full at %zu bytes\n",
            TAG, ctx->pcm_len);
        return -1; /* abort stream */
    }

    memcpy(ctx->pcm + ctx->pcm_len, pcm_data, pcm_len);
    ctx->pcm_len += pcm_len;
    return 0;
}

int voice_channel_test_tts(const char* text, const char* out_path)
{
    if (!text || !out_path) {
        printf("Usage: voice_test_tts <text> [output_path]\n");
        return -EINVAL;
    }

    printf("TTS: synthesizing \"%s\" ...\n", text);

    unsigned char* pcm = malloc(AGENT_VOICE_PCM_BUF_SIZE);
    if (!pcm) {
        printf("Error: out of memory\n");
        return -ENOMEM;
    }

    /* Use streaming TTS to avoid 64KB response buffer limit.
     * Streaming processes each chunk as it arrives from the server,
     * so arbitrarily long audio works without large buffers. */
    test_tts_ctx_t ctx = {
        .pcm = pcm,
        .pcm_len = 0,
        .pcm_cap = AGENT_VOICE_PCM_BUF_SIZE,
    };

    int ret = voice_tts_speak_stream(text, test_tts_stream_cb, &ctx);

    if (ret != 0) {
        free(pcm);
        printf("TTS failed: %d\n", ret);
        return ret;
    }

    if (ctx.pcm_len == 0) {
        free(pcm);
        printf("TTS: no audio data received\n");
        return -EPROTO;
    }

    size_t pcm_len = ctx.pcm_len;

    /* Resample TTS output from 24kHz to 16kHz so the file can be
     * used directly with voice_test_asr (which sends 16kHz to ASR).
     * Simple 3:2 decimation: take 2 out of every 3 samples. */
    {
        int16_t* samples = (int16_t*)pcm;
        int total = (int)pcm_len / 2;
        int out_idx = 0;

        for (int i = 0; i < total; i++) {
            /* 3:2 ratio: output samples 0,1 from input 0,1,2
             * i.e. skip every 3rd sample */
            if ((i % 3) != 2) {
                samples[out_idx++] = samples[i];
            }
        }

        pcm_len = (size_t)out_idx * 2;
        syslog(LOG_INFO, "[%s] TTS resampled 24k→16k: %zu bytes\n",
            TAG, pcm_len);
    }

    ret = write_pcm_file(out_path, pcm, pcm_len);
    free(pcm);

    if (ret == 0) {
        printf("TTS OK: %zu bytes -> %s\n", pcm_len, out_path);
    } else {
        printf("Failed to write %s: %d\n", out_path, ret);
    }

    return ret;
}

typedef struct {
    char pcm_path[256];
} asr_task_args_t;

static void* asr_file_worker(void* arg)
{
    asr_task_args_t* a = (asr_task_args_t*)arg;
    unsigned char* pcm = NULL;
    size_t pcm_len = 0;

    int ret = read_pcm_file(a->pcm_path, &pcm, &pcm_len);

    if (ret != 0) {
        printf("Failed to read %s: %d\n", a->pcm_path, ret);
        free(a);
        return NULL;
    }

    printf("ASR: recognizing %zu bytes from %s ...\n",
        pcm_len, a->pcm_path);

    char text[512];

    ret = voice_asr_recognize(pcm, pcm_len, text, sizeof(text));
    free(pcm);

    if (ret == 0) {
        printf("ASR result: %s\n", text);

        agent_msg_t msg;

        memset(&msg, 0, sizeof(msg));
        strncpy(msg.channel, AGENT_CHAN_VOICE,
            sizeof(msg.channel) - 1);
        strncpy(msg.chat_id, "voice",
            sizeof(msg.chat_id) - 1);
        msg.content = strdup(text);
        if (msg.content) {
            message_bus_push_inbound(&msg);
            printf("Sent to agent.\n");
        }
    } else {
        printf("ASR failed: %d\n", ret);
    }

    free(a);
    return NULL;
}

int voice_channel_test_asr(const char* pcm_path)
{
    if (!pcm_path) {
        printf("Usage: voice_test_asr <pcm_file>\n");
        return -EINVAL;
    }

    asr_task_args_t* args = malloc(sizeof(asr_task_args_t));

    if (!args) {
        printf("Error: out of memory\n");
        return -ENOMEM;
    }

    strncpy(args->pcm_path, pcm_path, sizeof(args->pcm_path) - 1);
    args->pcm_path[sizeof(args->pcm_path) - 1] = '\0';

    int ret = agent_task_create(asr_file_worker, "asr_test",
        ASR_THREAD_STACK, args, AGENT_VOICE_PRIO);

    if (ret != OK) {
        printf("Error: failed to create ASR thread\n");
        free(args);
        return -EIO;
    }

    printf("ASR test started (background thread).\n");
    return 0;
}

/* ── Plugin ──────────────────────────────────────────────────── */

/* After a failed speak, replies are dropped for a few seconds so the
 * error message itself does not trigger another failing speak. */
static volatile bool s_speak_cooldown;
static time_t s_speak_cooldown_until;

static int voice_send(const char* chat_id, const char* text, void* user)
{
    (void)chat_id;
    (void)user;
    if (s_speak_cooldown && time(NULL) < s_speak_cooldown_until) {
        syslog(LOG_WARNING, "[%s] voice cooldown active, dropping message\n",
               TAG);
        return 0;
    }
    s_speak_cooldown = false;
    int ret = voice_channel_speak(text);
    if (ret != 0) {
        syslog(LOG_ERR, "[%s] voice_channel_speak failed: %d\n", TAG, ret);
        s_speak_cooldown = true;
        s_speak_cooldown_until = time(NULL) + 5;
        return -1;
    }
    return 0;
}

static int voice_plugin_init(const agent_host_t* host)
{
    static const agent_channel_t ch = { .name = AGENT_CHAN_VOICE,
                                        .send = voice_send };
    int rc = host->register_channel(&ch);
#ifdef CONFIG_AGENT_MAIN_DEBUG_COMMANDS
    rc |= cmd_voice_register(host);
#endif
    return rc != 0 ? rc : (voice_channel_init() == OK ? 0 : -1);
}

AGENT_PLUGIN(voice,
             .order = AGENT_ORDER_CHANNEL,
             .init = voice_plugin_init,
             .stop = voice_channel_cleanup);
