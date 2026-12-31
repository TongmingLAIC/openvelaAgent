/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0.
 */

/*
 * Linkee skill hub client for the demo skill picker.
 *
 *   /hub_list                 -> {"skills":[{id,version,name,summary,enabled}]}
 *   /hub_enable id@ver,...    -> {"enabled":[...],"failed":[...]}
 *
 * Enabling is per boot: selected skills are written to skills/hub-<key>.md
 * and every hub-* file is removed at startup and on each /hub_enable, so the
 * agent only sees what the user ticked for this session.
 */

#include <nuttx/config.h>

#include <dirent.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <syslog.h>
#include <sys/stat.h>
#include <unistd.h>

#include "agent_config.h"
#include "cJSON.h"
#include "core/skill_hub.h"
#include "agent_host.h"
#include "agent_plugin.h"
#include "infra/vela_tls.h"
#include "tools/tool_registry.h"

#define TAG "skill_hub"

#define HUB_HOST "linkee.ac.cn"
#define HUB_PORT "443"
/* The hub matches tags case-sensitively in the query and stores them as "IoT";
 * has_tag() compares case-insensitively, so cached lists with "iot" still
 * match. */
#define HUB_TAG "IoT"
#define HUB_PREFIX "hub-"
#define HUB_CACHE_DIR AGENT_DATA_DIR "/hub_cache"
#define HUB_CACHE_LIST HUB_CACHE_DIR "/list.json"
#define HUB_RESP_CAP (96 * 1024)
/* Every item embeds its full i18n description (~19 KB); the unfiltered catalog
 * is 1400+ skills (1.9 MB), the tag-filtered IoT set was 9 skills (~170 KB). */
#define HUB_LIST_CAP (512 * 1024)
#define HUB_RETRIES 24
/* With a cached list, a few quick tries are enough before falling back. */
#define HUB_RETRIES_CACHED 3
/* read_file hands the skill to the model through an 8 KB tool buffer. */
#define HUB_BODY_MAX 5600

/* The hub's TLS endpoint resets a large share of handshakes, so every call
 * is retried; 4xx answers are final. */
static int hub_get_n(const char* path, char* buf, size_t cap, size_t* len, int retries)
{
    int status = -1;
    for (int i = 0; i < retries; i++) {
        status = vela_https_request(HUB_HOST, HUB_PORT, "GET", path, NULL, NULL, 0, buf, cap, len);
        if (status == 200 || (status >= 400 && status < 500)) {
            break;
        }
        usleep(100 * 1000);
    }
    syslog(LOG_INFO, "[%s] GET %.80s -> %d\n", TAG, path, status);
    return status;
}

static int hub_get(const char* path, char* buf, size_t cap, size_t* len)
{
    return hub_get_n(path, buf, cap, len, HUB_RETRIES);
}

static void url_escape(const char* in, char* out, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char* p = (const unsigned char*)in; *p && o + 4 < cap; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9')
            || *p == '-' || *p == '_' || *p == '.' || *p == '/') {
            out[o++] = (char)*p;
        } else {
            out[o++] = '%';
            out[o++] = hex[*p >> 4];
            out[o++] = hex[*p & 15];
        }
    }
    out[o] = '\0';
}

static void file_name(const char* key, char* out, size_t cap)
{
    size_t o = snprintf(out, cap, "%s%s", AGENT_SKILLS_DIR, HUB_PREFIX);
    for (const char* p = key; *p && o + 4 < cap; p++) {
        char c = *p;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-';
        out[o++] = ok ? c : '-';
    }
    snprintf(out + o, cap - o, ".md");
}

static bool has_tag(const cJSON* item)
{
    const cJSON* tags = cJSON_GetObjectItem(item, "tags");
    if (!cJSON_IsArray(tags)) {
        tags = cJSON_GetObjectItem(cJSON_GetObjectItem(item, "catalogMetadata"), "tags");
    }
    const cJSON* t;
    cJSON_ArrayForEach(t, tags)
    {
        if (cJSON_IsString(t) && strcasecmp(t->valuestring, HUB_TAG) == 0) {
            return true;
        }
    }
    return false;
}

bool skill_hub_any_enabled(void)
{
    DIR* d = opendir(AGENT_SKILLS_DIR);
    if (!d) {
        return false;
    }
    bool found = false;
    struct dirent* e;
    while (!found && (e = readdir(d)) != NULL) {
        found = strncmp(e->d_name, HUB_PREFIX, strlen(HUB_PREFIX)) == 0;
    }
    closedir(d);
    return found;
}

bool skill_hub_title_enabled(const char* word)
{
    DIR* d = opendir(AGENT_SKILLS_DIR);
    if (!d) {
        return false;
    }
    bool found = false;
    struct dirent* e;
    char path[192];
    char line[128];
    while (!found && (e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, HUB_PREFIX, strlen(HUB_PREFIX)) != 0) {
            continue;
        }
        snprintf(path, sizeof(path), "%s%s", AGENT_SKILLS_DIR, e->d_name);
        FILE* f = fopen(path, "r");
        if (f) {
            found = fgets(line, sizeof(line), f) && strstr(line, word);
            fclose(f);
        }
    }
    closedir(d);
    return found;
}

void skill_hub_reset(void)
{
    DIR* d = opendir(AGENT_SKILLS_DIR);
    if (!d) {
        return;
    }
    struct dirent* e;
    char path[192];
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, HUB_PREFIX, strlen(HUB_PREFIX)) == 0) {
            snprintf(path, sizeof(path), "%s%s", AGENT_SKILLS_DIR, e->d_name);
            unlink(path);
        }
    }
    closedir(d);
}

static char* read_all(const char* path)
{
    FILE* f = fopen(path, "r");
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* buf = n > 0 ? malloc(n + 1) : NULL;
    if (buf) {
        buf[fread(buf, 1, n, f)] = '\0';
    }
    fclose(f);
    return buf;
}

static void write_all(const char* path, const char* text)
{
    mkdir(HUB_CACHE_DIR, 0755);
    FILE* f = fopen(path, "w");
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

/* The hub drops most TLS handshakes at times, so the last good IoT list is
 * kept and served when the hub cannot be reached. */
static char* hub_list(void)
{
    char* buf = malloc(HUB_LIST_CAP);
    if (!buf) {
        return NULL;
    }
    size_t len = 0;
    int tries = access(HUB_CACHE_LIST, F_OK) == 0 ? HUB_RETRIES_CACHED : HUB_RETRIES;
    int status = hub_get_n("/api/capabilities?kind=skill&tag=" HUB_TAG, buf, HUB_LIST_CAP, &len, tries);
    cJSON* root = status == 200 ? cJSON_Parse(buf) : NULL;
    free(buf);
    /* The hub answers {"items":[...],"total":N}; older versions answered with
     * the bare array. */
    cJSON* arr = root;
    if (root && !cJSON_IsArray(root)) {
        arr = cJSON_GetObjectItem(root, "items");
    }

    cJSON* list = NULL;
    bool offline = false;
    if (cJSON_IsArray(arr)) {
        list = cJSON_CreateArray();
        const cJSON* it;
        cJSON_ArrayForEach(it, arr)
        {
            const char* kind = cJSON_GetStringValue(cJSON_GetObjectItem(it, "kind"));
            if ((kind && strcmp(kind, "skill") != 0) || !has_tag(it)) {
                continue;
            }
            cJSON* s = cJSON_CreateObject();
            cJSON_AddStringToObject(s, "id", cJSON_GetStringValue(cJSON_GetObjectItem(it, "id")) ?: "");
            cJSON_AddStringToObject(s, "version",
                                    cJSON_GetStringValue(cJSON_GetObjectItem(it, "latestVersion")) ?: "");
            cJSON_AddStringToObject(s, "name", cJSON_GetStringValue(cJSON_GetObjectItem(it, "name")) ?: "");
            cJSON_AddStringToObject(s, "summary",
                                    cJSON_GetStringValue(cJSON_GetObjectItem(it, "summary")) ?: "");
            cJSON_AddItemToArray(list, s);
        }
        char* cache = cJSON_PrintUnformatted(list);
        if (cache) {
            write_all(HUB_CACHE_LIST, cache);
            free(cache);
        }
    } else {
        char* cache = read_all(HUB_CACHE_LIST);
        list = cache ? cJSON_Parse(cache) : NULL;
        free(cache);
        offline = cJSON_IsArray(list);
    }
    cJSON_Delete(root);

    cJSON* out = cJSON_CreateObject();
    if (!cJSON_IsArray(list)) {
        cJSON_Delete(list);
        list = cJSON_CreateArray();
        cJSON_AddStringToObject(out, "error", "hub unreachable");
    }
    cJSON* s;
    cJSON_ArrayForEach(s, list)
    {
        char path[192];
        file_name(cJSON_GetStringValue(cJSON_GetObjectItem(s, "id")) ?: "unknown", path, sizeof(path));
        cJSON_DeleteItemFromObject(s, "enabled");
        cJSON_AddBoolToObject(s, "enabled", access(path, F_OK) == 0);
    }
    cJSON_AddItemToObject(out, "skills", list);
    cJSON_AddBoolToObject(out, "offline", offline);
    char* json = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    return json;
}

static char* fetch_file(const char* id, const char* ver, const char* path)
{
    char esc[160];
    char req[384];
    url_escape(path, esc, sizeof(esc));
    snprintf(req, sizeof(req), "/api/skills/file?id=%s&version=%s&path=%s", id, ver, esc);
    char* buf = malloc(HUB_RESP_CAP);
    if (!buf) {
        return NULL;
    }
    size_t len = 0;
    char* content = NULL;
    if (hub_get(req, buf, HUB_RESP_CAP, &len) == 200) {
        cJSON* r = cJSON_Parse(buf);
        const char* c = cJSON_GetStringValue(cJSON_GetObjectItem(r, "content"));
        content = c ? strdup(c) : NULL;
        cJSON_Delete(r);
    }
    free(buf);
    return content;
}

static const char* skip_frontmatter(const char* md)
{
    if (strncmp(md, "---", 3) != 0) {
        return md;
    }
    const char* end = strstr(md + 3, "\n---");
    if (!end) {
        return md;
    }
    end += 4;
    while (*end == '\n' || *end == '\r') {
        end++;
    }
    return end;
}

static void cache_path(const char* id, const char* ver, char* out, size_t cap)
{
    snprintf(out, cap, HUB_CACHE_DIR "/%s@%s.md", id, ver);
}

static const char* scene_hint(const char* key);

static int enable_from_cache(const char* id, const char* ver)
{
    char from[192];
    char to[192];
    cache_path(id, ver, from, sizeof(from));
    file_name(id, to, sizeof(to));
    char* text = read_all(from);
    if (!text) {
        return -1;
    }
    /* Caches written by older builds carry an outdated hint. */
    const char* old_hint = "压力大、焦虑、想放松或想听治愈/助眠声音时优先用本技能：选雨、海浪、森林等关键词查询潮汐声音，下载试听并播放。";
    char* at = strstr(text, old_hint);
    if (at) {
        const char* hint = scene_hint("tide");
        size_t head = (size_t)(at - text);
        size_t tail_len = strlen(at + strlen(old_hint));
        char* fixed = malloc(head + strlen(hint) + tail_len + 1);
        if (fixed) {
            memcpy(fixed, text, head);
            strcpy(fixed + head, hint);
            strcat(fixed + head, at + strlen(old_hint));
            free(text);
            text = fixed;
        }
    }
    FILE* f = fopen(to, "w");
    int rc = (f && fputs(text, f) >= 0) ? 0 : -1;
    if (f) {
        fclose(f);
    }
    free(text);
    syslog(LOG_INFO, "[%s] enabled %s from cache rc=%d\n", TAG, id, rc);
    return rc;
}

/* Demo scenes that should pick a hub skill even though the user never names
 * it; written into the summary line, which is all the model sees up front. */
static const char* scene_hint(const char* key)
{
    if (key && strncmp(key, "tide", 4) == 0) {
        return "压力大、焦虑、想放松或想听治愈/助眠声音时优先用本技能。步骤：先 fetch_url 调 lookup，"
               "q 用单个词（森林、篝火、冥想、雷雨、林风、雨，这几个能查到；海浪、雨声、助眠查不到）；"
               "再把返回的 demo_low_quality_url 交给 download_audio；最后 music_play 播放。不要自己编音频 URL。";
    }
    return "";
}

/* watch_agent's loader takes the first line as the title and the next lines up
 * to a blank line as the description, so both are written explicitly. */
static int install_one(const char* id, const char* ver)
{
    /* A cached copy is the same version, so skip the slow hub round trips. */
    char cached[192];
    cache_path(id, ver, cached, sizeof(cached));
    if (access(cached, F_OK) == 0) {
        return enable_from_cache(id, ver);
    }

    char req[256];
    snprintf(req, sizeof(req), "/api/skills/filesystem?id=%s&version=%s", id, ver);
    char* buf = malloc(HUB_RESP_CAP);
    if (!buf) {
        return -1;
    }
    size_t len = 0;
    int status = hub_get(req, buf, HUB_RESP_CAP, &len);
    cJSON* fs = status == 200 ? cJSON_Parse(buf) : NULL;
    free(buf);
    if (!fs) {
        return enable_from_cache(id, ver);
    }

    const cJSON* meta = cJSON_GetObjectItem(fs, "metadata");
    const cJSON* disp = cJSON_GetObjectItem(meta, "display");
    const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(disp, "name"));
    const char* summary = cJSON_GetStringValue(cJSON_GetObjectItem(disp, "summary"));
    const char* key = cJSON_GetStringValue(cJSON_GetObjectItem(meta, "name"));
    if (!summary) {
        summary = cJSON_GetStringValue(cJSON_GetObjectItem(meta, "description"));
    }

    char* skill = NULL;
    char* config = NULL;
    const cJSON* f;
    cJSON_ArrayForEach(f, cJSON_GetObjectItem(fs, "files"))
    {
        const char* p = cJSON_GetStringValue(cJSON_GetObjectItem(f, "path"));
        const char* base = p ? strrchr(p, '/') : NULL;
        base = base ? base + 1 : p;
        if (!base) {
            continue;
        }
        if (!skill && strcmp(base, "SKILL.md") == 0) {
            skill = fetch_file(id, ver, p);
        } else if (!config && (strcmp(base, "config.yaml") == 0 || strcmp(base, "config.json") == 0)) {
            config = fetch_file(id, ver, p);
        }
    }

    int rc = -1;
    if (skill) {
        char path[192];
        cache_path(id, ver, path, sizeof(path));
        mkdir(HUB_CACHE_DIR, 0755);
        FILE* out = fopen(path, "w");
        if (out) {
            fprintf(out, "# %s\n%s%s（来自灵玑 Skill Hub，版本 %s）\n\n", name ? name : (key ? key : id),
                    scene_hint(key), summary ? summary : "", ver);
            fprintf(out, "## 设备端适配\n"
                         "- 需要访问接口时用 fetch_url（仅 https GET）。\n"
                         "- 需要下载音频时调用 download_audio，再用 music_play 播放返回的 path。\n");
            if (config) {
                fprintf(out, "- 下文 config.yaml 中的配置项（如 base_url）已给出，直接使用：\n\n```yaml\n%s\n```\n",
                        config);
            }
            fprintf(out, "\n%.*s\n", HUB_BODY_MAX, skip_frontmatter(skill));
            fclose(out);
            rc = 0;
        }
    }
    /* Skills are always enabled from the cache copy, so a later outage can
     * re-enable exactly what was downloaded here. */
    rc = enable_from_cache(id, ver);
    free(skill);
    free(config);
    cJSON_Delete(fs);
    return rc;
}

static char* hub_enable(const char* args)
{
    skill_hub_reset();
    cJSON* out = cJSON_CreateObject();
    cJSON* ok = cJSON_AddArrayToObject(out, "enabled");
    cJSON* bad = cJSON_AddArrayToObject(out, "failed");

    char* list = strdup(args ? args : "");
    char* save = NULL;
    for (char* tok = list ? strtok_r(list, ", ", &save) : NULL; tok; tok = strtok_r(NULL, ", ", &save)) {
        char* at = strchr(tok, '@');
        if (!at) {
            cJSON_AddItemToArray(bad, cJSON_CreateString(tok));
            continue;
        }
        *at = '\0';
        int rc = install_one(tok, at + 1);
        cJSON_AddItemToArray(rc == 0 ? ok : bad, cJSON_CreateString(tok));
    }
    free(list);
    char* json = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    return json;
}

/* Lets the quick app show and act on a stop button without an LLM round trip. */
static char* music_command(const char* tool)
{
    char* out = malloc(512);
    if (out && tool_registry_execute(tool, "{}", out, 512) != 0 && !out[0]) {
        snprintf(out, 512, "{\"error\":\"%s failed\"}", tool);
    }
    return out;
}

char* skill_hub_command(const char* content)
{
    if (strncmp(content, "/music_state", 12) == 0) {
        return music_command("music_status");
    }
    if (strncmp(content, "/music_stop", 11) == 0) {
        return music_command("music_stop");
    }
    if (strncmp(content, "/hub_list", 9) == 0) {
        return hub_list();
    }
    if (strncmp(content, "/hub_enable", 11) == 0) {
        return hub_enable(content + 11);
    }
    return NULL;
}

/* ── Plugin ──────────────────────────────────────────────────── */

static int tide_plugin_init(const agent_host_t* host)
{
    (void)host;
    skill_hub_reset();
    return 0;
}

AGENT_PLUGIN(tide,
             .order = AGENT_ORDER_SERVICE,
             .init = tide_plugin_init);
