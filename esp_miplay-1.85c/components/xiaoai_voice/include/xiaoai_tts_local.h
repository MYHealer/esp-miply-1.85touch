/*
 * xiaoai_tts_local.h — esp-tts 本地中文语音合成（零网络依赖）
 *
 * 用 esp-tts (esp_tts_chinese + voice_xiaole) 在设备端合成 PCM，
 * 直接 audio_out_write → I2S → 喇叭。不走 AIVS 云、不超时。
 */
#pragma once

#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 初始化本地 TTS 引擎（惰性：首次 speak 时自动调用也可） */
esp_err_t xiaoai_tts_local_init(void);

/**
 * @brief 本地合成并播放中文文本。
 * @param text 中文文本（UTF-8）
 * @return ESP_OK 播完；ESP_FAIL 合成/播放失败
 */
esp_err_t xiaoai_tts_local_speak(const char *text);

/** 是否正在播放 */
bool xiaoai_tts_local_busy(void);

/** 打断当前播放（barge-in） */
void xiaoai_tts_local_abort(void);

#ifdef __cplusplus
}
#endif
