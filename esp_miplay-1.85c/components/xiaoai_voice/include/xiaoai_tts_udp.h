/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 MYHealer / esp-miplay-1.85c
 *
 * xiaoai_tts_udp.h — 局域网 UDP 直播 PCM 播放（音箱说出内容）。
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t xiaoai_tts_udp_init(void);

#ifdef __cplusplus
}
#endif