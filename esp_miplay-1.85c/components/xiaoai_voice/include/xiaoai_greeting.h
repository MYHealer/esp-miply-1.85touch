/*
 * xiaoai_greeting.h — 唤醒应答语音（「唉」/「我在」随机）
 * 优先用 AIVS TTS 预缓存 PCM（自然女声，与回答音色一致），
 * 兜底用本地 formant 合成（机械声，但零延迟零依赖）。
 */
#pragma once
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 预合成问候语音到 PSRAM（init 时调用一次，formant 版） */
esp_err_t xiaoai_greeting_init(void);

/**
 * @brief 用 AIVS TTS 预缓存「唉」/「我在」PCM 到 PSRAM（WiFi 就绪后调用）。
 *        成功后 xiaoai_greeting_play() 会优先用 AIVS 音色。
 *        阻塞 5-15s（两次云端合成），只在开机时调用一次。
 */
esp_err_t xiaoai_greeting_precache_aivs(void);

/** 随机播放「唉」或「我在」（阻塞到播完） */
void xiaoai_greeting_play(void);

/** 最长问候时长 ms（供 VAD_SKIP_MS 参考） */
int xiaoai_greeting_duration_ms(void);

#ifdef __cplusplus
}
#endif
