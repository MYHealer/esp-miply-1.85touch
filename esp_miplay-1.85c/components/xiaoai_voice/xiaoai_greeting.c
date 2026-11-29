/*
 * xiaoai_greeting.c — 唤醒应答语音合成（「唉」/「我在」）
 *
 * 用 additive formant 合成在 init 时预生成 PCM 到 PSRAM，
 * 唤醒时随机选一个直接 audio_out_write 播出，延迟 <10ms。
 *
 * 参考：源-滤波器模型，谐波幅度按 formant Lorentzian 加权。
 */
#include "xiaoai_greeting.h"
#include "xiaoai_aivs.h"
#include "board.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "greet_ai.h"
#include "greet_wozai.h"
#include <math.h>
#include <string.h>

static const char *TAG = "xiaoai_greet";

#define GREET_SR      16000
#define GREET_CH      2       /* stereo 输出 */
#define GREET_BITS    16
#define MAX_GREET_MS  800
#define MAX_SAMPLES   (GREET_SR * MAX_GREET_MS / 1000)

typedef struct {
    int16_t *buf;       /* stereo interleaved */
    int      n_samples; /* per-channel sample count */
} greet_pcm_t;

static greet_pcm_t s_ai;       /* 「唉」formant */
static greet_pcm_t s_wozai;    /* 「我在」formant */
static greet_pcm_t s_ai_aivs;  /* 「唉」AIVS TTS 预缓存 */
static greet_pcm_t s_wozai_aivs; /* 「我在」AIVS TTS 预缓存 */
static bool s_inited = false;

/* ── formant 合成核心 ── */

typedef struct {
    float f0_start, f0_end;   /* 基频 contour */
    float f1_start, f1_end;   /* F1 */
    float f2_start, f2_end;   /* F2 */
    float f3_start, f3_end;   /* F3 */
    float amp_start, amp_end; /* 幅度包络 */
    int   duration_ms;
    int   attack_ms, release_ms;
} formant_seg_t;

/* Lorentzian formant 增益 */
static inline float formant_gain(float freq, float fc, float bw)
{
    float d = (freq - fc) / bw;
    return 1.0f / (1.0f + d * d);
}

static int synth_segment(int16_t *out, int max_samples, const formant_seg_t *seg)
{
    int n = seg->duration_ms * GREET_SR / 1000;
    if (n > max_samples) n = max_samples;
    float phase = 0.0f;
    int attack_n  = seg->attack_ms  * GREET_SR / 1000;
    int release_n = seg->release_ms * GREET_SR / 1000;

    for (int i = 0; i < n; i++) {
        float t = (n > 1) ? (float)i / (n - 1) : 0.0f;
        /* 线性插值 contour */
        float f0 = seg->f0_start + (seg->f0_end - seg->f0_start) * t;
        float f1 = seg->f1_start + (seg->f1_end - seg->f1_start) * t;
        float f2 = seg->f2_start + (seg->f2_end - seg->f2_start) * t;
        float f3 = seg->f3_start + (seg->f3_end - seg->f3_start) * t;
        float amp = seg->amp_start + (seg->amp_end - seg->amp_start) * t;

        /* 包络 */
        if (i < attack_n && attack_n > 0) {
            amp *= (float)i / attack_n;
        } else if (i > n - release_n && release_n > 0) {
            amp *= (float)(n - i) / release_n;
        }

        /* additive synthesis: 谐波求和，formant 加权 */
        float sample = 0.0f;
        for (int h = 1; h <= 20; h++) {
            float fh = h * f0;
            if (fh > GREET_SR * 0.45f) break;
            float gain = 0.6f * formant_gain(fh, f1, 120.0f)
                       + 0.3f * formant_gain(fh, f2, 180.0f)
                       + 0.1f * formant_gain(fh, f3, 250.0f);
            sample += gain * sinf(phase * h) / h;
        }
        phase += 2.0f * (float)M_PI * f0 / GREET_SR;
        if (phase > 2.0f * (float)M_PI) phase -= 2.0f * (float)M_PI;

        /* mono → stereo interleave */
        int16_t v = (int16_t)(sample * amp * 6000.0f);  /* 6000：防削波（28000 会炸） */
        out[i * 2]     = v;
        out[i * 2 + 1] = v;
    }
    return n;
}

/* 「唉」ài — 降调（4声），/a/→/i/ 双元音 */
static int synth_ai(int16_t *buf, int max_samples)
{
    formant_seg_t seg = {
        .f0_start = 420, .f0_end = 240,
        .f1_start = 730, .f1_end = 270,
        .f2_start = 1090, .f2_end = 2290,
        .f3_start = 2440, .f3_end = 3010,
        .amp_start = 1.0f, .amp_end = 0.6f,
        .duration_ms = 350,
        .attack_ms = 15, .release_ms = 80,
    };
    return synth_segment(buf, max_samples, &seg);
}

/* 「我在」wǒ zài — 两音节 */
static int synth_wozai(int16_t *buf, int max_samples)
{
    formant_seg_t wo = {
        .f0_start = 320, .f0_end = 260,
        .f1_start = 480, .f1_end = 500,
        .f2_start = 800, .f2_end = 850,
        .f3_start = 2400, .f3_end = 2450,
        .amp_start = 1.0f, .amp_end = 0.85f,
        .duration_ms = 220,
        .attack_ms = 12, .release_ms = 40,
    };
    formant_seg_t zai = {
        .f0_start = 420, .f0_end = 230,
        .f1_start = 730, .f1_end = 280,
        .f2_start = 1100, .f2_end = 2280,
        .f3_start = 2450, .f3_end = 3020,
        .amp_start = 0.9f, .amp_end = 0.5f,
        .duration_ms = 280,
        .attack_ms = 8, .release_ms = 70,
    };

    int n1 = synth_segment(buf, max_samples, &wo);
    /* 音节间静音 30ms */
    int gap = 30 * GREET_SR / 1000;
    for (int i = 0; i < gap && n1 + i < max_samples; i++) {
        buf[(n1 + i) * 2] = 0;
        buf[(n1 + i) * 2 + 1] = 0;
    }
    int n2 = synth_segment(buf + (n1 + gap) * 2, max_samples - n1 - gap, &zai);
    return n1 + gap + n2;
}

esp_err_t xiaoai_greeting_init(void)
{
    if (s_inited) return ESP_OK;

    /* 嵌入的 SAPI 自然语音 PCM → 复制到 PSRAM（DMA 可读） */
    size_t ai_bytes = GREET_AI_SAMPLES * GREET_CH * sizeof(int16_t);
    size_t wozai_bytes = GREET_WOZAI_SAMPLES * GREET_CH * sizeof(int16_t);

    s_ai.buf = (int16_t *)heap_caps_malloc(ai_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_wozai.buf = (int16_t *)heap_caps_malloc(wozai_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_ai.buf || !s_wozai.buf) {
        ESP_LOGE(TAG, "PSRAM alloc fail for embedded greeting");
        return ESP_ERR_NO_MEM;
    }

    memcpy(s_ai.buf, greet_ai_pcm, ai_bytes);
    memcpy(s_wozai.buf, greet_wozai_pcm, wozai_bytes);
    s_ai.n_samples = GREET_AI_SAMPLES;
    s_wozai.n_samples = GREET_WOZAI_SAMPLES;
    s_inited = true;

    ESP_LOGI(TAG, "greeting embedded PCM: ai=%dms wozai=%dms",
             s_ai.n_samples * 1000 / GREET_SR,
             s_wozai.n_samples * 1000 / GREET_SR);
    return ESP_OK;
}

/* AIVS TTS 预缓存：WiFi 就绪后调用，把云端自然女声 PCM 存 PSRAM */
esp_err_t xiaoai_greeting_precache_aivs(void)
{
    size_t bytes = MAX_SAMPLES * GREET_CH * sizeof(int16_t);

    /* 分配 AIVS 缓冲（如未分配） */
    if (!s_ai_aivs.buf) {
        s_ai_aivs.buf = (int16_t *)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_wozai_aivs.buf) {
        s_wozai_aivs.buf = (int16_t *)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_ai_aivs.buf || !s_wozai_aivs.buf) {
        ESP_LOGW(TAG, "AIVS precache alloc fail, keep formant");
        return ESP_ERR_NO_MEM;
    }

    size_t got = 0;
    ESP_LOGI(TAG, "precache AIVS TTS for greeting...");
    esp_err_t ret = xiaoai_aivs_speak_capture("唉", s_ai_aivs.buf, bytes, &got);
    if (ret == ESP_OK && got > 0) {
        s_ai_aivs.n_samples = (int)(got / (GREET_CH * sizeof(int16_t)));
        ESP_LOGI(TAG, "AIVS '唉' cached: %dms", s_ai_aivs.n_samples * 1000 / GREET_SR);
    } else {
        ESP_LOGW(TAG, "AIVS '唉' precache fail %s, use formant", esp_err_to_name(ret));
        s_ai_aivs.n_samples = 0;
    }

    got = 0;
    ret = xiaoai_aivs_speak_capture("我在", s_wozai_aivs.buf, bytes, &got);
    if (ret == ESP_OK && got > 0) {
        s_wozai_aivs.n_samples = (int)(got / (GREET_CH * sizeof(int16_t)));
        ESP_LOGI(TAG, "AIVS '我在' cached: %dms", s_wozai_aivs.n_samples * 1000 / GREET_SR);
    } else {
        ESP_LOGW(TAG, "AIVS '我在' precache fail %s, use formant", esp_err_to_name(ret));
        s_wozai_aivs.n_samples = 0;
    }

    return (s_ai_aivs.n_samples > 0 || s_wozai_aivs.n_samples > 0) ? ESP_OK : ESP_FAIL;
}

void xiaoai_greeting_play(void)
{
    bool use_ai = (esp_random() & 1) == 0;
    const char *text = use_ai ? "诶" : "我在";

    /* ★音色策略（2026-11-03 用户要求）：优先小爱 TTS 音色。
     * AIVS 预缓存 PCM（`xiaoai_greeting_precache_aivs` 开机生成，
     * 与回答 TTS 同音色）→ 零延迟播放。
     * 仅当预缓存失败时回退嵌入 SAPI PCM（保底）。 */

    /* 1) AIVS 预缓存 PCM（小爱音色，零延迟） */
    greet_pcm_t *aivs = use_ai ? &s_ai_aivs : &s_wozai_aivs;
    if (aivs->buf && aivs->n_samples > 0) {
        ESP_LOGI(TAG, "greeting: '%s' (AIVS TTS %dms)", text,
                 aivs->n_samples * 1000 / GREET_SR);
        audio_out_set_clk(NULL, GREET_SR, GREET_CH, GREET_BITS);
        const int CHUNK = 2048;
        size_t total_bytes = (size_t)aivs->n_samples * GREET_CH * sizeof(int16_t);
        const uint8_t *p = (const uint8_t *)aivs->buf;
        while (total_bytes > 0) {
            size_t chunk = total_bytes < (size_t)CHUNK ? total_bytes : (size_t)CHUNK;
            size_t written = 0;
            esp_err_t err = audio_out_write(p, chunk, &written, pdMS_TO_TICKS(500));
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "audio_out_write fail %d", err);
                break;
            }
            p += written;
            total_bytes -= written;
            if (written == 0) break;
        }
        return;
    }

    /* 2) 回退：嵌入 SAPI PCM（非阻塞，保底正常响应） */
    greet_pcm_t *g = use_ai ? &s_ai : &s_wozai;
    if (s_inited && g->n_samples > 0) {
        ESP_LOGW(TAG, "AIVS precache empty, fallback embedded PCM %dms",
                 g->n_samples * 1000 / GREET_SR);
        audio_out_set_clk(NULL, GREET_SR, GREET_CH, GREET_BITS);
        const int CHUNK = 2048;
        size_t total_bytes = g->n_samples * GREET_CH * sizeof(int16_t);
        const uint8_t *p = (const uint8_t *)g->buf;
        while (total_bytes > 0) {
            size_t chunk = total_bytes < (size_t)CHUNK ? total_bytes : (size_t)CHUNK;
            size_t written = 0;
            esp_err_t err = audio_out_write(p, chunk, &written, pdMS_TO_TICKS(500));
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "audio_out_write fail %d", err);
                break;
            }
            p += written;
            total_bytes -= written;
            if (written == 0) break;
        }
        return;
    }

    ESP_LOGW(TAG, "greeting skip: no PCM available");
}

int xiaoai_greeting_duration_ms(void)
{
    /* 优先 AIVS 缓存时长 */
    int ms1 = (s_ai_aivs.n_samples > 0) ? s_ai_aivs.n_samples * 1000 / GREET_SR : 0;
    int ms2 = (s_wozai_aivs.n_samples > 0) ? s_wozai_aivs.n_samples * 1000 / GREET_SR : 0;
    if (ms1 > 0 || ms2 > 0) return (ms1 > ms2) ? ms1 : ms2;
    /* formant 兜底 */
    if (!s_inited) return 400;
    ms1 = s_ai.n_samples * 1000 / GREET_SR;
    ms2 = s_wozai.n_samples * 1000 / GREET_SR;
    return (ms1 > ms2) ? ms1 : ms2;
}
