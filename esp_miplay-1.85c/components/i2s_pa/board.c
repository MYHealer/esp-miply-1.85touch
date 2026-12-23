/*
 * ESP32-S3-Touch-LCD-1.85C audio output: PCM5101A pure I2S DAC.
 * No MCLK, no I2C codec, no PA control — data flows directly.
 */

#include "esp_check.h"
#include "esp_log.h"
#include "esp_err.h"
#include "echopal_board.h"
#include "include/board.h"

#include "driver/i2s_std.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "AUDIO_OUT";

static i2s_chan_handle_t s_tx_handle;
static esp_codec_dev_handle_t s_codec_dev;
static bool s_initialized;
static SemaphoreHandle_t s_audio_mux;
static bool s_output_enabled;
static bool s_output_paused = true;
static int16_t *s_vol_tmp = NULL;  /* PSRAM 8KB，软件音量临时缓冲 */
static volatile int s_sw_vol_percent = 100;  /* 软件音量 0-100 */
static int s_current_rate;
static int s_current_ch;
static int s_current_bits;
static bool s_format_valid;

i2s_chan_handle_t audio_out_get_tx_handle(void)
{
    return s_tx_handle;
}

esp_codec_dev_handle_t audio_out_init(void)
{
    if (s_initialized) {
        ESP_LOGW(TAG, "Already initialized");
        return s_codec_dev;
    }

    if (!s_audio_mux) {
        s_audio_mux = xSemaphoreCreateMutex();
        if (!s_audio_mux) {
            ESP_LOGE(TAG, "Create audio output mutex failed");
            return NULL;
        }
    }

    ESP_RETURN_ON_FALSE(echopal_board_init() == ESP_OK, NULL, TAG, "Init board failed");

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    chan_cfg.dma_desc_num = 12;
    chan_cfg.dma_frame_num = 512;
    esp_err_t ret = i2s_new_channel(&chan_cfg, &s_tx_handle, NULL);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel failed: %s", esp_err_to_name(ret));
        goto error;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(48000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                       I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,  /* PCM5101A: no MCLK */
            .bclk = GPIO_I2S_SCLK,
            .ws = GPIO_I2S_LRCK,
            .dout = GPIO_I2S_DOUT,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = { 0 },
        },
    };
    ret = i2s_channel_init_std_mode(s_tx_handle, &std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_init_std_mode failed: %s", esp_err_to_name(ret));
        goto error;
    }

    /* PCM5101A: no I2C codec — create a minimal codec_dev wrapper for esp_gmf compatibility */
    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = I2S_NUM_0,
        .tx_handle = s_tx_handle,
        .rx_handle = NULL,
    };
    const audio_codec_data_if_t *codec_data = audio_codec_new_i2s_data(&i2s_cfg);
    if (codec_data == NULL) goto error;

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = NULL,  /* No control interface for PCM5101A */
        .data_if = codec_data,
    };
    s_codec_dev = esp_codec_dev_new(&dev_cfg);
    if (s_codec_dev == NULL) goto error;

    esp_codec_dev_sample_info_t sample_info = {
        .sample_rate = 48000,
        .channel = 2,
        .bits_per_sample = 16,
    };
    int codec_ret = esp_codec_dev_open(s_codec_dev, &sample_info);
    if (codec_ret != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "esp_codec_dev_open failed: %d", codec_ret);
        goto error;
    }

    ret = i2s_channel_enable(s_tx_handle);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) goto error;

    s_initialized = true;
    s_output_enabled = true;
    s_output_paused = false;
    s_current_rate = sample_info.sample_rate;
    s_current_ch = sample_info.channel;
    s_current_bits = sample_info.bits_per_sample;
    s_format_valid = true;
    ESP_LOGI(TAG, "PCM5101A ready: BCK=%d LRCK=%d DOUT=%d (no MCLK)",
             GPIO_I2S_SCLK, GPIO_I2S_LRCK, GPIO_I2S_DOUT);
    return s_codec_dev;

error:
    if (s_codec_dev) {
        esp_codec_dev_close(s_codec_dev);
        esp_codec_dev_delete(s_codec_dev);
        s_codec_dev = NULL;
    }
    if (s_tx_handle) {
        i2s_del_channel(s_tx_handle);
        s_tx_handle = NULL;
    }
    s_output_enabled = false;
    s_output_paused = true;
    s_current_rate = 0;
    s_current_ch = 0;
    s_current_bits = 0;
    s_format_valid = false;
    return NULL;
}

esp_err_t audio_out_pause(void)
{
    if (!s_initialized || !s_tx_handle) return ESP_ERR_INVALID_STATE;
    if (s_audio_mux) xSemaphoreTake(s_audio_mux, portMAX_DELAY);

    esp_err_t ret = ESP_OK;
    if (s_output_enabled) {
        ret = i2s_channel_disable(s_tx_handle);
        if (ret == ESP_OK || ret == ESP_ERR_INVALID_STATE) {
            ret = ESP_OK;
            s_output_enabled = false;
        }
    }
    s_output_paused = true;

    if (s_audio_mux) xSemaphoreGive(s_audio_mux);
    return ret;
}

esp_err_t audio_out_resume(void)
{
    if (!s_initialized || !s_tx_handle) return ESP_ERR_INVALID_STATE;
    if (s_audio_mux) xSemaphoreTake(s_audio_mux, portMAX_DELAY);

    esp_err_t ret = ESP_OK;
    if (!s_output_enabled) {
        ret = i2s_channel_enable(s_tx_handle);
        if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
            if (s_audio_mux) xSemaphoreGive(s_audio_mux);
            return ret;
        }
    }
    s_output_enabled = true;
    s_output_paused = false;

    if (s_audio_mux) xSemaphoreGive(s_audio_mux);
    return ret;
}

int audio_out_get_rate(void)
{
    if (!s_initialized) return 0;
    if (s_audio_mux) xSemaphoreTake(s_audio_mux, portMAX_DELAY);
    int rate = s_current_rate;
    if (s_audio_mux) xSemaphoreGive(s_audio_mux);
    return rate;
}

int audio_out_get_ch(void)
{
    if (!s_initialized) return 0;
    if (s_audio_mux) xSemaphoreTake(s_audio_mux, portMAX_DELAY);
    int ch = s_current_ch;
    if (s_audio_mux) xSemaphoreGive(s_audio_mux);
    return ch;
}

static esp_err_t audio_out_write_pcm(const void *data, size_t size,
                                     size_t *bytes_written, uint32_t timeout_ms,
                                     bool apply_volume)
{
    if (bytes_written) *bytes_written = 0;
    if (!s_initialized || !s_tx_handle || !data || size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_audio_mux) xSemaphoreTake(s_audio_mux, portMAX_DELAY);
    if (!s_output_enabled || s_output_paused || !s_format_valid) {
        if (s_audio_mux) xSemaphoreGive(s_audio_mux);
        return ESP_ERR_INVALID_STATE;
    }

    /* 软件音量缩放：PCM5102A 无硬件音量，只能缩放样本值 */
    if (apply_volume && s_sw_vol_percent < 100 && (size & 1) == 0) {
        if (!s_vol_tmp) {
            s_vol_tmp = heap_caps_malloc(4096 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
            if (!s_vol_tmp) {
                ESP_LOGE(TAG, "vol_tmp PSRAM alloc fail");
                if (s_audio_mux) xSemaphoreGive(s_audio_mux);
                return ESP_ERR_NO_MEM;
            }
        }
        const int16_t *src = (const int16_t *)data;
        size_t samples = size / 2;
        esp_err_t ret = ESP_OK;
        size_t total_written = 0;
        for (size_t off = 0; off < samples; off += 4096) {
            size_t n = samples - off;
            if (n > 4096) n = 4096;
            for (size_t i = 0; i < n; i++) {
                s_vol_tmp[i] = (int16_t)((int32_t)src[off + i] * s_sw_vol_percent / 100);
            }
            size_t w = 0;
            ret = i2s_channel_write(s_tx_handle, s_vol_tmp, n * 2, &w, timeout_ms);
            total_written += w;
            if (ret != ESP_OK) break;
        }
        if (bytes_written) *bytes_written = total_written;
        if (s_audio_mux) xSemaphoreGive(s_audio_mux);
        return ret;
    }

    esp_err_t ret = i2s_channel_write(s_tx_handle, data, size, bytes_written, timeout_ms);
    if (s_audio_mux) xSemaphoreGive(s_audio_mux);
    return ret;
}

esp_err_t audio_out_write(const void *data, size_t size,
                          size_t *bytes_written, uint32_t timeout_ms)
{
    return audio_out_write_pcm(data, size, bytes_written, timeout_ms, true);
}

esp_err_t audio_out_write_alc(const void *data, size_t size,
                             size_t *bytes_written, uint32_t timeout_ms)
{
    return audio_out_write_pcm(data, size, bytes_written, timeout_ms, false);
}

bool audio_out_is_paused(void)
{
    if (s_audio_mux) xSemaphoreTake(s_audio_mux, portMAX_DELAY);
    bool paused = !s_initialized || s_output_paused;
    if (s_audio_mux) xSemaphoreGive(s_audio_mux);
    return paused;
}

void audio_out_set_sw_volume(int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    s_sw_vol_percent = percent;
}

int audio_out_get_sw_volume(void)
{
    return s_sw_vol_percent;
}

static esp_err_t configure_i2s_format(int rate, int ch, int bits)
{
    i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate);
    if (bits == 24) {
        clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_384;
    }
    esp_err_t ret = i2s_channel_reconfig_std_clock(s_tx_handle, &clk_cfg);
    if (ret != ESP_OK) return ret;

    i2s_data_bit_width_t bit_w;
    switch (bits) {
        case 24: bit_w = I2S_DATA_BIT_WIDTH_24BIT; break;
        case 32: bit_w = I2S_DATA_BIT_WIDTH_32BIT; break;
        default: bit_w = I2S_DATA_BIT_WIDTH_16BIT; break;
    }
    i2s_slot_mode_t slot_mode = ch == 1 ? I2S_SLOT_MODE_MONO : I2S_SLOT_MODE_STEREO;
    i2s_std_slot_config_t slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(bit_w, slot_mode);
    return i2s_channel_reconfig_std_slot(s_tx_handle, &slot_cfg);
}

esp_err_t audio_out_set_clk(esp_codec_dev_handle_t dev, int rate, int ch, int bits)
{
    (void)dev;
    if (!s_initialized || !s_tx_handle) return ESP_ERR_INVALID_STATE;
    if (rate <= 0 || (ch != 1 && ch != 2) ||
        (bits != 16 && bits != 24 && bits != 32)) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_audio_mux, portMAX_DELAY);
    esp_err_t ret = ESP_OK;
    if (!s_format_valid || rate != s_current_rate || ch != s_current_ch ||
        bits != s_current_bits) {
        if (s_output_enabled) {
            ret = i2s_channel_disable(s_tx_handle);
            if (ret != ESP_OK) goto done;
            s_output_enabled = false;
        }
        ret = configure_i2s_format(rate, ch, bits);
        if (ret == ESP_OK) {
            s_current_rate = rate;
            s_current_ch = ch;
            s_current_bits = bits;
            s_format_valid = true;
        } else {
            /* A failed slot update may already have changed the clock. */
            s_format_valid = configure_i2s_format(s_current_rate, s_current_ch,
                                                  s_current_bits) == ESP_OK;
        }
    }
    if (s_format_valid && !s_output_paused && !s_output_enabled) {
        esp_err_t enable_ret = i2s_channel_enable(s_tx_handle);
        s_output_enabled = enable_ret == ESP_OK;
        if (ret == ESP_OK) ret = enable_ret;
    }

done:
    xSemaphoreGive(s_audio_mux);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2S reconfiguration failed (%d Hz, %d bit, %d ch): %s",
                 rate, bits, ch, esp_err_to_name(ret));
    }
    return ret;
}
