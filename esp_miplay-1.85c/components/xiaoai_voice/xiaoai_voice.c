/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 MYHealer / esp-miplay-1.85c
 *
 * xiaoai_voice.c — 超级小爱 2.0 语音能力（状态机 + 组件装配）。
 *
 * 一期（M2）：
 *   xiaoai_voice_init(false)  → 只初始化 PDM 麦采集，供 main 自检与调试。
 *   xiaoai_voice_start_recording / stop_recording → 控制采集缓冲。
 *
 * M3 起：传入 use_wake=true 会再拉起 esp-sr WakeNet 唤醒 → 检测到「小爱同学」
 *   触发唤醒回调 → 上层播「诶」(chime) + 自动开录音。
 */
#include "xiaoai_voice.h"
#include "xiaoai_mic.h"
#include "xiaoai_aivs.h"
#include "xiaoai_wake.h"
#include "xiaoai_tts.h"
#include "xiaoai_a2a.h"
#include "tft_display.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "chime.h"
#include "xiaoai_greeting.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <math.h>

static const char *TAG = "xiaoai_voice";

static xiaoai_wake_cb_t s_wake_cb = NULL;
static void *s_wake_arg = NULL;
static bool s_wake_enabled = false;

/* ── barge-in（TTS 播放中唤醒打断）── */
static volatile bool s_tts_playing = false;
static volatile bool s_barge_in = false;
#define BARGE_IN_GRACE_MS  800   /* TTS 起播宽限期：忽略回声误触发 */

esp_err_t xiaoai_voice_init(bool use_wake)
{
    esp_err_t ret = xiaoai_mic_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "mic init fail %s", esp_err_to_name(ret));
        return ret;
    }
    s_wake_enabled = use_wake;
    ESP_LOGI(TAG, "xiaoai_voice init OK (wake=%d)", (int)use_wake);
    /* 预合成唤醒问候语（「唉」/「我在」） */
    xiaoai_greeting_init();
    if (s_wake_enabled) {
        ret = xiaoai_wake_init();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "wake init fail %s", esp_err_to_name(ret));
            xiaoai_mic_deinit();
            return ret;
        }
        xiaoai_wake_set_active(true);
        ESP_LOGI(TAG, "WakeNet active — say 小爱同学 to start");
    }
    return ESP_OK;
}

esp_err_t xiaoai_voice_start_recording(uint32_t max_ms)
{
    (void)max_ms;
    xiaoai_mic_start();
    return ESP_OK;
}

size_t xiaoai_voice_stop_recording(void)
{
    xiaoai_mic_stop();
    return xiaoai_mic_len();
}

const int16_t *xiaoai_voice_recording_data(void)
{
    return xiaoai_mic_data();
}

size_t xiaoai_voice_recording_len(void)
{
    return xiaoai_mic_len();
}

void xiaoai_voice_set_wake_cb(xiaoai_wake_cb_t cb, void *arg)
{
    s_wake_cb = cb;
    s_wake_arg = arg;
}

esp_err_t xiaoai_voice_selftest(uint32_t ms)
{
    esp_err_t ret = xiaoai_mic_selftest(ms);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "mic selftest fail %s", esp_err_to_name(ret));
    }
    return ret;
}

/* ── 串口命令任务（PC 驱动双向对话闭环）── */

static void trim_crlf(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ')) s[--n] = 0;
}

static void cmd_task(void *arg)
{
    (void)arg;
    char line[128];
    ESP_LOGI(TAG, "xiaoai cmd ready: 'xiaoai rec <sec>' / 'xiaoai tick' / 'xiaoai both <sec>'");
    uint32_t tick = 0;
    while (1) {
        /* 心跳证据：每 ~5s 打一条，确保任何读窗口都能看到 cmd 任务活着 */
        if ((tick++ % 50) == 0) {
            ESP_LOGI(TAG, "xiaoai alive (cmd task ready)");
        }
        if (!fgets(line, sizeof(line), stdin)) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        trim_crlf(line);
        if (line[0] == 0) continue;
        ESP_LOGI(TAG, "cmd: %s", line);

        char *p = line;
        /* 可选前缀 xiaoai */
        while (*p && isspace((unsigned char)*p)) p++;
        if (strncmp(p, "xiaoai", 6) == 0 && (p[6] == ' ' || p[6] == 0))
            p += 6;
        while (*p && isspace((unsigned char)*p)) p++;

        if (strncmp(p, "help", 4) == 0) {
            ESP_LOGI(TAG, "cmds: xiaoai rec <sec> | xiaoai tick | xiaoai both <sec>");
        } else if (strncmp(p, "rec", 3) == 0) {
            p += 3;
            while (*p && isspace((unsigned char)*p)) p++;
            long sec = (long)atol(p);
            if (sec <= 0) sec = 3;
            if (sec > 10) sec = 10;
            ESP_LOGI(TAG, "== recording %lds ==", sec);
            xiaoai_mic_start();
            for (long i = 0; i < sec * 10; i++) {
                vTaskDelay(pdMS_TO_TICKS(100));
                if ((i % 10) == 9) {
                    ESP_LOGI(TAG, "  rec half? len=%u", (unsigned)xiaoai_mic_len());
                }
            }
            xiaoai_mic_stop();
            size_t n = xiaoai_mic_len() / 2;
            const int16_t *d = xiaoai_mic_data();
            double sum = 0; int64_t maxv = 0;
            for (size_t i = 0; i < n; ++i) {
                int64_t v = d[i];
                sum += (double)v * (double)v;
                if (v < 0) v = -v;
                if (v > maxv) maxv = v;
            }
            double rms = (n > 0) ? sqrt(sum / n) : 0.0;
            ESP_LOGI(TAG, "REC_RST rec=%uB(%.2fs) samples=%u RMS=%.1f PEAK=%lld",
                     (unsigned)xiaoai_mic_len(), (double)xiaoai_mic_len() / 32000.0,
                     (unsigned)n, rms, (long long)maxv);
        } else if (strncmp(p, "tick", 4) == 0) {
            ESP_LOGI(TAG, "== playing tick ==");
            chime_play_tick();
        } else if (strncmp(p, "a2a", 3) == 0) {
            p += 3;
            while (*p && isspace((unsigned char)*p)) p++;
            /* 解析: <target> <text...> */
            char *target = p;
            while (*p && !isspace((unsigned char)*p)) p++;
            if (*p) *p++ = 0;
            while (*p && isspace((unsigned char)*p)) p++;
            char *text = p;
            if (!target[0] || !text[0]) {
                ESP_LOGW(TAG, "a2a usage: xiaoai a2a <target> <text>");
            } else {
                ESP_LOGI(TAG, "== a2a sendText to %s → %s ==", target, text);
                esp_err_t aret = xiaoai_a2a_send_text(target, text);
                ESP_LOGI(TAG, "a2a send ret=%s", esp_err_to_name(aret));
            }
        } else if (strncmp(p, "both", 4) == 0) {
            p += 4;
            while (*p && isspace((unsigned char)*p)) p++;
            long sec = (long)atol(p);
            if (sec <= 0) sec = 3;
            if (sec > 10) sec = 10;
            ESP_LOGI(TAG, "== both: record %lds then tick ==", sec);
            xiaoai_mic_start();
            for (long i = 0; i < sec * 10; i++) vTaskDelay(pdMS_TO_TICKS(100));
            xiaoai_mic_stop();
            size_t n = xiaoai_mic_len() / 2;
            const int16_t *d = xiaoai_mic_data();
            double sum = 0; int64_t maxv = 0;
            for (size_t i = 0; i < n; ++i) {
                int64_t v = d[i];
                sum += (double)v * (double)v;
                if (v < 0) v = -v;
                if (v > maxv) maxv = v;
            }
            double rms = (n > 0) ? sqrt(sum / n) : 0.0;
            ESP_LOGI(TAG, "REC_RST rec=%uB(%.2fs) RMS=%.1f PEAK=%lld",
                     (unsigned)xiaoai_mic_len(), (double)xiaoai_mic_len() / 32000.0,
                     rms, (long long)maxv);
            chime_play_tick();
            ESP_LOGI(TAG, "== both done ==");
        } else {
            ESP_LOGW(TAG, "unknown cmd: %s (help: xiaoai help)", line);
        }
    }
}

esp_err_t xiaoai_voice_cmd_init(void)
{
    if (xTaskCreatePinnedToCoreWithCaps(cmd_task, "xiaoai_cmd", 6 * 1024, NULL, 3, NULL, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
        return ESP_ERR_NO_MEM;
    return ESP_OK;
}

/* ── 自动闭环对话任务（无 stdin 依赖的 PC 驱动验证）──
 *
 * 由于本板主 console=UART0、USB-JTAG 仅是副口（无法作为 stdin 输入），
 * 命令通道物理不可达。用「自动时序」替代：
 *
 *   每个周期（默认 10s）:
 *     [0s   ] xiaoai_mic_start()   ← 电脑此刻可对麦放音(我说话给音箱听)
 *     [0-3s ] 录音 3s (PDM 麦 → RMS)
 *     [3s   ] xiaoai_mic_stop() + 打印 RMS  ← 若 RMS 高 ⇒ 电脑→音箱听到
 *     [3.1s ] chime_play_tick()             ← 音箱出声 ← 电脑麦可捕峰(音箱→电脑)
 *     [4-10s] 静默
 *
 * PC 侧：并行录音 12s + 对照时刻分析（0-3s RMS 应升、~3s 应有 tick 峰）。
 */
#define AUTODIALOG_PERIOD_MS   10000
#define AUTODIALOG_REC_MS      3000

static void autodialog_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "autodialog started: rec %dms / period %dms",
             AUTODIALOG_REC_MS, AUTODIALOG_PERIOD_MS);
    int64_t t0 = esp_timer_get_time() / 1000;
    int cycle = 0;
    while (1) {
        /* 对齐到周期边界，PC 侧好对齐时刻 */
        int64_t now = esp_timer_get_time() / 1000;
        int64_t target = t0 + ((now - t0) / AUTODIALOG_PERIOD_MS + 1) * AUTODIALOG_PERIOD_MS;
        int64_t wait = target - now;
        if (wait < 0) wait = 0;
        ESP_LOGI(TAG, "cycle %d: wait %lldms to period edge", cycle, (long long)wait);
        vTaskDelay(pdMS_TO_TICKS(wait));

        ESP_LOGI(TAG, "cycle %d: REC START (say now)", cycle);
        xiaoai_mic_start();
        vTaskDelay(pdMS_TO_TICKS(AUTODIALOG_REC_MS));
        xiaoai_mic_stop();
        size_t clen = xiaoai_mic_len();
        size_t n = clen / 2;
        const int16_t *d = xiaoai_mic_data();
        double sum = 0; int64_t maxv = 0;
        for (size_t i = 0; i < n; ++i) {
            int64_t v = d[i];
            sum += (double)v * (double)v;
            if (v < 0) v = -v;
            if (v > maxv) maxv = v;
        }
        double rms = (n > 0) ? sqrt(sum / n) : 0.0;
        ESP_LOGI(TAG, "cycle %d: REC_DONE rec=%uB(%.2fs) samples=%u RMS=%.1f PEAK=%lld",
                 cycle, (unsigned)clen, (double)clen / 32000.0, (unsigned)n,
                 rms, (long long)maxv);
        ESP_LOGI(TAG, "cycle %d: TICK_NOW", cycle);
        chime_play_tick();
        cycle++;
    }
}

esp_err_t xiaoai_voice_autodialog_start(void)
{
    if (xTaskCreatePinnedToCoreWithCaps(autodialog_task, "xiaoai_auto", 8 * 1024, NULL, 3, NULL, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
        return ESP_ERR_NO_MEM;
    return ESP_OK;
}

/* ============ 独立云对话循环（音箱自己问自己答）============
 * 周期：滴一声 → 录音（VAD 动态） → 送云 AIVS(ASR+对话+TTS) → 喇叭播回复 → 间隔 2s。
 * VAD 策略：唤醒/滴声后开始录音，5 秒内检测到声音就持续录到静音（1.5s）；
 *          5 秒内无声则停止录音，跳过送云。 */
#define CLOUD_GAP_MS        2000
#define VAD_POLL_MS         200     /* 轮询间隔 */
#define VAD_SKIP_MS         250     /* 跳过起始（问候语尾音/唤醒词尾音）——缩短以尽快进 VAD，
                                       不把迟到用户指令丢进 skip 段 */
#define VAD_SPEECH_RMS       80.0    /* 说话 RMS 门限（绝对下限；实际取 max(noise*2, 80)） */
#define VAD_SILENCE_RMS      40.0    /* 静音 RMS 门限（绝对下限；实际取 max(noise*1.2, 40)） */
#define VAD_SILENCE_HOLD_MS 1500    /* 静音持续多久才算说完（从3000降到1500，更快截断） */
#define VAD_MIN_SPEECH_MS   800     /* 检测到语音后至少再录这么久（防短触发截断） */
#define VAD_MAX_REC_MS      9000    /* 最长录音（给足 no-speech 8s 窗口，防用户开口晚了被截断） */
#define VAD_NOISE_FLOOR_MAX 300.0   /* 噪声底上限（真实环境基线可到 ~250） */
/* 16kHz × 16bit × 1ch = 32000 bytes/s = 32 bytes/ms */
#define BYTES_PER_MS        32

/* 计算一段 PCM16 的 RMS */
static double pcm_rms(const int16_t *p, size_t n)
{
    if (n == 0) return 0.0;
    double sum = 0;
    for (size_t i = 0; i < n; i++) sum += (double)p[i] * p[i];
    return sqrt(sum / n);
}

/* ── barge-in 监听任务：TTS 播放期间轮询唤醒信号 ── */
static void barge_in_monitor(void *arg)
{
    (void)arg;
    int64_t tts_start_ms = 0;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(200));
        if (!s_tts_playing) {
            tts_start_ms = 0;  /* TTS 结束，重置宽限期计时 */
            continue;
        }
        /* 回声保护：TTS 起播 800ms 内忽略唤醒（喇叭声→麦→WakeNet 误触发） */
        if (tts_start_ms == 0) tts_start_ms = esp_timer_get_time() / 1000;
        if ((esp_timer_get_time() / 1000 - tts_start_ms) < BARGE_IN_GRACE_MS) continue;
        if (xiaoai_wake_poll()) {
            ESP_LOGW(TAG, "BARGE-IN: wake during TTS → abort playback");
            xiaoai_tts_abort();
            s_barge_in = true;
            xiaoai_wake_signal();  /* 还信号，让 cloud_task 的 wake_wait 立即命中 */
        }
    }
}

static void cloud_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "cloud_task STARTED, waiting 5s for WiFi...");
    vTaskDelay(pdMS_TO_TICKS(5000));  /* 等 WiFi/云就绪 */

    /* 预缓存 AIVS TTS 问候语（自然女声，与回答音色一致） */
    ESP_LOGI(TAG, "precache AIVS greeting...");
    xiaoai_greeting_precache_aivs();

    ESP_LOGI(TAG, "cloud dialog ready — waiting for 小爱同学 ...");
    int cycle = 0;
    bool continuous_reentry = false;  /* ExpectSpeech 连续对话重入：不播问候语 */
    while (1) {
        /* 等唤醒词「小爱同学」 */
        xiaoai_wake_set_active(true);
        if (!xiaoai_wake_wait(30000)) {
            vTaskDelay(pdMS_TO_TICKS(100));  /* 防忙循环兜底（sem=NULL 时 wait 立即返回 false） */
            continue;
        }
        /* 唤醒后：★唤醒检测保持开（VAD/录音/greeting 期间可再次唤醒 → 立即打断重录）→ 开录音 → 问候语 → VAD */
        ESP_LOGI(TAG, "cloud[%d]: WAKE → start mic + greeting + VAD (max %dms)...", cycle, VAD_MAX_REC_MS);

        /* ★★打断重录入口：greeting/VAD 中再次唤醒 → 跳回此处，重说「我在」并重开录音 */
re_record:;
        xiaoai_mic_stop();   /* 停旧录音；mic_start() 会自动把缓冲 s_len 归零重录 */

        /* ★先开录音再播问候语：确保用户紧接唤醒词说的指令不丢失 */
        xiaoai_mic_start();
        ESP_LOGI(TAG, "cloud[%d]: mic started, len=%u", cycle, (unsigned)xiaoai_mic_len());

        if (continuous_reentry) {
            /* ★连续对话重入（ExpectSpeech goto 此处）：云端刚播完回复/追问 TTS，
             * 不再播「诶/我在」——否则用户听到「好的已发送指令，我在」（2026-11-05）。 */
            continuous_reentry = false;
            ESP_LOGI(TAG, "cloud[%d]: continuous dialog → skip greeting", cycle);
        } else {
        xiaoai_greeting_play();   /* 嵌入 PCM，~350-1012ms */

        /* ★★等完整个问候语再进 VAD（关键修复）：
         * 问候语尾音会被 VAD 误判为用户语音 → speech_start_bytes 偏移到问候语内，
         * 送给 ASR 的音频混入问候语、真实指令被截断 → 无回复。
         * 之前固定 150+600=750ms，但嵌入「诶」1012ms，尾音泄漏。 */
        int greet_ms = xiaoai_greeting_duration_ms();
        if (greet_ms < 350) greet_ms = 350;
        int await_greet = greet_ms + 200;   /* 播出时长 + 200ms 余量 */
        ESP_LOGI(TAG, "cloud[%d]: waiting %dms for greeting (%dms) to finish",
                 cycle, await_greet, greet_ms);
        /* 等问候语播完；期间再次唤醒 → 立即打断重录 */
        {
            int waited = 0;
            while (waited < await_greet) {
                if (xiaoai_wake_poll()) {
                    ESP_LOGW(TAG, "cloud[%d]: REWAKE during greeting → re-record", cycle);
                    goto re_record;
                }
                vTaskDelay(pdMS_TO_TICKS(40));
                waited += 40;
            }
        }
        }   /* end !continuous_reentry */

        /* 再跳过问候语尾音 + 估计噪声底 */
        vTaskDelay(pdMS_TO_TICKS(VAD_SKIP_MS));

        /* 诊断：确认 mic 在采集 */
        {
            size_t probe = xiaoai_mic_len();
            ESP_LOGI(TAG, "cloud[%d]: after skip, mic_len=%uB (expect >0 if capturing)",
                     cycle, (unsigned)probe);
        }

        /* 自适应噪声底：用「当前缓冲最近 200ms」估计环境噪声。
         * ★修复：之前用整个累积缓冲（含问候语回声）再 cap 25 → 严重低估
         * 真实环境（本机噪声基线 ~250），speech_th 被压到 62.5 远低于噪声，
         * VAD 一进循环就被环境噪声触发（200ms 必现），speech_at 指错，
         * ASR 拿到含问候语+噪声的失真音频 → 服务端主动断连。 */
        double noise_floor = 0.0;
        {
            size_t cur = xiaoai_mic_len();
            const int16_t *d = xiaoai_mic_data();
            const size_t win = 200 * BYTES_PER_MS / 2;   /* 200ms 样本数 */
            /* 等 VAD_SKIP_MS(600) 过后再采——避过问候语回声衰减段 */
            if (cur >= win * 2 + VAD_SKIP_MS * BYTES_PER_MS) {
                size_t base = (size_t)(VAD_SKIP_MS * BYTES_PER_MS / 2);
                noise_floor = pcm_rms(d + (cur / 2) - base - win, win);
            } else if (cur >= win * 2) {
                noise_floor = pcm_rms(d + (cur - win * 2) / 2, win);
            }
            if (noise_floor < 5.0)  noise_floor = 5.0;
            if (noise_floor > 300.0) noise_floor = 300.0;  /* 真实环境可到 ~250 */
        }
        /* 迟滞（hysteresis）：相对噪声底倍数 + 绝对下限。
         * speech 需显著高于噪声（1.8x）避免误触发；silence 略高于噪声（1.2x）快速截断。 */
        double speech_th = (noise_floor * 1.8 > VAD_SPEECH_RMS) ? noise_floor * 1.8 : VAD_SPEECH_RMS;
        double silence_th = (noise_floor * 1.2 > VAD_SILENCE_RMS) ? noise_floor * 1.2 : VAD_SILENCE_RMS;
        ESP_LOGI(TAG, "noise_floor=%.1f → speech_th=%.1f silence_th=%.1f (hysteresis)", noise_floor, speech_th, silence_th);

        /* VAD 循环：检测到语音→持续录到静音 VAD_SILENCE_HOLD_MS；5s 内无声→跳过 */
        bool speech_started = false;
        int silence_run_ms = 0;
        int rec_ms = 0;
        int speech_ms = 0;
        size_t speech_start_bytes = 0;  /* 语音起点字节偏移（跳过唤醒词+问候语） */
        while (rec_ms < VAD_MAX_REC_MS) {
            vTaskDelay(pdMS_TO_TICKS(VAD_POLL_MS));
            rec_ms += VAD_POLL_MS;

            /* ★录音中再次唤醒 → 立即打断重录（重说「我在」+ 重开录音） */
            if (xiaoai_wake_poll()) {
                ESP_LOGW(TAG, "cloud[%d]: REWAKE during VAD → re-record", cycle);
                goto re_record;
            }

            /* 计算最近 200ms 窗口的 RMS */
            size_t cur_bytes = xiaoai_mic_len();
            /* 诊断：每 1s 打印 cur_bytes 确认 mic 是否在写入 */
            if ((rec_ms % 1000) < VAD_POLL_MS) {
                ESP_LOGI(TAG, "cloud[%d]: vad t=%dms mic_len=%uB", cycle, rec_ms, (unsigned)cur_bytes);
            }
            size_t win_samples = (VAD_POLL_MS * BYTES_PER_MS) / 2;
            const int16_t *d = xiaoai_mic_data();
            size_t total_samples = cur_bytes / 2;
            if (total_samples < win_samples) continue;
            double rms = pcm_rms(d + total_samples - win_samples, win_samples);

            if (!speech_started) {
                if (rms >= speech_th) {
                    speech_started = true;
                    speech_ms = rec_ms;
                    speech_start_bytes = cur_bytes;  /* 记录语音起点 */
                    ESP_LOGI(TAG, "cloud[%d]: speech detected at %dms (RMS=%.1f th=%.1f) byte_off=%u",
                             cycle, rec_ms, rms, speech_th, (unsigned)speech_start_bytes);
                } else if (rec_ms >= 8000) {
                    ESP_LOGI(TAG, "cloud[%d]: no speech in 8s, skip", cycle);
                    break;
                }
            } else {
                if (rms < silence_th) {
                    silence_run_ms += VAD_POLL_MS;
                    /* 静音够久 + 已录到最少语音时长 → 说完 */
                    if (silence_run_ms >= VAD_SILENCE_HOLD_MS
                        && (rec_ms - speech_ms) >= VAD_MIN_SPEECH_MS) {
                        ESP_LOGI(TAG, "cloud[%d]: silence %dms after %dms speech → done",
                                 cycle, silence_run_ms, rec_ms - speech_ms);
                        break;
                    }
                } else {
                    silence_run_ms = 0;
                }
            }
        }
        xiaoai_mic_stop();

        size_t clen = xiaoai_mic_len();
        const int16_t *pcm = xiaoai_mic_data();
        size_t n = clen / 2;

        double rms = (n > 0) ? pcm_rms(pcm, n) : 0.0;
        /* 16kHz×16bit×1ch = 32000 B/s */
        ESP_LOGI(TAG, "cloud[%d]: rec=%uB(%.2fs) RMS=%.1f speech_at=%uB",
                 cycle, (unsigned)clen, (double)clen / 32000.0, rms, (unsigned)speech_start_bytes);

        if (clen < 3200 || rms < 15.0) {
            ESP_LOGI(TAG, "cloud[%d]: no speech, skip", cycle);
            cycle++;
            vTaskDelay(pdMS_TO_TICKS(CLOUD_GAP_MS));
            continue;
        }
        /* ★VAD 从未锁定语音起点（no speech in 5s）→ 不发送。
         * 否则发整段（含静音）给 ASR → 服务端返回
         * 'receive asr end mark but no audio bytes yet' (code=102)，白白浪费 WSS。 */
        if (!speech_started) {
            ESP_LOGI(TAG, "cloud[%d]: VAD no speech lock, skip send", cycle);
            cycle++;
            vTaskDelay(pdMS_TO_TICKS(CLOUD_GAP_MS));
            continue;
        }

        /* ★只送「语音起点」之后的音频给 ASR，跳过唤醒词尾巴+问候语。
         * pre-roll 1500ms 防截掉指令首字（实测 800ms 丢「现在」）。
         * 唤醒词尾巴可能占 500-1000ms，保守跳过 speech_start 前 1500ms。 */
        const int16_t *asr_pcm = pcm;
        size_t asr_len = clen;
        if (speech_start_bytes > 48000) {  /* >1500ms 才裁剪 */
            size_t skip = speech_start_bytes - 48000;
            asr_pcm = pcm + skip / 2;
            asr_len = clen - skip;
            ESP_LOGI(TAG, "cloud[%d]: trim to speech: skip %uB, send %uB",
                     cycle, (unsigned)skip, (unsigned)asr_len);
        }

        /* barge-in：播放期间允许唤醒打断 */
        xiaoai_tts_clear_abort();
        s_tts_playing = true;
        xiaoai_wake_set_active(true);   /* TTS 播放期间保持唤醒检测 */

        esp_err_t ret = xiaoai_aivs_recognize_and_speak(asr_pcm, asr_len);
        s_tts_playing = false;
        xiaoai_wake_set_active(false);  /* 关唤醒（会清空信号量） */
        ESP_LOGI(TAG, "cloud[%d]: dialog ret=%s", cycle, esp_err_to_name(ret));

        if (s_barge_in) {
            s_barge_in = false;
            xiaoai_wake_signal();  /* set_active(false) 清了信号量，重新注入 */
            ESP_LOGW(TAG, "cloud[%d]: barge-in → skip gap, immediate re-wake", cycle);
        } else if (xiaoai_aivs_expect_speech()) {
            /* ★连续对话：云端 ExpectSpeech（追问）→ 跳过唤醒词，立即录下一句（不播问候语） */
            ESP_LOGI(TAG, "cloud[%d]: ExpectSpeech → continuous dialog, skip wake wait", cycle);
            vTaskDelay(pdMS_TO_TICKS(500));  /* 等 TTS 尾音 */
            continuous_reentry = true;
            goto re_record;
        } else {
            vTaskDelay(pdMS_TO_TICKS(CLOUD_GAP_MS));
        }
        cycle++;
    }
}

esp_err_t xiaoai_voice_cloud_start(void)
{
    /* barge-in 监听任务（低优先级，200ms 轮询） */
    if (xTaskCreatePinnedToCoreWithCaps(barge_in_monitor, "barge_mon", 3 * 1024, NULL, 2, NULL, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGW(TAG, "barge_in_monitor create fail (non-fatal)");
    }
    /* 20KB 栈必须走 PSRAM（内部 SRAM 最大块仅 13KB，xTaskCreatePinnedToCore 默认内部会失败） */
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        cloud_task, "xiaoai_cloud", 20 * 1024, NULL, 5, NULL, 1, MALLOC_CAP_SPIRAM);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "cloud_task create FAIL (ret=%d)", (int)ok);
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "cloud_task created OK (20KB PSRAM stack)");
    return ESP_OK;
}
