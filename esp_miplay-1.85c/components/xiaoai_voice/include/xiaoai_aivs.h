/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 MYHealer / esp-miplay-1.85c
 *
 * xiaoai_aivs.h — AIVS 云语音协议客户端（小爱 ASR/TTS 云通道）。
 *
 * 链路（音箱独立跑小爱）：
 *   PDM 麦 → xiaoai_mic (PCM16) → xiaoai_aivs (WSS 上行 Recognize)
 *     → 云 ASR + NLP + TTS 自动全链 → 收 Speak.url
 *     → HTTP GET url → MP3 → esp_mp3_dec → audio_out_write → 喇叭
 *
 * 协议要点（逆向自 2026-10-05 资料，已在 PC 实弹验证）：
 *   - WSS wss://speech.xiaomixiaoai.com/speech/v1.0/longaccess
 *   - Authorization: AO-TOKEN-V1 dev_app_id:...,access_token:<V3_>
 *   - WS 二进制帧 = protobuf Packet: field1=1 音频 / 2 文本(gzip(JSON))
 *   - 上行必发 Settings.GlobalConfig
 *   - ASR: SpeechRecognizer.Recognize + PCM 分片 + RecognizeStreamFinished
 *   - 下行: RecognizeResult / Nlp.* / SpeechSynthesizer.Speak(url) / FinishSpeakStream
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
 * @brief 初始化 AIVS 云（连接 WSS、鉴权、就绪）。
 * @return ESP_OK 成功
 */
esp_err_t xiaoai_aivs_init(void);

/**
 * @brief 更新 AIVS 鉴权 token（扫码登录后由内部 RAM 栈任务调用）。
 *        发布版无编译期回退：NULL/空串表示清空，清空后 AIVS 拒绝连接。
 */
void xiaoai_aivs_set_token(const char *token);

/**
 * @brief 更新 miclaw/agent-api 凭据（扫码登录后由内部 RAM 栈任务调用）。
 *        发布版无编译期回退：任一为空则 agent_http 拒绝发请求。
 * @param service_token miclaw serviceToken
 * @param c_user_id     miclaw cUserId
 */
void xiaoai_aivs_set_agent_credentials(const char *service_token, const char *c_user_id);

/**
 * @brief 凭据变更（扫码登录 / 换账号）后重置动态设备表与 NLU 别名。
 *        下次指令会重新走 A2A 设备发现，避免沿用上一个账号的手机列表。
 */
void xiaoai_aivs_reset_devices(void);

/**
 * @brief 播放一句 TTS（云合成 -> Speak.url -> HTTP GET -> MP3 -> I2S）。
 *        阻塞直到播完或失败。
 * @param text 要合成的文本
 */
esp_err_t xiaoai_aivs_speak(const char *text);

/**
 * @brief 合成 TTS 但把解码 PCM 写入缓冲而非播放（用于预缓存问候语）。
 *        输出格式：stereo 16bit，采样率跟随 TTS 源（通常 16kHz）。
 * @param text      要合成的文本
 * @param pcm_buf   输出 PCM 缓冲（调用者分配）
 * @param max_bytes 缓冲最大字节数
 * @param out_bytes [out] 实际写入字节数
 */
esp_err_t xiaoai_aivs_speak_capture(const char *text, void *pcm_buf,
                                    size_t max_bytes, size_t *out_bytes);

/**
 * @brief 将一段 PCM16 (16k/16bit/mono) 送云做一轮 "ASR+对话+TTS"，
 *        音箱自动收到语音回复并播放（阻塞到播完）。
 * @param pcm  PCM16 mono 数据
 * @param bytes 字节数
 */
esp_err_t xiaoai_aivs_recognize_and_speak(const int16_t *pcm, size_t bytes);

/**
 * @brief ★多轮对话：云端 ExpectSpeech 后返回 true（跳过唤醒词等追问）
 */
bool xiaoai_aivs_expect_speech(void);

/**
 * @brief 用文本走 AIVS NLP 全链路（ASR 文本 → NLP → TTS），
 *        用于智能家居意图归一化后重查（如「打开灯」→「打开台灯」）。
 * @param text 归一化后的查询文本
 */
esp_err_t xiaoai_aivs_recognize_and_speak_text(const char *text);

#ifdef __cplusplus
}
#endif