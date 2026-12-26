/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 MYHealer / esp-miplay-1.85c
 *
 * xiaoai_mic.c — PDM 数字麦采集（I2S1 RX → PCM_16 / 16kHz / mono）
 *
 * 硬件：ESP32-S3-Touch-LCD-1.85C 板载 PDM 麦
 *   MIC_WS  = GPIO2  (ws)
 *   MIC_SCK = GPIO15 (bclk)
 *   MIC_SD  = GPIO39 (din)
 *
 * 采集链路（对齐官方 demo，读 I2S 更稳）：
 *   I2S1 RX(std 模式, 16k, 32-bit slot mono RIGHT)
 *     → i2s_channel_read → int32 帧 → >>12 取有效 16bit
 *     → PCM16 mono buffer (PSRAM)
 * 一期只做采集 + 串口打印 RMS，供 M2 验证与后续 M3/M4 复用。
 */
#include "xiaoai_mic.h"
#include "xiaoai_wake.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "driver/i2s_std.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "chime.h"
#include <stdio.h>
#include <math.h>
#include <string.h>

static const char *TAG = "xiaoai_mic";

/* PDM 麦引脚（官方 demo MIC_Speech.h 定义） */
#define MIC_WS_PIN   GPIO_NUM_2
#define MIC_SCK_PIN  GPIO_NUM_15
#define MIC_SD_PIN   GPIO_NUM_39

#define MIC_I2S_NUM  I2S_NUM_1        /* 与现有 I2S0 TX 完全隔离 */
#define MIC_SAMPLE_RATE 16000
#define MIC_BITS        (I2S_DATA_BIT_WIDTH_32BIT)
#define MIC_CHANNELS    1

/* 录音缓冲上限：M2 预留 10s (16000*16bit*1ch = 3200 B/s) */
#define MIC_BUF_MAX_MS   10000
#define MIC_BUF_BYTES    (16000 * 2 * (MIC_BUF_MAX_MS / 1000))  /* 320000 B */

static i2s_chan_handle_t s_rx = NULL;
static int16_t *s_buf = NULL;                 /* PSRAM PCM16 */
static volatile size_t s_len = 0;             /* 已写字节数 */
static volatile bool s_capturing = false;
static volatile bool s_running = false;
static SemaphoreHandle_t s_capture_done;

/* WakeNet 帧累积器：I2S 可能返回不足 512 样本，攒够再喂 */
static int16_t s_wake_accum[512];
static size_t  s_wake_fill = 0;

/* ---- 采集任务 ---- */
static void mic_capture_task(void *arg)
{
    int32_t *tmp = arg;
    size_t frame_bytes = MIC_CHANNELS * (MIC_BITS / 8);   /* 4 B/frame (32bit) */
    size_t chunk = 512 * frame_bytes;                     /* 512 帧/次 */
    size_t read = 0;
    while (s_running) {
        esp_err_t err = i2s_channel_read(s_rx, tmp, chunk, &read, pdMS_TO_TICKS(200));
        if (err != ESP_OK || read == 0) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        size_t n_samples = read / frame_bytes;
        /* 32-bit slot 右移 12 取 16-bit 有效值（增益 >>14→>>12 提升 4 倍） */
        for (size_t i = 0; i < n_samples; ++i) {
            int32_t v = tmp[i] >> 12;
            if (v > 32767) v = 32767;
            else if (v < -32768) v = -32768;
            int16_t s16 = (int16_t)v;
            if (s_capturing && s_len + 2 <= MIC_BUF_BYTES) {
                s_buf[s_len / 2] = s16;
                s_len += 2;
            }
            /* 唤醒帧累积：攒够 512 样本才喂 WakeNet，不丢部分读 */
            if (s_wake_fill < 512) {
                s_wake_accum[s_wake_fill++] = s16;
                if (s_wake_fill == 512) {
                    xiaoai_wake_feed(s_wake_accum, 512);
                    s_wake_fill = 0;
                }
            }
        }
        /* 调试：每 ~10s 打印 RMS（验证麦是否有信号输入）。
         * 降为 LOGD + 拉长周期：1Hz 的 INFO 日志经 115200 UART 同步输出
         * 每次要阻塞数 ms，长期看是纯功耗/CPU 浪费。 */
        {
            static uint32_t s_dbg_cnt = 0;
            if ((++s_dbg_cnt % 300) == 0) {
                double sum = 0;
                size_t ns = n_samples < 512 ? n_samples : 512;
                for (size_t i = 0; i < ns; i++) {
                    int16_t v = (int16_t)(tmp[i] >> 12);
                    sum += (double)v * v;
                }
                double rms = (ns > 0) ? sqrt(sum / ns) : 0;
                ESP_LOGD(TAG, "mic RMS=%.1f samples=%u", rms, (unsigned)n_samples);
            }
        }
        /* 串口打点：每 ~100ms 打印一次 RMS，方便 M2 对麦说话观察 */
        if (s_capturing && (s_len % 6400) == 0) {
            ESP_LOGI(TAG, "rec len=%u (%.2fs)  last_sample[0]=%d",
                     (unsigned)s_len, (double)s_len / 3200.0, (int)tmp[0] >> 12);
        }
    }
    heap_caps_free(tmp);
    xSemaphoreGive(s_capture_done);
    vTaskDeleteWithCaps(xTaskGetCurrentTaskHandle());
}

/* ---- 对外实现 ---- */

esp_err_t xiaoai_mic_init(void)
{
    if (s_running) return ESP_OK;

    s_buf = heap_caps_malloc(MIC_BUF_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_buf) {
        ESP_LOGE(TAG, "PSRAM rec buffer %u fail", (unsigned)MIC_BUF_BYTES);
        return ESP_ERR_NO_MEM;
    }
    int32_t *tmp = heap_caps_malloc(512 * sizeof(*tmp), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_capture_done = xSemaphoreCreateBinary();
    esp_err_t ret = ESP_ERR_NO_MEM;
    if (!tmp || !s_capture_done) goto fail;

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(MIC_I2S_NUM, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ret = i2s_new_channel(&chan_cfg, NULL, &s_rx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel(rx) fail %s", esp_err_to_name(ret));
        goto fail;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MIC_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(MIC_BITS, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = MIC_SCK_PIN,
            .ws   = MIC_WS_PIN,
            .dout = I2S_GPIO_UNUSED,
            .din  = MIC_SD_PIN,
            .invert_flags = { 0 },
        },
    };
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_RIGHT;
    ret = i2s_channel_init_std_mode(s_rx, &std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "i2s init std fail %s", esp_err_to_name(ret));
        goto fail;
    }
    ret = i2s_channel_enable(s_rx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "i2s enable fail %s", esp_err_to_name(ret));
        goto fail;
    }

    s_running = true;
    if (xTaskCreatePinnedToCoreWithCaps(mic_capture_task, "xiaoai_mic", 6 * 1024, tmp,
                                       5, NULL, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_running = false;
        i2s_channel_disable(s_rx);
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }
    ESP_LOGI(TAG, "mic init OK (I2S%d std 16k/32bit RX, PDM HP GPIO2/15/39)", (int)MIC_I2S_NUM);
    return ESP_OK;

fail:
    if (s_rx) {
        i2s_del_channel(s_rx);
        s_rx = NULL;
    }
    if (s_capture_done) {
        vSemaphoreDelete(s_capture_done);
        s_capture_done = NULL;
    }
    heap_caps_free(tmp);
    heap_caps_free(s_buf);
    s_buf = NULL;
    return ret;
}

void xiaoai_mic_start(void)
{
    if (!s_buf) {
        ESP_LOGE(TAG, "mic capture START FAIL: s_buf=NULL");
        return;
    }
    s_len = 0;
    s_capturing = true;
    ESP_LOGI(TAG, "mic capture START buf=%p", s_buf);
}

void xiaoai_mic_stop(void)
{
    s_capturing = false;
    ESP_LOGI(TAG, "mic capture STOP len=%u", (unsigned)s_len);
}

size_t xiaoai_mic_len(void)
{
    return s_len;
}

const int16_t *xiaoai_mic_data(void)
{
    return s_buf;
}

void xiaoai_mic_deinit(void)
{
    if (!s_running) return;
    s_capturing = false;
    s_running = false;
    xSemaphoreTake(s_capture_done, portMAX_DELAY);
    vSemaphoreDelete(s_capture_done);
    s_capture_done = NULL;
    if (s_rx) {
        i2s_channel_disable(s_rx);
        i2s_del_channel(s_rx);
        s_rx = NULL;
    }
    if (s_buf) {
        heap_caps_free(s_buf);
        s_buf = NULL;
    }
    s_len = 0;
    s_wake_fill = 0;
}

esp_err_t xiaoai_mic_selftest(uint32_t ms)
{
    if (!s_buf) {
        ESP_LOGE(TAG, "selftest: mic not init");
        return ESP_ERR_INVALID_STATE;
    }
    /* 兼容 M2 调试：直接在采集线程未受控时重启采集 */
    xiaoai_mic_start();
    vTaskDelay(pdMS_TO_TICKS(ms));
    xiaoai_mic_stop();

    size_t n = s_len / 2;              /* 样本数 */
    const int16_t *p = s_buf;
    double sum = 0;
    int64_t maxv = 0;
    for (size_t i = 0; i < n; ++i) {
        int64_t v = p[i];
        sum += (double)v * (double)v;
        if (v < 0) v = -v;
        if (v > maxv) maxv = v;
    }
    double rms = (n > 0) ? sqrt(sum / n) : 0.0;
    ESP_LOGI(TAG, "selftest: rec=%uB (%.2fs) samples=%u RMS=%.1f PEAK=%lld",
             (unsigned)s_len, (double)s_len / 3200.0, (unsigned)n,
             rms, (long long)maxv);

    /* 端到端验证：录完播一声 tick，喇叭发声可被外部麦克风收到 */
    chime_play_tick();

    /* 落盘 wav（片内 temp，标头 WAV + PCM16）*/
    const char *path = "/tmp/xiaoai_mic_selftest.wav";  /* 无 FS 时报错但不崩 */
    FILE *f = fopen(path, "wb");
    if (f) {
        uint32_t data_len = (uint32_t)s_len;
        char hdr[44];
        memcpy(hdr, "RIFF", 4);
        uint32_t riff = 36 + data_len;
        memcpy(hdr + 4, &riff, 4);
        memcpy(hdr + 8, "WAVE", 4);
        memcpy(hdr + 12, "fmt ", 4);
        uint32_t fmt_sz = 16;
        memcpy(hdr + 16, &fmt_sz, 4);
        uint16_t audio_fmt = 1, channels = 1, bits = 16;
        uint32_t sr = 16000, byte_rate = 16000 * 2 * 1, block_align = 2;
        memcpy(hdr + 20, &audio_fmt, 2); memcpy(hdr + 22, &channels, 2);
        memcpy(hdr + 24, &sr, 4); memcpy(hdr + 28, &byte_rate, 4);
        memcpy(hdr + 32, &block_align, 2); memcpy(hdr + 34, &bits, 2);
        memcpy(hdr + 36, "data", 4);
        memcpy(hdr + 40, &data_len, 4);
        fwrite(hdr, 1, 44, f);
        fwrite(s_buf, 1, s_len, f);
        fclose(f);
        ESP_LOGI(TAG, "selftest wav saved %s", path);
    }
    return ESP_OK;
}
