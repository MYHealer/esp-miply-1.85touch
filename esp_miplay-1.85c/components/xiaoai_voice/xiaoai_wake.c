/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 MYHealer / esp-miplay-1.85c
 *
 * xiaoai_wake.c — esp-sr WakeNet 唤醒词检测（「小爱同学」）。
 *
 * 架构：mic_capture_task 每收一帧 512 样本就调 xiaoai_wake_feed()。
 *       WakeNet 检测到唤醒词 → xSemaphoreGive(s_wake_sem)。
 *       cloud_task 用 xiaoai_wake_wait() 等唤醒。
 */
#include "xiaoai_wake.h"
#include "esp_log.h"
#include "esp_wn_iface.h"
#include "esp_wn_models.h"
#include "model_path.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>

static const char *TAG = "xiaoai_wake";

static const esp_wn_iface_t *s_wn = NULL;
static model_iface_data_t *s_model = NULL;
static SemaphoreHandle_t s_wake_sem = NULL;
static volatile bool s_active = false;

esp_err_t xiaoai_wake_init(void)
{
    if (s_model) return ESP_OK;  /* 已初始化 */

    s_wake_sem = xSemaphoreCreateBinary();
    if (!s_wake_sem) return ESP_ERR_NO_MEM;

    /* 从 model 分区加载模型（分区表: model, data, undefined, 0x820000, 1M） */
    srmodel_list_t *models = esp_srmodel_init("model");
    if (!models) {
        ESP_LOGE(TAG, "srmodel_init fail (partition 'model' not found)");
        return ESP_ERR_NOT_FOUND;
    }

    /* 找「小爱同学」唤醒模型（关键字前缀 wn + xiaoaitongxue） */
    char *name = esp_srmodel_filter(models, "wn", "xiaoaitongxue");
    if (!name) {
        name = esp_srmodel_filter(models, "wn", NULL);  /* 备选：任意 wakenet */
    }
    if (!name) {
        ESP_LOGE(TAG, "no wakenet model found");
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "found model: %s", name);

    s_wn = esp_wn_handle_from_name(name);
    if (!s_wn) {
        ESP_LOGE(TAG, "wn handle fail for %s", name);
        return ESP_FAIL;
    }

    s_model = s_wn->create(name, DET_MODE_90);  /* 90 = 最灵敏模式 */
    if (!s_model) {
        ESP_LOGE(TAG, "wn create fail");
        return ESP_FAIL;
    }

    int chunk = s_wn->get_samp_chunksize(s_model);
    int rate = s_wn->get_samp_rate(s_model);
    ESP_LOGI(TAG, "WakeNet ready: %s (chunk=%d samples, rate=%d Hz)",
             name, chunk, rate);
    return ESP_OK;
}

/* 由 mic_capture_task 每帧调用（512 int16 samples） */
void xiaoai_wake_feed(const int16_t *pcm, size_t n_samples)
{
    if (!s_active || !s_wn || !s_model || !pcm) return;

    /* WakeNet 要求正好 chunksize 个样本 */
    int chunk = s_wn->get_samp_chunksize(s_model);
    if ((int)n_samples != chunk) return;

    wakenet_state_t r = s_wn->detect(s_model, (int16_t *)pcm);
    if (r == WAKENET_DETECTED) {
        const char *word = s_wn->get_word_name(s_model, 1);
        ESP_LOGI(TAG, "WAKEWORD DETECTED: %s", word ? word : "?");
        if (s_wake_sem) xSemaphoreGive(s_wake_sem);
    }
}

void xiaoai_wake_set_active(bool active)
{
    s_active = active;
    if (!active && s_wake_sem) {
        /* 清空残留信号 */
        xSemaphoreTake(s_wake_sem, 0);
    }
}

bool xiaoai_wake_wait(uint32_t timeout_ms)
{
    if (!s_wake_sem) {
        /* 防忙循环：sem 未初始化时按超时等待，语义等同无唤醒 */
        vTaskDelay(pdMS_TO_TICKS(timeout_ms));
        return false;
    }
    return xSemaphoreTake(s_wake_sem, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

bool xiaoai_wake_poll(void)
{
    if (!s_wake_sem) return false;
    return xSemaphoreTake(s_wake_sem, 0) == pdTRUE;
}

void xiaoai_wake_signal(void)
{
    if (s_wake_sem) xSemaphoreGive(s_wake_sem);
}
