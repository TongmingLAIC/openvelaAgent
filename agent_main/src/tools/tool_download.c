/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0.
 */

/*
 * download_audio: fetch an https audio file to local storage so music_play
 * can open it. fetch_url only returns text (32 KB), which cannot carry the
 * binary previews returned by hub skills such as tide-sound-lookup.
 */

#include <nuttx/config.h>

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <syslog.h>

#include "agent_compat.h"
#include "agent_config.h"
#include "cJSON.h"
#include "infra/url_parse.h"
#include "infra/vela_tls.h"
#include "tools/tool_download.h"

#define TAG "download"

#define DOWNLOAD_DIR AGENT_DATA_DIR "/tide"
#define DOWNLOAD_MAX_BYTES (2 * 1024 * 1024)

/* Only hosts used by demo skills; widening this turns the tool into an
 * arbitrary file writer driven by model output. */
static const char* const k_allowed_hosts[] = {
    "pics.tide.moreless.io",
    "testplatform.tlaic.ac.cn",
    NULL,
};

static bool host_allowed(const char* host)
{
    for (const char* const* h = k_allowed_hosts; *h; h++) {
        if (strcasecmp(host, *h) == 0) {
            return true;
        }
    }
    return false;
}

static unsigned int hash_str(const char* s)
{
    unsigned int h = 5381;
    while (*s) {
        h = ((h << 5) + h) + (unsigned char)*s++;
    }
    return h;
}

/* Extension from the payload itself: CDN previews have no suffix and the
 * content type (video/mp4 for m4a) is not exposed by vela_https_request. */
static const char* sniff_ext(const unsigned char* b, size_t n)
{
    if (n >= 8 && memcmp(b + 4, "ftyp", 4) == 0) {
        return "m4a";
    }
    if (n >= 3 && (memcmp(b, "ID3", 3) == 0 || (b[0] == 0xFF && (b[1] & 0xE0) == 0xE0))) {
        return "mp3";
    }
    if (n >= 12 && memcmp(b, "RIFF", 4) == 0 && memcmp(b + 8, "WAVE", 4) == 0) {
        return "wav";
    }
    if (n >= 4 && memcmp(b, "OggS", 4) == 0) {
        return "ogg";
    }
    return NULL;
}

int tool_download_audio_execute(const char* input_json, char* output, size_t output_size)
{
    cJSON* root = cJSON_Parse(input_json);
    const char* url = root ? cJSON_GetStringValue(cJSON_GetObjectItem(root, "url")) : NULL;
    if (!url) {
        snprintf(output, output_size, "{\"error\":\"missing url\"}");
        cJSON_Delete(root);
        return ERROR;
    }

    parsed_url_t pu;
    if (url_parse(url, &pu) != 0 || !pu.use_tls) {
        snprintf(output, output_size, "{\"error\":\"only https urls are supported\"}");
        cJSON_Delete(root);
        return ERROR;
    }
    if (!host_allowed(pu.host)) {
        snprintf(output, output_size, "{\"error\":\"host %s is not allowed\"}", pu.host);
        cJSON_Delete(root);
        return ERROR;
    }

    char* buf = malloc(DOWNLOAD_MAX_BYTES + 1);
    if (!buf) {
        snprintf(output, output_size, "{\"error\":\"out of memory\"}");
        cJSON_Delete(root);
        return ERROR;
    }

    size_t len = 0;
    int status = vela_https_request(pu.host, pu.port, "GET", pu.path, NULL, NULL, 0, buf,
                                    DOWNLOAD_MAX_BYTES + 1, &len);
    int rc = ERROR;
    const char* ext = status == 200 ? sniff_ext((unsigned char*)buf, len) : NULL;
    if (status != 200) {
        snprintf(output, output_size, "{\"error\":\"http %d\"}", status);
    } else if (len >= DOWNLOAD_MAX_BYTES) {
        snprintf(output, output_size, "{\"error\":\"file larger than %d bytes\"}", DOWNLOAD_MAX_BYTES);
    } else if (!ext) {
        snprintf(output, output_size, "{\"error\":\"not a supported audio file\"}");
    } else {
        char path[96];
        snprintf(path, sizeof(path), DOWNLOAD_DIR "/dl_%08x.%s", hash_str(url), ext);
        mkdir(DOWNLOAD_DIR, 0755);
        FILE* f = fopen(path, "wb");
        if (!f || fwrite(buf, 1, len, f) != len) {
            snprintf(output, output_size, "{\"error\":\"write %s failed: %d\"}", path, errno);
        } else {
            snprintf(output, output_size, "{\"path\":\"%s\",\"bytes\":%zu,\"format\":\"%s\"}", path, len, ext);
            rc = OK;
        }
        if (f) {
            fclose(f);
        }
    }
    syslog(LOG_INFO, "[%s] %s -> status=%d bytes=%zu %s\n", TAG, pu.host, status, len, output);

    free(buf);
    cJSON_Delete(root);
    return rc;
}
