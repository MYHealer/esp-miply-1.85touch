/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 MYHealer / esp-miplay-1.85c
 *
 * xiaoai_mic.h — PDM 数字麦采集接口。
 *
 * 输出格式：PCM_16 / 16kHz / mono（AIVS 云 ASR 需要的格式）。
 */
#pragma once

#include "esp_err.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t xiaoai_mic_init(void);
void xiaoai_mic_deinit(void);

/* 开始/停止写入录音缓冲（PCM16 mono） */
void xiaoai_mic_start(void);
void xiaoai_mic_stop(void);

/* 已录字节数 / 数据指针 / 录音字节数 */
size_t xiaoai_mic_len(void);
const int16_t *xiaoai_mic_data(void);

/* M2 自检：录制 ms 毫秒，打印时长/RMS/峰值并落 wav（写到的 temp 路径由实现决定）*/
esp_err_t xiaoai_mic_selftest(uint32_t ms);

#ifdef __cplusplus
}
#endif