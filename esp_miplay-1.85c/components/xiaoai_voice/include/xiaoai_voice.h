/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 MYHealer / esp-miplay-1.85c
 *
 * xiaoai_voice.h — 超级小爱 2.0 语音能力（组件外部接口）
 *
 * 一期原型：PDM 麦采集（I2S1 RX）+ 唤醒词（esp-sr WakeNet 后续 M3）+ 录音。
 * 本文档是组件对上层的薄接口。
 */
#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化超级小爱语音。
 *
 * @param use_wake 是否启用唤醒词（M3 起为 true）
 * @return esp_err_t
 */
esp_err_t xiaoai_voice_init(bool use_wake);

/**
 * @brief 启动录音（麦克风采集到内部/PSRAM 缓冲）。
 *
 * @param max_ms 最长录音毫秒数（>0）
 * @return esp_err_t
 */
esp_err_t xiaoai_voice_start_recording(uint32_t max_ms);

/**
 * @brief 停止录音，返回已录字节数。
 * @return 已录 PCM 字节数（0 表示未录/失败）
 */
size_t xiaoai_voice_stop_recording(void);

/**
 * @brief 获取已录音数据指针（PCM_16 / 16k / mono）。
 * @return PCM 缓冲首地址；未录时 NULL
 */
const int16_t *xiaoai_voice_recording_data(void);

/**
 * @brief 当前录音字节数（未停止也可调）。
 */
size_t xiaoai_voice_recording_len(void);

/**
 * @brief 唤醒回调：唤醒词被检测到时调用。
 *        由 xiaoai_voice.c 内部触发上层（播「诶」+ 开录音）。
 * 一期：上层通过 xiaoai_voice_start_recording 或自定义注册挂上。
 */
typedef void (*xiaoai_wake_cb_t)(void *arg);
void xiaoai_voice_set_wake_cb(xiaoai_wake_cb_t cb, void *arg);

/**
 * @brief M2 自检：录制 ms 毫秒，打印时长/RMS/峰值（可听麦）。
 */
esp_err_t xiaoai_voice_selftest(uint32_t ms);

/**
 * @brief 启动串口命令任务（读 stdin UART 命令，支持:
 *   xiaoai rec <sec>  — 录 sec 秒并打印 RMS/PEAK
 *   xiaoai tick       — 播一声 tick 提示音
 *   xiaoai both <sec> — 先录 sec 秒统计，再播 tick
 *   xiaoai help       — 帮助
 * 用于 PC 驱动的双向对话闭环。
 */
esp_err_t xiaoai_voice_cmd_init(void);

/**
 * @brief 启动自动对话闭环任务（无 stdin 依赖）。
 * 每 10s 周期：录音 3s(PDM 麦 RMS) → 播 tick。
 * PC 侧并行录麦 12s 分析 0-3s RMS(电脑→音箱) + ~3s tick 峰(音箱→电脑)。
 */
esp_err_t xiaoai_voice_autodialog_start(void);

/**
 * @brief 启动独立云对话循环：录 6s → AIVS(ASR+对话+TTS) → 喇叭播回复 → 间隔。
 * 音箱自己连云跑小爱，电脑关了照常对话。开发期用电脑扬声器下指令、电脑麦验收。
 */
esp_err_t xiaoai_voice_cloud_start(void);

#ifdef __cplusplus
}
#endif