/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 MYHealer / esp-miplay-1.85c
 *
 * xiaoai_tts_udp.c — 局域网 UDP 直播 PCM 播放（音箱说出有内容的句子）。
 *
 * 链路：PC 生成 TTS 音频 → ffmpeg 转 48k/stereo/16bit s16le → UDP 发到本机端口
 *   → 本组件收 UDP → audio_out_write() 直写现有 I2S → PCM5101A → 喇叭。
 *
 * 帧格式（UDP payload）：
 *   [4B BE length][s16le PCM 数据 length 字节]
 *  I2S 期望 48k / 2ch / 16bit（与 audio_out 默认一致）。
 *
 * 一期：无握手，UDP unicast 指向音箱 IP；播完空 200ms 静音收尾。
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

static const char *TAG = "xiaoai_udp";

#define UDP_PORT  12345
#define UDP_BUF   16000  /* 单块上限（16k 样本=~166ms@48k/2ch）*/
#define SILENCE_TAIL_MS 120

static volatile bool s_running = false;

static void udp_task(void *arg)
{
    (void)arg;
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        ESP_LOGE(TAG, "socket fail");
        vTaskDelete(NULL);
        return;
    }
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(UDP_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "bind %d fail", UDP_PORT);
        close(fd);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "UDP PCM player listening port %d (48k stereo s16)", UDP_PORT);

    uint8_t buf[UDP_BUF];
    struct sockaddr_in from;
    socklen_t fromlen = sizeof(from);
    int64_t last_frame_us = 0;
    uint32_t block_idx = 0;
    uint32_t total_bytes = 0;

    while (s_running) {
        int n = recvfrom(fd, buf, sizeof(buf), 0,
                         (struct sockaddr *)&from, &fromlen);
        if (n < 0) {
            if (errno == EWOULDBLOCK || errno == EAGAIN) {
                /* 空闲超时兜底：静音超门槛则播静音断开 */
                if (last_frame_us && (esp_timer_get_time() - last_frame_us) > 1000000) {
                    ESP_LOGI(TAG, "idle >1s, silence tail (rcvd %u blk %uB)",
                             block_idx, total_bytes);
                    last_frame_us = 0;
                }
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
            ESP_LOGW(TAG, "recv err %d", errno);
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (n < 5) continue;  /* 太短 */
        uint32_t len_be = (uint32_t)buf[0] << 24 | (uint32_t)buf[1] << 16 |
                          (uint32_t)buf[2] << 8 | (uint32_t)buf[3];
        int32_t plen = (int32_t)len_be;
        if (plen <= 0 || plen > (int32_t)(UDP_BUF - 4)) {
            ESP_LOGW(TAG, "bad len %d", plen);
            continue;
        }
        size_t written = 0;
        esp_err_t err = audio_out_write(buf + 4, (size_t)plen, &written, pdMS_TO_TICKS(200));
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "audio write fail %d", err);
        } else {
            block_idx++;
            total_bytes += plen;
            /* 每 20 块打一次进度（证明在收流/在播） */
            if ((block_idx % 20) == 0) {
                ESP_LOGI(TAG, "rcvd %u blk (%uB) last=%dW/%dB",
                         block_idx, total_bytes, (int)written, (int)plen);
            }
        }
        last_frame_us = esp_timer_get_time();
    }
    close(fd);
    vTaskDelete(NULL);
}

esp_err_t xiaoai_tts_udp_init(void)
{
    if (s_running) return ESP_OK;
    s_running = true;
    int ok = xTaskCreatePinnedToCoreWithCaps(udp_task, "xiaoai_udp", 8 * 1024, NULL, 6, NULL, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        s_running = false;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "udp tts player up");
    return ESP_OK;
}