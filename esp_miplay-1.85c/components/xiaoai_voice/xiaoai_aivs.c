/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 MYHealer / esp-miplay-1.85c
 *
 * xiaoai_aivs.c — AIVS 云语音协议客户端（小爱 ASR/TTS 云通道，音箱独立跑）。
 *
 * 一期最小可验证：xiaoai_aivs_speak(text)
 *   1. 连 WSS speech.xiaomixiaoai.com/speech/v1.0/longaccess (AO-TOKEN-V1)
 *   2. 发 Settings.GlobalConfig (gzip TEXT 帧)
 *   3. 发 SpeechSynthesizer.Synthesize {text, tts:{lang,speaker,codec,audio_type:url}}
 *   4. 收 SpeechSynthesizer.Speak.url
 *   5. HTTP GET url → MP3 → esp_mp3_dec → audio_out_write → I2S
 *
 * 帧格式（逆向 2026-10-05，PC 实弹验证）：
 *   WS binary 帧 = protobuf Packet: field1 packetType(1=audio/2=text), field2 payload
 *   field2(text) = gzip(JSON)。明文被静默丢弃（必须 gzip）。
 *   鉴权: Authorization: AO-TOKEN-V1 dev_app_id:{app_id},access_token:{token}
 */
#include "xiaoai_aivs.h"
#include "xiaoai_tts.h"
#include "xiaoai_creds.h"
#include "xiaoai_miot.h"
#include "xiaoai_a2a.h"
#include "esp_log.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "esp_mp3_dec.h"
#include "esp_audio_dec.h"
#include "board.h"
#include "xiaoai_nlu.h"
#include "xiaoai_router.h"
#include "xiaoai_persona.h"
#include "nvs.h"   /* #175 默认手机持久化 */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>
#include <time.h>

static const char *TAG = "xiaoai_aivs";

/* ---- PSRAM 静态缓冲（省内部 SRAM）----
 * ★内部 SRAM 紧张（agent-api 时 internal_free≈1.7KB → TLS 建连失败 401）。
 * 大块只被 CPU 读写、不喂 DMA 的缓冲 → 移 PSRAM。
 * 首次调用 alloc 一次；失败回退内部。 */
#define STATIC_BUF_PSRAM(name, bytes)                     \
    static char *name = NULL;                                \
    if (!name) {                                             \
        name = heap_caps_malloc((bytes), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); \
        if (!name) name = heap_caps_malloc((bytes), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); \
    }

/* ---- AIVS 常量 ---- */
#define AIVS_WSS_URI       "wss://speech.xiaomixiaoai.com/speech/v1.0/longaccess"
#define AIVS_DEV_APP_ID    XIAOAI_DEV_APP_ID

/* ★扫码登录写入的运行时凭据缓存（由内部 RAM 栈任务填充，消费端只读）。
 * 避免 PSRAM 栈任务直接调 NVS（#175 教训）。发布版无编译期回退：
 * 缓存为空即拒绝连接/请求，绝不 fallback 到硬编码 token。 */
static char s_nvs_aivs_token[512];
static char s_miclaw_svc_token[1024];
static char s_miclaw_cuid[128];

void xiaoai_aivs_set_token(const char *token)
{
    if (!token) { s_nvs_aivs_token[0] = 0; return; }
    snprintf(s_nvs_aivs_token, sizeof(s_nvs_aivs_token), "%s", token);
    ESP_LOGI(TAG, "AIVS token 已更新为扫码登录凭据 (len=%d)", (int)strlen(s_nvs_aivs_token));
}

void xiaoai_aivs_set_agent_credentials(const char *service_token, const char *c_user_id)
{
    s_miclaw_svc_token[0] = 0;
    s_miclaw_cuid[0] = 0;
    if (service_token) snprintf(s_miclaw_svc_token, sizeof(s_miclaw_svc_token), "%s", service_token);
    if (c_user_id)     snprintf(s_miclaw_cuid, sizeof(s_miclaw_cuid), "%s", c_user_id);
    ESP_LOGI(TAG, "miclaw/agent 凭据已更新 (svc_len=%d cuid_len=%d)",
             (int)strlen(s_miclaw_svc_token), (int)strlen(s_miclaw_cuid));
}

#define PT_AUDIO  1
#define PT_TEXT   2

#define WS_TIMEOUT_MS  15000

#define MAX_TTS_URL_LEN  512
#define MAX_JSON_BUF     8192   /* 下行 gzip 解压后 JSON 缓冲 */

/* ============ protobuf Packet 编解码 ============ */

static void pb_varint(uint8_t **p, uint32_t v)
{
    while (v > 0x7F) { *(*p)++ = (uint8_t)(v & 0x7F) | 0x80; v >>= 7; }
    *(*p)++ = (uint8_t)v;
}

static size_t pb_packet(uint8_t *out, uint32_t type, const uint8_t *payload, size_t plen)
{
    uint8_t *p = out;
    *p++ = 0x08;                      /* field1 = packetType (wire 0) */
    pb_varint(&p, type);
    *p++ = 0x12;                      /* field2 = payload (wire 2) */
    pb_varint(&p, plen);
    memcpy(p, payload, plen);
    p += plen;
    return (size_t)(p - out);
}

/* 解析 Packet：取 type 和 payload 起点/长度。 */
static const uint8_t *pb_parse(const uint8_t *buf, size_t len, uint32_t *type, size_t *plen)
{
    size_t i = 0;
    uint32_t t = 0;
    const uint8_t *payload = NULL;
    while (i < len) {
        uint32_t key = 0, shift = 0;
        while (i < len && shift < 32) {
            uint8_t b = buf[i++];
            key |= (uint32_t)(b & 0x7F) << shift;
            shift += 7;
            if (!(b & 0x80)) break;
        }
        uint32_t field = key >> 3;
        uint32_t wire  = key & 7;
        if (wire == 0) {
            uint32_t val = 0; shift = 0;
            while (i < len && shift < 32) {
                uint8_t b = buf[i++];
                val |= (uint32_t)(b & 0x7F) << shift;
                shift += 7;
                if (!(b & 0x80)) break;
            }
            if (field == 1) t = val;
        } else if (wire == 2) {
            uint32_t ln = 0; shift = 0;
            while (i < len && shift < 32) {
                uint8_t b = buf[i++];
                ln |= (uint32_t)(b & 0x7F) << shift;
                shift += 7;
                if (!(b & 0x80)) break;
            }
            if (ln > len - i) break;
            if (field == 2) { payload = buf + i; *plen = ln; }
            i += ln;
        } else break;
    }
    *type = t;
    return payload;
}

/* ============ gzip (de)compress via gzip_miniz (gmf_io 已带) ============ */

#include "gzip_miniz.h"

/* 压缩：gzip_miniz_zip 一次生成标准 gzip 字节。 */
static size_t gzip_compress(const uint8_t *src, size_t src_len,
                            uint8_t *out, size_t out_cap, uint32_t *out_crc)
{
    int len = gzip_miniz_zip(src, src_len, out, (int)out_cap);
    if (len < 0) return 0;
    *out_crc = 0;
    return (size_t)len;
}

/* 内存源 read_cb（gzip_miniz 流式读）+ 逐步 read */
typedef struct {
    const uint8_t *data;
    size_t len;
    size_t pos;
} mem_source_t;

static int mem_read_cb(uint8_t *out, int size, void *ctx)
{
    mem_source_t *ms = (mem_source_t *)ctx;
    int n = size;
    if (ms->pos + (size_t)n > ms->len) n = (int)(ms->len - ms->pos);
    if (n <= 0) return 0;
    memcpy(out, ms->data + ms->pos, (size_t)n);
    ms->pos += (size_t)n;
    return n;
}

/* 解压：gzip 输入 → 解压到 out，返回真/长度。 */
static bool gzip_decompress(const uint8_t *in, size_t in_len,
                             uint8_t *out, size_t out_cap, size_t *out_len)
{
    /* 可能是未压缩 JSON（理论）或 gzip。先试 gzip。 */
    mem_source_t ms = { in, in_len, 0 };
    gzip_miniz_cfg_t cfg = { .read_cb = mem_read_cb, .chunk_size = 64, .ctx = &ms };
    gzip_miniz_handle_t zip = gzip_miniz_init(&cfg);
    if (!zip) {
        /* 不解压路径：若明文则直接拷贝 */
        if (in_len < out_cap) { memcpy(out, in, in_len); *out_len = in_len; return true; }
        return false;
    }
    size_t total = 0;
    for (;;) {
        int n = gzip_miniz_read(zip, out + total, (int)(out_cap - total));
        if (n < 0) {
            ESP_LOGW(TAG, "gzip_miniz_read err %d (total=%u)", n, (unsigned)total);
            break;
        }
        if (n == 0) break;
        total += (size_t)n;
        if (total >= out_cap) break;
    }
    gzip_miniz_deinit(zip);
    *out_len = total;
    if (total == 0) return false;  /* 解压空 = 失败 */
    return true;
}

/* ============ JSON 提取（轻量，不引 json 库）============ */

/* 从 json 找 "name":"Speak" 的 name 值，并找同对象里 "url":"..."。简化：
 * 直接找 `"name": "Speak"`；然后找 `"url": "` 后面的值。 */
static bool json_contains(const char *json, const char *pat)
{
    return strstr(json, pat) != NULL;
}

/* 简单提取：找 `"key":"` 或 `"key": "` 的字符串值（兼容紧凑/带空格 JSON）。 */
static bool json_str_value(const char *json, const char *key, char *out, size_t out_sz)
{
    char pat[64];
    /* 先试紧凑格式 `"key":"` */
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (!p) {
        /* 再试带空格 `"key": "` */
        snprintf(pat, sizeof(pat), "\"%s\": \"", key);
        p = strstr(json, pat);
    }
    if (!p) return false;
    p += strlen(pat);
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_sz) out[i++] = *p++;
    out[i] = 0;
    return i > 0;
}

/* ============ WSS 客户端 + 事件回调 ============ */

static esp_websocket_client_handle_t s_ws = NULL;
static esp_websocket_client_handle_t s_ws_dead = NULL;  /* 断连待销毁（不能在事件回调里 destroy） */
static SemaphoreHandle_t s_ws_ready = NULL;   /* WSS 连接完成信号 */
static SemaphoreHandle_t s_url_got  = NULL;   /* Speak.url 已得信号 */
static SemaphoreHandle_t s_asr_done = NULL;   /* ASR final 结果已得信号 */
static volatile bool s_asr_final = false;       /* ASR is_final=true 收到（ws 任务写，cloud 任务读） */

static EXT_RAM_BSS_ATTR char s_tts_url[MAX_TTS_URL_LEN];
static bool s_url_received = false;
static char s_asr_text[256];   /* 最近一次 ASR 识别文本（问句）*/
static EXT_RAM_BSS_ATTR char s_cloud_toast[256]; /* 云端 Template.Toast 文本（非兜底时跳过三级策略）*/
static char s_dialog_id[64];   /* ★多轮对话上下文：Nlp.StartAnswer 的 dialog_id */
static volatile bool s_expect_speech = false;  /* ★云端 ExpectSpeech：等追问，跳过唤醒词 */

/* ── 环形缓冲：流式 TTS 音频（PT_AUDIO 帧 → MP3 数据 → 边收边播）── */
#define RING_SIZE (128 * 1024)  /* 128KB PSRAM 环形缓冲：#177 云端 TTS 按 TCP 突发
                                 * 推送（377B 文本 1.7s 灌 98KB），48KB 装不下必
                                 * ring full drop 丢尾巴 →「没讲完就停」；128KB 削峰 */
static uint8_t *s_ring = NULL;
static volatile size_t s_ring_w = 0;     /* 写位置（producer: WS handler） */
static volatile size_t s_ring_r = 0;     /* 读位置（consumer: playback task） */
static volatile bool   s_ring_done = false;  /* producer 不再写入 */
static volatile bool   s_ring_playing = false; /* playback task 运行中 */
static volatile bool   s_discard_audio = false; /* 丢弃过期云端 TTS 音频（防双播） */
/* ★#175：兜底 TTS（对不起/还在学习）的 dialog_id——其 Speak/FinishSpeakStream
 * 不给 url_got，否则会唤醒 xiaoai_aivs_speak 误播「对不起」与本地
 * 「已发送指令」双播（dialog_id 每请求唯一，残留旧值不会误匹配）。 */
static char s_fallback_dlg[64] = {0};
/* ★#176 流认领制：本地 Synthesize 与云端 Speak/Finish 的归属裁决 ──
 * s_synth_pending: speak() 已发 Synthesize，等自家 Speak 到达认领；
 * s_synth_text:    自家待合成文本（认领主判据 = 公共前缀匹配）；
 * s_local_dlg:     已认领自家流的 dialog_id（Finish 收尾/关门依据）；
 * s_cloud_rival:   本轮 1931 已本地接管，之后同轮流式帧/Finish = 对手；
 * s_text_query_mode: 文本查询在等云端流（合法 give 窗口，不设 pending）。 */
static volatile bool s_synth_pending = false;
static EXT_RAM_BSS_ATTR char s_synth_text[300] = {0};
static char s_local_dlg[64] = {0};
static volatile bool s_cloud_rival = false;
static volatile bool s_text_query_mode = false;
/* ── 捕获模式：把解码 PCM 写入缓冲而非播放（用于预缓存问候语）── */
static int16_t *s_cap_buf = NULL;
static size_t   s_cap_max = 0;   /* 缓冲最大字节数 */
static size_t   s_cap_len = 0;   /* 已写入字节数 */
static volatile bool s_cap_active = false;

static void ring_reset(void)
{
    s_ring_w = 0;
    s_ring_r = 0;
    s_ring_done = false;
}

static bool ring_ensure(void)
{
    if (s_ring) return true;
    s_ring = (uint8_t *)heap_caps_malloc(RING_SIZE, MALLOC_CAP_SPIRAM);
    if (!s_ring) { ESP_LOGE(TAG, "ring alloc fail"); return false; }
    return true;
}

/* producer: 写入环形缓冲（WS handler 调用）
 * ★#177：满时有界背压（等消费者最多 2s）而非立即丢——背压经 TCP 流控传回
 * 云端让源头降到播放速率；2s 硬上限防播放任务异常时 ws 任务永久挂死。
 * 等待中若本轮关门（s_discard_audio）立即放弃，防写入过期音频。 */
static void ring_write(const uint8_t *data, size_t len)
{
    if (s_discard_audio) return;   /* 过期云端 TTS 音频，丢弃防双播 */
    if (!ring_ensure()) return;
    int wait_ms = 0;
    for (size_t i = 0; i < len; ) {
        size_t next = (s_ring_w + 1) % RING_SIZE;
        if (next == s_ring_r) {
            if (s_discard_audio) return;            /* 等待期间关门 → 放弃 */
            if (wait_ms >= 2000) {
                ESP_LOGW(TAG, "ring full, drop %u bytes", (unsigned)(len - i));
                return;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            wait_ms += 20;
            continue;                               /* 重查空间（消费者可能已腾） */
        }
        s_ring[s_ring_w] = data[i++];
        s_ring_w = next;
        wait_ms = 0;   /* 写入成功即重置：长帧可分段背压，2s 针对连续停滞 */
    }
}

/* consumer: 读取环形缓冲，返回实际读到的字节数 */
static size_t ring_read(uint8_t *dst, size_t max_len)
{
    size_t n = 0;
    while (n < max_len && s_ring_r != s_ring_w) {
        dst[n++] = s_ring[s_ring_r];
        s_ring_r = (s_ring_r + 1) % RING_SIZE;
    }
    return n;
}

/* 环形缓冲是否为空且 producer 完成 */
static bool ring_empty_and_done(void)
{
    return s_ring_done && (s_ring_r == s_ring_w);
}

/* ── 流式播放任务：从环形缓冲读 MP3 → 解码 → I2S（边收边播）── */
static esp_err_t ring_streaming_play(void)
{
    ring_ensure();
    esp_audio_dec_handle_t dec = NULL;
    esp_audio_err_t dret = esp_mp3_dec_open(NULL, 0, (void **)&dec);
    if (dret != ESP_AUDIO_ERR_OK || !dec) {
        ESP_LOGE(TAG, "mp3 open fail %d", dret);
        return ESP_FAIL;
    }

    /* ★PSRAM：mp3_buf/carry 仅 CPU 读写（MP3 解码），无 DMA → 移 PSRAM 省内部 SRAM */
    static uint8_t *mp3_buf = NULL;
    static uint8_t *carry = NULL;
    if (!mp3_buf) mp3_buf = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!carry)   carry   = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!mp3_buf || !carry) {
        ESP_LOGE(TAG, "mp3_buf/carry PSRAM alloc fail, fallback internal");
        if (!mp3_buf) mp3_buf = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!carry)   carry   = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!mp3_buf || !carry) { ESP_LOGE(TAG, "mp3_buf/carry alloc fail"); return ESP_ERR_NO_MEM; }
    }
    /* pcm_buf[8192] 解码输出（I2S DMA）必须内部，保留 */
    static uint8_t pcm_buf[8192];
    static size_t  carry_len = 0;
    carry_len = 0;
    esp_audio_dec_info_t info = {0};
    bool info_set = false;
    size_t total_decoded = 0;

    /* 流式循环：有数据就读，空了且 done 就退出；空转 8s 无新数据强制退出 */
    int idle_ms = 0;
    while (!ring_empty_and_done()) {
        if (xiaoai_tts_aborted()) {
            ESP_LOGW(TAG, "stream playback ABORTED (barge-in)");
            break;
        }
        /* 先补上上次未消费的字节，防止 MP3 帧边界截断 */
        memcpy(mp3_buf, carry, carry_len);
        size_t n = ring_read(mp3_buf + carry_len, 4096 - carry_len);
        n += carry_len;
        carry_len = 0;
        if (n == 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
            idle_ms += 10;
            if (idle_ms > 8000) {
                ESP_LOGW(TAG, "stream idle 8s, force stop (w=%u r=%u done=%d)",
                         (unsigned)s_ring_w, (unsigned)s_ring_r, (int)s_ring_done);
                break;
            }
            continue;
        }
        idle_ms = 0;
        /* 增量 MP3 解码 */
        size_t consumed_total = 0;
        while (consumed_total < n) {
            esp_audio_dec_in_raw_t raw = {
                .buffer = mp3_buf + consumed_total,
                .len = (uint32_t)(n - consumed_total),
                .consumed = 0,
            };
            esp_audio_dec_out_frame_t frame = {
                .buffer = pcm_buf, .len = sizeof(pcm_buf),
                .needed_size = 0, .decoded_size = 0,
            };
            esp_audio_err_t ret = esp_mp3_dec_decode(dec, &raw, &frame, &info);
            if (ret != ESP_AUDIO_ERR_OK && ret != ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                if (raw.consumed == 0) break;
            }
            /* 首帧后设置 I2S 采样率 */
            if (!info_set && frame.decoded_size > 0) {
                info_set = true;
                ESP_LOGI(TAG, "stream mp3 info: rate=%lu ch=%lu",
                         (unsigned long)info.sample_rate, (unsigned long)info.channel);
                audio_out_set_clk(NULL, (int)info.sample_rate, 2, 16);
            }
            if (frame.decoded_size > 0) {
                /* mono → stereo */
                size_t out_bytes = frame.decoded_size;
                if (info.channel == 1) {
                    int sn = frame.decoded_size / 2;
                    for (int i = sn - 1; i >= 0; i--) {
                        int16_t v = (int16_t)(pcm_buf[i*2] | (pcm_buf[i*2+1] << 8));
                        pcm_buf[i*4+0] = (uint8_t)(v & 0xFF);
                        pcm_buf[i*4+1] = (uint8_t)((v >> 8) & 0xFF);
                        pcm_buf[i*4+2] = (uint8_t)(v & 0xFF);
                        pcm_buf[i*4+3] = (uint8_t)((v >> 8) & 0xFF);
                    }
                    out_bytes = (size_t)sn * 4;
                }
                if (s_cap_active && s_cap_buf) {
                    /* 捕获模式：写入缓冲而非播放 */
                    size_t copy = out_bytes;
                    if (s_cap_len + copy > s_cap_max) copy = s_cap_max - s_cap_len;
                    memcpy((uint8_t *)s_cap_buf + s_cap_len, pcm_buf, copy);
                    s_cap_len += copy;
                } else {
                    size_t written = 0;
                    audio_out_write(pcm_buf, out_bytes, &written, pdMS_TO_TICKS(200));
                }
                total_decoded += frame.decoded_size;
            }
            consumed_total += raw.consumed;
            if (raw.consumed == 0) break;
        }
        /* 保存未消费字节到 carry（下次读取时拼接，防帧边界丢失） */
        if (consumed_total < n && (n - consumed_total) <= 4096) {  /* carry 容量 4096 */
            carry_len = n - consumed_total;
            memcpy(carry, mp3_buf + consumed_total, carry_len);
        }
    }

    esp_mp3_dec_close(dec);
    ESP_LOGI(TAG, "stream playback done (total %u bytes PCM)", (unsigned)total_decoded);
    return total_decoded > 0 ? ESP_OK : ESP_ERR_NOT_FOUND;
}

/* 等待流式播放完成（带超时） */
static esp_err_t wait_streaming_done(int timeout_ms)
{
    int waited = 0;
    while (waited < timeout_ms) {
        if (ring_empty_and_done() && !s_ring_playing) return ESP_OK;
        vTaskDelay(pdMS_TO_TICKS(50));
        waited += 50;
    }
    ESP_LOGW(TAG, "streaming wait timeout");
    return ESP_ERR_TIMEOUT;
}

/* 兼容旧接口 */
static void audio_append(const uint8_t *data, size_t len) { ring_write(data, len); }
static void audio_reset(void) { ring_reset(); }

/* ★#176 认领判据：Speak.text 与自家 Synthesize 文本跳空白后公共前缀 ≥6 字节
 * （≈2 个汉字起步；短句/文本提取失败靠 codec=="MP3" 第二判据兜底） */
static bool synth_text_match(const char *stext)
{
    if (!stext || !stext[0] || !s_synth_text[0]) return false;
    const char *a = stext, *b = s_synth_text;
    int matched = 0;
    while (*a && *b) {
        if (*a==' ' || *a=='\t' || *a=='\n' || *a=='\r') { a++; continue; }
        if (*b==' ' || *b=='\t' || *b=='\n' || *b=='\r') { b++; continue; }
        if (*a != *b) break;
        matched++; a++; b++;
    }
    return matched >= 6;
}

/* WebSocket 消息重组缓冲（处理 1024B 分片，音频帧可达 10KB+，放 PSRAM） */
static uint8_t *s_msg_buf = NULL;
static size_t   s_msg_cap = 0;
static size_t   s_msg_len = 0;

static bool msg_ensure_buf(void)
{
    if (s_msg_buf) return true;
    s_msg_cap = 64 * 1024;   /* 64KB PSRAM */
    s_msg_buf = (uint8_t *)heap_caps_malloc(s_msg_cap, MALLOC_CAP_SPIRAM);
    if (!s_msg_buf) { ESP_LOGE(TAG, "msg buf alloc fail"); return false; }
    return true;
}

/* 事件回调（web socket 任务） */
static void ws_event_handler(void *handler_args, esp_event_base_t base,
                             int32_t event_id, void *event_data)
{
    (void)handler_args; (void)base;
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;
    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "WSS connected");
        if (s_ws_ready) xSemaphoreGive(s_ws_ready);
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "WSS disconnected");
        /* 不销毁客户端（destroy 后 mbedTLS 内存释放慢，重建会 ALLOC_FAILED）。
         * 只标记断连，aivs_connect 里用 stop+start 复用同一个 client。 */
        break;
    case WEBSOCKET_EVENT_DATA:
        /* data->data_ptr 是整帧（含 payload 头），data->data_len 帧长。 */
        if (data->data_len >= 4 && data->data_ptr) {
            ESP_LOGI(TAG, "RX frame: op=%d len=%d off=%d/%d head=%02x%02x%02x%02x",
                     data->op_code, data->data_len, data->payload_offset, data->payload_len,
                     ((const uint8_t*)data->data_ptr)[0],
                     ((const uint8_t*)data->data_ptr)[1],
                     ((const uint8_t*)data->data_ptr)[2],
                     ((const uint8_t*)data->data_ptr)[3]);
        } else {
            ESP_LOGW(TAG, "RX frame: op=%d len=%d (skip head dump)", data->op_code, data->data_len);
        }
        /* ── WebSocket 消息重组（1024B buffer 分片）── */
        {
            if (!msg_ensure_buf()) break;
            if (data->payload_offset == 0) s_msg_len = 0;
            size_t room = s_msg_cap - s_msg_len;
            size_t ncopy = ((size_t)data->data_len < room) ? (size_t)data->data_len : room;
            memcpy(s_msg_buf + s_msg_len, data->data_ptr, ncopy);
            s_msg_len += ncopy;
            /* 消息未完，等后续分片 */
            if (data->payload_offset + data->data_len < data->payload_len) break;
        }
        /* ── 完整消息在 s_msg_buf[0..s_msg_len-1]，解析 protobuf Packet ── */
        {
            uint32_t ptype = 0; size_t plen = 0;
            const uint8_t *pay = pb_parse(s_msg_buf, s_msg_len, &ptype, &plen);
            if (ptype == PT_TEXT && pay && plen) {
                /* path = gzip(JSON) */
                STATIC_BUF_PSRAM(jbuf, MAX_JSON_BUF);
                if (!jbuf) { ESP_LOGE(TAG, "jbuf alloc fail"); break; }
                size_t jlen = 0;
                if (gzip_decompress(pay, plen, (uint8_t *)jbuf, MAX_JSON_BUF, &jlen)) {
                    jbuf[jlen] = 0;
                    ESP_LOGI(TAG, "RX JSON (%u B): %.400s", (unsigned)jlen, (char *)jbuf);
                    /* 抓 "name": "Speak" ——★#176 流认领制归属裁决 ── */
                    if (json_contains((char *)jbuf, "\"Speak\"")) {
                        char stext[256] = {0};
                        json_str_value((char *)jbuf, "text", stext, sizeof(stext));
                        char fdid[64] = {0};
                        json_str_value((char *)jbuf, "dialog_id", fdid, sizeof(fdid));
                        char codec[32] = {0};
                        json_str_value((char *)jbuf, "codec", codec, sizeof(codec));
                        bool fb = stext[0] &&
                            (strstr(stext, "对不起") || strstr(stext, "还在学习") ||
                             strstr(stext, "没听清") || strstr(stext, "不太明白"));
                        /* ① 认领：pending 且非兜底，文本匹配或 codec=MP3 → 自家流
                         *    （唯一开门点：s_discard_audio=false + 记 local_dlg） */
                        bool claimed = false;
                        if (s_synth_pending && !fb &&
                            (synth_text_match(stext) ||
                             (codec[0] && strcmp(codec, "MP3") == 0))) {
                            claimed = true;
                            s_synth_pending = false;
                            s_discard_audio = false;   /* ★开门只发生在这里 */
                            if (fdid[0]) snprintf(s_local_dlg, sizeof(s_local_dlg), "%s", fdid);
                            ESP_LOGI(TAG, "local Speak claimed (dlg=%.40s text=%.60s)",
                                     fdid, stext);
                        }
                        if (fb) {
                            /* 本地流播放中，对手兜底不得截断本地音频 */
                            if (s_local_dlg[0] && fdid[0] &&
                                strcmp(fdid, s_local_dlg) != 0 && !s_ring_done) {
                                ESP_LOGW(TAG, "rival fallback Speak during local play → ignore");
                            } else {
                                s_discard_audio = true;
                                if (fdid[0]) {
                                    snprintf(s_fallback_dlg, sizeof(s_fallback_dlg), "%s", fdid);
                                }
                                ESP_LOGI(TAG, "fallback Speak '%.80s' → ignore (no url_got)", stext);
                            }
                        } else if (s_synth_pending && !claimed) {
                            /* ② 对手：不给信号、不写 url（修 H2 误唤醒空 ring →
                             * speak 成功分支 NOT_FOUND 直接 return 不重试） */
                            if (fdid[0]) {
                                snprintf(s_fallback_dlg, sizeof(s_fallback_dlg), "%s", fdid);
                            }
                            ESP_LOGW(TAG, "rival Speak during pending → no give (text=%.60s)",
                                     stext);
                        } else if (claimed || !s_cloud_rival) {
                            /* ③ 合法窗口：自家流 / 非接管轮（早答、text-query） */
                            char url[MAX_TTS_URL_LEN];
                            if (json_str_value((char *)jbuf, "url", url, sizeof(url)) && url[0]) {
                                snprintf(s_tts_url, sizeof(s_tts_url), "%s", url);
                                s_url_received = true;
                                ESP_LOGI(TAG, "Got Speak.url: %.160s", url);
                                if (s_url_got && (claimed || s_text_query_mode)) {
                                    xSemaphoreGive(s_url_got);
                                }
                            } else {
                                ESP_LOGI(TAG, "Speak frame (streaming mode) → start play now");
                                if (s_url_got && (claimed || s_text_query_mode)) {
                                    xSemaphoreGive(s_url_got);
                                }
                            }
                        } else {
                            /* ④ rival 窗口非 pending：url 照写（HOME 直播靠轮询
                             * s_url_received 播原 url），streaming 不 give */
                            char url[MAX_TTS_URL_LEN];
                            if (json_str_value((char *)jbuf, "url", url, sizeof(url)) && url[0]) {
                                snprintf(s_tts_url, sizeof(s_tts_url), "%s", url);
                                s_url_received = true;
                                ESP_LOGI(TAG, "rival Speak.url captured (HOME live): %.120s", url);
                            } else {
                                ESP_LOGW(TAG, "rival Speak → no give");
                            }
                        }
                    }
                    /* 抓 RecognizeResult 的识别文本（问句） */
                    if (json_contains((char *)jbuf, "\"RecognizeResult\"")) {
                        char txt[256];
                        if (json_str_value((char *)jbuf, "text", txt, sizeof(txt)) && txt[0]) {
                            snprintf(s_asr_text, sizeof(s_asr_text), "%s", txt);
                            ESP_LOGI(TAG, "ASR text: %s", txt);
                        } else {
                            ESP_LOGW(TAG, "RecognizeResult but no text extracted");
                        }
                        /* is_final=true = 最终识别结果，触发 agent-api 流程 */
                        if (json_contains((char *)jbuf, "\"is_final\":true")) {
                            s_asr_final = true;
                            ESP_LOGI(TAG, "ASR FINAL: '%s'", s_asr_text);
                            if (s_asr_done) xSemaphoreGive(s_asr_done);
                        }
                    }
                    /* 抓 Template.Toast 的云端回答文本（智能家庅/技能等场景） */
                    if (json_contains((char *)jbuf, "\"Toast\"") &&
                        json_contains((char *)jbuf, "\"Template\"")) {
                        char txt[256];
                        if (json_str_value((char *)jbuf, "text", txt, sizeof(txt)) && txt[0]) {
                            snprintf(s_cloud_toast, sizeof(s_cloud_toast), "%s", txt);
                            ESP_LOGI(TAG, "cloud Toast: %s", txt);
                            /* ★兜底 Toast（对不起/还在学习）→ 立即丢弃云端 TTS 音频帧，
                             * 防止流式音频在本地路由前抢播（双播/超时根因）*/
                            if (strstr(txt, "对不起") || strstr(txt, "还在学习") ||
                                strstr(txt, "没听清") || strstr(txt, "不太明白")) {
                                s_discard_audio = true;
                                /* ★#175 记 dialog_id：抑制该轮 fallback 的
                                 * FinishSpeakStream give（否则会误唤醒 speak()） */
                                char did[64] = {0};
                                if (json_str_value((char *)jbuf, "dialog_id", did, sizeof(did))
                                    && did[0]) {
                                    snprintf(s_fallback_dlg, sizeof(s_fallback_dlg), "%s", did);
                                }
                                ESP_LOGI(TAG, "fallback Toast → discard cloud TTS audio (dlg=%s)", did);
                            }
                        }
                    }
                    /* ★抓 Nlp.StartAnswer 的 dialog_id（多轮对话上下文） */
                    if (json_contains((char *)jbuf, "\"StartAnswer\"") &&
                        json_contains((char *)jbuf, "\"Nlp\"")) {
                        char did[64];
                        if (json_str_value((char *)jbuf, "dialog_id", did, sizeof(did)) && did[0]) {
                            snprintf(s_dialog_id, sizeof(s_dialog_id), "%s", did);
                            ESP_LOGI(TAG, "dialog_id captured: %s", did);
                        }
                    }
                    /* FinishSpeakStream / Dialog.Finish = TTS 音频发完
                     * ★#176 五级归属裁决（顺序敏感）：
                     *  1 fallback 匹配 → ignore（#175 原语义）
                     *  2 本地认领流匹配 → 收尾 + 关门（修 H4：自家播完即 close）
                     *  3 还在 pending 等自家 Finish → 一律 ignore（修 H3 对手 Finish 误收尾）
                     *  4 本地播放中他家 Finish → ignore（修中途截断）
                     *  5 rival 轮 → ignore（不 ring_done 不 give）
                     *  6 legacy → ring_done + give（text-query / 早答 / 前接管窗口） */
                    if (json_contains((char *)jbuf, "\"FinishSpeakStream\"") ||
                        json_contains((char *)jbuf, "\"Finish\"")) {
                        char fdid[64] = {0};
                        json_str_value((char *)jbuf, "dialog_id", fdid, sizeof(fdid));
                        if (s_fallback_dlg[0] && fdid[0] &&
                            strcmp(fdid, s_fallback_dlg) == 0) {
                            ESP_LOGI(TAG, "fallback FinishSpeakStream → ignore (dlg match)");
                        } else if (s_local_dlg[0] && fdid[0] &&
                                   strcmp(fdid, s_local_dlg) == 0) {
                            s_ring_done = true;
                            s_discard_audio = true;   /* ★自家收尾即关门（修 H4） */
                            s_synth_pending = false;
                            ESP_LOGI(TAG, "local pipe closed after Finish (ring w=%u r=%u)",
                                     (unsigned)s_ring_w, (unsigned)s_ring_r);
                            if (s_url_got) xSemaphoreGive(s_url_got);
                        } else if (s_synth_pending) {
                            ESP_LOGW(TAG, "Finish while pending (not ours) → ignore (dlg=%.40s)",
                                     fdid);
                        } else if (s_local_dlg[0] && fdid[0] &&
                                   strcmp(fdid, s_local_dlg) != 0 && !s_ring_done) {
                            ESP_LOGW(TAG, "foreign Finish during local play → ignore (dlg=%.40s)",
                                     fdid);
                        } else if (s_cloud_rival) {
                            ESP_LOGW(TAG, "rival Finish → ignore");
                        } else {
                            s_ring_done = true;
                            ESP_LOGI(TAG, "TTS audio done (ring w=%u r=%u)",
                                     (unsigned)s_ring_w, (unsigned)s_ring_r);
                            if (s_url_got) xSemaphoreGive(s_url_got);
                        }
                    }
                    /* ★Dialog.Finish = 本轮结束，不清上下文（ExpectSpeech 后还有追问） */
                    /* ★CloseDialog = 对话真结束，清除多轮上下文 */
                    if (json_contains((char *)jbuf, "\"CloseDialog\"")) {
                        s_dialog_id[0] = 0;
                        ESP_LOGI(TAG, "dialog closed, context cleared");
                    }
                    /* ★ExpectSpeech = 云端等追问，保持上下文，跳过唤醒词 */
                    if (json_contains((char *)jbuf, "\"ExpectSpeech\"")) {
                        s_expect_speech = true;
                        ESP_LOGI(TAG, "ExpectSpeech: keeping dialog context for follow-up");
                    }
                } else {
                    ESP_LOGW(TAG, "gzip decompress fail (plen=%u)", (unsigned)plen);
                }
            } else if (ptype == PT_AUDIO && pay && plen) {
                /* 流式 TTS 音频帧 */
                audio_append(pay, plen);
                ESP_LOGI(TAG, "RX audio +%u (ring w=%u)", (unsigned)plen, (unsigned)s_ring_w);
            } else {
                ESP_LOGW(TAG, "unknown packet type=%u plen=%u msglen=%u",
                         (unsigned)ptype, (unsigned)plen, (unsigned)s_msg_len);
            }
        }
        break;
    default:
        break;
    }
}

/* 连接 + 就绪（同步） */
static esp_err_t aivs_connect(void)
{
    if (!s_ws_ready) s_ws_ready = xSemaphoreCreateBinary();
    if (!s_url_got)  s_url_got  = xSemaphoreCreateBinary();
    if (!s_asr_done) s_asr_done = xSemaphoreCreateBinary();

    /* 复用已有 client：若连接死了则彻底销毁重建
     * ★修复：之前 stop→start 复用旧 client，其 mbedTLS 上下文状态不干净，
     * restart 后立即 send 大块 PCM 会 SSL_WRITE_FAILED（tls_error_code=1, errno=0）。
     * destroy 是完整释放（TLS+socket），重建后状态干净。 */
    if (s_ws) {
        if (esp_websocket_client_is_connected(s_ws)) return ESP_OK;
        ESP_LOGI(TAG, "WS not connected, full destroy + recreate...");
        esp_websocket_client_destroy(s_ws);
        s_ws = NULL;
        /* 排干旧信号（重新连接后重新 give） */
        if (s_ws_ready) xSemaphoreTake(s_ws_ready, 0);
        /* 继续走下方全新创建路径 */
    }

    /* ★ 只读扫码登录填充的缓存，aivs_connect 绝不碰 NVS（PSRAM 栈任务会崩）。
     * 发布版无编译期回退：缓存为空即拒绝连接，提示用户先扫码登录。 */
    if (!s_nvs_aivs_token[0]) {
        ESP_LOGE(TAG, "AIVS token 未注入（请先扫码登录），拒绝连接");
        return ESP_ERR_INVALID_STATE;
    }
    const char *use_token = s_nvs_aivs_token;

    STATIC_BUF_PSRAM(headers, 768);
    snprintf(headers, 768,
             "Authorization: AO-TOKEN-V1 dev_app_id:%s,access_token:%s\r\n"
             "User-Agent: AIVS/1.0 (Linux; Android 14) XiaoAi\r\n"
             "Heartbeat-Client: 90\r\n"
             "supportCompress: true\r\n",
             AIVS_DEV_APP_ID, use_token);

    esp_websocket_client_config_t cfg = {
        .uri = AIVS_WSS_URI,
        .headers = headers,
        .network_timeout_ms = WS_TIMEOUT_MS,
        .disable_auto_reconnect = true,
        .crt_bundle_attach = esp_crt_bundle_attach,  /* ★用 cert bundle 省内部 SRAM */
    };

    s_ws = esp_websocket_client_init(&cfg);
    if (!s_ws) { ESP_LOGE(TAG, "ws init fail"); return ESP_ERR_NO_MEM; }
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY,
                                  ws_event_handler, NULL);
    esp_websocket_client_start(s_ws);

    if (xSemaphoreTake(s_ws_ready, pdMS_TO_TICKS(8000)) != pdTRUE) {
        ESP_LOGE(TAG, "WSS connect timeout");
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

/* 发送一条 JSON 事件（gzip TEXT 帧） */
static esp_err_t send_event_json(const char *namespace_, const char *name,
                                 const char *payload_json_compact)
{
    if (!s_ws) return ESP_ERR_INVALID_STATE;
    STATIC_BUF_PSRAM(json, 3072);
    /* ★多轮对话：dialog_id 只带进 Nlp 域事件（ASR/追问上下文）。
     * Synthesize/GlobalConfig 是独立请求，带过期 dialog_id 会让云端不响应。 */
    char ctx[128] = "[]";
    if (s_dialog_id[0] && strcmp(namespace_, "Nlp") == 0) {
        snprintf(ctx, sizeof(ctx),
                 "[{\"dialog_id\":\"%s\"}]", s_dialog_id);
    }
    snprintf(json, 3072,
             "{\"header\":{\"namespace\":\"%s\",\"name\":\"%s\",\"id\":\"req-%lu\"},"
             "\"context\":%s,\"payload\":%s}",
             namespace_, name, (unsigned long)esp_random(), ctx, payload_json_compact);

    STATIC_BUF_PSRAM(gz, 2048);
    uint32_t crc = 0;
    size_t gzlen = gzip_compress((uint8_t *)json, strlen(json), (uint8_t *)gz, 2048, &crc);
    if (gzlen == 0) {
        ESP_LOGE(TAG, "gzip compress fail for %s.%s", namespace_, name);
        return ESP_FAIL;
    }
    STATIC_BUF_PSRAM(pkt, 1200);
    size_t plen = pb_packet((uint8_t *)pkt, PT_TEXT, (const uint8_t *)gz, gzlen);

    int ret = esp_websocket_client_send_bin(s_ws, (char *)pkt, plen, pdMS_TO_TICKS(3000));
    if (ret < 0) {
        ESP_LOGE(TAG, "send_bin fail %d", ret);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "-> %s.%s (%u B gz head=%02x%02x%02x%02x)",
             namespace_, name, (unsigned)gzlen, gz[0], gz[1], gz[2], gz[3]);
    return ESP_OK;
}

/* ============ TTS（一期核心）============ */

/* 清洗 markdown 噪声：**粗体**、*斜体*、---、#、反引号、nn 残留、多余引号 */
/* TTS 播报长度上限：长回答（知识/天气）截断到首段，避免 1000+ 字全文播 */
#define TTS_MAX_CHARS  120

static void tts_clean_text(const char *src, char *dst, size_t dstlen)
{
    size_t di = 0;
    const char *p = src;
    while (*p && di < dstlen - 1) {
        /* 换行/回车 → 句号（JSON 解码后残留的 \n \r） */
        if (*p == '\n' || *p == '\r') {
            while (*p == '\n' || *p == '\r') p++;
            if (di > 0 && dst[di-1] != '。' && dst[di-1] != '！' && dst[di-1] != '？') {
                if (di < dstlen - 2) { dst[di++] = '。'; }
            }
            continue;
        }
        /* ** 或 * → 跳过 */
        if (p[0] == '*' && p[1] == '*') { p += 2; continue; }
        if (p[0] == '*') { p++; continue; }
        /* --- 分隔线 → 句号 */
        if (p[0] == '-' && p[1] == '-' && p[2] == '-') {
            while (*p == '-') p++;
            if (di < dstlen - 2) { dst[di++] = '。'; }
            continue;
        }
        /* # 标题标记 → 跳过 */
        if (p[0] == '#') { while (*p == '#') p++; if (*p == ' ') p++; continue; }
        /* 反引号 → 跳过 */
        if (p[0] == '`') { p++; continue; }
        /* nn 残留（\n 被 JSON 转义后的痕迹）→ 句号 */
        if (p[0] == 'n' && p[1] == 'n') {
            while (*p == 'n') p++;
            if (di > 0 && dst[di-1] != '。') {
                if (di < dstlen - 2) { dst[di++] = '。'; }
            }
            continue;
        }
        /* 单个 n 后跟标记（n- n* n# 等 = JSON 转义残留的换行+标记）→ 跳过 n */
        if (p[0] == 'n' && (p[1] == '-' || p[1] == '*' || p[1] == '#') && (p == src || *(p-1) < 0x30)) {
            p++; continue;
        }
        /* 英文引号 → 跳过 */
        if (*p == '"' || *p == '\'' || *p == '"') { p++; continue; }
        dst[di++] = *p++;
    }
    /* 尾部清理 */
    while (di > 0 && (dst[di-1] == '。' || dst[di-1] == ' ')) di--;
    dst[di] = 0;

    /* ★长度截断：UTF-8 中文按字节算，3字节/汉字 → 限 ~120 字符 = 360 字节 */
    size_t max_bytes = TTS_MAX_CHARS * 3;
    if (di > max_bytes) {
        /* UTF-8 句读首字节：。=E3 80 82 / ！？，=EF BC xx — 只看首字节定位 */
        size_t cut = max_bytes;
        while (cut > 0) {
            unsigned char b = (unsigned char)dst[cut];
            if (b == 0xE3 || b == 0xEF) {
                unsigned char b2 = (cut + 1 < di) ? (unsigned char)dst[cut + 1] : 0;
                if (b == 0xE3 && b2 == 0x80) break;  /* 。 */
                if (b == 0xEF && b2 == 0xBC) break;  /* ！？， */
            }
            cut--;
        }
        if (cut == 0) cut = max_bytes;
        else cut += 3;  /* 跳过 3 字节标点 */
        if (cut > di) cut = di;
        while (cut > 0 && ((unsigned char)dst[cut] & 0xC0) == 0x80) cut--;
        dst[cut] = 0;
        ESP_LOGI(TAG, "tts truncated %u→%u B (limit %d chars)", (unsigned)di, (unsigned)cut, TTS_MAX_CHARS);
    }
}

esp_err_t xiaoai_aivs_speak(const char *text)
{
    if (!text) return ESP_ERR_INVALID_ARG;
    /* 清洗 markdown 噪声后再播 */
    STATIC_BUF_PSRAM(clean_buf, 3072);
    tts_clean_text(text, clean_buf, 3072);
    if (!clean_buf[0]) {
        ESP_LOGW(TAG, "text empty after clean, skip TTS");
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "TTS text (cleaned): %.300s", clean_buf);
    text = clean_buf;

    /* ── 两轮策略：先试现有连接，超时才重连重试 ── */
    for (int attempt = 0; attempt < 2; attempt++) {
        s_url_received = false;
        s_tts_url[0] = 0;
        audio_reset();
        /* ★#176 窗口期关门 + 挂认领铃：Synthesize→自家 Speak 到达之间
         * 云端任何帧都拒收（修 H1 空窗混播）；开门点=Speak 认领处。 */
        s_discard_audio = true;
        s_synth_pending = true;
        s_local_dlg[0] = 0;
        snprintf(s_synth_text, sizeof(s_synth_text), "%s", text);
        if (s_url_got) xSemaphoreTake(s_url_got, 0);  /* 排干旧信号 */

        if (attempt == 1) {
            /* 第二轮：强制重连 */
            ESP_LOGW(TAG, "TTS attempt 2: force reconnect");
            if (s_ws) {
                esp_websocket_client_destroy(s_ws);
                s_ws = NULL;
                if (s_ws_ready) xSemaphoreTake(s_ws_ready, 0);
            }
        }
        /* attempt==0 时 aivs_connect 会复用已有连接（若已连接则直接返回 OK） */

        esp_err_t ret = aivs_connect();
        if (ret != ESP_OK) continue;

        /* GlobalConfig（wss onOpen 必发；复用连接时也发一次确保状态干净） */
        send_event_json("Settings", "GlobalConfig",
            "{\"tts\":{\"codec\":\"MP3\",\"lang\":\"zh-CN\",\"speaker\":\"female\",\"vendor\":\"xiaoai\",\"audio_type\":\"url\","
            "\"streaming_audio_type\":\"url\",\"tuning_params\":{\"rate\":16000}},"
            "\"asr\":{\"format\":{\"codec\":\"PCM\",\"bits\":16,\"rate\":16000,\"channel\":1},"
            "\"vad\":true,\"lang\":\"zh-CN\",\"partial_result\":true},"
            "\"sdk\":{\"lang\":\"JAVA\",\"version\":\"2.0.0\"},"
            "\"client_info\":{\"device_id\":\"ESP-1.85c\",\"env\":\"prod\"}}");
        vTaskDelay(pdMS_TO_TICKS(100));

        /* Synthesize */
        STATIC_BUF_PSRAM(payload, 3072);
        char text_esc[2600];
        int ei = 0;
        for (const char *p = text; *p && ei < (int)sizeof(text_esc) - 2; p++) {
            if (*p == '\n') { text_esc[ei++] = '\\'; text_esc[ei++] = 'n'; }
            else if (*p == '"') { text_esc[ei++] = '\\'; text_esc[ei++] = '"'; }
            else if (*p == '\\') { text_esc[ei++] = '\\'; text_esc[ei++] = '\\'; }
            else text_esc[ei++] = *p;
        }
        text_esc[ei] = 0;
        snprintf(payload, 3072,
            "{\"text\":\"%s\",\"ssml_text\":null,"
            "\"tts\":{\"lang\":\"zh-CN\",\"speaker\":\"xiaoai\",\"vendor\":\"xiaoai\",\"codec\":\"MP3\","
            "\"audio_type\":\"url\",\"sample_rate\":16000},"
            "\"need_avatar\":false,\"is_external\":false}", text_esc);
        send_event_json("SpeechSynthesizer", "Synthesize", payload);
        /* ★#176 此处不再开门——开门点已移到 Speak 认领（synth_text_match/
         * codec 判据）。Synthesize→Speak 间隙对手帧一律进不来（修 H1）。 */

        /* 第一轮等 4s，第二轮等 12s */
        int wait_ms = (attempt == 0) ? 4000 : 12000;
        if (xSemaphoreTake(s_url_got, pdMS_TO_TICKS(wait_ms)) == pdTRUE) {
            /* ★#176 到此必已认领（give 只来自认领/Finish 收尾），discard 状态由认领管理 */
            /* 收到结果 → 播放 */
            if (s_ring_w != s_ring_r || !s_url_received) {
                ESP_LOGI(TAG, "playing streaming TTS audio (ring w=%u r=%u done=%d)",
                         (unsigned)s_ring_w, (unsigned)s_ring_r, (int)s_ring_done);
                return ring_streaming_play();
            }
            if (s_url_received && s_tts_url[0]) {
                ESP_LOGI(TAG, "Speak.url = %.200s", s_tts_url);
                return xiaoai_tts_play_url(s_tts_url);
            }
            return ESP_ERR_NOT_FOUND;
        }
        ESP_LOGW(TAG, "TTS timeout on attempt %d (wait %dms)", attempt + 1, wait_ms);
    }
    s_synth_pending = false;   /* ★#176 两轮皆败：撤铃，防迟到 Speak 误认领 */
    ESP_LOGE(TAG, "TTS fail after 2 attempts");
    return ESP_ERR_TIMEOUT;
}

/* ── 合成 TTS 并捕获 PCM 到缓冲（不播放）——用于预缓存问候语 ── */
esp_err_t xiaoai_aivs_speak_capture(const char *text, void *pcm_buf,
                                    size_t max_bytes, size_t *out_bytes)
{
    if (!text || !pcm_buf || !out_bytes) return ESP_ERR_INVALID_ARG;
    *out_bytes = 0;

    /* 设置捕获模式 */
    s_cap_buf = (int16_t *)pcm_buf;
    s_cap_max = max_bytes;
    s_cap_len = 0;
    s_cap_active = true;

    esp_err_t ret = xiaoai_aivs_speak(text);

    s_cap_active = false;
    *out_bytes = s_cap_len;
    s_cap_buf = NULL;

    ESP_LOGI(TAG, "speak_capture '%s' -> %u bytes PCM (ret=%s)",
             text, (unsigned)*out_bytes, esp_err_to_name(ret));
    return (*out_bytes > 0) ? ESP_OK : ret;
}

/* ★多轮对话：云端 ExpectSpeech 后返回 true（跳过唤醒词等追问）*/
bool xiaoai_aivs_expect_speech(void)
{
    return s_expect_speech;
}

/* ── 文本 NLP 查询：重开 AIVS 连接，用文本走 ASR+NLP+TTS 全链路 ──
 * 用于智能家居意图归一化后重查（如「打开灯」→「打开台灯」） */
esp_err_t xiaoai_aivs_recognize_and_speak_text(const char *text)
{
    if (!text || !text[0]) return ESP_ERR_INVALID_ARG;

    s_url_received = false;
    s_tts_url[0] = 0;
    s_asr_text[0] = 0;
    s_cloud_toast[0] = 0;
    s_asr_final = false;
    /* ★每轮对话开始清 ExpectSpeech（2026-11-05：事件回调只置位从不清除 → 一次
     * ExpectSpeech 后永久连续对话模式）。本轮内云端若再下发会在回调里重新置位。 */
    s_expect_speech = false;
    audio_reset();
    /* ★#176 清认领状态 + 开门收帧（本路径不发 Synthesize，等的是云端流） */
    s_synth_pending = false;
    s_local_dlg[0] = 0;
    s_cloud_rival = false;
    s_discard_audio = false;
    if (s_url_got) xSemaphoreTake(s_url_got, 0);
    if (s_asr_done) xSemaphoreTake(s_asr_done, 0);

    esp_err_t ret = aivs_connect();
    if (ret != ESP_OK) return ret;

    send_event_json("Settings", "GlobalConfig",
        "{\"tts\":{\"codec\":\"MP3\",\"lang\":\"zh-CN\",\"speaker\":\"female\",\"vendor\":\"xiaoai\",\"audio_type\":\"url\","
        "\"streaming_audio_type\":\"url\",\"tuning_params\":{\"rate\":16000}},"
        "\"asr\":{\"format\":{\"codec\":\"PCM\",\"bits\":16,\"rate\":16000,\"channel\":1},"
        "\"vad\":true,\"lang\":\"zh-CN\",\"partial_result\":true},"
        "\"sdk\":{\"lang\":\"JAVA\",\"version\":\"2.0.0\"},"
        "\"client_info\":{\"device_id\":\"ESP-1.85c\",\"env\":\"prod\"}}");
    vTaskDelay(pdMS_TO_TICKS(150));

    /* 用文本走 NLP：发 Recognize 带 text 字段（云端会走 NLP 而非 ASR） */
    char payload[512];
    snprintf(payload, 3072,
        "{\"text\":\"%s\","
        "\"tts\":{\"lang\":\"zh-CN\",\"speaker\":\"female\",\"vendor\":\"xiaoai\",\"codec\":\"MP3\","
        "\"audio_type\":\"url\",\"sample_rate\":16000}}", text);
    send_event_json("SpeechRecognizer", "Recognize", payload);
    send_event_json("SpeechRecognizer", "RecognizeStreamFinished", "{}");

    /* 等 TTS 结果（★#176 等待期开 text_query_mode → 云端 Speak 合法 give） */
    s_text_query_mode = true;
    if (xSemaphoreTake(s_url_got, pdMS_TO_TICKS(12000)) != pdTRUE) {
        s_text_query_mode = false;
        ESP_LOGE(TAG, "text query timeout");
        return ESP_ERR_TIMEOUT;
    }
    s_text_query_mode = false;

    if (s_ring_w != s_ring_r || !s_url_received) {
        ESP_LOGI(TAG, "text query TTS audio (ring w=%u r=%u done=%d)",
                 (unsigned)s_ring_w, (unsigned)s_ring_r, (int)s_ring_done);
        return ring_streaming_play();
    }
    if (s_url_received && s_tts_url[0]) {
        ESP_LOGI(TAG, "text query Speak.url = %.200s", s_tts_url);
        return xiaoai_tts_play_url(s_tts_url);
    }
    return ESP_ERR_NOT_FOUND;
}

/* ============ agent-api 智能对话（超级小爱 2.0 云会话）============ */
/* ASR 文本 → agent-api(febdfad6c119) → LLM 回复 → TTS 播放
 * 参考手册 §3.3 时间注入边界 + §4.1 agent 选择 */

#define AGENT_API_BASE  "https://api.miclaw.xiaomi.net/miclaw/pc/agent-api/v2"
/* agent 路由：按意图选最优 agent（日常对话情商最高 = febdfad6c119） */
#define AGENT_DEFAULT        "febdfad6c119"   /* deep-research-assistant 日常对话/综合 */
#define AGENT_OFFICE         "c328f7a33386"   /* office-assistant 文档/表格 */
#define AGENT_WEBPAGE        "595534184632"   /* webpage-assistant 网页/HTML */
#define AGENT_DEEP_RESEARCH  "8a12f4f55e17"   /* default-deep-research 深度研究 */
#define AGENT_ID_SMART       AGENT_DEFAULT    /* 保留兼容名，走默认 */

/* 根据 ASR 文本选 agent（参考小爱 MCP 智慧路由：意图→能力域→工具） */
static const char *pick_agent(const char *text)
{
    if (!text) return AGENT_DEFAULT;
    /* ★固件意图分类 prompt → 必须秒回：默认 deep-research 实测 >20s 阻塞对话；
     * webpage-assistant 是通用快轨（返回 JSON 分类足够） */
    if (strstr(text, "意图识别引擎")) return AGENT_WEBPAGE;
    /* ★天气 → webpage-assistant（实测唯一有实时天气的 agent，2026-11-02） */
    if (strstr(text, "天气") || strstr(text, "下雨") || strstr(text, "气温") ||
        strstr(text, "穿什么") || strstr(text, "紫外线") || strstr(text, "限行") ||
        strstr(text, "湿度") || strstr(text, "雾霾") || strstr(text, "台风"))
        return AGENT_WEBPAGE;
    /* 办公/文档 */
    if (strstr(text, "表格") || strstr(text, "Excel") || strstr(text, "文档") ||
        strstr(text, "PDF") || strstr(text, "Word") || strstr(text, "PPT"))
        return AGENT_OFFICE;
    /* 网页/HTML */
    if (strstr(text, "网页") || strstr(text, "HTML") || strstr(text, "做个页面") ||
        strstr(text, "生成页面"))
        return AGENT_WEBPAGE;
    /* 深度研究 */
    if (strstr(text, "研究") || strstr(text, "分析报告") || strstr(text, "调研"))
        return AGENT_DEEP_RESEARCH;
    /* 默认：日常对话情商最高 */
    return AGENT_DEFAULT;
}

/* HTTP 响应收集（惰性分配 PSRAM，省内部 SRAM）
 * ★#177: 8192→16384 — CHAT 常驻会话的 events 随轮数累积（单轮 1.1-2.4KB），
 * 8KB 满即保头丢尾 → 第 3 轮起本轮事件被截掉；5 轮上限 5×2.6KB≈13KB < 16KB */
#define HTTP_RESP_CAP       16384
#define CHAT_SESSION_MAX_TURNS 5   /* CHAT 常驻会话满 5 轮回收重建，防 events 爆缓冲 */
static char *s_http_resp = NULL;
static int   s_http_resp_len = 0;

/* 确保响应缓冲可用；PSRAM 优先，回退内部。 */
static bool http_resp_ensure(void)
{
    if (s_http_resp) return true;
    s_http_resp = (char *)heap_caps_malloc(HTTP_RESP_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_http_resp)
        s_http_resp = (char *)heap_caps_malloc(HTTP_RESP_CAP, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_http_resp) { ESP_LOGE(TAG, "http resp alloc fail"); return false; }
    ESP_LOGI(TAG, "http resp buf → PSRAM");
    return true;
}

static esp_err_t http_resp_handler(esp_http_client_event_t *evt)
{
    switch (evt->event_id) {
    case HTTP_EVENT_ON_DATA:
        if (!s_http_resp) break;
        if (s_http_resp_len + evt->data_len < HTTP_RESP_CAP - 1) {
            memcpy(s_http_resp + s_http_resp_len, evt->data, evt->data_len);
            s_http_resp_len += evt->data_len;
            s_http_resp[s_http_resp_len] = 0;
        }
        break;
    default:
        break;
    }
    return ESP_OK;
}

/* 发 HTTP POST/GET，返回状态码，响应在 s_http_resp */
static int agent_http(const char *method, const char *url, const char *body)
{
    if (!http_resp_ensure()) return -1;
    s_http_resp_len = 0;
    s_http_resp[0] = 0;

    /* 发布版无编译期回退：miclaw 凭据未注入则拒绝发请求。 */
    if (!s_miclaw_svc_token[0] || !s_miclaw_cuid[0]) {
        ESP_LOGE(TAG, "miclaw/agent 凭据未注入（请先扫码登录），拒绝请求");
        return -1;
    }
    STATIC_BUF_PSRAM(cookie, 3072);
    /* 与 PC 端 xiaoai_mcp.py 对齐：仅 serviceToken + cUserId（extra userId 会干扰鉴权） */
    snprintf(cookie, 3072,
             "serviceToken=%s; cUserId=%s",
             s_miclaw_svc_token, s_miclaw_cuid);

    esp_http_client_config_t cfg = {
        .url = url,
        .method = (strcmp(method, "POST") == 0) ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .event_handler = http_resp_handler,
        .timeout_ms = 30000,
        .buffer_size = 4096,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .skip_cert_common_name_check = true,
        .disable_auto_redirect = true,
    };
    ESP_LOGI(TAG, "agent_http %s %.200s", method, url);
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGE(TAG, "agent_http init fail (client=NULL)");
        return -1;
    }

    esp_http_client_set_header(client, "Cookie", cookie);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Accept", "application/json, text/event-stream");
    esp_http_client_set_header(client, "User-Agent", "Hyperconnect/2.0.2.524");

    if (body && strcmp(method, "POST") == 0) {
        esp_http_client_set_post_field(client, body, strlen(body));
    }

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    ESP_LOGI(TAG, "agent_http result: err=%s(0x%x) status=%d resp_len=%d",
             esp_err_to_name(err), err, status, s_http_resp_len);
    esp_http_client_cleanup(client);

    /* 即使 perform 报错，只要 HTTP 状态码有效就用它 */
    if (status >= 100 && status < 600) {
        return status;
    }
    if (err != ESP_OK) {
        return -1;
    }
    return status;
}

/* 从 JSON 字符串提取指定 key 的字符串值（简单解析） */
static bool json_extract_str(const char *json, const char *key, char *out, size_t outlen)
{
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\":", key);
    const char *p = strstr(json, pattern);
    if (!p) return false;
    p += strlen(pattern);
    while (*p == ' ') p++;
    if (*p != '"') return false;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i < outlen - 1) {
        if (*p == '\\' && *(p+1)) { p++; }
        out[i++] = *p++;
    }
    out[i] = 0;
    return i > 0;
}

/* ══ #175 设备表：动态反问 + NVS 默认手机（发布版：设备全部来自扫码账号）══
 * 静态型号表已删除：设备/别名全部来自 claw.relation.getdevicelist 发现结果。
 * 用户答一台（pending 截获）→ 记默认 deviceId；以后不指定即用默认。
 * ★NVS 默认存稳定 deviceId 而非下标——账号设备表是动态的，下标会漂移。 */
typedef struct {
    char name[XIAOAI_A2A_DEV_NAME_LEN];       /* TTS 播报名 / 重构指令用名 */
    char id[XIAOAI_A2A_DEV_ID_LEN];           /* A2A 目标 deviceId */
    char alias[4][XIAOAI_A2A_DEV_NAME_LEN];   /* 动态别名：name/model/id 末段 */
    int  alias_n;
} xdev_t;

static EXT_RAM_BSS_ATTR xdev_t s_xdevs[XIAOAI_A2A_MAX_DEVICES];
static int s_xdev_n = 0;
static bool s_xdev_ready = false;              /* 成功发现后才锁，失败可重试 */
static uint32_t s_xdev_last_try_ms = 0;        /* 失败节流：30s 内不重复阻塞 */
#define XDEV_NS  "xdev"

static bool s_pending = false;            /* 已反问，等用户答设备名 */
static xiaoai_route_t s_pending_route;    /* 挂起的查询/调节动作 */

/* 大小写不敏感子串（不依赖 strcasestr，跨平台稳） */
static const char *xdev_casestr(const char *h, const char *n)
{
    if (!h || !n || !*n) return NULL;
    for (; *h; h++) {
        const char *p = h, *q = n;
        while (*p && *q && tolower((unsigned char)*p) == tolower((unsigned char)*q)) { p++; q++; }
        if (!*q) return h;
    }
    return NULL;
}

/* 从 A2A 动态设备表构建本地表（优先 phone；无 phone 则收全部类型）。
 * ★失败可重试：开机未登录时首次发现会失败，扫码登录后须能再发现。
 *   成功才锁 s_xdev_ready；失败按 30s 节流，避免每条指令都阻塞 8s。 */
static void xdev_ensure(void)
{
    if (s_xdev_ready) return;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    if (s_xdev_last_try_ms && (now - s_xdev_last_try_ms) < 30000) return;
    s_xdev_last_try_ms = now;

    s_xdev_n = 0;
    /* discover 内部会按需 login（凭据须已扫码注入）；失败不锁，30s 后可重试 */
    esp_err_t er = xiaoai_a2a_discover_devices();
    if (er != ESP_OK)
        ESP_LOGW(TAG, "xdev: 设备发现失败 %s", esp_err_to_name(er));

    const xiaoai_a2a_device_t *devs = NULL;
    int n = xiaoai_a2a_get_devices(&devs);
    if (!devs || n <= 0) return;

    for (int pass = 0; pass < 2 && s_xdev_n < XIAOAI_A2A_MAX_DEVICES; pass++) {
        for (int i = 0; i < n && s_xdev_n < XIAOAI_A2A_MAX_DEVICES; i++) {
            const xiaoai_a2a_device_t *d = &devs[i];
            if (pass == 0 && d->type != 0) continue;   /* 先收 phone */
            if (pass == 1 && d->type == 0) continue;   /* 再补非 phone */
            xdev_t *o = &s_xdevs[s_xdev_n];
            memset(o, 0, sizeof(*o));
            snprintf(o->id, sizeof(o->id), "%s", d->id);
            snprintf(o->name, sizeof(o->name), "%s", d->name[0] ? d->name : d->model);
            if (!o->name[0]) snprintf(o->name, sizeof(o->name), "手机");

            /* 动态别名：设备名 / 型号 / deviceId 末段（均大小写不敏感匹配） */
            if (o->alias_n < 4)
                strlcpy(o->alias[o->alias_n++], o->name, XIAOAI_A2A_DEV_NAME_LEN);
            if (d->model[0] && o->alias_n < 4 && !xdev_casestr(o->name, d->model))
                snprintf(o->alias[o->alias_n++], XIAOAI_A2A_DEV_NAME_LEN, "%s", d->model);
            const char *last = strrchr(d->id, ':');
            if (last && last[1] && o->alias_n < 4)
                snprintf(o->alias[o->alias_n++], XIAOAI_A2A_DEV_NAME_LEN, "%s", last + 1);

            s_xdev_n++;
            ESP_LOGI(TAG, "xdev[%d]: %s | %s | type=%d online=%d",
                     s_xdev_n - 1, o->id, o->name, d->type, d->online);
        }
    }

    /* 把动态别名注册进 NLU（发布版 NLU 无任何固定型号字面量） */
    if (s_xdev_n > 0) {
        xiaoai_nlu_clear_device_aliases();
        for (int i = 0; i < s_xdev_n; i++)
            for (int h = 0; h < s_xdevs[i].alias_n; h++)
                xiaoai_nlu_add_device_alias(s_xdevs[i].alias[h]);
        s_xdev_ready = true;
    }
}

/* 匹配 param/ASR 文本 → 设备下标；-1 = 无型号词（空/「手机」等泛称） */
static int xdev_match(const char *text)
{
    if (!text || !text[0]) return -1;
    xdev_ensure();
    for (int i = 0; i < s_xdev_n; i++)
        for (int h = 0; h < s_xdevs[i].alias_n; h++)
            if (xdev_casestr(text, s_xdevs[i].alias[h])) return i;
    return -1;
}

/* 默认机存稳定 deviceId（账号设备表动态，下标会漂移）。
 * s_def_cache: -2 未加载 / -1 无默认 / 0..s_xdev_n-1 命中动态表下标 */
static int s_def_cache = -2;

/* 凭据变更（扫码/换账号）后清掉已发现设备与 NLU 别名，下次指令重新发现。
 * ★只清动态表状态，不动 NVS 默认机偏好（def_id 用稳定 deviceId 存，跨账号仍有效）。 */
void xiaoai_aivs_reset_devices(void)
{
    s_xdev_ready = false;
    s_xdev_n = 0;
    s_xdev_last_try_ms = 0;
    s_def_cache = -2;
    xiaoai_nlu_clear_device_aliases();
    ESP_LOGI(TAG, "xdev: 设备表已重置，下次指令重新发现");
}

/* ★NVS 读+写都必须在内部 RAM 栈执行：aivs 路由任务(cloud_task)栈在 PSRAM，
 * 任何 nvs_* 触发的 flash 操作关 cache 后栈不可访问 → IDF assert
 * esp_task_stack_is_sane_cache_disabled（#175 R4 硬复位后首读实测崩溃）。 */
static SemaphoreHandle_t s_nvs_done;     /* worker 完成信号（懒创建） */
static volatile int s_nvs_op;            /* 0 空闲 / 1 load / 2 save */
static char s_nvs_def_id[XIAOAI_A2A_DEV_ID_LEN];  /* save: 写入的 deviceId */

static void xdev_nvs_worker(void *arg)
{
    nvs_handle_t h;
    if (s_nvs_op == 2) {                 /* save deviceId 字符串 */
        if (nvs_open(XDEV_NS, NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_str(h, "def_id", s_nvs_def_id);
            nvs_commit(h);
            nvs_close(h);
            ESP_LOGI(TAG, "xdev: 默认手机已持久化 NVS def_id=%.32s", s_nvs_def_id);
        } else {
            ESP_LOGW(TAG, "xdev: NVS open 失败，仅 RAM 生效");
        }
    } else {                             /* load deviceId 字符串 */
        s_nvs_def_id[0] = 0;
        if (nvs_open(XDEV_NS, NVS_READONLY, &h) == ESP_OK) {
            size_t len = sizeof(s_nvs_def_id);
            nvs_get_str(h, "def_id", s_nvs_def_id, &len);
            nvs_close(h);
        }
        ESP_LOGI(TAG, "xdev: NVS 默认机加载 def_id=%.32s", s_nvs_def_id);
    }
    s_nvs_op = 0;
    if (s_nvs_done) xSemaphoreGive(s_nvs_done);
    vTaskDelete(NULL);
}

/* 同步跑一次 NVS 操作（内部栈 worker + 信号量等待）；false=超时/创建失败 */
static bool xdev_nvs_run(int op, uint32_t timeout_ms)
{
    if (!s_nvs_done) s_nvs_done = xSemaphoreCreateBinary();
    if (!s_nvs_done || s_nvs_op) return false;
    s_nvs_op = op;
    if (xTaskCreatePinnedToCoreWithCaps(xdev_nvs_worker, "xdev_nvs", 4096,
            NULL, 5, NULL, tskNO_AFFINITY,
            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
        s_nvs_op = 0;
        ESP_LOGW(TAG, "xdev: NVS worker 创建失败");
        return false;
    }
    if (xSemaphoreTake(s_nvs_done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        s_nvs_op = 0;
        ESP_LOGW(TAG, "xdev: NVS worker 超时");
        return false;
    }
    return true;
}

/* 加载默认机：先读 NVS deviceId，再在当前动态表里按下标匹配 */
static int xdev_default_get(void)
{
    if (s_def_cache != -2) return s_def_cache;
    s_def_cache = -1;
    if (!xdev_nvs_run(1, 2500)) return -1;   /* 加载失败→按无默认，避免每次卡 2.5s */
    if (!s_nvs_def_id[0]) return -1;
    xdev_ensure();
    for (int i = 0; i < s_xdev_n; i++)
        if (strcmp(s_xdevs[i].id, s_nvs_def_id) == 0) { s_def_cache = i; break; }
    return s_def_cache;
}

/* 记住默认机：存 deviceId 字符串（动态表下标会漂移） */
static void xdev_default_set(int idx)
{
    if (idx < 0 || idx >= s_xdev_n) return;
    s_def_cache = idx;
    snprintf(s_nvs_def_id, sizeof(s_nvs_def_id), "%s", s_xdevs[idx].id);
    ESP_LOGI(TAG, "xdev: 默认手机 → %s", s_xdevs[idx].name);
    if (!xdev_nvs_run(2, 3500))
        ESP_LOGW(TAG, "xdev: NVS 写未确认，本次仅 RAM 生效");
}

/* 反问文案：设备名从动态表生成（账号换设备不用改句子） */
static void xdev_question(char *out, size_t n, const char *verb)
{
    xdev_ensure();
    if (!n) return;
    out[0] = 0;
    /* 设备名列表先拼到受限容量，末尾留给问句后缀，避免 -Wformat-truncation
     * 且列表过长时不会吞掉「请问要X哪台设备？」 */
    size_t name_cap = (n > 40) ? n - 32 : n;
    strlcat(out, "账号下有 ", name_cap);
    for (int i = 0; i < s_xdev_n; i++) {
        if (i) strlcat(out, (i == s_xdev_n - 1) ? " 和 " : "、", name_cap);
        strlcat(out, s_xdevs[i].name, name_cap);
    }
    strlcat(out, "，请问要", n);
    strlcat(out, verb ? verb : "", n);
    strlcat(out, "哪台设备？", n);
}

/* 是否为「纯选机回答」（去动态设备名/别名 + 填充词后无剩余）：
 * 命中设备且只说了型号/代号 → true；
 * 型号后还带内容（如「XX亮不亮」）→ false，放弃挂起走正常路由 */
static bool xdev_is_pure_pick(const char *text)
{
    if (xdev_match(text) < 0) return false;
    xdev_ensure();
    char buf[128];
    strlcpy(buf, text, sizeof(buf));
    bool changed;
    do {   /* 剔除全部动态设备别名（大小写不敏感） */
        changed = false;
        for (int i = 0; i < s_xdev_n; i++)
            for (int h = 0; h < s_xdevs[i].alias_n; h++) {
                const char *p = xdev_casestr(buf, s_xdevs[i].alias[h]);
                if (p) {
                    size_t al = strlen(s_xdevs[i].alias[h]);
                    memmove((void *)p, p + al, strlen(p + al) + 1);
                    changed = true;
                }
            }
    } while (changed);
    static const char *fill[] = {"红米", "小米", "REDMI", "redmi", "这台", "那台",
                                 "那个", "手机", "平板", "就", "是", "选", "用",
                                 "吧", "吗", "嗯", "啊", "的", "。", "？", " ", ""};
    do {   /* 剔除填充词 */
        changed = false;
        for (int k = 0; fill[k][0]; k++) {
            char *p = strstr(buf, fill[k]);
            if (p) { size_t fl = strlen(fill[k]); memmove(p, p + fl, strlen(p + fl) + 1); changed = true; }
        }
    } while (changed);
    return buf[0] == '\0';
}

/* 前向声明 */
static bool agent_api_ask(const char *question, char *answer, size_t anslen);
static bool agent_api_ask_webpage(const char *question, char *answer, size_t anslen);

/* ── LLM 意图分类（大模型意图识别主脑）──
 * 把 ASR 文本发给 LLM，让它分类意图并提取参数。
 * 返回 JSON: {"d":"HOME|PHONE|MEDIA|CLOUD|CHAT","a":"action","v":number,"p":"param"}
 * 解析后填入 xiaoai_route_t。
 */
static bool llm_classify_intent(const char *text, xiaoai_route_t *out)
{
    if (!text || !out) return false;

    char prompt[1024];
    snprintf(prompt, sizeof(prompt),
             "你是智能音箱意图识别引擎。用户说：\"%s\"\n"
             "判断意图并返回JSON（只返回JSON）：\n"
             "{\"d\":\"HOME|PHONE|MEDIA|CLOUD|CHAT\",\"a\":\"动作\",\"v\":0,\"p\":\"参数\"}\n"
             "d=HOME(家居控制) PHONE(手机操作) MEDIA(音乐) CLOUD(云数据) CHAT(对话/知识)\n"
             "a=具体动作如 light_on/light_off/set_brightness/set_alarm/play_music/query_notes/chat\n"
             "v=数值参数(亮度/温度/音量等) p=文本参数(设备名/歌名等)",
             text);

    char llm_reply[512] = {0};
    /* ★#172：分类调用强制 webpage 快轨（不依赖 pick_agent 关键词命中） */
    if (!agent_api_ask_webpage(prompt, llm_reply, sizeof(llm_reply)) || !llm_reply[0]) {
        ESP_LOGW(TAG, "llm_classify: agent_api_ask fail");
        return false;
    }
    ESP_LOGI(TAG, "llm_classify raw: %.300s", llm_reply);

    /* 解析 JSON（轻量 strstr 解析，不引 cJSON） */
    const char *dp = strstr(llm_reply, "\"d\"");
    const char *ap = strstr(llm_reply, "\"a\"");
    const char *vp = strstr(llm_reply, "\"v\"");
    const char *pp = strstr(llm_reply, "\"p\"");

    if (dp) {
        const char *q1 = strchr(dp + 3, '"');
        if (q1) {
            const char *q2 = strchr(q1 + 1, '"');
            if (q2 && q2 - q1 < 16) {
                char d[16] = {0};
                memcpy(d, q1 + 1, q2 - q1 - 1);
                if (!strcmp(d, "HOME")) out->domain = XIAOAI_HOME;
                else if (!strcmp(d, "PHONE")) out->domain = XIAOAI_PHONE;
                else if (!strcmp(d, "MEDIA")) out->domain = XIAOAI_MEDIA;
                else if (!strcmp(d, "CLOUD")) out->domain = XIAOAI_CLOUD;
                else out->domain = XIAOAI_CHAT;
            }
        }
    }
    /* ★2026-11-05 修：a(动作) 曾暂存 out->param 再被 p 覆盖 → 映射恒失败；
     *   改存局部 act，映射用 act 比对 */
    char act[48] = {0};
    if (ap) {
        const char *q1 = strchr(ap + 3, '"');
        if (q1) {
            const char *q2 = strchr(q1 + 1, '"');
            if (q2 && q2 - q1 < (int)sizeof(act)) {
                memcpy(act, q1 + 1, q2 - q1 - 1);
                act[q2 - q1 - 1] = 0;
            }
        }
    }
    if (vp) {
        /* ★atoi(vp+3) 对 `"v":50` 算 ":50" 恒 0；须跳到冒号后再解析 */
        const char *colon = strchr(vp, ':');
        if (colon) out->value = atoi(colon + 1);
    }
    if (pp) {
        const char *q1 = strchr(pp + 3, '"');
        if (q1) {
            const char *q2 = strchr(q1 + 1, '"');
            if (q2 && q2 - q1 < (int)sizeof(out->param)) {
                /* p 覆盖 a 的位置（param 是文本参数） */
                memcpy(out->param, q1 + 1, q2 - q1 - 1);
                out->param[q2 - q1 - 1] = 0;
            }
        }
    }

    /* 映射 action 字符串到枚举（★用局部 act，param 此时已是 p 的设备名） */
    if (!strcmp(act, "light_on")) out->action = XIAOAI_ACT_LIGHT_ON;
    else if (!strcmp(act, "light_off")) out->action = XIAOAI_ACT_LIGHT_OFF;
    else if (!strcmp(act, "set_brightness")) out->action = XIAOAI_ACT_SET_BRIGHTNESS;
    else if (!strcmp(act, "set_volume")) out->action = XIAOAI_ACT_SET_VOLUME;
    else if (!strcmp(act, "set_alarm")) out->action = XIAOAI_ACT_SET_ALARM;
    else if (!strcmp(act, "set_countdown")) out->action = XIAOAI_ACT_SET_COUNTDOWN;
    else if (!strcmp(act, "play_music")) out->action = XIAOAI_ACT_MUSIC_PLAY;
    else if (!strcmp(act, "query_notes")) out->action = XIAOAI_ACT_QUERY_NOTES;

    ESP_LOGI(TAG, "llm_classify → domain=%d action=%d value=%d param='%s'",
             out->domain, out->action, out->value, out->param);
    return true;
}

/* 调 agent-api 拿 LLM 回复（带时间前缀） */

/* 释放已断开的 WSS client，把内部 SRAM(含 mbedTLS context)还给堆。
 * ★agent-api 的 HTTPS (esp_http_client+mbedTLS) 需要内部 SRAM。
 * AIVS WSS 断连后其 client 未销毁 → TLS 上下文一直占内部 SRAM
 * （实测 internal_free≈1.7KB）→ agent-api 建连失败 → 401/兜底"我在呢"。
 * 只在「已断开（无活动流）」时销毁，安全：TTS 兜底稍后 aivs_connect 会重建。 */
static void aivs_release_dead_ws(void)
{
    if (s_ws && !esp_websocket_client_is_connected(s_ws)) {
        ESP_LOGI(TAG, "release dead WSS → free internal TLS RAM");
        esp_websocket_client_destroy(s_ws);
        s_ws = NULL;
    }
}

/* force_agent 非 NULL → 强制指定 agent（#172：deep-research 仅限 CHAT 聊天；
   分类/CLOUD 等必须走快轨，防 >20s 阻塞） */

/* ★#177 CHAT 常驻会话：每轮新建+DELETE → 无上下文 → 同一句「给我讲个笑话」
 * 永远同一个程序员答案。force_agent==NULL（CHAT）复用 s_chat_session 不 DELETE；
 * classify/CLOUD webpage 轨（force≠NULL）保持无状态，防分类上下文污染。 */
static char s_chat_session[64];
static int  s_chat_turns;

/* events 响应按 created_at 升序（免额度 MCP 实测：user.message→…→idle）。
 * 多轮复用后响应含全部历史，只有最后一个 "user.message" 之后的尾部 = 本轮。 */
static const char *events_round_tail(const char *resp)
{
    const char *last = NULL;
    const char *p = resp;
    while ((p = strstr(p, "\"user.message\"")) != NULL) {
        last = p;
        p += 14;   /* strlen("\"user.message\"") */
    }
    return last ? last : resp;
}

/* 取最后一个 "agent.message"（多 delta 时最新最完整）；无则 NULL */
static const char *last_agent_message(const char *s)
{
    const char *last = NULL;
    const char *p = s;
    while ((p = strstr(p, "\"agent.message\"")) != NULL) {
        last = p;
        p += 15;   /* strlen("\"agent.message\"") */
    }
    return last;
}

/* 成功收尾：非 keep → DELETE（原行为）；keep → 计数，满 5 轮回收 */
static void agent_session_finish(const char *session_id, bool keep)
{
    if (!keep) {
        char url[256];
        snprintf(url, sizeof(url), "%s/sessions/%s", AGENT_API_BASE, session_id);
        agent_http("DELETE", url, NULL);
        return;
    }
    s_chat_turns++;
    if (s_chat_turns >= CHAT_SESSION_MAX_TURNS) {
        char url[256];
        snprintf(url, sizeof(url), "%s/sessions/%s", AGENT_API_BASE, session_id);
        agent_http("DELETE", url, NULL);
        s_chat_turns = 0;
        s_chat_session[0] = 0;
        ESP_LOGI(TAG, "chat session recycled after %d turns", CHAT_SESSION_MAX_TURNS);
    }
}

static bool agent_api_ask_as(const char *question, char *answer, size_t anslen,
                             const char *force_agent)
{
    /* ★agent-api 前先释放已断 WSS，给 HTTPS/mbedTLS 腾内部 SRAM */
    aivs_release_dead_ws();

    /* 时间前缀：精确时间必须注入（手册 §3.3） */
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    char content[512];
    snprintf(content, sizeof(content),
             "[当前时间: %04d-%02d-%02d %02d:%02d:%02d]\n%s",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec, question);
    ESP_LOGI(TAG, "agent-api ask: %.200s", content);

    const bool keep = (force_agent == NULL);
    char session_id[64] = {0};
    bool reused = false;

    /* 预构建发送体（与 session 无关，stale 重建时复用） */
    char msg_body[768];
    char content_esc[640];
    int ei = 0;
    for (const char *p = content; *p && ei < (int)sizeof(content_esc) - 2; p++) {
        if (*p == '\n') { content_esc[ei++] = '\\'; content_esc[ei++] = 'n'; }
        else if (*p == '"') { content_esc[ei++] = '\\'; content_esc[ei++] = '"'; }
        else content_esc[ei++] = *p;
    }
    content_esc[ei] = 0;
    snprintf(msg_body, sizeof(msg_body),
             "{\"type\":\"user.message\",\"content\":\"%s\",\"metadata\":{}}", content_esc);

    char url[256];
    int st = -1;

    /* CHAT 复用常驻会话（不再每轮新建） */
    if (keep && s_chat_session[0]) {
        memcpy(session_id, s_chat_session, sizeof(session_id));
        session_id[sizeof(session_id) - 1] = 0;
        reused = true;
        ESP_LOGI(TAG, "agent-api reuse chat session %s turn=%d",
                 session_id, s_chat_turns);
    }

retry_create:
    if (!reused) {
        /* 1. 创建会话 */
        snprintf(url, sizeof(url), "%s/sessions?bizId=xiaoai_pc&featureId=common",
                 AGENT_API_BASE);
        const char *agent = force_agent ? force_agent : pick_agent(question);
        char create_body[256];
        snprintf(create_body, sizeof(create_body),
                 "{\"agent_id\":\"%s\",\"mode\":\"default\",\"metadata\":{}}", agent);
        ESP_LOGI(TAG, "agent-api using agent: %s", agent);
        int cst = agent_http("POST", url, create_body);
        if (cst < 200 || cst >= 300) {
            ESP_LOGE(TAG, "agent-api create session fail: %d", cst);
            return false;
        }
        if (!json_extract_str(s_http_resp, "id", session_id, sizeof(session_id))) {
            ESP_LOGE(TAG, "agent-api no session id: %.200s", s_http_resp);
            return false;
        }
        ESP_LOGI(TAG, "agent-api session: %s", session_id);
        if (keep) {
            memcpy(s_chat_session, session_id, sizeof(s_chat_session));
            s_chat_session[sizeof(s_chat_session) - 1] = 0;
        }
    }

    /* 2. 发送消息 */
    snprintf(url, sizeof(url), "%s/sessions/%s/events", AGENT_API_BASE, session_id);
    st = agent_http("POST", url, msg_body);
    if (st < 200 || st >= 300) {
        /* 复用会话被服务端 TTL 回收 → 清本地重建重发一次 */
        if (keep && reused) {
            ESP_LOGW(TAG, "agent-api reuse stale (st=%d), recreate", st);
            s_chat_session[0] = 0;
            s_chat_turns = 0;
            reused = false;
            goto retry_create;
        }
        ESP_LOGE(TAG, "agent-api send message fail: %d", st);
        return false;
    }

    /* 3. 轮询回复（最多 30s）——终止条件: session.status state:idle 或 agent.message 有文本 */
    snprintf(url, sizeof(url), "%s/sessions/%s/events", AGENT_API_BASE, session_id);
    int tries = 0;
    answer[0] = 0;
    while (tries < 30) {
        vTaskDelay(pdMS_TO_TICKS(1200));
        tries++;
        st = agent_http("GET", url, NULL);
        if (st < 200 || st >= 300) {
            continue;
        }
        /* 截断检测：handler 保头丢尾，尾部丢掉 = 本轮 idle/答案丢失 */
        if (s_http_resp_len >= HTTP_RESP_CAP - 2) {
            ESP_LOGW(TAG, "agent-api resp truncated (%d B), drop session", s_http_resp_len);
            if (keep) { s_chat_session[0] = 0; s_chat_turns = 0; }
            break;
        }
        /* 多轮历史升序 → 只看最后一个 user.message 之后的尾部（本轮） */
        const char *ev = events_round_tail(s_http_resp);
        /* 检查 session 是否完成 */
        if (strstr(ev, "\"state\":\"idle\"") || strstr(ev, "\"state\":\"failed\"")) {
            /* 会话结束，提取最后的 agent.message */
            const char *p = last_agent_message(ev);
            if (p) {
                /* 在 agent.message 后的 content 中按优先级找文本字段 */
                const char *fields[] = {"output", "report", "report_preview", "text", "message", "summary"};
                for (int fi = 0; fi < 6; fi++) {
                    if (json_extract_str(p, fields[fi], answer, anslen)) {
                        ESP_LOGI(TAG, "agent-api answer [%s] (%d B): %.300s",
                                 fields[fi], (int)strlen(answer), answer);
                        agent_session_finish(session_id, keep);
                        return true;
                    }
                }
                /* fallback: 取 content 的前 300 字符 */
                const char *c = strstr(p, "\"content\":");
                if (c) {
                    c += 10;
                    while (*c == ' ') c++;
                    if (*c == '{') c++;
                    size_t n = 0;
                    while (*c && *c != '}' && n < anslen - 1) answer[n++] = *c++;
                    answer[n] = 0;
                    if (n > 5) {
                        ESP_LOGW(TAG, "agent-api fallback answer (%d B): %.300s", (int)n, answer);
                        agent_session_finish(session_id, keep);
                        return true;
                    }
                }
            }
            /* 会话结束但无答案：坏会话不复用 */
            if (keep) { s_chat_session[0] = 0; s_chat_turns = 0; }
            break;
        }
        /* 也检查 agent.error（限本轮尾部，防旧轮 error 误伤新轮） */
        if (strstr(ev, "\"agent.error\"")) {
            ESP_LOGW(TAG, "agent-api error event");
            if (keep) { s_chat_session[0] = 0; s_chat_turns = 0; }
            break;
        }
        /* 未完成：先尝试提取已有的 agent.message（增量回复）——同样只取尾部 */
        const char *p = last_agent_message(ev);
        if (p) {
            const char *fields[] = {"output", "report", "report_preview", "text", "message", "summary"};
            for (int fi = 0; fi < 6; fi++) {
                if (json_extract_str(p, fields[fi], answer, anslen)) {
                    ESP_LOGI(TAG, "agent-api answer [%s] (%d B): %.300s",
                             fields[fi], (int)strlen(answer), answer);
                    agent_session_finish(session_id, keep);
                    return true;
                }
            }
        }
    }
    ESP_LOGW(TAG, "agent-api no answer in %d tries", tries);
    return false;
}

/* 默认路由（pick_agent；CHAT 日常聊天 → deep-research = 用户要求 #172） */
static bool agent_api_ask(const char *question, char *answer, size_t anslen)
{
    return agent_api_ask_as(question, answer, anslen, NULL);
}

/* 强制 webpage 快轨（llm_classify / CLOUD 兜底——不许落 deep-research #172） */
static bool agent_api_ask_webpage(const char *question, char *answer, size_t anslen)
{
    return agent_api_ask_as(question, answer, anslen, AGENT_WEBPAGE);
}

/* ============ #173 查询类回包解析（手机 chatMsg → 结果播报）============ */

/* JSON 字符串反转义：\uXXXX(BMP→UTF-8) \" \\ \/ \n \t \r */
static size_t json_unescape_to(const char *in, size_t in_len, char *out, size_t cap)
{
    size_t o = 0, i = 0;
    while (i < in_len && o + 4 < cap) {
        char c = in[i++];
        if (c != '\\' || i >= in_len) { out[o++] = c; continue; }
        char e = in[i++];
        switch (e) {
        case 'n': out[o++] = '\n'; break;
        case 't': out[o++] = '\t'; break;
        case 'r': out[o++] = '\r'; break;
        case '"': out[o++] = '"';  break;
        case '\\': out[o++] = '\\'; break;
        case '/': out[o++] = '/';  break;
        case 'u': {
            if (i + 4 > in_len) { out[o++] = 'u'; break; }
            unsigned cp = 0;
            bool ok = true;
            for (int k = 0; k < 4; k++) {
                char h = in[i + k];
                cp <<= 4;
                if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                else { ok = false; break; }
            }
            i += 4;
            if (!ok) break;
            if (cp >= 0x800) {          /* BMP 3 字节 UTF-8（代理对暂跳过） */
                if (o + 3 >= cap) break;
                out[o++] = (char)(0xE0 | (cp >> 12));
                out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                out[o++] = (char)(0x80 | (cp & 0x3F));
            } else if (cp >= 0x80) {
                if (o + 2 >= cap) break;
                out[o++] = (char)(0xC0 | (cp >> 6));
                out[o++] = (char)(0x80 | (cp & 0x3F));
            } else {
                out[o++] = (char)cp;
            }
            break;
        }
        default: out[o++] = e; break;
        }
    }
    out[o] = 0;
    return o;
}

/* ── #173 双层转义兼容 ──────────────────────────────────────────
 * artifact-update 帧的 body 是被二次 stringify 的 JSON 字符串，
 * 引号形态为 \"key\":\"...（单层 "key":" 也会出现在 status-update 帧），
 * 提取必须两种 pat 都认，否则「无可用答案字段」恒成立。 */

/* 两种 pat（单层/双层）各自取最后命中，返回更靠后者；*out_plen=命中 pat 长度 */
static const char *find_last_pat2(const char *json, const char *pat1,
                                  const char *pat2, size_t *out_plen)
{
    const char *a = NULL, *b = NULL, *p;
    for (p = json; (p = strstr(p, pat1)) != NULL; p += strlen(pat1)) a = p;
    for (p = json; (p = strstr(p, pat2)) != NULL; p += strlen(pat2)) b = p;
    if (a && b) {
        if (a >= b) { *out_plen = strlen(pat1); return a; }
        *out_plen = strlen(pat2); return b;
    }
    if (a) { *out_plen = strlen(pat1); return a; }
    if (b) { *out_plen = strlen(pat2); return b; }
    return NULL;
}

/* 两种 pat 各自取第一个命中，返回更靠前者 */
static const char *find_first_pat2(const char *json, const char *pat1,
                                   const char *pat2, size_t *out_plen)
{
    const char *a = strstr(json, pat1);
    const char *b = strstr(json, pat2);
    if (a && b) {
        if (a <= b) { *out_plen = strlen(pat1); return a; }
        *out_plen = strlen(pat2); return b;
    }
    if (a) { *out_plen = strlen(pat1); return a; }
    if (b) { *out_plen = strlen(pat2); return b; }
    return NULL;
}

/* pat2 层值区扫描。pat2(\\"key\\")层值内引号=\\\"(3反,值文本经历两层 stringify)、
 * 换行=\\n(2反)、字段边界=\\"(1反+引)。3反引优先消耗,1反引=边界;
 * pat1(单层)值内=\\",边界=裸引,用「反+1字符,遇裸引结束」。返回值区末端,失败NULL。 */
static const char *scan_value_end(const char *s, bool doubled)
{
    const char *e = s;
    if (!doubled) {
        while (*e && *e != '"') { if (*e == '\\' && e[1]) e++; e++; }
        return (*e == '"') ? e : NULL;
    }
    while (*e) {
        if (e[0] == '\\' && e[1] == '\\' && e[2] == '\\' && e[3] == '"') { e += 4; continue; }
        if (e[0] == '\\' && e[1] == '\\') { e += 2; continue; }
        if (e[0] == '\\' && e[1] == '"') return e;
        if (*e == '"') return e;
        e++;
    }
    return NULL;
}

/* 取 key 字符串值并反转义；兼容单层/双层（双层解两遍）,取最后命中 */
static bool extract_json_str_unesc(const char *json, const char *key,
                                   char *out, size_t cap)
{
    char pat1[64], pat2[80];
    snprintf(pat1, sizeof(pat1), "\"%s\":\"", key);
    snprintf(pat2, sizeof(pat2), "\\\"%s\\\":\\\"", key);
    size_t plen = 0;
    const char *hit = find_last_pat2(json, pat1, pat2, &plen);
    if (!hit) return false;
    bool doubled = (plen != strlen(pat1));
    const char *s = hit + plen;
    const char *end = scan_value_end(s, doubled);
    if (!end || end <= s) return false;
    if (doubled) {
        char tmp[512];
        json_unescape_to(s, (size_t)(end - s), tmp, sizeof(tmp));
        json_unescape_to(tmp, strlen(tmp), out, cap);
    } else {
        json_unescape_to(s, (size_t)(end - s), out, cap);
    }
    return out[0] != 0;
}

/* parts[].kind=="text" 的 text（取最后命中；pat 单/双层都认） */
static bool extract_parts_text(const char *json, char *out, size_t cap)
{
    size_t kplen = 0;
    const char *k = find_last_pat2(json, "\"kind\":\"text\"",
                                   "\\\"kind\\\":\\\"text\\\"", &kplen);
    if (!k) return false;
    const char *t1 = strstr(k, "\"text\":\"");
    const char *t2 = strstr(k, "\\\"text\\\":\\\"");
    const char *t = NULL;
    size_t tplen = 0;
    if (t1 && t2) { if (t1 <= t2) { t = t1; tplen = 8; } else { t = t2; tplen = 10; } }
    else if (t1) { t = t1; tplen = 8; }
    else if (t2) { t = t2; tplen = 10; }
    if (!t) return false;
    bool doubled = (tplen == 10);
    const char *s = t + tplen;
    const char *end = scan_value_end(s, doubled);
    if (!end || end <= s) return false;
    if (doubled) {
        char tmp[512];
        json_unescape_to(s, (size_t)(end - s), tmp, sizeof(tmp));
        json_unescape_to(tmp, strlen(tmp), out, cap);
    } else {
        json_unescape_to(s, (size_t)(end - s), out, cap);
    }
    return out[0] != 0;
}

/* settingKey + value 兜底（如 "settingKey":"brightness","value":49 或双层）
   ★brightness/value:0 是滑块模板默认值（前轮实测手机 49%），>0 才采信 */
static bool extract_setting_value(const char *json, const char *key, int *out_v)
{
    char q1[64], q2[80];
    snprintf(q1, sizeof(q1), "\"settingKey\":\"%s\"", key);
    snprintf(q2, sizeof(q2), "\\\"settingKey\\\":\\\"%s\\\"", key);
    size_t plen = 0;
    const char *p = find_first_pat2(json, q1, q2, &plen);
    if (!p) return false;
    const char *v = find_first_pat2(p, "\"value\":", "\\\"value\\\":", &plen);
    if (!v) return false;
    v += plen;
    if (*v == '\\') v++;
    if (*v == '"') v++;
    int val = atoi(v);
    if (val <= 0) return false;
    *out_v = val;
    return true;
}

/* HR/人话 TTS 化（#173）：手机 agent 常把「人话\n\n{卡片JSON}」整段塞进 HR，
 * 播报只取第一段（到真换行/字面\n/JSON块为止），剥 ** markdown，trim 尾标点。
 * ★数值 0% 是合法真值（用户可把亮度调到 0），不拒收。 */
static void hr_tts_clean(char *s)
{
    for (char *p = s; *p; p++) {
        if (*p == '\n' || *p == '\r') { *p = 0; break; }
        if (p[0] == '\\' && (p[1] == 'n' || p[1] == 'r')) { *p = 0; break; }
        if (*p == '{') { *p = 0; break; }
    }
    char *w = s, *r = s;
    while (*r) {
        if (r[0] == '*' && r[1] == '*') { r += 2; continue; }
        *w++ = *r++;
    }
    *w = 0;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == ',' ||
                 s[n - 1] == '：' || s[n - 1] == ':'))
        s[--n] = 0;
}

/* 回包 → 播报文本。优先级对齐 pull_phone_command._summarize：
   humanReadableResult(人话) → parts text → settingKey+value */
static bool phone_reply_to_speech(const char *reply, int action,
                                  char *out, size_t cap)
{
    if (extract_json_str_unesc(reply, "humanReadableResult", out, cap)) {
        hr_tts_clean(out);
        if (out[0]) {
            ESP_LOGI(TAG, "reply→humanReadableResult: %.200s", out);
            return true;
        }
    }
    if (extract_parts_text(reply, out, cap)) {
        hr_tts_clean(out);
        if (out[0]) {
            ESP_LOGI(TAG, "reply→parts.text: %.200s", out);
            return true;
        }
    }
    int v;
    if (action == XIAOAI_ACT_QUERY_BRIGHTNESS && extract_setting_value(reply, "brightness", &v)) {
        snprintf(out, cap, "当前亮度是%d%%", v);
        ESP_LOGI(TAG, "reply→settingKey brightness=%d", v);
        return true;
    }
    if (action == XIAOAI_ACT_QUERY_VOLUME && extract_setting_value(reply, "volume", &v)) {
        snprintf(out, cap, "当前音量是%d%%", v);
        ESP_LOGI(TAG, "reply→settingKey volume=%d", v);
        return true;
    }
    if (action == XIAOAI_ACT_QUERY_BATTERY && extract_setting_value(reply, "battery", &v)) {
        snprintf(out, cap, "电量还剩%d%%", v);
        return true;
    }
    return false;
}

/* 整包分段 dump（每行 440 字符）——回包结构未完全确认，一次烧录即可看清真身 */
static void dump_reply(const char *r)
{
    int len = (int)strlen(r);
    ESP_LOGI(TAG, "REPLY_DUMP len=%d", len);
    for (int i = 0; i < len; i += 440) {
        int n = len - i;
        if (n > 440) n = 440;
        ESP_LOGI(TAG, "REPLY[%04d/%d]: %.*s", i, len, n, r + i);
    }
}

/* ============ 一轮「ASR+对话+TTS」（音箱独立问自己答）============ *
 * 云端一次 Recognize 自动全链：ASR→NLP→TTS（实测 _probe_asr_real）。
 *   pcm: PCM16/16k/mono（来自 xiaoai_mic）
 * 返回后：s_asr_text 有识别文本，回复已从喇叭播完。 */

/* 发一段 PCM 作 PT_AUDIO 流式帧。
 * ★修复（2026-11-03 终版）：
 *   服务端接受【多条独立 PT_AUDIO WS 消息】（PC 复现 3200B×N 帧成功）。
 *   但 esp_websocket_client 的 send_bin 若输入 >16KB（MAX_SEND_BUFFER）
 *   会自动拆成多条 WS 消息且不可控 → 服务端碎片/0 字节。
 *   → 手动分块 ≤12KB，每块一个合法 PT_AUDIO 帧，块间 15ms 延时（防拥塞）。 */
#define SEND_PCM_CHUNK_BYTES  12288   /* 12KB < 16KB 内部发送缓冲 */

static esp_err_t send_pcm(const int16_t *pcm, size_t bytes)
{
    STATIC_BUF_PSRAM(pkt, 12400);   /* 12KB + 头部余量（PSRAM：仅 CPU 用，无 DMA） */
    int idx = 0;
    while (bytes > 0) {
        /* ★服务端已识别完（ASR FINAL 到达）→ 停止后续发送。
         * 否则服务端答完主动关 dialog/WSS，我们的后续块会撞 close 报错。 */
        if (s_asr_final) {
            ESP_LOGI(TAG, "send_pcm: ASR final reached, stop at blk%d", idx);
            break;
        }
        size_t n = bytes;
        if (n > SEND_PCM_CHUNK_BYTES) n = SEND_PCM_CHUNK_BYTES;
        size_t plen = pb_packet((uint8_t *)pkt, PT_AUDIO, (const uint8_t *)pcm, n);

        int ret = esp_websocket_client_send_bin(s_ws, (char *)pkt, plen,
                                                pdMS_TO_TICKS(3000));
        if (ret != plen) {
            ESP_LOGE(TAG, "send pcm fail @blk%d (ret=%d exp=%u)", idx, ret, (unsigned)plen);
            return ESP_FAIL;
        }
        pcm += n / 2;  /* int16 指针推进 */
        bytes -= n;
        vTaskDelay(pdMS_TO_TICKS(15));   /* 帧间节流，防服务端缓冲溢出 */
        idx++;
    }
    return ESP_OK;
}

/* 云端 toast 是否「可播的好结果」：排除拒答/没听清等兜底文本，避免误播 */
static bool toast_is_useful(const char *t)
{
    if (!t || !t[0]) return false;
    if (strstr(t, "对不起")) return false;
    if (strstr(t, "还在学习")) return false;
    if (strstr(t, "没听清")) return false;
    if (strstr(t, "换个方式")) return false;
    if (strstr(t, "听不清")) return false;
    return true;
}

esp_err_t xiaoai_aivs_recognize_and_speak(const int16_t *pcm, size_t bytes)
{
    if (!pcm || bytes < 3200) return ESP_ERR_INVALID_ARG;

    /* 送云前打内存水位（内部 SRAM 紧张会导致 WSS TLS 分配失败崩溃） */
    ESP_LOGI(TAG, "before AIVS: internal_free=%u largest=%u psram_free=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    s_url_received = false;
    s_tts_url[0] = 0;
    s_asr_text[0] = 0;
    s_cloud_toast[0] = 0;
    s_asr_final = false;
    /* ★每轮对话开始清 ExpectSpeech（2026-11-05：事件回调只置位从不清除 → 一次
     * ExpectSpeech 后永久连续对话模式）。本轮内云端若再下发会在回调里重新置位。 */
    s_expect_speech = false;
    audio_reset();
    /* ★#176 清认领状态 + 开门（新轮开始：早答路径需收云端帧；
     * 1931 本地接管时会重新关门并置 rival） */
    s_synth_pending = false;
    s_local_dlg[0] = 0;
    s_cloud_rival = false;
    s_text_query_mode = false;
    s_discard_audio = false;
    if (s_url_got) xSemaphoreTake(s_url_got, 0);
    if (s_asr_done) xSemaphoreTake(s_asr_done, 0);

    esp_err_t ret = aivs_connect();
    if (ret != ESP_OK) return ret;

    /* GlobalConfig（wss onOpen 必发） */
    send_event_json("Settings", "GlobalConfig",
        "{\"tts\":{\"codec\":\"MP3\",\"lang\":\"zh-CN\",\"speaker\":\"female\",\"vendor\":\"xiaoai\",\"audio_type\":\"url\","
        "\"streaming_audio_type\":\"url\",\"tuning_params\":{\"rate\":16000}},"
        "\"asr\":{\"format\":{\"codec\":\"PCM\",\"bits\":16,\"rate\":16000,\"channel\":1},"
        "\"vad\":true,\"lang\":\"zh-CN\",\"partial_result\":true},"
        "\"sdk\":{\"lang\":\"JAVA\",\"version\":\"2.0.0\"},"
        "\"client_info\":{\"device_id\":\"ESP-1.85c\",\"env\":\"prod\"}}");
    vTaskDelay(pdMS_TO_TICKS(150));

    /* Recognize：ASR PCM16 */
    send_event_json("SpeechRecognizer", "Recognize",
        "{\"asr\":{\"vad\":true,\"lang\":\"zh-CN\",\"partial_result\":true,"
        "\"format\":{\"codec\":\"PCM_16\",\"bits\":16,\"rate\":16000,\"channel\":1}},"
        "\"tts\":{\"lang\":\"zh-CN\",\"speaker\":\"xiaoai\",\"vendor\":\"xiaoai\",\"codec\":\"MP3\","
        "\"audio_type\":\"url\",\"sample_rate\":16000}}");
    vTaskDelay(pdMS_TO_TICKS(200));  /* 递给服务端缓冲窗口，再接流式音频 */

    ESP_LOGI(TAG, "sending PCM %u bytes (throttled real-time)", (unsigned)bytes);
    if (send_pcm(pcm, bytes) != ESP_OK) return ESP_FAIL;

    /* EOF 门闩 */
    send_event_json("SpeechRecognizer", "RecognizeStreamFinished", "{}");

    /* 等 ASR 最终结果（不等 AIVS NLP/TTS） */
    if (xSemaphoreTake(s_asr_done, pdMS_TO_TICKS(15000)) != pdTRUE) {
        ESP_LOGW(TAG, "timeout waiting ASR final");
        return ESP_ERR_TIMEOUT;
    }
    if (!s_asr_text[0]) {
        ESP_LOGW(TAG, "ASR final but empty text");
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "ASR done: '%s', trying local quick answer...", s_asr_text);
    /* hex debug: 打印 s_asr_text 前 32 字节 */
    {
        char hexdump[80] = {0};
        int n = strlen(s_asr_text);
        for (int i = 0; i < n && i < 32; i++)
            snprintf(hexdump + strlen(hexdump), sizeof(hexdump) - strlen(hexdump), "%02x ", (unsigned char)s_asr_text[i]);
        ESP_LOGI(TAG, "asr_hex[%d]: %s", n, hexdump);
    }

    /* ── 云端已答（Toast 非兜底文本）→ 播放云端 TTS 音频 ── */
    if (s_cloud_toast[0] && !strstr(s_cloud_toast, "对不起") && !strstr(s_cloud_toast, "还在学习")) {
        ESP_LOGI(TAG, "cloud already answered: '%s', playing ring TTS", s_cloud_toast);
        esp_err_t play_ret = ring_streaming_play();
        /* ring 无音频（云端只回 Toast 没发 TTS）→ 用 Toast 文本本地合成 */
        if (play_ret != ESP_OK) {
            ESP_LOGI(TAG, "ring TTS empty, speak Toast text locally: '%s'", s_cloud_toast);
            return xiaoai_aivs_speak(s_cloud_toast);
        }
        return play_ret;
    }

    /* ── 云端已执行成功（Toast 含「开啦/关啦/已经/好啦」等完成信号）──
     * ★AIVS 云端原生支持设备控制（「设备已经开啦」等）——此时固件
     *   不应再走本地 MIoT 抢答/误报（云端已做且已回话）。直接收尾。 */
    if (s_cloud_toast[0] &&
        (strstr(s_cloud_toast, "开啦") || strstr(s_cloud_toast, "关啦") ||
         strstr(s_cloud_toast, "已经") || strstr(s_cloud_toast, "好啦") ||
         strstr(s_cloud_toast, "搞定") || strstr(s_cloud_toast, "完成了") ||
         strstr(s_cloud_toast, "已为") || strstr(s_cloud_toast, "可以的"))) {
        ESP_LOGI(TAG, "cloud executed intent, skip local MIoT: '%s'", s_cloud_toast);
        return xiaoai_aivs_speak(s_cloud_toast);
    }

    /* Toast 是兜底文本（对不起/还在学习）→ 丢弃云端 TTS 音频帧，走 agent-api 防双播 */
    s_discard_audio = true;
    s_cloud_rival = true;   /* ★#176 此后同轮流式 Speak/Finish = 对手（url 仍可捕给 HOME） */
    audio_reset();

    /* ═══════════ ML 智慧路由（LLM 意图识别 → 工具派发）═══════════
     * 大模型意图识别主脑：ASR 文本 → LLM 分类 → 路由到最佳工具
     * 本地 NLU 降为快速通道（时间/日期等秒回命令）。
     */
    STATIC_BUF_PSRAM(answer, 2048);
    answer[0] = 0;

    /* ★日常对话不设静态寒暄块——「你好/谢谢/你是谁/再见…」全部统一走
     * CHAT/agent 一条路（云端小爱自然回答），避免「两套响应叠加/双播」。 */

    /* ── 快速通道：时间/日期/星期（不走 LLM，秒回）── */
    {
        time_t now = time(NULL);
        struct tm tmv;
        localtime_r(&now, &tmv);
        bool is_time_q = strstr(s_asr_text, "几点") || strstr(s_asr_text, "时间");
        bool is_date_q = strstr(s_asr_text, "几号") || strstr(s_asr_text, "日期");
        bool is_day_q  = strstr(s_asr_text, "星期") || strstr(s_asr_text, "礼拜");
        if (is_time_q || is_date_q || is_day_q) {
            const char *days[] = {"日","一","二","三","四","五","六"};
            if (is_time_q && !is_date_q && !is_day_q)
                snprintf(answer, 2048, "现在是%d点%d分", tmv.tm_hour, tmv.tm_min);
            else if (is_date_q && !is_time_q && !is_day_q)
                snprintf(answer, 2048, "今天是%d月%d号", tmv.tm_mon+1, tmv.tm_mday);
            else if (is_day_q && !is_time_q && !is_date_q)
                snprintf(answer, 2048, "今天是星期%s", days[tmv.tm_wday]);
            else
                snprintf(answer, 2048, "现在是%d月%d号%d点%d分",
                         tmv.tm_mon+1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min);
            ESP_LOGI(TAG, "route: local/time → %s", answer);
            return xiaoai_aivs_speak(answer);
        }
    }

    /* ── 本地 NLU 快速通道（明显命令秒回，不等 LLM）──
     * 先确保账号设备别名已注册：NLU 分类/纠偏完全依赖运行时别名（无固定型号）。 */
    xdev_ensure();
    xiaoai_route_t route;
    memset(&route, 0, sizeof(route));
    bool nlu_ok = xiaoai_nlu_parse(s_asr_text, &route);
    ESP_LOGI(TAG, "NLU: domain=%d action=%d value=%d param='%s' ok=%d",
             route.domain, route.action, route.value, route.param, nlu_ok);

    /* #175: 反问后用户答设备名（纯选机句）→ 执行挂起动作 + 记 NVS 默认；
     * 非选机句（含带型号的新指令如「XX亮不亮」）→ 放弃挂起走正常路由。 */
    if (s_pending) {
        int pick = xdev_is_pure_pick(s_asr_text) ? xdev_match(s_asr_text) : -1;
        if (pick >= 0) {
            route = s_pending_route;
            strlcpy(route.param, s_xdevs[pick].name, sizeof(route.param));
            nlu_ok = true;
            s_pending = false;
            xdev_default_set(pick);
            ESP_LOGI(TAG, "route: 反问→选机 %s action=%d value=%d（已记默认）",
                     s_xdevs[pick].name, route.action, route.value);
        } else {
            s_pending = false;
            ESP_LOGI(TAG, "route: 挂起选机放弃（非选机句）→ 正常路由");
        }
    }

    /* ⚠️ HOME 设备控制 ★不走本地拦截★：AIVS 云端原生支持设备控制
     *（Toast「设备已经开啦」即执行结果）。固件不再用本地 MIoT 抢答——
     * 让文本自然流向云端（toast 答案直接播；否则 agent 兜底）。
     * ★本地 MIoT 降为「末尾唯一兜底」：云端全失败才试（见 CHAT 兜底）。 */

    /* ── LLM 意图识别主脑（复杂/模糊查询走这里）──
     * ★跳过条件（2026-11-05 二修）：
     *   1. 静态 NLU 已给出具体动作（action≠NONE）→ 确定性命令，跳过 LLM。
     *      根因：llm_classify 走 agent-api(默认 deep-research) 实测阻塞 >20s，
     *      对话卡死 → TTS 不播 + ExpectSpeech 重入（skip greeting）无法回归。
     *   2. HOME 域（原逻辑）：NLU 已确定设备指令，云端原生控设备。 */
    if (nlu_ok && route.action != XIAOAI_ACT_NONE) {
        ESP_LOGI(TAG, "route: NLU action=%d → 跳过 llm_classify（静态动作已确定）",
                 route.action);
    } else if (!(nlu_ok && route.domain == XIAOAI_HOME)) {
        ESP_LOGI(TAG, "route: llm_classify_intent('%s')...", s_asr_text);
        xiaoai_route_t llm_route;
        memset(&llm_route, 0, sizeof(llm_route));
        bool llm_ok = llm_classify_intent(s_asr_text, &llm_route);
        if (llm_ok) {
            ESP_LOGI(TAG, "LLM classify → domain=%d action=%d value=%d param='%s'",
                     llm_route.domain, llm_route.action, llm_route.value, llm_route.param);
            /* LLM 是主脑，但字段级覆盖：LLM 缺的字段（action=0/value=0/param空）
             * 保留静态 NLU 提取结果，避免整体覆盖把 NLU 的动作/值冲掉
             * （2026-11-05：LLM 解析 bug 曾使 action/value 恒 0 → 落 default） */
            xiaoai_route_t nlu_route = route;
            route = llm_route;
            if (!route.action && nlu_route.action)
                route.action = nlu_route.action;
            if (!route.value && nlu_route.value)
                route.value = nlu_route.value;
            if (!route.param[0] && nlu_route.param[0])
                strlcpy(route.param, nlu_route.param, sizeof(route.param));
        }
    } else {
        ESP_LOGI(TAG, "route: HOME(NLU确定) 跳过 llm_classify，直接等云端执行");
    }

    /* HOME 域：★不阻断★——AIVS 云端原生控设备。
     * 1. 优先等云端执行结果（Toast「设备已经开啦」即答案）——等 ≤2.5s。
     * 2. 超时未回 → 落 agent 兜底（云端原生，勿裸发本地 MIoT）。 */
    if (route.domain == XIAOAI_HOME) {
        ESP_LOGI(TAG, "route: HOME → 等待云端执行(toast) 优先");
        int64_t deadline = esp_timer_get_time() + 2500 * 1000;  /* 2.5s toast 窗口 */
        while (esp_timer_get_time() < deadline) {
            if (s_cloud_toast[0]) {
                ESP_LOGI(TAG, "route: HOME/cloud → '%s'", s_cloud_toast);
                /* ★播云端原生答案，优先「云端原回答 Speak.url」（快、单遍）：
                 *   云端对设备执行已发 TTS url（原 dialog），等到就直接播。 */
                if (s_url_received && s_tts_url[0]) {
                    ESP_LOGI(TAG, "route: HOME/cloud → 播云端原回答 url %.160s", s_tts_url);
                    return xiaoai_tts_play_url(s_tts_url);
                }
                /* 稍等 <600ms 给云端原 url 到达（异步） */
                int64_t dl = esp_timer_get_time() + 600 * 1000;
                while (esp_timer_get_time() < dl) {
                    if (s_url_received && s_tts_url[0]) {
                        ESP_LOGI(TAG, "route: HOME/cloud → 播云端原回答 url（等 600ms）");
                        return xiaoai_tts_play_url(s_tts_url);
                    }
                    vTaskDelay(pdMS_TO_TICKS(40));
                }
                /* 云端原 url 未到 → 走 Synthesize 快 TTS（AIVS，依旧单遍快；
                 *   避免退到本地慢 IE 合成）。 */
                ESP_LOGW(TAG, "HOME/cloud 云端原 url 未到 → Synthesize 兜底");
                return xiaoai_aivs_speak(s_cloud_toast);
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        ESP_LOGW(TAG, "route: HOME 云端 2.5s 未回 toast → 落 agent 兜底");
    }

    /* ── PHONE/CLOUD 域 → A2A sendMsg 真调手机（亮度/音量/闹钟等）──
     * #173: 查询类不播「已发送指令」——arm 回包 → send → wait → 解析播报。
     * #172: CLOUD(笔记/日历/短信等 300-306 本就是手机侧数据) 并入 A2A 真查手机，
     *       失败才落下面 agent(webpage) 兜底；CHAT 仍走 deep-research。 */
    if (route.domain == XIAOAI_PHONE || route.domain == XIAOAI_CLOUD) {
        /* ★指令重构：不发原始 ASR 文本（可能含误识别），从 NLU 路由重构干净指令 */
        char a2a_msg[256];
        /* 发布版无硬编码兜底机：设备全部来自扫码账号的动态发现表。
         * 型号词→动态表；泛称/空→NVS 默认机（存 deviceId）；
         * 仍无命中→反问设备列表并挂起（选机截获见 pending 块）。 */
        const char *target = NULL;
        int dev_idx = xdev_match(route.param);
        bool is_dev_query = (route.action >= XIAOAI_ACT_QUERY_BATTERY &&
                             route.action <= XIAOAI_ACT_QUERY_MEDIA);
        if (dev_idx < 0) {
            int def = xdev_default_get();
            if (def >= 0) dev_idx = def;
        }
        if (dev_idx < 0) {
            xdev_ensure();
            if (s_xdev_n <= 0)
                return xiaoai_aivs_speak("账号下没有可用的手机设备，请先扫码登录并确认手机在线");
            char q[160];
            xdev_question(q, sizeof(q), is_dev_query ? "查询" : "调节");
            s_pending_route = route;
            s_pending = true;
            ESP_LOGI(TAG, "route: 无型号词(param='%s') 且无默认 → 反问设备列表: %s",
                     route.param, q);
            return xiaoai_aivs_speak(q);
        }
        target = s_xdevs[dev_idx].id;
        /* 从 route.action + value + param 重构干净指令文本 */
        const char *dev = (dev_idx >= 0) ? s_xdevs[dev_idx].name
                                         : (route.param[0] ? route.param : "");
        switch (route.action) {
            case XIAOAI_ACT_SET_VOLUME:
                /* ★#180: 不许 `value > 0 ? value : 50`——0 是合法真值（静音/关屏）。
                 * NLU extract_int 找不到数字时已回填 def（nlu.c:979 语义表），
                 * route.value 恒有效；三元曾把「调到0」改写成「调到50」。 */
                snprintf(a2a_msg, sizeof(a2a_msg), "把%s的音量调到%d%%",
                         dev[0] ? dev : "手机", route.value);
                break;
            case XIAOAI_ACT_SET_BRIGHTNESS:
                /* 2026-11-05: 亮度与音量同构；不加此 case 会落 default 发原始
                 * ASR 文本（能用但不防误识别，如「把手机的亮度调到五十」）。
                 * ★#180: 同音量，0% 是合法真值（用户手机可真调到0），禁三元兜50 */
                snprintf(a2a_msg, sizeof(a2a_msg), "把%s的亮度调到%d%%",
                         dev[0] ? dev : "手机", route.value);
                break;
            case XIAOAI_ACT_QUERY_BATTERY:
                snprintf(a2a_msg, sizeof(a2a_msg), "查一下%s的电量",
                         dev[0] ? dev : "手机");
                break;
            case XIAOAI_ACT_QUERY_STORAGE:
                snprintf(a2a_msg, sizeof(a2a_msg), "查一下%s的存储空间",
                         dev[0] ? dev : "手机");
                break;
            case XIAOAI_ACT_QUERY_VOLUME:
                snprintf(a2a_msg, sizeof(a2a_msg), "查一下%s的音量",
                         dev[0] ? dev : "手机");
                break;
            case XIAOAI_ACT_QUERY_BRIGHTNESS:
                snprintf(a2a_msg, sizeof(a2a_msg), "查一下%s的亮度",
                         dev[0] ? dev : "手机");
                break;
            case XIAOAI_ACT_QUERY_NOTIFICATIONS:
                snprintf(a2a_msg, sizeof(a2a_msg), "看看%s有什么通知",
                         dev[0] ? dev : "手机");
                break;
            case XIAOAI_ACT_QUERY_WIFI_STATUS:
                snprintf(a2a_msg, sizeof(a2a_msg), "查一下%s的WiFi状态",
                         dev[0] ? dev : "手机");
                break;
            case XIAOAI_ACT_QUERY_BT_STATUS:
                snprintf(a2a_msg, sizeof(a2a_msg), "查一下%s的蓝牙状态",
                         dev[0] ? dev : "手机");
                break;
            /* #174 新查询 + 补齐 #171 有枚举但缺 case 的两项（原先落 default 发原始 ASR） */
            case XIAOAI_ACT_QUERY_RUNNING_APPS:
                snprintf(a2a_msg, sizeof(a2a_msg), "查一下%s正在运行的应用",
                         dev[0] ? dev : "手机");
                break;
            case XIAOAI_ACT_QUERY_ALARM_LIST:
                snprintf(a2a_msg, sizeof(a2a_msg), "查一下%s有哪些闹钟",
                         dev[0] ? dev : "手机");
                break;
            case XIAOAI_ACT_QUERY_DARK_MODE:
                snprintf(a2a_msg, sizeof(a2a_msg), "查一下%s的深色模式状态",
                         dev[0] ? dev : "手机");
                break;
            case XIAOAI_ACT_QUERY_CLIPBOARD:
                snprintf(a2a_msg, sizeof(a2a_msg), "读一下%s的剪贴板",
                         dev[0] ? dev : "手机");
                break;
            case XIAOAI_ACT_QUERY_MEDIA:
                snprintf(a2a_msg, sizeof(a2a_msg), "查一下%s当前播放的是什么歌",
                         dev[0] ? dev : "手机");
                break;
            case XIAOAI_ACT_SET_ALARM:
                snprintf(a2a_msg, sizeof(a2a_msg), "设一个闹钟");
                break;
            case XIAOAI_ACT_SET_COUNTDOWN:
                /* ★#180: def=5 已在 nlu.c:967 extract_int 回填，此处禁三元 */
                snprintf(a2a_msg, sizeof(a2a_msg), "设一个%d分钟倒计时",
                         route.value);
                break;
            case XIAOAI_ACT_TAKE_PHOTO:
                snprintf(a2a_msg, sizeof(a2a_msg), "拍一张照片");
                break;
            case XIAOAI_ACT_SCREENSHOT:
                snprintf(a2a_msg, sizeof(a2a_msg), "截屏");
                break;
            default:
                /* 兜底：用润色后的原始文本（至少修了数字/设备名） */
                snprintf(a2a_msg, sizeof(a2a_msg), "%s", s_asr_text);
                break;
        }
        /* #173: 查询类动作（CLOUD 300-306 + 设备查询 500-511）须等回包解析结果
         * #174: 上界从 ALARM_LIST(508) 扩到 QUERY_MEDIA(511)，否则新查询播「已发送指令」 */
        bool is_query =
            (route.action >= XIAOAI_ACT_QUERY_NOTES && route.action <= XIAOAI_ACT_QUERY_TODO) ||
            (route.action >= XIAOAI_ACT_QUERY_BATTERY && route.action <= XIAOAI_ACT_QUERY_MEDIA);
        ESP_LOGI(TAG, "route: PHONE/CLOUD → A2A sendMsg to %s (query=%d): '%s'",
                 target, is_query, a2a_msg);
        if (is_query) xiaoai_a2a_arm_reply();
        esp_err_t a2a_ret = xiaoai_a2a_send_text(target, a2a_msg);
        if (a2a_ret == ESP_OK) {
            if (!is_query) {
                ESP_LOGI(TAG, "route: A2A sendMsg OK (action ack)");
                return xiaoai_aivs_speak("好的，已发送指令");
            }
            /* 查询类：等手机回包（进度帧→思考→最终答案，整包实测 ~10-14s，#173 提到 20s）
             * #175: DARK_MODE 手机侧 settings darkmode CLI 慢（#174 轮B 20s 无
             * finalState），单独放宽到 30s；其余查询保持 20s。 */
            int wait_ms = (route.action == XIAOAI_ACT_QUERY_DARK_MODE) ? 30000 : 20000;
            ESP_LOGI(TAG, "route: query → wait phone reply (%dms)...", wait_ms);
            const char *rep = xiaoai_a2a_wait_reply(wait_ms);
            if (rep && rep[0]) {
                dump_reply(rep);
                char result[512] = {0};
                if (phone_reply_to_speech(rep, route.action, result, sizeof(result)) && result[0]) {
                    ESP_LOGI(TAG, "route: reply → speak: %s", result);
                    return xiaoai_aivs_speak(result);
                }
                ESP_LOGW(TAG, "route: reply 无可用答案字段");
                return xiaoai_aivs_speak("手机收到了任务，但还没查到结果");
            }
            ESP_LOGW(TAG, "route: query 超时无回包");
            return xiaoai_aivs_speak("手机没有回复我");
        } else {
            ESP_LOGW(TAG, "route: A2A sendMsg fail(%s)", esp_err_to_name(a2a_ret));
            /* #177 回归B：send_text 等 ack 瞬态超时(ESP_ERR_TIMEOUT)曾落进
             * 播「好的」的假成功分支——失败路径绝不播成功文案。
             * 查询轮已 arm，失败须 disarm 防后续 chatMsg 残留捕获（幂等）。 */
            xiaoai_a2a_disarm_reply();
            if (route.domain == XIAOAI_CLOUD) {
                /* CLOUD 发送失败 → 落下面 agent(webpage) 兜底（不 return） */
            } else {
                return xiaoai_aivs_speak("发送失败了，再试一次吧");
            }
        }
    }

    /* ── MEDIA 域 → 音乐播放 → 短答确认 ── */
    if (route.domain == XIAOAI_MEDIA) {
        ESP_LOGI(TAG, "route: MEDIA/music('%s') → ack", route.param);
        return xiaoai_aivs_speak("好的，为你播放");
    }

    /* ── CLOUD 域兜底 → agent（#172: 强制 webpage 快轨，禁 deep-research 阻塞）──
     * 正常路径上面 A2A 已真查手机；这里只兜 A2A 发送失败/解析失败的场景。 */
    if (route.domain == XIAOAI_CLOUD) {
        ESP_LOGI(TAG, "route: CLOUD/query → agent(webpage 快轨兜底)");
        if (agent_api_ask_webpage(s_asr_text, answer, 2048) && answer[0])
            return xiaoai_aivs_speak(answer);
        return xiaoai_aivs_speak("我在呢");
    }

    /* ── CHAT 域 → agent-api（LLM 自然对话主路径）── */
    /* ★HOME 设备指令不裸发 agent（agent 无权限上下文会拒答「无法控制设备」）。
     * 云端 2.5s 未回 toast → 这里直接中性确认，绝不当普通问句丢 agent。 */
    if (route.domain == XIAOAI_HOME) {
        ESP_LOGI(TAG, "route: HOME/ack（不裸发 agent）→ 已帮你处理");
        return xiaoai_aivs_speak("好的，我已经帮你处理了");
    }
    ESP_LOGI(TAG, "route: CHAT/agent (pick_agent)");
    if (agent_api_ask(s_asr_text, answer, 2048) && answer[0]) {
        ESP_LOGI(TAG, "agent-api answer: %.300s", answer);
        return xiaoai_aivs_speak(answer);
    }

    /* ── 末尾唯一 MIoT 兜底：
     * 云端(agent)完全失败时，若为 HOME 设备命令 → 本地 MIoT 试一次（模糊话术）。 */
    if (route.domain == XIAOAI_HOME && nlu_ok) {
        char miot_fb[256] = {0};
        if (xiaoai_miot_try_control(s_asr_text, miot_fb, sizeof(miot_fb))) {
            ESP_LOGI(TAG, "route: MIoT/fallback(last) → %s", miot_fb);
            return xiaoai_aivs_speak(miot_fb);
        }
    }
    return xiaoai_aivs_speak("我在呢");
}

/* ============ init ============ */

esp_err_t xiaoai_aivs_init(void)
{
    /* WSS 惰性连接（首次 speak 时连）为最简。此处预留。 */
    esp_netif_init();
    return ESP_OK;
}