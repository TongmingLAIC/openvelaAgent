/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0.
 */

/*
 * Tide demo fast path: a System One decision (Laya on the phone, reached over
 * the hotspot) picks the intent; parameters come from simple rules; the action
 * runs as a local tool or a native AppFunction; the reply is a template.
 * Anything low-confidence or open-ended returns NULL and goes to the LLM.
 */

#include <nuttx/config.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include "agent_config.h"
#include "cJSON.h"
#include "netutils/netlib.h"
#include "core/skill_hub.h"
#include "core/tide_fast_path.h"
#include "infra/vela_tls.h"
#include "tools/tool_proxyquickapp.h"
#include "tools/tool_registry.h"

#define TAG "tide_fast"

#define DECISION_HOST_DEFAULT CONFIG_AGENT_MAIN_TIDE_DECISION_HOST
#define DECISION_HOST_FILE    AGENT_DATA_DIR "/decision_host"
#define DECISION_PORT         "8765"
#define DECISION_IFNAME       "wlan0"
#define CONF_THRESHOLD        0.7
#define NATIVE_PACKAGE        CONFIG_AGENT_MAIN_TIDE_NATIVE_PACKAGE
#define NOISE_DIR             AGENT_DATA_DIR "/tide"
#define NOISE_FILE            NOISE_DIR "/rain.mp3"
#define NOISE_URL_PATH        "/static/rain.mp3"
#define RESP_CAP              4096
#define TOOL_OUT_CAP          2048

/* V4 question set: focus is a duration, alarm is a clock time (V3 confused them).
 * Reminder and note mirror agent_skills/reminder.md and note-taker.md. */
static const char* const k_questions =
    "{\"intent\":{\"type\":\"choice\","
    "\"instructions\":\"用户对手表说了 `text`，属于哪一类请求？\","
    "\"criteria\":{"
    "\"play_white_noise\":\"开始播放声音：雨声、海浪、白噪音、助眠音乐\","
    "\"stop_white_noise\":\"停止、关掉、暂停正在播放的声音\","
    "\"start_focus\":\"开始番茄钟或专注计时：持续多少分钟、多少小时（时长，不是几点钟）\","
    "\"stop_focus\":\"结束、取消番茄钟或专注计时\","
    "\"start_breathing\":\"开始呼吸训练、冥想、正念放松\","
    "\"set_smart_alarm\":\"在将来某个时刻（几点几分）响铃叫醒或起床，例如明早七点叫我起床、设个闹钟\","
    "\"set_reminder\":\"到某个时间提醒我做某件事，例如五分钟后提醒我喝水、下午三点提醒我开会\","
    "\"take_note\":\"记录、记下一段内容，例如帮我记个笔记、记一下明天要交报告\","
    "\"query_sleep\":\"查询已经发生的睡眠数据：昨晚睡得怎样、深睡时长、睡眠评分\","
    "\"query_stress\":\"查询当前压力值、紧张程度、HRV\","
    "\"other_weather_news\":\"询问天气、新闻、股票、航班等外部信息\","
    "\"other_chitchat\":\"闲聊、讲笑话、讲故事、打招呼\","
    "\"other_advice\":\"寻求建议或原因解释：怎么办、为什么、有什么方法\","
    "\"other_knowledge\":\"百科知识、计算、翻译等问答\"}}}";

static long now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec * 1000L + tv.tv_usec / 1000;
}

/* The demo phone's hotspot hands out a new subnet each session, and the phone
 * is the watch's gateway on it; the override file and Kconfig stay as fallbacks. */
static void decision_host(char* host, size_t cap)
{
    FILE* f = fopen(DECISION_HOST_FILE, "r");
    if (f) {
        char line[64];
        bool ok = fgets(line, sizeof(line), f) != NULL;
        fclose(f);
        if (ok) {
            line[strcspn(line, " \r\n")] = '\0';
            if (line[0]) {
                snprintf(host, cap, "%s", line);
                return;
            }
        }
    }
    struct in_addr gw;
    if (netlib_get_dripv4addr(DECISION_IFNAME, &gw) == 0 && gw.s_addr != INADDR_ANY) {
        inet_ntop(AF_INET, &gw, host, cap);
        return;
    }
    snprintf(host, cap, "%s", DECISION_HOST_DEFAULT);
}

/* ── Chinese / Arabic number parsing ─────────────────────────────── */

static int cn_digit(const char* p)
{
    static const char* const d[] = { "零", "一", "二", "三", "四", "五", "六", "七", "八", "九" };
    for (int i = 0; i < 10; i++) {
        if (strncmp(p, d[i], 3) == 0) {
            return i;
        }
    }
    if (strncmp(p, "两", 3) == 0) {
        return 2;
    }
    return -1;
}

/* Parses a number at p (digits or 一..九十..), sets *len to bytes consumed. */
static int parse_number(const char* p, int* len)
{
    *len = 0;
    if (*p >= '0' && *p <= '9') {
        int v = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10 + (*p++ - '0');
            (*len)++;
        }
        return v;
    }
    int v = 0;
    int cur = -1;
    bool any = false;
    for (;;) {
        int d = cn_digit(p);
        if (d >= 0) {
            cur = d;
            p += 3;
            *len += 3;
            any = true;
        } else if (strncmp(p, "十", 3) == 0) {
            v += (cur < 0 ? 1 : cur) * 10;
            cur = -1;
            p += 3;
            *len += 3;
            any = true;
        } else {
            break;
        }
    }
    if (!any) {
        return -1;
    }
    return v + (cur < 0 ? 0 : cur);
}

/* "25分钟" / "一小时" / "一个半小时" / "半小时" → minutes, or -1. */
static int parse_minutes(const char* text)
{
    if (strstr(text, "半小时") || strstr(text, "半个小时")) {
        const char* p = strstr(text, "个半小时");
        if (p) {
            for (const char* q = text; q < p; q++) {
                int len;
                int n = parse_number(q, &len);
                if (n > 0 && q + len == p) {
                    return n * 60 + 30;
                }
            }
        }
        return 30;
    }
    for (const char* p = text; *p; p++) {
        int len;
        int n = parse_number(p, &len);
        if (n <= 0) {
            continue;
        }
        const char* u = p + len;
        if (strncmp(u, "个", 3) == 0) {
            u += 3;
        }
        if (strncmp(u, "小时", 6) == 0 || strncmp(u, "钟头", 6) == 0) {
            return n * 60;
        }
        if (strncmp(u, "分", 3) == 0) {
            return n;
        }
        p += len - 1;
    }
    return -1;
}

/* "七点" / "7点半" / "下午三点十分" / "7:30" → hour/minute; returns 0 on success. */
static int parse_clock(const char* text, int* hour, int* minute)
{
    for (const char* p = text; *p; p++) {
        int len;
        int h = parse_number(p, &len);
        if (h < 0 || h > 24) {
            continue;
        }
        const char* u = p + len;
        int m = 0;
        if (*u == ':' || strncmp(u, "：", 3) == 0) {
            u += (*u == ':') ? 1 : 3;
            int ml;
            m = parse_number(u, &ml);
            if (m < 0 || m > 59) {
                continue;
            }
        } else if (strncmp(u, "点", 3) == 0) {
            u += 3;
            if (strncmp(u, "半", 3) == 0) {
                m = 30;
            } else if (strncmp(u, "一刻", 6) == 0) {
                m = 15;
            } else {
                int ml;
                int mm = parse_number(u, &ml);
                if (mm >= 0 && mm <= 59) {
                    m = mm;
                }
            }
        } else {
            p += len - 1;
            continue;
        }
        bool pm = strstr(text, "下午") || strstr(text, "晚上") || strstr(text, "傍晚");
        if (pm && h < 12) {
            h += 12;
        }
        *hour = h % 24;
        *minute = m;
        return 0;
    }
    return -1;
}

/* ── Reminder / note text rules ──────────────────────────────────── */

static size_t utf8_step(const char* p)
{
    unsigned char c = (unsigned char)*p;
    if ((c & 0xE0) == 0xC0) {
        return 2;
    }
    if ((c & 0xF0) == 0xE0) {
        return 3;
    }
    if ((c & 0xF8) == 0xF0) {
        return 4;
    }
    return 1;
}

static void remove_all(char* s, const char* w)
{
    size_t n = strlen(w);
    char* p;
    while ((p = strstr(s, w)) != NULL) {
        memmove(p, p + n, strlen(p + n) + 1);
    }
}

static bool starts_with(const char* s, const char* w)
{
    return strncmp(s, w, strlen(w)) == 0;
}

/* Drops leading/trailing filler words and punctuation in place. */
static void trim_edges(char* s, const char* const* lead, const char* const* tail)
{
    bool changed = true;
    while (changed) {
        changed = false;
        for (const char* const* w = lead; *w; w++) {
            if (s[0] && starts_with(s, *w)) {
                size_t n = strlen(*w);
                memmove(s, s + n, strlen(s + n) + 1);
                changed = true;
            }
        }
        size_t len = strlen(s);
        for (const char* const* w = tail; *w; w++) {
            size_t n = strlen(*w);
            if (len >= n && strcmp(s + len - n, *w) == 0) {
                s[len - n] = '\0';
                len -= n;
                changed = true;
            }
        }
    }
}

/* Removes "5分钟" / "三点半" / "7:30" style spans so only the task remains. */
static void strip_time_spans(char* s)
{
    static const char* const units[] = { "个半小时", "个小时", "个钟头", "小时", "钟头", "分钟",
                                         "点钟", "点", "分", "：", ":", NULL };
    char* q = s;
    while (*q) {
        int len;
        int n = parse_number(q, &len);
        if (n < 0 || len == 0) {
            q += utf8_step(q);
            continue;
        }
        char* u = q + len;
        const char* const* unit = units;
        while (*unit && !starts_with(u, *unit)) {
            unit++;
        }
        if (!*unit) {
            q += len;
            continue;
        }
        u += strlen(*unit);
        int ml;
        if (parse_number(u, &ml) >= 0 && ml > 0) {
            u += ml;
            if (starts_with(u, "分")) {
                u += strlen("分");
            }
        } else if (starts_with(u, "半")) {
            u += strlen("半");
        } else if (starts_with(u, "一刻")) {
            u += strlen("一刻");
        }
        memmove(q, u, strlen(u) + 1);
    }
}

static const char* const k_edge_punct[] = { "，", "。", "！", "？", "：", ",", ".", "!", "?", ":", " ", NULL };

/* "5分钟后提醒我喝水" / "明天下午三点提醒我开会" → trigger time; 0 on success. */
static int parse_reminder_time(const char* text, time_t* at)
{
    time_t now = time(NULL);
    bool relative = strstr(text, "后") || starts_with(text, "过");
    int hour;
    int minute;
    bool has_clock = parse_clock(text, &hour, &minute) == 0;
    int minutes = parse_minutes(text);
    if (!has_clock && relative && minutes > 0) {
        *at = now + minutes * 60;
        return 0;
    }
    if (!has_clock) {
        return -1;
    }

    int day = 0;
    bool explicit_day = true;
    if (strstr(text, "大后天")) {
        day = 3;
    } else if (strstr(text, "后天")) {
        day = 2;
    } else if (strstr(text, "明天") || strstr(text, "明早") || strstr(text, "明晚")) {
        day = 1;
    } else if (!strstr(text, "今天") && !strstr(text, "今晚")) {
        explicit_day = false;
    }
    if (hour < 12 && (strstr(text, "今晚") || strstr(text, "明晚"))) {
        hour += 12;
    }
    struct tm tm_at;
    localtime_r(&now, &tm_at);
    tm_at.tm_mday += day;
    tm_at.tm_hour = hour;
    tm_at.tm_min = minute;
    tm_at.tm_sec = 0;
    tm_at.tm_isdst = -1;
    time_t t = mktime(&tm_at);

    /* No day and no am/pm said: "3点" already past this morning most likely means 15:00. */
    bool am_said = strstr(text, "上午") || strstr(text, "早上") || strstr(text, "早晨") || strstr(text, "凌晨");
    if (!explicit_day && t <= now && hour < 12 && !am_said && t + 12 * 3600 > now) {
        t += 12 * 3600;
    } else if (!explicit_day && t <= now) {
        t += 24 * 3600;
    }
    if (t <= now) {
        return -1;
    }
    *at = t;
    return 0;
}

static void reminder_label(const char* text, char* out, size_t cap)
{
    static const char* const fillers[] = { "大后天", "后天", "明天", "明早", "明晚", "今天", "今晚",
                                           "上午", "下午", "晚上", "早上", "早晨", "中午", "傍晚",
                                           "凌晨", "半个小时", "半小时", "以后", "之后", "到时候",
                                           "提醒我", "提醒一下", "提醒", "记得", "帮我", "给我", NULL };
    static const char* const lead[] = { "后", "过", "一下", "我", "要", "去", "，", ",", "：", ":", " ", NULL };
    static const char* const tail[] = { "吧", "哦", "啊", "一下", "，", "。", "！", ",", ".", "!", " ", NULL };

    const char* p = strstr(text, "提醒我");
    snprintf(out, cap, "%s", p ? p + strlen("提醒我") : text);
    for (int pass = 0; pass < 2; pass++) {
        strip_time_spans(out);
        for (const char* const* w = fillers; *w; w++) {
            remove_all(out, *w);
        }
        trim_edges(out, lead, tail);
        if (out[0] || !p || pass > 0) {
            break;
        }
        /* "下午三点开会提醒我一下": the task is before the trigger word. */
        snprintf(out, cap, "%.*s", (int)(p - text), text);
    }
}

/* "帮我记个笔记：今天完成了代码审查" → "今天完成了代码审查"; empty if nothing to save. */
static void note_body(const char* text, char* out, size_t cap)
{
    static const char* const markers[] = { "记个笔记", "记一下", "记下来", "记下", "记录一下",
                                           "记录", "备忘一下", "备忘", "笔记", NULL };
    static const char* const lead[] = { "吧", "，", "：", ",", ":", " ", NULL };
    static const char* const tail[] = { "帮我", "请", "给我", "，", "。", ",", ".", " ", NULL };
    static const char* const front[] = { "帮我", "请", "给我", "，", ",", " ", NULL };

    const char* colon = strstr(text, "：");
    if (!colon) {
        colon = strchr(text, ':');
    }
    if (colon) {
        snprintf(out, cap, "%s", colon + (*colon == ':' ? 1 : strlen("：")));
        trim_edges(out, k_edge_punct, k_edge_punct);
        return;
    }
    const char* hit = NULL;
    size_t hit_len = 0;
    for (const char* const* m = markers; *m && !hit; m++) {
        hit = strstr(text, *m);
        hit_len = strlen(*m);
    }
    if (!hit) {
        out[0] = '\0';
        return;
    }
    snprintf(out, cap, "%s", hit + hit_len);
    trim_edges(out, lead, k_edge_punct);
    if (!out[0]) {
        /* "今天完成了代码审查，帮我记一下": the content is before the marker. */
        snprintf(out, cap, "%.*s", (int)(hit - text), text);
        trim_edges(out, front, tail);
    }
}

/* ── Phone decision engine ───────────────────────────────────────── */

static int decide_q(const char* text, const char* questions, const char* key,
                    char* intent, size_t cap, double* conf)
{
    cJSON* body = cJSON_CreateObject();
    cJSON* state = cJSON_AddObjectToObject(body, "state");
    cJSON_AddStringToObject(state, "text", text);
    cJSON_AddItemToObject(body, "questions", cJSON_Parse(questions));
    char* json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!json) {
        return -1;
    }

    char host[64];
    decision_host(host, sizeof(host));
    char* resp = malloc(RESP_CAP);
    if (!resp) {
        free(json);
        return -1;
    }
    long t0 = now_ms();
    int status = vela_http_post_json(host, DECISION_PORT, "/v1/systemone", NULL, json, resp, RESP_CAP);
    free(json);
    if (status != 200) {
        syslog(LOG_WARNING, "[%s] decision %s:%s failed: %d\n", TAG, host, DECISION_PORT, status);
        free(resp);
        return -1;
    }

    cJSON* r = cJSON_Parse(resp);
    free(resp);
    cJSON* a = r ? cJSON_GetObjectItem(cJSON_GetObjectItem(r, "answers"), key) : NULL;
    const char* choice = a ? cJSON_GetStringValue(cJSON_GetObjectItem(a, "choice")) : NULL;
    cJSON* c = a ? cJSON_GetObjectItem(a, "answer_confidence") : NULL;
    int rc = -1;
    if (choice && cJSON_IsNumber(c)) {
        snprintf(intent, cap, "%s", choice);
        *conf = c->valuedouble;
        rc = 0;
        syslog(LOG_INFO, "[%s] %s %s conf=%.3f in %ldms\n", TAG, key, intent, *conf, now_ms() - t0);
    }
    cJSON_Delete(r);
    return rc;
}

static int decide(const char* text, char* intent, size_t cap, double* conf)
{
    return decide_q(text, k_questions, "intent", intent, cap, conf);
}

/* ── Actions ─────────────────────────────────────────────────────── */

static int call_native(const char* function_id, cJSON* args, char* out, size_t cap)
{
    cJSON* in = cJSON_CreateObject();
    cJSON_AddStringToObject(in, "package", NATIVE_PACKAGE);
    cJSON_AddStringToObject(in, "function_id", function_id);
    cJSON_AddItemToObject(in, "arguments", args ? args : cJSON_CreateObject());
    char* json = cJSON_PrintUnformatted(in);
    cJSON_Delete(in);
    if (!json) {
        return -1;
    }
    int rc = tool_appfunction_execute(json, out, cap);
    free(json);
    syslog(LOG_INFO, "[%s] native %s rc=%d out=%.160s\n", TAG, function_id, rc, out);
    return (rc == 0 && !strstr(out, "\"error\"")) ? 0 : -1;
}

static int http_get_file(const char* host, const char* path, const char* dst)
{
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo* res = NULL;
    if (getaddrinfo(host, DECISION_PORT, &hints, &res) != 0 || !res) {
        return -1;
    }
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0 || connect(fd, res->ai_addr, res->ai_addrlen) < 0) {
        if (fd >= 0) {
            close(fd);
        }
        freeaddrinfo(res);
        return -1;
    }
    freeaddrinfo(res);
    char req[160];
    int n = snprintf(req, sizeof(req), "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n", path, host);
    if (write(fd, req, n) != n) {
        close(fd);
        return -1;
    }

    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.part", dst);
    int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        close(fd);
        return -1;
    }
    char* buf = malloc(4096);
    bool body = false;
    int status = 0;
    size_t hdr_len = 0;
    ssize_t r;
    while (buf && (r = read(fd, buf + (body ? 0 : hdr_len), 4096 - (body ? 0 : hdr_len))) > 0) {
        if (body) {
            write(out, buf, r);
            continue;
        }
        hdr_len += r;
        char* end = memmem(buf, hdr_len, "\r\n\r\n", 4);
        if (!end) {
            if (hdr_len >= 4096) {
                break;
            }
            continue;
        }
        sscanf(buf, "HTTP/1.%*d %d", &status);
        size_t skip = (size_t)(end + 4 - buf);
        write(out, end + 4, hdr_len - skip);
        body = true;
    }
    free(buf);
    close(out);
    close(fd);
    if (status != 200) {
        unlink(tmp);
        return -1;
    }
    return rename(tmp, dst);
}

static char* act_play_noise(void)
{
    struct stat st;
    if (stat(NOISE_FILE, &st) != 0 || st.st_size == 0) {
        char host[64];
        decision_host(host, sizeof(host));
        mkdir(NOISE_DIR, 0755);
        if (http_get_file(host, NOISE_URL_PATH, NOISE_FILE) != 0) {
            syslog(LOG_WARNING, "[%s] noise download failed\n", TAG);
            return NULL;
        }
    }
    char out[TOOL_OUT_CAP];
    if (tool_registry_execute("music_play", "{\"url\":\"" NOISE_FILE "\"}", out, sizeof(out)) != 0) {
        return NULL;
    }
    return strdup("好的，已经为你播放雨声，放松下来吧。");
}

/* Tide skill fast path: Laya on the phone picks the sound, the rest of the
 * skill (lookup, download, play) is fixed and needs no LLM. Keywords are
 * ones the lookup service is known to resolve. */
#define TIDE_HOST "testplatform.tlaic.ac.cn"
#define TIDE_LOOKUP "/tide-sound-lookup/lookup?lang=zh-Hans&prefer_low_quality=true&q="

static const char* const k_sound_question =
    "{\"sound\":{\"type\":\"choice\","
    "\"instructions\":\"用户对手表说了 `text`。如果是想听声音或想放松，选最合适的声音；没指定就选最适合放松助眠的。\","
    "\"criteria\":{"
    "\"forest\":\"森林、树林、鸟叫、大自然的声音\","
    "\"campfire\":\"篝火、火堆、壁炉、温暖的声音\","
    "\"meditation\":\"冥想、正念、静心、减压放松、助眠\","
    "\"thunder\":\"雷雨、打雷、暴雨\","
    "\"wind\":\"风声、微风、林间的风\","
    "\"rain\":\"雨声、下雨、雨天、雨林、海浪、水声\","
    "\"none\":\"不是要播放声音：询问潮汐是什么、有哪些声音、是否免费等问题\"}}}";

static const struct {
    const char* key;
    const char* query;
} k_sounds[] = {
    { "forest", "森林" }, { "campfire", "篝火" }, { "meditation", "冥想" },
    { "thunder", "雷雨" }, { "wind", "林风" }, { "rain", "雨" },
};

static void pct_encode(const char* in, char* out, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char* c = (const unsigned char*)in; *c && o + 4 < cap; c++) {
        if ((*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z')) {
            out[o++] = (char)*c;
        } else {
            out[o++] = '%';
            out[o++] = hex[*c >> 4];
            out[o++] = hex[*c & 0x0f];
        }
    }
    out[o] = '\0';
}

static char* act_tide_play(const char* text)
{
    char key[32];
    double conf = 0;
    if (decide_q(text, k_sound_question, "sound", key, sizeof(key), &conf) != 0) {
        return NULL;
    }
    const char* q = NULL;
    for (size_t i = 0; i < sizeof(k_sounds) / sizeof(k_sounds[0]); i++) {
        if (strcmp(key, k_sounds[i].key) == 0) {
            q = k_sounds[i].query;
        }
    }
    if (!q) {
        return NULL;
    }

    char enc[64];
    char path[192];
    pct_encode(q, enc, sizeof(enc));
    snprintf(path, sizeof(path), "%s%s", TIDE_LOOKUP, enc);
    char* resp = malloc(RESP_CAP);
    if (!resp) {
        return NULL;
    }
    int status = vela_https_get(TIDE_HOST, "443", path, resp, RESP_CAP);
    cJSON* r = status == 200 ? cJSON_Parse(resp) : NULL;
    free(resp);
    if (!r) {
        syslog(LOG_WARNING, "[%s] tide lookup %s failed: %d\n", TAG, q, status);
        return NULL;
    }
    const char* url = cJSON_GetStringValue(cJSON_GetObjectItem(r, "demo_low_quality_url"));
    if (!url || !url[0]) {
        url = cJSON_GetStringValue(cJSON_GetObjectItem(r, "demo_sound_url"));
    }
    const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(r, "name"));
    bool is_free = cJSON_IsTrue(cJSON_GetObjectItem(r, "is_free"));
    char* reply = NULL;
    if (url && url[0]) {
        cJSON* in = cJSON_CreateObject();
        cJSON_AddStringToObject(in, "url", url);
        char* in_json = cJSON_PrintUnformatted(in);
        cJSON_Delete(in);
        char out[TOOL_OUT_CAP];
        out[0] = '\0';
        if (in_json && tool_registry_execute("download_audio", in_json, out, sizeof(out)) == 0) {
            cJSON* d = cJSON_Parse(out);
            const char* local = d ? cJSON_GetStringValue(cJSON_GetObjectItem(d, "path")) : NULL;
            if (local) {
                char play_in[192];
                char play_out[256];
                snprintf(play_in, sizeof(play_in), "{\"url\":\"%s\"}", local);
                if (tool_registry_execute("music_play", play_in, play_out, sizeof(play_out)) == 0
                    && strstr(play_out, "\"ok\":true")) {
                    char buf[256];
                    snprintf(buf, sizeof(buf), "已用潮汐为你播放《%s》%s，戴上耳机放松一下吧。",
                             name ? name : q, is_free ? "" : "（订阅声音，这是试听片段）");
                    reply = strdup(buf);
                }
            }
            cJSON_Delete(d);
        }
        free(in_json);
    }
    cJSON_Delete(r);
    return reply;
}

static char* act_stop_noise(void)
{
    char out[TOOL_OUT_CAP];
    tool_registry_execute("music_stop", "{}", out, sizeof(out));
    return strdup("好的，已经停止播放。");
}

static char* act_focus(const char* text, bool start)
{
    char out[TOOL_OUT_CAP];
    char msg[96];
    if (!start) {
        call_native("stop_focus", NULL, out, sizeof(out));
        return strdup("好的，专注已结束。");
    }
    int minutes = parse_minutes(text);
    if (minutes <= 0) {
        minutes = 25;
    }
    cJSON* args = cJSON_CreateObject();
    cJSON_AddNumberToObject(args, "minutes", minutes);
    if (call_native("start_focus", args, out, sizeof(out)) != 0) {
        return NULL;
    }
    snprintf(msg, sizeof(msg), "好的，%d 分钟专注开始了，加油！", minutes);
    return strdup(msg);
}

static char* act_breathing(void)
{
    char out[TOOL_OUT_CAP];
    if (call_native("start_breathing", NULL, out, sizeof(out)) != 0) {
        return NULL;
    }
    return strdup("好的，跟着节奏慢慢吸气、呼气。");
}

static char* act_alarm(const char* text)
{
    int hour;
    int minute;
    if (parse_clock(text, &hour, &minute) != 0) {
        return NULL;
    }
    bool smart = !strstr(text, "准时") && !strstr(text, "普通闹钟");
    cJSON* args = cJSON_CreateObject();
    cJSON_AddNumberToObject(args, "hour", hour);
    cJSON_AddNumberToObject(args, "minute", minute);
    cJSON_AddBoolToObject(args, "smart", smart);
    char out[TOOL_OUT_CAP];
    if (call_native("set_alarm", args, out, sizeof(out)) != 0) {
        return NULL;
    }
    char msg[128];
    snprintf(msg, sizeof(msg), "好的，已设置 %02d:%02d 的%s闹钟。", hour, minute,
             smart ? "智能唤醒（会在浅睡时提前叫醒你）" : "");
    return strdup(msg);
}

static char* act_sleep(void)
{
    char out[TOOL_OUT_CAP];
    cJSON* args = cJSON_CreateObject();
    cJSON_AddBoolToObject(args, "show", true);
    if (call_native("query_sleep", args, out, sizeof(out)) != 0) {
        return NULL;
    }
    cJSON* r = cJSON_Parse(out);
    cJSON* d = r;
    char msg[256];
    if (!d || !cJSON_IsTrue(cJSON_GetObjectItem(d, "has_data"))) {
        snprintf(msg, sizeof(msg), "暂时没有昨晚的睡眠记录，记得戴着手表睡觉哦。");
    } else {
        int total = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(d, "total_min"));
        int score = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(d, "score"));
        int deep = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(d, "deep_pct"));
        int n = snprintf(msg, sizeof(msg), "昨晚睡了 %d 小时 %d 分钟", total / 60, total % 60);
        if (deep >= 0) {
            n += snprintf(msg + n, sizeof(msg) - n, "，深睡占 %d%%", deep);
        }
        if (score > 0) {
            snprintf(msg + n, sizeof(msg) - n, "，睡眠评分 %d。", score);
        } else {
            snprintf(msg + n, sizeof(msg) - n, "。");
        }
    }
    cJSON_Delete(r);
    return strdup(msg);
}

static char* act_stress(void)
{
    char out[TOOL_OUT_CAP];
    if (tool_registry_execute("get_stress", "{}", out, sizeof(out)) != 0) {
        return NULL;
    }
    cJSON* r = cJSON_Parse(out);
    cJSON* s = r ? cJSON_GetObjectItem(r, "stress") : NULL;
    char* reply = NULL;
    if (cJSON_IsNumber(s) && s->valuedouble > 0) {
        int v = (int)s->valuedouble;
        const char* level = v < 40 ? "放松" : v < 60 ? "正常" : v < 80 ? "中等" : "偏高";
        char msg[128];
        snprintf(msg, sizeof(msg), "你现在的压力值是 %d，处于%s水平。%s", v, level,
                 v >= 60 ? "要不要做个深呼吸放松一下？" : "");
        reply = strdup(msg);
    }
    cJSON_Delete(r);
    return reply;
}

static char* act_reminder(const char* text)
{
    time_t at;
    if (parse_reminder_time(text, &at) != 0) {
        return NULL;
    }
    char label[128];
    reminder_label(text, label, sizeof(label));
    if (!label[0]) {
        snprintf(label, sizeof(label), "时间到了");
    }
    cJSON* args = cJSON_CreateObject();
    cJSON_AddNumberToObject(args, "at_epoch", (double)at);
    cJSON_AddStringToObject(args, "label", label);
    char out[TOOL_OUT_CAP];
    if (call_native("add_reminder", args, out, sizeof(out)) != 0) {
        return NULL;
    }

    struct tm tm_at;
    struct tm tm_now;
    time_t now = time(NULL);
    localtime_r(&at, &tm_at);
    localtime_r(&now, &tm_now);
    char when[48];
    long delta = (long)(at - now);
    if (delta < 3600) {
        snprintf(when, sizeof(when), "%ld 分钟后", (delta + 59) / 60);
    } else {
        int days = (tm_at.tm_year - tm_now.tm_year) * 366 + tm_at.tm_yday - tm_now.tm_yday;
        snprintf(when, sizeof(when), "%s %02d:%02d", days == 0 ? "今天" : days == 1 ? "明天" : days == 2 ? "后天" : "",
                 tm_at.tm_hour, tm_at.tm_min);
    }
    char msg[256];
    snprintf(msg, sizeof(msg), "好的，%s提醒你：%s。", when, label);
    return strdup(msg);
}

/* Same file note-taker.md writes and memory_read_recent() feeds back to the LLM.
 * Appended directly: read_file + write_file would truncate files larger than the buffer. */
static char* act_note(const char* text)
{
    char body[512];
    note_body(text, body, sizeof(body));
    if (!body[0]) {
        return NULL;
    }
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char path[160];
    snprintf(path, sizeof(path), AGENT_MEMORY_DIR "/daily/%04d-%02d-%02d.md", tm_now.tm_year + 1900,
             tm_now.tm_mon + 1, tm_now.tm_mday);
    mkdir(AGENT_MEMORY_DIR, 0755);
    mkdir(AGENT_MEMORY_DIR "/daily", 0755);
    FILE* f = fopen(path, "a");
    if (!f) {
        syslog(LOG_WARNING, "[%s] note open %s failed: %d\n", TAG, path, errno);
        return NULL;
    }
    fprintf(f, "- [%02d:%02d] %s\n", tm_now.tm_hour, tm_now.tm_min, body);
    fclose(f);
    syslog(LOG_INFO, "[%s] note saved to %s\n", TAG, path);
    char msg[640];
    snprintf(msg, sizeof(msg), "已记下：%s", body);
    return strdup(msg);
}

/* Tasks only the phone can do; the quick app forwards the marked reply to
 * the phone agent over its message stream. */
#define PHONE_MARK "[[phone]]"
static const char* const k_phone_words[] = { "打车", "叫车", "叫个车", "网约车", "滴滴", NULL };

static char* delegate_to_phone(const char* text)
{
    for (int i = 0; k_phone_words[i]; i++) {
        if (strstr(text, k_phone_words[i])) {
            size_t n = strlen(PHONE_MARK) + strlen(text) + 1;
            char* r = malloc(n);
            if (r) {
                snprintf(r, n, "%s%s", PHONE_MARK, text);
                syslog(LOG_INFO, "[%s] phone task, delegating to phone agent\n", TAG);
            }
            return r;
        }
    }
    return NULL;
}

char* tide_fast_path(const char* text)
{
    if (!text || !text[0]) {
        return NULL;
    }
    char* phone = delegate_to_phone(text);
    if (phone) {
        return phone;
    }
    /* An enabled hub skill (e.g. Tide sound lookup) must answer requests that
     * name it; the built-in white-noise intent would otherwise win. */
    bool tide_on = skill_hub_title_enabled("潮汐");
    if (strstr(text, "潮汐") && skill_hub_any_enabled() && !tide_on) {
        syslog(LOG_INFO, "[%s] hub skill requested, leaving to agent\n", TAG);
        return NULL;
    }
    /* "我压力有点大" asks for relief, "我压力大吗" asks for a reading: only the
     * former goes to the Tide skill. */
    bool relief = (strstr(text, "压力") || strstr(text, "焦虑") || strstr(text, "放松") || strstr(text, "治愈")
                   || strstr(text, "紧张") || strstr(text, "烦"))
        && !strstr(text, "吗") && !strstr(text, "多少") && !strstr(text, "怎么样") && !strstr(text, "查");
    if (tide_on && (relief || strstr(text, "潮汐"))) {
        long ts = now_ms();
        char* tide = act_tide_play(text);
        syslog(LOG_INFO, "[%s] tide skill fast path handled=%d total=%ldms\n", TAG, tide != NULL, now_ms() - ts);
        return tide;
    }
    long t0 = now_ms();
    char intent[48];
    double conf = 0;
    if (decide(text, intent, sizeof(intent), &conf) != 0) {
        return NULL;
    }

    /* The model mixes up "duration" and "clock time"; the parsed parameters
     * are unambiguous, so let them correct the intent. */
    int hour;
    int minute;
    bool has_clock = parse_clock(text, &hour, &minute) == 0;
    bool has_minutes = parse_minutes(text) > 0;
    bool wake_words = strstr(text, "叫我") || strstr(text, "起床") || strstr(text, "闹钟")
        || strstr(text, "叫醒") || strstr(text, "唤醒");
    bool corrected = false;
    bool note_words = strstr(text, "笔记") || strstr(text, "记一下") || strstr(text, "记下")
        || strstr(text, "备忘") || strstr(text, "记录一下");
    if (strstr(text, "提醒") && !strstr(text, "取消") && !strstr(text, "删除") && (has_clock || has_minutes)) {
        if (strcmp(intent, "set_reminder") != 0) {
            snprintf(intent, sizeof(intent), "set_reminder");
            corrected = true;
        }
    } else if (note_words && !strstr(text, "提醒")) {
        if (strcmp(intent, "take_note") != 0) {
            snprintf(intent, sizeof(intent), "take_note");
            corrected = true;
        }
    } else if (strcmp(intent, "set_smart_alarm") == 0 && !has_clock && has_minutes) {
        snprintf(intent, sizeof(intent), "start_focus");
        corrected = true;
    } else if (strcmp(intent, "set_smart_alarm") != 0 && has_clock && wake_words && !has_minutes) {
        snprintf(intent, sizeof(intent), "set_smart_alarm");
        corrected = true;
    } else if (strncmp(intent, "other_", 6) == 0 && has_minutes
        && (strstr(text, "番茄") || strstr(text, "专注") || strstr(text, "学习")
            || strstr(text, "工作") || strstr(text, "计时"))) {
        snprintf(intent, sizeof(intent), "start_focus");
        corrected = true;
    }
    if (corrected) {
        syslog(LOG_INFO, "[%s] intent corrected by parameters -> %s\n", TAG, intent);
    } else if (conf < CONF_THRESHOLD || strncmp(intent, "other_", 6) == 0) {
        return NULL;
    }

    char* reply = NULL;
    if (strcmp(intent, "play_white_noise") == 0) {
        reply = tide_on ? act_tide_play(text) : NULL;
        if (!reply) {
            reply = act_play_noise();
        }
    } else if (strcmp(intent, "stop_white_noise") == 0) {
        reply = act_stop_noise();
    } else if (strcmp(intent, "start_focus") == 0) {
        reply = act_focus(text, true);
    } else if (strcmp(intent, "stop_focus") == 0) {
        reply = act_focus(text, false);
    } else if (strcmp(intent, "start_breathing") == 0) {
        reply = act_breathing();
    } else if (strcmp(intent, "set_smart_alarm") == 0) {
        reply = act_alarm(text);
    } else if (strcmp(intent, "query_sleep") == 0) {
        reply = act_sleep();
    } else if (strcmp(intent, "query_stress") == 0) {
        reply = act_stress();
    } else if (strcmp(intent, "set_reminder") == 0) {
        reply = act_reminder(text);
    } else if (strcmp(intent, "take_note") == 0) {
        reply = act_note(text);
    }
    syslog(LOG_INFO, "[%s] %s handled=%d total=%ldms\n", TAG, intent, reply != NULL, now_ms() - t0);
    return reply;
}
