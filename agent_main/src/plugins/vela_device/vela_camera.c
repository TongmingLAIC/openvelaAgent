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

#include "agent_compat.h"
#include "agent_config.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <syslog.h>
#include <unistd.h>

#include <nuttx/video/video.h>

static const char *TAG = "vela_camera";

#ifndef AGENT_CAMERA_DEV
#define AGENT_CAMERA_DEV "/dev/video0"
#endif

#define CAM_NUM_BUFFERS  2
#define CAM_DQBUF_TIMEOUT_MS  5000

/* BES hardware JPEG pixel format (V4L2_PIX_FMT_ENTROPY).
 * Verify this value against your BSP's aoncam_v4l2.h if capture fails. */
#ifndef V4L2_PIX_FMT_ENTROPY
#define V4L2_PIX_FMT_ENTROPY  v4l2_fourcc('G', 'R', 'E', 'P')
#endif

/**
 * Capture one JPEG frame from the camera via V4L2.
 *
 * @param width    Desired width (320 or 1280)
 * @param height   Desired height (180 or 720)
 * @param out_data Pointer to receive malloc'd JPEG data (caller frees)
 * @param out_size Receives the JPEG data size in bytes
 * @return OK on success, ERROR on failure
 */
int vela_camera_capture(int width, int height, uint8_t **out_data,
                        size_t *out_size)
{
    int fd = -1;
    int ret = ERROR;
    void *buffers[CAM_NUM_BUFFERS] = { NULL };
    size_t buf_sizes[CAM_NUM_BUFFERS] = { 0 };
    uint32_t nbuffers = 0;

    *out_data = NULL;
    *out_size = 0;

    /* Open camera device */
    fd = open(AGENT_CAMERA_DEV, O_RDWR);
    if (fd < 0) {
        syslog(LOG_ERR, "[%s] Cannot open %s: %d\n",
               TAG, AGENT_CAMERA_DEV, errno);
        return ERROR;
    }

    /* Query capabilities */
    struct v4l2_capability cap;
    memset(&cap, 0, sizeof(cap));
    if (ioctl(fd, VIDIOC_QUERYCAP, (uintptr_t)&cap) < 0) {
        syslog(LOG_ERR, "[%s] VIDIOC_QUERYCAP failed: %d\n", TAG, errno);
        goto cleanup;
    }

    if (!(cap.capabilities & V4L2_CAP_VIDEO_CAPTURE)) {
        syslog(LOG_ERR, "[%s] Device does not support video capture\n", TAG);
        goto cleanup;
    }

    /* Set format: AONCam only supports V4L2_PIX_FMT_ENTROPY (BES HW JPEG).
     * Leave sizeimage = 0 so the V4L2 upper-half calculates it from the
     * resolution (width * height).  Previously sizeimage was set to 160KB,
     * causing REQBUFS to allocate 2×160KB contiguous memory on the CP
     * core, which fails with ENOMEM. */

    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type                = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width       = width;
    fmt.fmt.pix.height      = height;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_ENTROPY;
    fmt.fmt.pix.field       = V4L2_FIELD_NONE;

    if (ioctl(fd, VIDIOC_S_FMT, (uintptr_t)&fmt) < 0) {
        syslog(LOG_ERR, "[%s] VIDIOC_S_FMT failed: %d\n", TAG, errno);
        goto cleanup;
    }

    /* Read back the negotiated format for logging */

    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_G_FMT, (uintptr_t)&fmt) == 0) {
        syslog(LOG_INFO,
            "[%s] Driver format: %lux%lu fmt=0x%lx sizeimage=%lu\n",
            TAG, (unsigned long)fmt.fmt.pix.width,
            (unsigned long)fmt.fmt.pix.height,
            (unsigned long)fmt.fmt.pix.pixelformat,
            (unsigned long)fmt.fmt.pix.sizeimage);
    }

    syslog(LOG_INFO, "[%s] Format set: %dx%d\n", TAG, width, height);

    /* Request buffers */
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count  = CAM_NUM_BUFFERS;
    req.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;

    if (ioctl(fd, VIDIOC_REQBUFS, (uintptr_t)&req) < 0) {
        syslog(LOG_ERR, "[%s] VIDIOC_REQBUFS failed: %d\n", TAG, errno);
        goto cleanup;
    }

    nbuffers = req.count;

    /* Query and mmap buffers */
    for (uint32_t i = 0; i < nbuffers; i++) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index  = i;

        if (ioctl(fd, VIDIOC_QUERYBUF, (uintptr_t)&buf) < 0) {
            syslog(LOG_ERR, "[%s] VIDIOC_QUERYBUF %lu failed\n", TAG, (unsigned long)i);
            goto cleanup;
        }

        buf_sizes[i] = buf.length;
        buffers[i] = mmap(NULL, buf.length, PROT_READ | PROT_WRITE,
                          MAP_SHARED, fd, buf.m.offset);
        if (buffers[i] == MAP_FAILED) {
            buffers[i] = NULL;
            syslog(LOG_ERR, "[%s] mmap buffer %lu failed\n", TAG, (unsigned long)i);
            goto cleanup;
        }
    }

    /* Enqueue all buffers */
    for (uint32_t i = 0; i < nbuffers; i++) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index  = i;

        if (ioctl(fd, VIDIOC_QBUF, (uintptr_t)&buf) < 0) {
            syslog(LOG_ERR, "[%s] VIDIOC_QBUF %lu failed\n", TAG, (unsigned long)i);
            goto cleanup;
        }
    }

    /* Start streaming */
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_STREAMON, (uintptr_t)&type) < 0) {
        syslog(LOG_ERR, "[%s] VIDIOC_STREAMON failed: %d\n", TAG, errno);
        goto cleanup;
    }

    /* Dequeue one frame with timeout to avoid blocking the agent loop */
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int poll_ret = poll(&pfd, 1, CAM_DQBUF_TIMEOUT_MS);
    if (poll_ret <= 0) {
        syslog(LOG_ERR, "[%s] Frame capture timeout (%d ms)\n",
               TAG, CAM_DQBUF_TIMEOUT_MS);
        ioctl(fd, VIDIOC_STREAMOFF, (uintptr_t)&type);
        goto cleanup;
    }

    struct v4l2_buffer dqbuf;
    memset(&dqbuf, 0, sizeof(dqbuf));
    dqbuf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    dqbuf.memory = V4L2_MEMORY_MMAP;

    if (ioctl(fd, VIDIOC_DQBUF, (uintptr_t)&dqbuf) < 0) {
        syslog(LOG_ERR, "[%s] VIDIOC_DQBUF failed: %d\n", TAG, errno);
        ioctl(fd, VIDIOC_STREAMOFF, (uintptr_t)&type);
        goto cleanup;
    }

    syslog(LOG_INFO, "[%s] Captured frame: %lu bytes from buffer %lu\n",
           TAG, (unsigned long)dqbuf.bytesused, (unsigned long)dqbuf.index);

    /* Copy JPEG data out (mmap buffer will be released) */
    if (dqbuf.bytesused > 0 && dqbuf.index < nbuffers) {
        *out_data = malloc(dqbuf.bytesused);
        if (*out_data) {
            memcpy(*out_data, buffers[dqbuf.index], dqbuf.bytesused);
            *out_size = dqbuf.bytesused;
            ret = OK;
        } else {
            syslog(LOG_ERR, "[%s] OOM copying frame (%lu bytes)\n",
                   TAG, (unsigned long)dqbuf.bytesused);
        }
    }

    /* Stop streaming */
    ioctl(fd, VIDIOC_STREAMOFF, (uintptr_t)&type);

cleanup:
    /* Unmap buffers */
    for (uint32_t i = 0; i < nbuffers; i++) {
        if (buffers[i] && buffers[i] != MAP_FAILED) {
            munmap(buffers[i], buf_sizes[i]);
        }
    }

    /* Release buffers */
    if (fd >= 0) {
        struct v4l2_requestbuffers rel;
        memset(&rel, 0, sizeof(rel));
        rel.count  = 0;
        rel.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        rel.memory = V4L2_MEMORY_MMAP;
        ioctl(fd, VIDIOC_REQBUFS, (uintptr_t)&rel);
        close(fd);
    }

    return ret;
}
