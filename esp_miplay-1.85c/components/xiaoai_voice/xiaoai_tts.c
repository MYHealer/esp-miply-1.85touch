/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 MYHealer / esp-miplay-1.85c
 *
 * xiaoai_tts.c — TTS 音频流式播放（HTTP GET → MP3 解码 → I2S）。
 *
 * 参考本项目 DLNA/GMF 流式播放精神（io_http→解码→I2S）：
 *   esp_http_client 分块 GET Speak.url(MP3)
 *     → esp_mp3_dec_decode 逐步解码
 *     → audio_out_write 输出到 I2S → PCM5101A
 *  边下边解边播，不一次全缓冲。
 */
#include "xiaoai_tts.h"
#include "board.h"
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_mp3_dec.h"
#include "esp_audio_dec.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

static const char *TAG = "xiaoai_tts";

#define PCM_BUF    4096     /* 解码 PCM 缓冲 */

/* ── 打断（barge-in）控制 ── */
static volatile bool s_abort = false;

void xiaoai_tts_abort(void)
{
    s_abort = true;
}

bool xiaoai_tts_aborted(void)
{
    return s_abort;
}

void xiaoai_tts_clear_abort(void)
{
    s_abort = false;
}

typedef struct {
    esp_http_client_handle_t client;
    void                     *dec;   /* esp_mp3_dec_handle (opaque) */
    esp_audio_dec_info_t     info;
    bool                     info_set;
    bool                     done;
} play_ctx_t;

/* 前向声明 */
static esp_err_t http_event_handler(esp_http_client_event_t *evt);
static esp_err_t handle_http_data(play_ctx_t *ctx, esp_http_client_event_t *evt);

/* 从 PCM buffer 取第 i 个 int16 sample */
static inline int16_t s16_at(uint8_t *buf, int i)
{
    return (int16_t)(buf[i*2] | (buf[i*2+1] << 8));
}

esp_err_t xiaoai_tts_play_url(const char *url)
{
    if (!url) return ESP_ERR_INVALID_ARG;

    esp_audio_dec_handle_t dec_ = NULL;
    esp_audio_err_t dret = esp_mp3_dec_open(NULL, 0, (void **)&dec_);
    if (dret != ESP_AUDIO_ERR_OK || !dec_) {
        ESP_LOGE(TAG, "mp3 open fail %d", dret);
        return ESP_FAIL;
    }
    void *dec = dec_;

    play_ctx_t ctx = {
        .client = NULL, .dec = dec,
        .info = {0}, .info_set = false, .done = false,
    };

    esp_http_client_config_t cfg = {
        .url = url,
        .event_handler = http_event_handler,
        .user_data = &ctx,
        .timeout_ms = 10000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGE(TAG, "http client init fail");
        esp_mp3_dec_close(dec);
        return ESP_FAIL;
    }
    ctx.client = client;

    /* 分块 GET：事件回调里有每次数据 → 解码 → 播放 */
    esp_err_t err = esp_http_client_perform(client);

    esp_http_client_cleanup(client);
    esp_mp3_dec_close(dec);

    if (err == ESP_OK && ctx.done) {
        ESP_LOGI(TAG, "TTS stream play done");
        return ESP_OK;
    }
    ESP_LOGE(TAG, "TTS play fail err=%s done=%d", esp_err_to_name(err), (int)ctx.done);
    return (err != ESP_OK) ? err : ESP_ERR_INVALID_STATE;
}

/* 统一 HTTP 事件入口 */
static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    play_ctx_t *ctx = (play_ctx_t *)evt->user_data;
    if (!ctx) return ESP_OK;
    switch (evt->event_id) {
    case HTTP_EVENT_ON_DATA:
        return handle_http_data(ctx, evt);
    case HTTP_EVENT_ON_FINISH:
        ESP_LOGI(TAG, "HTTP GET finish (data completed)");
        ctx->done = true;
        return ESP_OK;
    default:
        return ESP_OK;
    }
}

/* 流式：每块 HTTP 数据 → MP3 逐步解码 → audio_out_write */
static esp_err_t handle_http_data(play_ctx_t *ctx, esp_http_client_event_t *evt)
{
    if (evt->data_len <= 0 || !evt->data) return ESP_OK;

    uint8_t *raw_ptr = (uint8_t *)evt->data;
    uint32_t raw_len = (uint32_t)evt->data_len;
    /* 大缓冲放 static(PSRAM)，避免任务栈溢出 */
    static uint8_t out[PCM_BUF];
    while (raw_len > 0) {
        if (s_abort) return ESP_OK;  /* barge-in 打断 */
        esp_audio_dec_in_raw_t raw = {
            .buffer = raw_ptr, .len = raw_len, .consumed = 0,
        };
        esp_audio_dec_out_frame_t frame = {
            .buffer = out, .len = sizeof(out), .needed_size = 0, .decoded_size = 0,
        };
        esp_audio_err_t ret = esp_mp3_dec_decode(ctx->dec, &raw, &frame, &ctx->info);
        if (ret != ESP_AUDIO_ERR_OK && ret != ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            ESP_LOGW(TAG, "mp3 dec ret=%d consumed=%lu", ret, (unsigned long)raw.consumed);
            break;
        }
        /* 首帧后应用解码采样率/通道到 I2S */
        if (!ctx->info_set && frame.decoded_size > 0) {
            ctx->info_set = true;
            ESP_LOGI(TAG, "mp3 info: rate=%lu ch=%lu bits=%lu",
                     (unsigned long)ctx->info.sample_rate,
                     (unsigned long)ctx->info.channel,
                     (unsigned long)ctx->info.bits_per_sample);
            /* mono 源会被扩成 stereo 写入 → I2S 必须设 ch=2，否则每样本只读 2B 导致位深/音色错乱 */
            audio_out_set_clk(NULL, (int)ctx->info.sample_rate, 2, 16);
        }
        if (frame.decoded_size > 0) {
            /* mono → stereo 双写扩展 */
            size_t out_bytes = frame.decoded_size;
            if (ctx->info.channel == 1) {
                int n = frame.decoded_size / 2;   /* 16-bit mono 样本数 */
                for (int i = n - 1; i >= 0; i--) {
                    int16_t v = s16_at(out, i);
                    out[i*4+0] = (uint8_t)(v & 0xFF);
                    out[i*4+1] = (uint8_t)((v >> 8) & 0xFF);
                    out[i*4+2] = (uint8_t)(v & 0xFF);
                    out[i*4+3] = (uint8_t)((v >> 8) & 0xFF);
                }
                out_bytes = (size_t)n * 4;
            }
            size_t written = 0;
            esp_err_t werr = audio_out_write(out, out_bytes, &written, pdMS_TO_TICKS(200));
            if (werr != ESP_OK) {
                ESP_LOGW(TAG, "audio_out_write fail %d", werr);
                break;
            }
        }
        raw_ptr += raw.consumed;
        raw_len -= raw.consumed;
        if (raw.consumed == 0) break;  /* 防死循环 */
    }
    return ESP_OK;
}

/* ============ 内存 MP3 播放（AIVS 流式 PT_AUDIO 帧）============ */

esp_err_t xiaoai_tts_play_mp3(const uint8_t *data, size_t len)
{
    if (!data || len == 0) return ESP_ERR_INVALID_ARG;

    esp_audio_dec_handle_t dec_ = NULL;
    esp_audio_err_t dret = esp_mp3_dec_open(NULL, 0, (void **)&dec_);
    if (dret != ESP_AUDIO_ERR_OK || !dec_) {
        ESP_LOGE(TAG, "mp3 open fail %d", dret);
        return ESP_FAIL;
    }

    static uint8_t out[PCM_BUF];
    esp_audio_dec_info_t info = {0};
    bool info_set = false;
    size_t consumed_total = 0;

    while (consumed_total < len) {
        if (s_abort) break;  /* barge-in 打断 */
        esp_audio_dec_in_raw_t raw = {
            .buffer = (uint8_t *)data + consumed_total,
            .len = (uint32_t)(len - consumed_total),
            .consumed = 0,
        };
        esp_audio_dec_out_frame_t frame = {
            .buffer = out, .len = sizeof(out), .needed_size = 0, .decoded_size = 0,
        };
        esp_audio_err_t ret = esp_mp3_dec_decode(dec_, &raw, &frame, &info);
        if (ret != ESP_AUDIO_ERR_OK && ret != ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            ESP_LOGW(TAG, "mp3 dec ret=%d consumed=%lu", ret, (unsigned long)raw.consumed);
            if (raw.consumed == 0) break;
        }
        if (!info_set && frame.decoded_size > 0) {
            info_set = true;
            ESP_LOGI(TAG, "mp3 info: rate=%lu ch=%lu bits=%lu",
                     (unsigned long)info.sample_rate,
                     (unsigned long)info.channel,
                     (unsigned long)info.bits_per_sample);
            /* mono 源会被扩成 stereo 写入 → I2S 必须设 ch=2 */
            audio_out_set_clk(NULL, (int)info.sample_rate, 2, 16);
        }
        if (frame.decoded_size > 0) {
            /* mono → stereo 双写扩展 */
            size_t out_bytes = frame.decoded_size;
            if (info.channel == 1) {
                int n = frame.decoded_size / 2;
                for (int i = n - 1; i >= 0; i--) {
                    int16_t v = s16_at(out, i);
                    out[i*4+0] = (uint8_t)(v & 0xFF);
                    out[i*4+1] = (uint8_t)((v >> 8) & 0xFF);
                    out[i*4+2] = (uint8_t)(v & 0xFF);
                    out[i*4+3] = (uint8_t)((v >> 8) & 0xFF);
                }
                out_bytes = (size_t)n * 4;
            }
            size_t written = 0;
            esp_err_t werr = audio_out_write(out, out_bytes, &written, pdMS_TO_TICKS(200));
            if (werr != ESP_OK) {
                ESP_LOGW(TAG, "audio_out_write fail %d", werr);
                break;
            }
        }
        consumed_total += raw.consumed;
        if (raw.consumed == 0) break;
    }

    esp_mp3_dec_close(dec_);

    ESP_LOGI(TAG, "mp3 play done (%u bytes consumed)", (unsigned)consumed_total);
    return ESP_OK;
}