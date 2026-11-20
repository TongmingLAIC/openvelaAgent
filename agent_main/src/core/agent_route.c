/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 */

#include "core/agent_route.h"

#include "agent_compat.h"
#include "llm/llm_router.h"

#include <stddef.h>
#include <string.h>

/* ── Reason strings (stable static literals) ─────────────────── */

static const char REASON_DEFAULT[]      = "default";
static const char REASON_EMPTY[]        = "empty";
static const char REASON_KW_TOOL[]      = "keyword:tool";
static const char REASON_KW_CHAT[]      = "keyword:chat";
static const char REASON_COMPLEX_LOW[]  = "complexity:simple";
static const char REASON_COMPLEX_MID[]  = "complexity:medium";
static const char REASON_COMPLEX_HIGH[] = "complexity:complex";

/* ── Keyword tables ──────────────────────────────────────────── */

/* Tool keywords: any match means PlannerExecute. Scanned first. */
static const char *s_tool_keywords[] = {
    "打开", "关闭", "启动", "退出", "播放", "暂停", "停止",
    "查", "看", "告诉我", "提醒", "设置", "修改", "发送",
    "电量", "电池", "心率", "步数", "天气", "时间", "音量",
    "搜索", "搜", "翻译", "导航",
    "安排", "日程", "待办", "计划", "闹钟", "笔记", "记一下", "记录",
    "潮汐", "声音", "音乐", "下载",
    "open", "close", "start", "stop", "play", "pause",
    "remind", "set", "send",
    "battery", "heart", "step", "weather", "volume",
    "search", "translate", "navigate",
    NULL,
};

/* Questions answered from the skill summary already in the prompt;
 * with tools the model reads every skill file first. */
static const char *s_skill_list_keywords[] = {
    "什么技能", "哪些技能", "技能列表", "有什么能力", "会什么", "能做什么",
    NULL,
};

/* Chat keywords: only checked if no tool keyword matched. */
static const char *s_chat_keywords[] = {
    "你好", "早上好", "晚上好", "晚安", "谢谢", "再见", "拜拜",
    "好的", "嗯", "好", "对", "不是",
    "hi", "hello", "thanks", "thank you", "bye", "good night",
    "ok", "yes", "no",
    NULL,
};

/* ── Helpers ─────────────────────────────────────────────────── */

static int starts_with_ws(const char *s)
{
    return s == NULL || s[0] == '\0' ||
           (s[0] == ' ') || (s[0] == '\t') ||
           (s[0] == '\r') || (s[0] == '\n');
}

static const char *skip_leading_ws(const char *s)
{
    if (!s) {
        return NULL;
    }
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
        s++;
    }
    return s;
}

/* Lowercase a single ASCII byte; pass non-ASCII through unchanged so
 * UTF-8 Chinese substrings still match. */
static char ascii_lower(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return (char)(c + ('a' - 'A'));
    }
    return c;
}

/* Case-insensitive (ASCII-only) substring search that preserves
 * exact UTF-8 byte matches. Returns 1 if needle is found. */
static int contains_ci(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !needle[0]) {
        return 0;
    }
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0' &&
               ascii_lower(p[i]) == ascii_lower(needle[i])) {
            i++;
        }
        if (i == nlen) {
            return 1;
        }
    }
    return 0;
}

static int match_any(const char *text, const char *const *table)
{
    for (size_t i = 0; table[i] != NULL; i++) {
        if (contains_ci(text, table[i])) {
            return 1;
        }
    }
    return 0;
}

/* ── Public API ──────────────────────────────────────────────── */

const char *agent_route_name(agent_route_t route)
{
    return route == AGENT_ROUTE_DIRECT_ANSWER
               ? "direct_answer"
               : "planner_execute";
}

agent_route_result_t agent_route_classify(const char *user_text)
{
    agent_route_result_t out;
    out.route = AGENT_ROUTE_PLANNER_EXECUTE;
    out.reason = REASON_DEFAULT;

    if (starts_with_ws(user_text)) {
        const char *trimmed = skip_leading_ws(user_text);
        if (!trimmed || trimmed[0] == '\0') {
            out.reason = REASON_EMPTY;
            return out;
        }
        user_text = trimmed;
    }

    if (match_any(user_text, s_skill_list_keywords)) {
        out.route = AGENT_ROUTE_DIRECT_ANSWER;
        out.reason = REASON_KW_CHAT;
        return out;
    }

    /* Tool keywords win on conflict. Scan first. */
    if (match_any(user_text, s_tool_keywords)) {
        out.route = AGENT_ROUTE_PLANNER_EXECUTE;
        out.reason = REASON_KW_TOOL;
        return out;
    }

    if (match_any(user_text, s_chat_keywords)) {
        out.route = AGENT_ROUTE_DIRECT_ANSWER;
        out.reason = REASON_KW_CHAT;
        return out;
    }

    /* Fallback: ask the existing complexity estimator. SIMPLE goes to
     * DirectAnswer, MEDIUM and COMPLEX stay on PlannerExecute. */
    size_t len = strlen(user_text);
    llm_complexity_t c = llm_router_estimate_complexity(user_text, len);
    switch (c) {
        case LLM_COMPLEXITY_SIMPLE:
            out.route = AGENT_ROUTE_DIRECT_ANSWER;
            out.reason = REASON_COMPLEX_LOW;
            break;
        case LLM_COMPLEXITY_MEDIUM:
            out.route = AGENT_ROUTE_PLANNER_EXECUTE;
            out.reason = REASON_COMPLEX_MID;
            break;
        case LLM_COMPLEXITY_COMPLEX:
            out.route = AGENT_ROUTE_PLANNER_EXECUTE;
            out.reason = REASON_COMPLEX_HIGH;
            break;
        default:
            out.route = AGENT_ROUTE_PLANNER_EXECUTE;
            out.reason = REASON_DEFAULT;
            break;
    }

    return out;
}
