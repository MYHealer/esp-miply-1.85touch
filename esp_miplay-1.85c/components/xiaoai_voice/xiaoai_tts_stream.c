/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 MYHealer / esp-miplay-1.85c
 *
 * xiaoai_tts_stream.c — 局域网 TCP 直播 PCM 播放（音箱独立发声，音频来自小爱云 TTS）。
 *
 * 链路：PC 用小爱云 AIVS TTS 合成语音 → ffmpeg 转 48k/stereo/16bit s16le
 *   → TCP 连音箱 12345 → 连续送 PCM 流
 *   → 本组件 accept → recv → audio_out_write() 直写现有 I2S → PCM5101A → 喇叭。
 *
 * I2S 期望 48k / 2ch / 16bit（audio_out 默认）。
 * TCP 比 UDP 可靠；播完 PC 关闭连接，音箱 loop 回到 accept 等下一句。
 */
#include "board.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#include <stdlib.h>

static const char *TAG = "xiaoai_tcp";

#define TCP_PORT  12345
#define TCP_BUF   8192  /* 每块读 8KB =~42ms@48k/stereo */

static volatile bool s_running = false;

static void tcp_task(void *arg)
{
    (void)arg;
    int ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls < 0) {
        ESP_LOGE(TAG, "socket fail");
        vTaskDelete(NULL);
        return;
    }
    int opt = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(TCP_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(ls, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "bind %d fail", TCP_PORT);
        close(ls);
        vTaskDelete(NULL);
        return;
    }
    listen(ls, 1);
    ESP_LOGI(TAG, "TCP PCM player listening port %d (48k stereo s16)",
             TCP_PORT);

    uint8_t *buf = malloc(TCP_BUF);
    if (!buf) {
        ESP_LOGE(TAG, "malloc fail");
        close(ls);
        vTaskDelete(NULL);
        return;
    }

    while (s_running) {
        int cs = accept(ls, NULL, NULL);
        if (cs < 0) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        /* 立即清掉上一次的发送缓冲，避免 PC 端写入阻塞/粘连 。
         * SO_RCVTIMEO 超时断开闲置连接。 */
        struct timeval tv = { .tv_sec = 15, .tv_usec = 0 };
        setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ESP_LOGI(TAG, "TCP client connected, streaming PCM...");

        uint32_t tot = 0;
        while (s_running) {
            int n = recv(cs, buf, TCP_BUF, 0);
            if (n <= 0) break;   /* 断开/超时 */
            size_t written = 0;
            esp_err_t err = audio_out_write(buf, (size_t)n, &written,
                                            pdMS_TO_TICKS(200));
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "audio write fail %d", err);
            } else {
                tot += (uint32_t)written;
                /* 每 ~256KB 打一次进度 */
                if ((tot / 262144) > ((tot - written) / 262144))
                    ESP_LOGI(TAG, "streamed %u KB", tot / 1024);
            }
        }
        close(cs);
        ESP_LOGI(TAG, "TCP stream closed (rcvd %u B)", tot);
    }
    close(ls);
    free(buf);
    vTaskDelete(NULL);
}

esp_err_t xiaoai_tts_stream_init(void)
{
    if (s_running) return ESP_OK;
    s_running = true;
    int ok = xTaskCreatePinnedToCoreWithCaps(tcp_task, "xiaoai_tcp", 8 * 1024,
                                     NULL, 6, NULL, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        s_running = false;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "tcp tts player up");
    return ESP_OK;
}