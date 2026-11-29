/*
 * xiaoai_wake.h — esp-sr WakeNet 唤醒词检测接口
 */
#ifndef _XIAOAI_WAKE_H_
#define _XIAOAI_WAKE_H_

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 初始化 WakeNet（从 srmodel 分区加载「小爱同学」模型） */
esp_err_t xiaoai_wake_init(void);

/** 由 mic_capture_task 每帧喂 PCM（512 int16 samples @ 16kHz mono） */
void xiaoai_wake_feed(const int16_t *pcm, size_t n_samples);

/** 启用/停用唤醒检测（录音时停用避免误触） */
void xiaoai_wake_set_active(bool active);

/** 等待唤醒词检测（阻塞），返回 true = 检测到唤醒 */
bool xiaoai_wake_wait(uint32_t timeout_ms);

/** 非阻塞查询唤醒信号（barge-in 用）：true=有唤醒（信号已消费） */
bool xiaoai_wake_poll(void);

/** 手动注入唤醒信号（barge-in 后还信号给 cloud_task） */
void xiaoai_wake_signal(void);

#ifdef __cplusplus
}
#endif

#endif /* _XIAOAI_WAKE_H_ */
