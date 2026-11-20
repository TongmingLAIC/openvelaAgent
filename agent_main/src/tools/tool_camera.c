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

/**
 * tool_camera.c — Camera capture tool for AI Agent
 *
 * Captures a photo from the device camera via NuttX V4L2 interface,
 * then sends the JPEG data to a Vision LLM for analysis.
 *
 * Written for an always-on camera that outputs hardware-compressed
 * JPEG via V4L2_PIX_FMT_ENTROPY.
 */

#include "tools/tool_camera.h"
#include "llm/llm_proxy.h"
#include "agent_compat.h"
#include "agent_config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "agent_device.h"

#include "cJSON.h"

#ifdef CONFIG_AGENT_MAIN_CAMERA

static const char *TAG = "camera";

#define CAM_WIDTH_HIGH   1280
#define CAM_HEIGHT_HIGH  720
#define CAM_WIDTH_LOW    320
#define CAM_HEIGHT_LOW   180

#define CAM_DEFAULT_PROMPT \
    "Describe what you see in this image in detail. " \
    "If there is text, read it. If there are objects, identify them."

/* ── RAW grayscale → BMP conversion ───────────────────────── */

/**
 * Demosaic Bayer BGGR data and produce a 24-bit RGB BMP.
 *
 * The AONCam binning pipeline outputs 320×180 Bayer BGGR data where
 * each 2×2 block contains [B, G_top; G_bottom, R].  This function
 * performs a simple nearest-neighbour demosaic: each 2×2 block maps
 * to a single RGB pixel, then the pixel is replicated to fill all
 * four positions so the output BMP keeps the original resolution.
 *
 * BMP layout: 24-bit, no palette, top-down (negative height).
 * Row stride is padded to 4-byte boundary.
 *
 * @param bayer    Input Bayer BGGR buffer (not modified)
 * @param bayer_sz Size in bytes (must equal width * height)
 * @param width    Image width  (must be even)
 * @param height   Image height (must be even)
 * @param out_data Receives malloc'd BMP data (caller frees)
 * @param out_size Receives BMP data size
 * @return OK on success, ERROR on failure
 */

static int bayer_to_rgb_bmp(const uint8_t *bayer, size_t bayer_sz,
                            int width, int height,
                            uint8_t **out_data, size_t *out_size)
{
    if (bayer_sz != (size_t)(width * height)
        || (width & 1) || (height & 1)) {
        syslog(LOG_ERR, "[%s] bayer_to_bmp: bad params sz=%zu w=%d h=%d\n",
               TAG, bayer_sz, width, height);
        return ERROR;
    }

    /* 8-bit grayscale BMP: 1 byte per pixel + 256-entry palette.
     * RGB BMP would be ~173KB which exceeds CP core heap.
     * Grayscale BMP is ~59KB and still recognizable by Vision LLMs. */

    int row_stride = (width + 3) & ~3;
    int palette_size = 256 * 4;
    int header_size = 14 + 40 + palette_size;
    int pixel_size = row_stride * height;
    int file_size = header_size + pixel_size;

    uint8_t *bmp = malloc(file_size);
    if (!bmp) {
        syslog(LOG_ERR, "[%s] bayer_to_bmp: malloc %d failed\n",
               TAG, file_size);
        return ERROR;
    }

    memset(bmp, 0, file_size);
    uint8_t *p = bmp;

    /* ── File header (14 bytes) ── */

    *p++ = 'B'; *p++ = 'M';
    uint32_t val;
    val = (uint32_t)file_size; memcpy(p, &val, 4); p += 4;
    val = 0;                   memcpy(p, &val, 4); p += 4;
    val = (uint32_t)header_size; memcpy(p, &val, 4); p += 4;

    /* ── Info header (40 bytes) ── */

    val = 40;                  memcpy(p, &val, 4); p += 4;
    int32_t sval;
    sval = width;              memcpy(p, &sval, 4); p += 4;
    sval = -height;            memcpy(p, &sval, 4); p += 4; /* top-down */
    uint16_t sv16;
    sv16 = 1;                  memcpy(p, &sv16, 2); p += 2; /* planes */
    sv16 = 8;                  memcpy(p, &sv16, 2); p += 2; /* bpp */
    val = 0;                   memcpy(p, &val, 4); p += 4;  /* compression */
    val = (uint32_t)pixel_size; memcpy(p, &val, 4); p += 4;
    val = 0;                   memcpy(p, &val, 4); p += 4;  /* x ppm */
    val = 0;                   memcpy(p, &val, 4); p += 4;  /* y ppm */
    val = 256;                 memcpy(p, &val, 4); p += 4;  /* colors used */
    val = 0;                   memcpy(p, &val, 4); p += 4;  /* important */

    /* ── Grayscale palette (256 entries × 4 bytes) ── */

    for (int i = 0; i < 256; i++) {
        *p++ = (uint8_t)i; /* blue */
        *p++ = (uint8_t)i; /* green */
        *p++ = (uint8_t)i; /* red */
        *p++ = 0;           /* reserved */
    }

    /* ── Pixel data: Bayer BGGR → luminance ── */

    uint8_t *pixels = bmp + header_size;

    for (int y = 0; y < height; y += 2) {
        for (int x = 0; x < width; x += 2) {
            uint8_t b  = bayer[y * width + x];
            uint8_t g1 = bayer[y * width + x + 1];
            uint8_t g2 = bayer[(y + 1) * width + x];
            uint8_t r  = bayer[(y + 1) * width + x + 1];
            uint8_t lum = (uint8_t)(((uint16_t)r + (uint16_t)g1
                                     + (uint16_t)g2 + (uint16_t)b) / 4);

            /* Replicate to all 4 pixel positions */

            pixels[y * row_stride + x]           = lum;
            pixels[y * row_stride + x + 1]       = lum;
            pixels[(y + 1) * row_stride + x]     = lum;
            pixels[(y + 1) * row_stride + x + 1] = lum;
        }
    }

    *out_data = bmp;
    *out_size = file_size;

    syslog(LOG_INFO, "[%s] Bayer BGGR → %dx%d grayscale BMP (%d bytes)\n",
           TAG, width, height, file_size);
    return OK;
}


/* ── Tool execute entry point ────────────────────────────── */

int tool_camera_capture_execute(const char *input_json,
                                char *output, size_t output_size)
{
    const char *prompt = CAM_DEFAULT_PROMPT;
    char *prompt_copy = NULL;
    int width = CAM_WIDTH_LOW;
    int height = CAM_HEIGHT_LOW;

    /* Parse optional parameters */
    cJSON *root = cJSON_Parse(input_json);
    if (root) {
        cJSON *p = cJSON_GetObjectItem(root, "prompt");
        if (p && cJSON_IsString(p) && p->valuestring[0]) {
            prompt_copy = strdup(p->valuestring);
            if (prompt_copy) {
                prompt = prompt_copy;
            }
        }

        /* Resolution is locked to low (320x180) on memory-constrained
         * devices.  High resolution (1280x720) requires ~1.8MB for V4L2
         * buffers which exceeds available contiguous memory on the CP
         * core, causing VIDIOC_REQBUFS ENOMEM.  Ignore the "resolution"
         * parameter from the LLM to prevent this failure. */
    }
    cJSON_Delete(root);

    syslog(LOG_INFO, "[%s] Capturing %dx%d\n", TAG, width, height);

    /* Capture JPEG from camera */
    uint8_t *jpeg_data = NULL;
    size_t jpeg_size = 0;

    const agent_device_ops_t *dev = agent_device();
    int ret = dev->camera_capture
                  ? dev->camera_capture(width, height, &jpeg_data, &jpeg_size)
                  : -ENOSYS;
    if (ret != OK || !jpeg_data || jpeg_size == 0) {
        free(jpeg_data);
        snprintf(output, output_size, "%s",
                 ret == -ENOSYS
                     ? "{\"error\":\"Camera not available on this device\"}"
                     : "{\"error\":\"Camera capture failed\"}");
        free(prompt_copy);
        return ERROR;
    }

    /* Save raw capture to file for debugging */
    int save_fd = open(AGENT_CAPTURE_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (save_fd >= 0) {
        write(save_fd, jpeg_data, jpeg_size);
        close(save_fd);
        syslog(LOG_INFO, "[%s] Saved %zu raw bytes to %s\n",
               TAG, jpeg_size, AGENT_CAPTURE_PATH);
    }

    /* Check if data is standard JPEG (starts with FF D8 FF).
     * The always-on camera outputs raw Bayer in binning mode, not JPEG.
     * Convert to BMP so Vision LLM can process it. */
    const char *mime;
    if (jpeg_size >= 2 && jpeg_data[0] == 0xFF && jpeg_data[1] == 0xD8) {
        mime = "image/jpeg";
        syslog(LOG_INFO, "[%s] Data is JPEG, %zu bytes\n", TAG, jpeg_size);
    } else {
        syslog(LOG_INFO, "[%s] Data is RAW Bayer, converting to BMP\n", TAG);

        /* AONCam binning mode outputs 320×180 Bayer BGGR data.
         * Demosaic to grayscale BMP (~59KB fits CP core heap). */

        uint8_t *bmp_data = NULL;
        size_t bmp_size = 0;
        if (bayer_to_rgb_bmp(jpeg_data, jpeg_size, width, height,
                             &bmp_data, &bmp_size) == OK) {
            free(jpeg_data);
            jpeg_data = bmp_data;
            jpeg_size = bmp_size;
            mime = "image/bmp";
            syslog(LOG_INFO, "[%s] BMP conversion: %zu bytes\n", TAG, bmp_size);
        } else {
            syslog(LOG_ERR, "[%s] BMP conversion failed, sending raw\n", TAG);
            mime = "application/octet-stream";
        }
    }

    syslog(LOG_INFO, "[%s] Sending %zu bytes (%s) to Vision LLM\n",
           TAG, jpeg_size, mime);

    /* Send to Vision LLM.  Instead of allocating a separate resp_buf,
     * reuse the output buffer directly to avoid OOM on memory-
     * constrained devices.  llm_chat_vision_raw writes its response
     * into the provided buffer. */
    ret = llm_chat_vision_raw(prompt, jpeg_data, jpeg_size, mime,
                              output, output_size);
    free(jpeg_data);
    free(prompt_copy);

    if (ret != OK) {
        /* output already contains error message from llm_chat_vision_raw */
        return ERROR;
    }

    /* output already contains the LLM response text.
     * Wrap it in JSON. We need a temp copy since we're writing
     * back into the same buffer. */
    size_t resp_len = strlen(output);
    char *resp_copy = malloc(resp_len + 1);
    if (!resp_copy) {
        /* Can't wrap in JSON, but raw text is still useful */
        return OK;
    }
    memcpy(resp_copy, output, resp_len + 1);

    /* Build JSON result */
    cJSON *result = cJSON_CreateObject();
    if (result) {
        cJSON_AddStringToObject(result, "analysis", resp_copy);
        cJSON_AddStringToObject(result, "image_path", AGENT_CAPTURE_PATH);
        char *json_str = cJSON_PrintUnformatted(result);
        cJSON_Delete(result);

        if (json_str) {
            strncpy(output, json_str, output_size - 1);
            output[output_size - 1] = '\0';
            free(json_str);
        }
    }
    free(resp_copy);

    return OK;
}

#else /* !CONFIG_AGENT_MAIN_CAMERA */

int tool_camera_capture_execute(const char *input_json,
                                char *output, size_t output_size)
{
    (void)input_json;
    snprintf(output, output_size,
             "{\"error\":\"Camera not supported (CONFIG_AGENT_MAIN_CAMERA disabled)\"}");
    return ERROR;
}

#endif /* CONFIG_AGENT_MAIN_CAMERA */
