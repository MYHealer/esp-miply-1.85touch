/* xiaoai_persona.c — 语音人格实现 */
#include "xiaoai_persona.h"
#include <string.h>
#include <stdio.h>

/* 三套预设人设 */
static const xiaoai_persona_t PERSONAS[] = {
    [XIAOAI_PERSONA_DEFAULT] = {
        .name = "小爱", .warmth = 0.8f, .brevity = 0.6f,
        .opening = "我在", .error = "抱歉，我再试试",
    },
    [XIAOAI_PERSONA_COOL] = {
        .name = "小冰", .warmth = 0.3f, .brevity = 0.9f,
        .opening = "嗯", .error = "没搞成",
    },
    [XIAOAI_PERSONA_WARM] = {
        .name = "小暖", .warmth = 1.0f, .brevity = 0.3f,
        .opening = "来啦", .error = "不好意思呀，我再试试看",
    },
    [XIAOAI_PERSONA_CUSTOM] = {
        .name = "自定义", .warmth = 0.7f, .brevity = 0.5f,
        .opening = "你好", .error = "出了点问题",
    },
};

const xiaoai_persona_t *xiaoai_persona_get(xiaoai_persona_id_t id) {
    if (id > XIAOAI_PERSONA_CUSTOM) id = XIAOAI_PERSONA_DEFAULT;
    return &PERSONAS[id];
}

/* UTF-8 安全截断到 n 个字符（不是字节） */
static size_t utf8_truncate(char *s, size_t max_chars) {
    size_t chars = 0;
    size_t i = 0;
    while (s[i] && chars < max_chars) {
        unsigned char c = s[i];
        if (c < 0x80)      i += 1;
        else if ((c & 0xE0) == 0xC0) i += 2;
        else if ((c & 0xF0) == 0xE0) i += 3;
        else if ((c & 0xF8) == 0xF0) i += 4;
        else i += 1;
        chars++;
    }
    s[i] = '\0';
    return i;
}

/* UTF-8 句末判断：。！？.\n */
static bool is_sentence_end(const char *p) {
    if (*p == '\n' || *p == '.' || *p == '!' || *p == '?') return true;
    if (strncmp(p, "。", 3) == 0) return true;
    if (strncmp(p, "！", 3) == 0) return true;
    if (strncmp(p, "？", 3) == 0) return true;
    return false;
}

/* 句末标点宽度（1=ASCII 3=UTF-8中文） */
static int sentence_end_width(const char *p) {
    return strncmp(p, "。", 3) == 0 || strncmp(p, "！", 3) == 0
        || strncmp(p, "？", 3) == 0 ? 3 : 1;
}

/* 在句号/感叹号/问号/换行处截断到前 n 句 */
static void truncate_sentences(char *s, int max_sentences) {
    int count = 0;
    for (char *p = s; *p; ) {
        int clen = 1;
        unsigned char c = (unsigned char)*p;
        if (c >= 0xF0) clen = 4;
        else if (c >= 0xE0) clen = 3;
        else if (c >= 0xC0) clen = 2;

        if (is_sentence_end(p)) {
            count++;
            if (count >= max_sentences) {
                p[sentence_end_width(p)] = '\0';
                return;
            }
        }
        p += clen;
    }
}

size_t xiaoai_persona_format(char *out, size_t outlen, const char *text,
                             const char *source, xiaoai_domain_t domain,
                             const xiaoai_persona_t *persona) {
    if (!out || outlen < 2) return 0;
    if (!text || !text[0]) {
        const char *err = (persona && persona->error) ? persona->error : "抱歉";
        snprintf(out, outlen, "%s", err);
        return strlen(out);
    }

    snprintf(out, outlen, "%s", text);

    if (!persona) persona = &PERSONAS[XIAOAI_PERSONA_DEFAULT];

    /* agent 直出：brevity 高时裁剪长文本 */
    if (strcmp(source, "agent") == 0) {
        if (persona->brevity > 0.7f && strlen(out) > 120) {
            truncate_sentences(out, 2);
            size_t len = strlen(out);
            if (len > 0 && !is_sentence_end(out + len - (len >= 3 && (unsigned char)out[len-1] >= 0x80 ? 3 : 1))) {
                if (len + 4 < outlen) strcat(out, "。");
            }
        }
        return strlen(out);
    }

    /* 工具·家控：短句确认（< 30 字） */
    if (domain == XIAOAI_HOME) {
        utf8_truncate(out, 28);
        if (strlen(out) >= outlen - 4) return strlen(out);
        if (strstr(text, out) != text) strcat(out, "…");
        return strlen(out);
    }

    /* 工具·手机：原文返回 */
    if (domain == XIAOAI_PHONE) return strlen(out);

    /* 工具·云数据：JSON 拦截 */
    if (domain == XIAOAI_CLOUD) {
        if (out[0] == '{' || out[0] == '[') {
            snprintf(out, outlen, "数据拿到了，但格式不太对，我再整理一下");
        }
        return strlen(out);
    }

    return strlen(out);
}

size_t xiaoai_persona_tts_json(char *out, size_t outlen,
                               const xiaoai_persona_t *persona) {
    if (!persona) persona = &PERSONAS[XIAOAI_PERSONA_DEFAULT];
    return snprintf(out, outlen,
        "{\"lang\":\"zh-CN\",\"speaker\":\"Female\",\"codec\":\"MP3\","
        "\"audio_type\":\"stream\",\"sample_rate\":16000}");
}
