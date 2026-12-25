/*
 * LVGL 显示驱动 — ST7735S SPI flush 回调
 *
 * 使用整屏双缓冲 + PSRAM，通过 tft_write_rect 写入 SPI
 */

#include "lvgl_port.h"
#include "lvgl.h"
#include "tft_display.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>

static const char *TAG = "LVGL_DISP";

/* LVGL 画布放 PSRAM。ESP32-S3 的 GDMA (EDMA) 可以直接读 PSRAM —— demo 就是把
 * LVGL 缓冲指针直接交给 esp_lcd_panel_draw_bitmap 的，无需 SRAM bounce。
 * 条带高度按内部 DMA bounce 缓冲容量对齐：360*22*2 = 15840B ≤ 16KB
 * （tft_display.c 的 TFT_MAX_TRANSFER_SZ），每次 flush 一趟 QSPI 事务，
 * 整屏 flush 次数 20 → 17；再大就会被 chunk 拆回多趟，反而没有收益。 */
#define DISP_BUF_ROWS  22
#define DISP_PIXEL_BYTES 2      /* RGB565 */
/* LVGL tick 任务用内部 RAM 栈（回调里写 NVS flash，PSRAM 栈会断言崩溃）。
 * 16KB 对 lv_timer_handler 过宽，10KB 仍留充足余量并释放 6KB 内部 DRAM。 */
#define LVGL_TASK_STACK_BYTES (10U * 1024U)
static EXT_RAM_BSS_ATTR uint8_t s_buf1_data[TFT_W * DISP_BUF_ROWS * DISP_PIXEL_BYTES] __attribute__((aligned(32)));
static EXT_RAM_BSS_ATTR uint8_t s_buf2_data[TFT_W * DISP_BUF_ROWS * DISP_PIXEL_BYTES] __attribute__((aligned(32)));
static lv_display_t *s_disp;

/* ── LVGL 互斥锁 ── */
static SemaphoreHandle_t s_lvgl_mux;

/* ── SPI flush 回调 ── */
static void disp_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    int w = lv_area_get_width(area);
    int h = lv_area_get_height(area);
    /* ST77916 QSPI expects big-endian RGB565; LVGL native is little-endian on
     * ESP32-S3. tft_write_rect_swap() byte-swaps while copying into the
     * internal DMA bounce buffer — avoids an extra in-place swap pass over
     * PSRAM (previously: swap PSRAM in place, then memcpy to bounce). */
    tft_write_rect_swap(area->x1, area->y1, w, h, (const uint16_t *)px_map);
    lv_display_flush_ready(disp);
}

static uint32_t lvgl_tick_get_cb(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

/* ── LVGL 定时器处理任务 ── */
static void lvgl_tick_task(void *arg)
{
    int tick = 0;
    while (1) {
        lvgl_port_lock();
        uint32_t wait_ms = lv_timer_handler();
        lvgl_port_unlock();
        /* lv_timer_handler() 返回距下一个到期的 ms 数：按需延时，空闲时不再
         * 每 5ms 空转一次（降低 LVGL 锁竞争与后台唤醒次数）。
         * 无定时器就绪（0xFFFFFFFF）或过长时封顶 20ms，保证新定时器/手势及时响应。 */
        if (wait_ms > 20) wait_ms = 20;
        if (wait_ms < 1) wait_ms = 1;
        if ((++tick % 3000) == 0) {
            ESP_LOGI("LVGL_TICK", "alive (heap=%d stack_hwm=%u)",
                     esp_get_free_heap_size(),
                     (unsigned)uxTaskGetStackHighWaterMark(NULL));
        }
        vTaskDelay(pdMS_TO_TICKS(wait_ms));
    }
}

/* ── 初始化 ── */
esp_err_t lvgl_port_init(int task_priority)
{
    /* 互斥锁 */
    s_lvgl_mux = xSemaphoreCreateMutex();
    if (!s_lvgl_mux) return ESP_FAIL;

    /* LVGL 初始化 */
    lv_init();
    lv_tick_set_cb(lvgl_tick_get_cb);

    /* 注册显示驱动 */
    s_disp = lv_display_create(TFT_W, TFT_H);
    if (!s_disp) goto fail;
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_flush_cb(s_disp, disp_flush);
    lv_display_set_buffers(s_disp, s_buf1_data, s_buf2_data, sizeof(s_buf1_data),
                           LV_DISPLAY_RENDER_MODE_PARTIAL);

    /* 内部 SRAM 栈（PSRAM 栈 + flash 操作 = 断言崩溃）*/
    size_t iram_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t iram_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    ESP_LOGI(TAG, "before tick task: internal_free=%u largest=%u",
             (unsigned)iram_free, (unsigned)iram_largest);
    lvgl_port_lock();
    BaseType_t ret = xTaskCreatePinnedToCore(
        lvgl_tick_task, "lvgl_tick", LVGL_TASK_STACK_BYTES, NULL,
        task_priority, NULL, 0);
    if (ret != pdPASS) {
        lvgl_port_unlock();
        ESP_LOGE(TAG, "lvgl_tick_task create FAILED (heap=%d int_free=%u int_largest=%u)",
                 esp_get_free_heap_size(), (unsigned)iram_free, (unsigned)iram_largest);
        goto fail;
    }

    /* The refresh task waits for the lock until display setup is complete. */
    esp_err_t touch_ret = lvgl_port_touch_init(s_disp);
    if (touch_ret != ESP_OK) {
        ESP_LOGW(TAG, "Touch input unavailable: %s", esp_err_to_name(touch_ret));
    }
    lvgl_port_ui_create();
    lvgl_port_unlock();

    ESP_LOGI(TAG, "LVGL ready (%dx%d, %dKB PSRAM canvas, EDMA direct flush)",
             TFT_W, TFT_H,
             (int)(2 * sizeof(s_buf1_data) / 1024));
    return ESP_OK;

fail:
    if (s_disp) {
        lv_display_delete(s_disp);
        s_disp = NULL;
    }
    lv_deinit();
    vSemaphoreDelete(s_lvgl_mux);
    s_lvgl_mux = NULL;
    return ESP_ERR_NO_MEM;
}

/* ── 互斥锁 ── */
void lvgl_port_lock(void)
{
    if (s_lvgl_mux) xSemaphoreTake(s_lvgl_mux, portMAX_DELAY);
}

void lvgl_port_unlock(void)
{
    if (s_lvgl_mux) xSemaphoreGive(s_lvgl_mux);
}
