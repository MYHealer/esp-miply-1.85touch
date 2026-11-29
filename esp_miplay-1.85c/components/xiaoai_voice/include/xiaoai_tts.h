/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 MYHealer / esp-miplay-1.85c
 *
 * xiaoai_tts.h — TTS 音频拉取/解码/流式播放。
 *
 * 流式播放参考本项目 DLNA/GMF（io_http→解码→I2S）——不一次全缓冲，
 * esp_http_client 分块 GET → esp_mp3_decoder 逐块解码 → audio_out_write 输出。
 */
#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 播放一段 TTS 音频 URL（MP3，**流式**：边下边解边播）。
 * @param url HTTPS MP3 直链（Speak.url）
 */
esp_err_t xiaoai_tts_play_url(const char *url);

/**
 * @brief 播放内存中的 MP3 数据（AIVS 流式 PT_AUDIO 帧累积）。
 * @param data MP3 字节流
 * @param len  数据长度
 */
esp_err_t xiaoai_tts_play_mp3(const uint8_t *data, size_t len);

/** 请求打断当前 TTS 播放（barge-in）：置位 abort 标志，播放循环逐帧检查后退出 */
void xiaoai_tts_abort(void);

/** 查询 abort 标志是否置位 */
bool xiaoai_tts_aborted(void);

/** 清除 abort 标志（每次新播放前调用） */
void xiaoai_tts_clear_abort(void);

#ifdef __cplusplus
}
#endif