/* DLNA MediaRenderer — GMF pipeline 播放
 *
 * 从 ESP-ADF 迁移到 ESP-GMF，保留 DLNA 协议逻辑不变。
 * 音频管线：io_http → aud_dec → aud_alc → aud_ch_cvt → aud_bit_cvt → io_codec_dev
 */

#include "esp_log.h"
#include "esp_pm.h"
#include "nvs_flash.h"
#include "board.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_random.h"
#include "esp_netif.h"
#include "esp_event.h"

/* GMF 音频框架 */
#include "esp_gmf_pipeline.h"
#include "esp_gmf_pool.h"
#include "esp_gmf_io_http.h"
#include "esp_gmf_io_codec_dev.h"
#include "esp_gmf_io_miplay.h"
#include "esp_gmf_audio_dec.h"
#include "esp_gmf_alc.h"
#include "esp_gmf_event.h"
#include "esp_gmf_info.h"
#include "esp_gmf_audio_element.h"
#include "gmf_loader_setup_defaults.h"

#include "custom_dlna.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "freertos/ringbuf.h"
#include "driver/gpio.h"
#include "echopal_board.h"
#include "tft_display.h"
#include "lvgl_port.h"
#include "lyrics_fetch.h"
#include "miplay.h"
#include "wifi_provision.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_jpeg_dec.h"
#include "webp/decode.h"
#include "mbedtls/base64.h"
#include <limits.h>
#include <string.h>
#include <strings.h>
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "mdns.h"
#include "esp_sntp.h"
#include "bat_monitor.h"
#include "chime.h"
#include "xiaoai_voice.h"
#include "xiaoai_a2a.h"
#include "xiaoai_aivs.h"
#include "xiaoai_miot.h"
#include "xiaomi_login_store.h"

#define lodepng_malloc(s)    heap_caps_malloc(s, MALLOC_CAP_SPIRAM)
#define lodepng_realloc(p,s) heap_caps_realloc(p, s, MALLOC_CAP_SPIRAM)
#define lodepng_calloc(n,s)  heap_caps_calloc(n, s, MALLOC_CAP_SPIRAM)
#define lodepng_free(p)      heap_caps_free(p)
#include "lvgl.h"
#include "libs/lodepng/lodepng.h"

static const char *TAG = "DLNA_APP";

/* PSRAM strdup：URI/元数据字符串统一放 PSRAM，节省内部 SRAM */
static char *strdup_psram(const char *s) {
    if (!s) return NULL;
    size_t len = strlen(s) + 1;
    char *p = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
    if (p) memcpy(p, s, len);
    return p;
}

#define DLNA_DEVICE_UUID "8db0797a-f01a-4949-8f59-51188b18180b"

/* ─────────────────────── 播放状态机 ─────────────────────── */
typedef enum {
    PS_NO_MEDIA      = -1,
    PS_STOPPED       = 0,
    PS_PLAYING       = 1,
    PS_PAUSED        = 2,
    PS_TRANSITIONING = 3,
} play_state_t;

/* GMF 音频管线 */
static esp_gmf_pipeline_handle_t s_pipe       = NULL;
static esp_gmf_task_handle_t     s_work_task  = NULL;
static esp_codec_dev_handle_t    s_codec_dev   = NULL;
static esp_gmf_element_handle_t  s_dec_el     = NULL;
static esp_gmf_element_handle_t  s_alc_el     = NULL;
static esp_gmf_pool_handle_t     s_pool       = NULL;

/* MiPlay GMF 管线：io_miplay → aud_dec → aud_alc → io_codec_dev */
static esp_gmf_pipeline_handle_t s_miplay_pipe  = NULL;
static esp_gmf_task_handle_t     s_miplay_task  = NULL;
static esp_gmf_element_handle_t  s_miplay_alc_el = NULL;
static RingbufHandle_t           s_ts_ringbuf    = NULL;

static SemaphoreHandle_t s_state_mux     = NULL;
static play_state_t  s_state             = PS_STOPPED;
static char         *s_track_uri         = NULL;
static int           s_vol               = 35;
static int           s_last_applied_vol  = 35;  /* 上次实际应用到 ALC 的音量 */
static int           s_mute              = 0;
/* I2S 时钟跟踪：避免重复重配 */
/* 断点续播：记住暂停/停止时的播放位置 */
static int           s_saved_pos_sec     = 0;
static int           s_pending_seek_sec  = 0;  /* 延迟到 RUNNING 状态再 seek */
static int           s_dur_cache_sec     = 0;  /* 最近一次有效时长（秒） */
static void deferred_seek_worker(void *arg);   /* 定义在 s_dur_cache_sec 之后 */
static char         *s_saved_uri         = NULL;
static unsigned long s_music_id          = 0;   /* 当前歌曲 ID，用于检测音质切换 */
/* 用于 GENA 去抖：相同状态不重复 notify */
static play_state_t  s_last_notified     = PS_STOPPED;
static char         *s_next_uri          = NULL;
static char         *s_next_metadata     = NULL;
/* 用户主动停止标志 */
static int           s_user_stopped      = 0;
/* 卡住暂停检测：记录非用户暂停的起始时间 */
static int64_t       s_stuck_paused_since = 0;
/* 歌词 UI 清除请求（新歌切歌时，UI 任务处理） */
static volatile bool s_lyrics_ui_clear_pending = false;
/* 歌词补取：会话重置/中途投屏后字段被清空，等标题到达时必须重新抓歌词。
 * 不然"播到一半再投屏"时手机只上报 position，永远等不到 new_track → 暂无歌词。 */
static volatile bool s_lyrics_refetch_pending = false;
/* 小米音箱模式：HyperAll REMOTE_SUBMIX 音频接管 */
static volatile bool s_xiaomi_speaker_mode = false;
/* MiPlay 媒体事件由网络任务投递，统一在 UI 任务中消费。 */
#define MIPLAY_MEDIA_QUEUE_LEN 8
static QueueHandle_t s_miplay_media_queue = NULL;
static StaticQueue_t s_miplay_media_queue_control;
static EXT_RAM_BSS_ATTR uint8_t s_miplay_media_queue_storage[
    MIPLAY_MEDIA_QUEUE_LEN * sizeof(miplay_media_event_t)];
static EXT_RAM_BSS_ATTR miplay_media_event_t s_miplay_media_event_work;
static EXT_RAM_BSS_ATTR miplay_media_event_t s_miplay_media_drop_work;
static volatile bool s_miplay_connected = false;
static volatile bool s_miplay_session_reset_pending = false;
static volatile int s_miplay_state = PS_STOPPED;  /* MiPlay 反控状态镜像，跨任务读写 */
static int s_miplay_position_ms = 0;
static int s_miplay_duration_ms = 0;
static int64_t s_miplay_position_anchor_us = 0;
static EXT_RAM_BSS_ATTR char s_miplay_id[64];
static EXT_RAM_BSS_ATTR char s_miplay_audio_id[64];
static EXT_RAM_BSS_ATTR char s_miplay_title[128];
static EXT_RAM_BSS_ATTR char s_miplay_artist[128];
static EXT_RAM_BSS_ATTR char s_miplay_album[128];
static EXT_RAM_BSS_ATTR char s_miplay_cover_url[MIPLAY_COVER_SOURCE_MAX];
/* 位置追踪：纯软件方案（参考 miair-next）
 * s_play_start_us / s_grace_until 是 int64_t，32 位 MCU 上读写为两条指令，
 * 会被更高优先级任务抢占撕裂（高低半字混合 → 进度计算荒谬）。
 * 必须通过 pos_* 访问器在临界区内读写。 */
static int64_t        s_play_start_us     = 0;   /* 播放开始时间（esp_timer us），0=未在播放 */
static int64_t        s_grace_until       = 0;   /* 宽限期截止（esp_timer us） */
static int            s_accumulated_ms    = 0;   /* 累计已播放 ms（暂停/停止时冻结） */

static portMUX_TYPE s_pos_mux = portMUX_INITIALIZER_UNLOCKED;

static inline int64_t pos_load_i64(int64_t *v)
{
    portENTER_CRITICAL(&s_pos_mux);
    int64_t r = *v;
    portEXIT_CRITICAL(&s_pos_mux);
    return r;
}

static inline void pos_store_i64(int64_t *v, int64_t val)
{
    portENTER_CRITICAL(&s_pos_mux);
    *v = val;
    portEXIT_CRITICAL(&s_pos_mux);
}
static char          *s_playing_uri       = NULL; /* 当前音频管道实际加载的 URI，用于检测暂停时切歌 */
/* 主动播完检测（参考 miair-next _check_play_status）：
 * 软件位置接近曲末但底层未触发 FINISHED 时的兜底，避免控制器等不到 STOPPED 不切歌 */
static int             s_near_end_count    = 0;   /* 连续接近曲末的 tick 数 */
static volatile int    s_media_generation  = 0;   /* 媒体代数：每次新 URI +1，异步任务校验 */
static volatile int   s_album_art_gen = 0;  /* 封面任务代次，切歌时递增取消旧任务 */
/* 封面 worker 任务：队列驱动 + PSRAM 栈（避免内部 SRAM 碎片导致任务创建失败）。
 * ★ 对齐参考工程 esp_miplay-main/dlna.c:154 的 80KB。原为 256KB（3.2 倍虚开）：
 *   同一条封面解码路径（lodepng/zlib inflate）在参考工程 80KB 下可跑通，
 *   256KB 只是推高创建时的 memset 开销并占用 PSRAM cache 映射，无实际收益。 */
#define ALBUM_ART_QUEUE_LEN 1
#define ALBUM_ART_TASK_STACK_BYTES      (80U * 1024U)
#define DLNA_DELAYED_STOP_STACK_BYTES   (12U * 1024U)
#define DLNA_UI_UPDATE_STACK_BYTES      (24U * 1024U)
static QueueHandle_t  s_album_art_queue = NULL;
static TaskHandle_t   s_album_art_task = NULL;


/* ── 工具：获取字符串形式的 DLNA 状态 ── */
static const char *state_str(play_state_t s)
{
    switch (s) {
        case PS_PLAYING:       return "PLAYING";
        case PS_PAUSED:        return "PAUSED_PLAYBACK";
        case PS_NO_MEDIA:      return "NO_MEDIA_PRESENT";
        case PS_TRANSITIONING: return "TRANSITIONING";
        default:               return "STOPPED";
    }
}

static void dlna_delete_current_task(void)
{
    TaskHandle_t current = xTaskGetCurrentTaskHandle();
    StackType_t *stack = NULL;
    StaticTask_t *tcb = NULL;

    if (xTaskGetStaticBuffers(current, &stack, &tcb) == pdTRUE) {
        vTaskDeleteWithCaps(current);
    } else {
        vTaskDelete(NULL);
    }
}

static BaseType_t dlna_create_task(TaskFunction_t task, const char *name,
                                   uint32_t stack_bytes, void *arg,
                                   UBaseType_t priority, TaskHandle_t *handle,
                                   BaseType_t core)
{
    const uint32_t stack_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;

    if (handle) *handle = NULL;
    BaseType_t ret = xTaskCreatePinnedToCoreWithCaps(task, name, stack_bytes,
                                                     arg, priority, handle,
                                                     core, stack_caps);
    if (ret == pdPASS) {
        ESP_LOGI(TAG, "Task %s created with PSRAM stack (%u bytes)",
                 name, (unsigned)stack_bytes);
        return ret;
    }

    ESP_LOGW(TAG, "Task %s PSRAM stack creation failed; trying internal stack",
             name);
    ret = xTaskCreatePinnedToCore(task, name, stack_bytes, arg,
                                  priority, handle, core);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Task %s creation failed (stack=%u bytes)",
                 name, (unsigned)stack_bytes);
    }
    return ret;
}

/* ── Wi-Fi 省电模式：按播放状态自适应 ──
 * 实时音频流用 WIFI_PS_NONE（避免 DTIM 休眠引入的接收延迟 → 卡顿/爆音）；
 * 空闲/暂停/待机降到 WIFI_PS_MIN_MODEM（按 DTIM 周期醒来，射频间歇休眠）。
 * 注：ESP-IDF 要求 station 开启 modem-sleep 才支持自动 Light-sleep 协同；
 * 常开 WIFI_PS_NONE 会让空闲态也一直占着射频。 */
static void wifi_ps_update(bool realtime)
{
    wifi_ps_type_t want = realtime ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM;
    wifi_ps_type_t cur;
    if (esp_wifi_get_ps(&cur) == ESP_OK && cur == want) return;
    if (esp_wifi_set_ps(want) == ESP_OK) {
        ESP_LOGI(TAG, "WiFi PS -> %s", realtime ? "NONE (realtime)"
                                                 : "MIN_MODEM (power-save)");
    }
}

/* ── 写状态（持锁）── */
static void set_state(play_state_t s)
{
    if (s_state_mux) xSemaphoreTake(s_state_mux, portMAX_DELAY);
    s_state = s;
    if (s_state_mux) xSemaphoreGive(s_state_mux);

    /* 播放状态变化即刻切换 Wi-Fi 省电档（MiPlay 镜像状态也计入） */
    bool realtime = (s == PS_PLAYING || s == PS_TRANSITIONING) ||
                    (s_miplay_connected &&
                     (s_miplay_state == PS_PLAYING || s_miplay_state == PS_TRANSITIONING));
    wifi_ps_update(realtime);

    /* GENA: 只有真正的状态变迁才 notify (async: safe from esp_audio task) */
    if (s != s_last_notified) {
        s_last_notified = s;
        custom_dlna_notify_transport_state_async();
    }
}

/* ── 读状态（持锁）── */
static play_state_t get_state(void)
{
    play_state_t s;
    if (s_state_mux) xSemaphoreTake(s_state_mux, portMAX_DELAY);
    s = s_state;
    if (s_state_mux) xSemaphoreGive(s_state_mux);
    return s;
}

/* ── Delayed STOPPED notification (forward decl) ── */
typedef struct { int generation; } finish_arg_t;
static void delayed_stop_notify(void *arg);
static void schedule_delayed_stop_notify(void);
void sntp_time_start(void);
static void start_charge_monitor(void);
/* UI 刷新任务句柄：按钮按下时通知它立刻刷新（避免等满 40ms 轮询周期）。
 * 声明前置——按钮回调在文件中部就要用到它。 */

static TaskHandle_t s_ui_update_task = NULL;
static void cb_play(void);
static void cb_next(void);
static void cb_previous(void);
static void cb_play_toggle(void);
static void dlna_on_miplay_media(const miplay_media_event_t *event);
static void dlna_on_miplay_media_start(bool start);
static void on_miplay_vol_changed(uint32_t vol_percent);
static void miplay_pipeline_init(void);
static void miplay_pipeline_start(void);
static void miplay_pipeline_stop(void);
static esp_gmf_err_t miplay_pipeline_event_cb(esp_gmf_event_pkt_t *event, void *ctx);
static void fetch_album_art_async(const char *url);
static void dlna_detach_miplay_if_active(void);

static void schedule_delayed_stop_notify(void)
{
    finish_arg_t *fa = malloc(sizeof(finish_arg_t));
    if (!fa) {
        ESP_LOGW(TAG, "Finish notify arg alloc failed");
        return;
    }
    fa->generation = s_media_generation;
    if (dlna_create_task(delayed_stop_notify, "stop_dly",
                         DLNA_DELAYED_STOP_STACK_BYTES, fa,
                         5, NULL, 1) != pdPASS) {
        free(fa);
    }
}

/* ─────────────────────── GMF pipeline 事件回调 ─────────────────────── */
/* 延迟 seek worker（对齐 cb_seek 的成熟路径）：
 * GMF 的 pipeline_seek 只接受 PAUSED/STOPPED/FINISHED，播放中（RUNNING/OPENING）
 * 直接 seek 会被拒。所以照搬 cb_seek：先 pause → 按字节 seek → 再 resume。
 * 字节偏移优先用 HTTP IO 的 file_info（真实文件大小），缺省按 16KB/s 估算。
 * 注意：FreeRTOS 任务绝不能 return，结束时必须 vTaskDelete(NULL)。 */
static void deferred_seek_worker(void *arg)
{
    int sec = *(int *)arg;
    free(arg);

    if (s_pipe && get_state() == PS_PLAYING) {
        s_media_generation++;
        esp_gmf_pipeline_pause(s_pipe);
        vTaskDelay(pdMS_TO_TICKS(100));

        uint64_t byte_pos = 0;
        esp_gmf_info_file_t file_info = {0};
        esp_gmf_io_handle_t in_io = ESP_GMF_PIPELINE_GET_IN_INSTANCE(s_pipe);
        if (in_io) {
            esp_gmf_io_get_info(in_io, &file_info);
        }
        if (file_info.size > 0 && s_dur_cache_sec > 0) {
            byte_pos = ((uint64_t)sec * file_info.size) / s_dur_cache_sec;
        } else {
            byte_pos = (uint64_t)sec * 16000;  /* 粗略估算 128kbps MP3 */
        }

        esp_gmf_err_t err = esp_gmf_pipeline_seek(s_pipe, byte_pos);
        ESP_LOGI(TAG, "Deferred seek: %d s → byte %llu (err=%d)", sec, byte_pos, err);
        vTaskDelay(pdMS_TO_TICKS(50));
        esp_gmf_pipeline_resume(s_pipe);
        pos_store_i64(&s_play_start_us, esp_timer_get_time());
    }
    dlna_delete_current_task();
}

static esp_gmf_err_t pipeline_event_cb(esp_gmf_event_pkt_t *event, void *ctx)
{
    (void)ctx;
    if (!event) return ESP_GMF_ERR_OK;

    if (event->type == ESP_GMF_EVT_TYPE_CHANGE_STATE) {
        esp_gmf_event_state_t st = (esp_gmf_event_state_t)event->sub;
        ESP_LOGD(TAG, "GMF event: state=%s", esp_gmf_event_get_state_str(st));

        switch (st) {
            case ESP_GMF_EVENT_STATE_RUNNING:
                set_state(PS_PLAYING);
                if (pos_load_i64(&s_play_start_us) == 0) {
                    pos_store_i64(&s_play_start_us, esp_timer_get_time());
                }
                /* 延迟 seek：GMF 的 pipeline_seek 只接受 PAUSED/STOPPED/FINISHED，
                 * 管线刚 run 完处于 OPENING，立即 seek 会被拒（实测踩坑）。
                 * 投递独立 worker 走 cb_seek 同款路径：pause → seek → resume。 */
                if (s_pending_seek_sec > 0) {
                    int sec = s_pending_seek_sec;
                    s_pending_seek_sec = 0;
                    int *sec_arg = malloc(sizeof(int));
                    if (sec_arg) {
                        *sec_arg = sec;
                        if (dlna_create_task(deferred_seek_worker, "dlna_seek",
                                             4096, sec_arg, 5, NULL, 0) != pdPASS) {
                            free(sec_arg);
                        }
                    }
                }
                break;
            case ESP_GMF_EVENT_STATE_PAUSED:
                if (s_user_stopped) set_state(PS_PAUSED);
                break;
            case ESP_GMF_EVENT_STATE_STOPPED:
                /* Grace 保护期内忽略降级事件（旧管线的残留事件） */
                if (esp_timer_get_time() < pos_load_i64(&s_grace_until)) {
                    ESP_LOGD(TAG, "STOPPED ignored (grace period)");
                    break;
                }
                if (get_state() != PS_PAUSED) set_state(PS_STOPPED);
                break;
            case ESP_GMF_EVENT_STATE_FINISHED:
                if (get_state() == PS_PAUSED) break;
                /* 小米音箱模式：流结束 → 自动退出 */
                if (s_xiaomi_speaker_mode) {
                    s_xiaomi_speaker_mode = false;
                    ESP_LOGI(TAG, "=== 小米音箱模式 DEACTIVATED (stream finished) ===");
                    lvgl_port_lock();
                    lvgl_port_ui_set_speaker_mode(false);
                    lvgl_port_unlock();
                    custom_dlna_set_music_source(MUSIC_SRC_NETEASE);
                }
                schedule_delayed_stop_notify();
                break;
            case ESP_GMF_EVENT_STATE_ERROR:
                if (esp_timer_get_time() < pos_load_i64(&s_grace_until)) {
                    ESP_LOGD(TAG, "ERROR ignored (grace period)");
                    break;
                }
                /* 小米音箱模式：流中断 → 自动退出 */
                if (s_xiaomi_speaker_mode) {
                    s_xiaomi_speaker_mode = false;
                    ESP_LOGI(TAG, "=== 小米音箱模式 DEACTIVATED (stream error) ===");
                    lvgl_port_lock();
                    lvgl_port_ui_set_speaker_mode(false);
                    lvgl_port_unlock();
                    custom_dlna_set_music_source(MUSIC_SRC_NETEASE);
                }
                set_state(PS_STOPPED);
                break;
            default:
                break;
        }
    } else if (event->type == ESP_GMF_EVT_TYPE_REPORT_INFO
               && event->sub == ESP_GMF_INFO_SOUND) {
        /* 解码器报告音频信息 → 原子重配 I2S（参照 FAKE_POD_NANO） */
        if (event->payload && event->payload_size >= sizeof(esp_gmf_info_sound_t)) {
            esp_gmf_info_sound_t info;
            memcpy(&info, event->payload, sizeof(info));
            int rate = info.sample_rates;
            int bits = info.bits;
            int ch   = info.channels;
            if (rate <= 0) rate = 48000;
            if (bits != 16 && bits != 24 && bits != 32) bits = 16;
            if (ch <= 0 || ch > 2) ch = 2;
            ESP_LOGI(TAG, "Audio info: %d Hz, %d ch, %d bit", rate, ch, bits);
            audio_out_set_clk(NULL, rate, ch, bits);
        }
    }
    return ESP_GMF_ERR_OK;
}

/* ─────────────────────── DLNA 回调桥 ─────────────────────── */
static bool is_video_uri(const char *uri);  /* forward decl */

static const char *cb_get_transport_state(void)
{
    /* 宽限期内：切歌/seek 进行中，强制报告 PLAYING，防止手机 poll 看到中间状态
     * （对齐 miair-next _play_grace_until 机制） */
    if (esp_timer_get_time() < pos_load_i64(&s_grace_until)) {
        play_state_t st = get_state();
        if (st == PS_PLAYING || st == PS_STOPPED || st == PS_TRANSITIONING) {
            return "PLAYING";
        }
    }
    return state_str(get_state());
}
static const char *cb_get_uri(void)             { return s_track_uri ? s_track_uri : ""; }

static int cb_get_position_sec(void)
{
    if (get_state() == PS_PLAYING && pos_load_i64(&s_play_start_us) > 0) {
        int elapsed_ms = (int)((esp_timer_get_time() - pos_load_i64(&s_play_start_us)) / 1000LL);
        return (s_accumulated_ms + elapsed_ms) / 1000;
    }
    return s_accumulated_ms / 1000;
}

static int cb_get_position_ms(void)
{
    if (get_state() == PS_PLAYING && pos_load_i64(&s_play_start_us) > 0) {
        int elapsed_ms = (int)((esp_timer_get_time() - pos_load_i64(&s_play_start_us)) / 1000LL);
        return s_accumulated_ms + elapsed_ms;
    }
    return s_accumulated_ms;
}

/* ── 当前歌曲信息（从 DIDL-Lite metadata 解析）── */
static EXT_RAM_BSS_ATTR char s_cur_title[128];
static EXT_RAM_BSS_ATTR char s_cur_artist[128];

/* ── HTML 转义还原（DIDL-Lite 经过 HTML 编码）── */
static void html_unescape(char *dst, int dst_size, const char *src, int src_len)
{
    int di = 0;
    for (int i = 0; i < src_len && di < dst_size - 1; i++) {
        if (src[i] == '&') {
            if (strncmp(&src[i], "&amp;", 5) == 0)      { dst[di++] = '&';  i += 4; }
            else if (strncmp(&src[i], "&lt;", 4) == 0)   { dst[di++] = '<';  i += 3; }
            else if (strncmp(&src[i], "&gt;", 4) == 0)   { dst[di++] = '>';  i += 3; }
            else if (strncmp(&src[i], "&quot;", 6) == 0)  { dst[di++] = '"';  i += 5; }
            else if (strncmp(&src[i], "&apos;", 6) == 0)  { dst[di++] = '\''; i += 5; }
            else { dst[di++] = src[i]; }
        } else {
            dst[di++] = src[i];
        }
    }
    dst[di] = '\0';
}

/* 从 DIDL-Lite XML 中提取标签内容（HTML 转义版本） */
static int extract_tag(char *out, int out_size, const char *xml, const char *tag)
{
    /* 搜索 &lt;tagname...&gt; 或 &lt;tagname/&gt;（支持标签带属性） */
    char open_pat[48], close[48];
    snprintf(open_pat, sizeof(open_pat), "&lt;%s", tag);
    snprintf(close, sizeof(close), "&lt;/%s&gt;", tag);

    const char *p = strstr(xml, open_pat);
    if (!p) {
        /* 未转义形式 <tagname...> */
        char open2[32], close2[32];
        snprintf(open2, sizeof(open2), "<%s", tag);
        snprintf(close2, sizeof(close2), "</%s>", tag);
        p = strstr(xml, open2);
        if (!p) return -1;
        p += strlen(open2);
        while (*p && *p != '>' && !(*p == '/' && *(p+1) == '>')) p++;
        if (*p == '>') p++;
        else if (*p == '/') p += 2;
        if (!*p) return -1;
        const char *end = strstr(p, close2);
        if (!end) return -1;
        html_unescape(out, out_size, p, end - p);
        return 0;
    }
    /* 跳过 &lt;tagname，找到下一个 &gt; 或 > */
    p += strlen(open_pat);
    while (*p) {
        if (strncmp(p, "&gt;", 4) == 0) { p += 4; break; }
        if (*p == '>') { p++; break; }
        if (*p == '/' && *(p+1) == '>') { p += 2; break; }
        p++;
    }
    if (!*p) return -1;
    const char *end = strstr(p, close);
    if (!end) return -1;
    html_unescape(out, out_size, p, end - p);
    return 0;
}

static void parse_duration_from_metadata(const char *meta)
{
    if (!meta) return;
    /* 搜索 duration=&quot; （HTML 转义的引号） */
    const char *p = strstr(meta, "duration=&quot;");
    if (!p) {
        /* 也尝试未转义的形式 */
        p = strstr(meta, "duration=\"");
        if (!p) return;
        p += 10;
    } else {
        p += 15; /* skip 'duration=&quot;' */
    }
    int h = 0, m = 0, s = 0;
    if (sscanf(p, "%d:%d:%d", &h, &m, &s) >= 2) {
        int total = h * 3600 + m * 60 + s;
        if (total > 0) {
            s_dur_cache_sec = total;
            ESP_LOGI(TAG, "Parsed duration from metadata: %02d:%02d:%02d = %d sec",
                     h, m, s, total);
        }
    }
}

static int cb_get_duration_sec(void)
{
    /* 只有无媒体时才返回 0；STOPPED 时保留 metadata 时长
     * （网易云 Stop→SetURI→Play 连发，轮询落在 STOPPED 间隙会误报 0）
     * 优先返回从 metadata 解析的时长（准确），
     * 不再依赖 esp_audio_duration_get（返回的是解码累计时间，不是歌曲时长） */
    play_state_t st = get_state();
    if (st == PS_NO_MEDIA) return 0;
    return s_dur_cache_sec;
}

static int cb_get_volume(void) { return s_mute ? 0 : s_vol; }

/* ── 音量百分比 → ALC 增益(dB) 感知曲线 ──
 * 原来的 -(100-v)^2*30/10000 是"反向"的：低音量区斜率太平（1%→10% 只差 5dB），
 * 且 100% 就到顶，浪费了 ALC 的正增益余量。
 * 改为对数型感知曲线（人耳响度近似 dB 线性）：
 *   - 低音量压得更低（1% ≈ -63dB，原来只有 -29dB）
 *   - 高音量给正增益（100% = +6dB，原来是 0dB）
 * ALC 合法范围 [-64, 63]，低于 -64 视为静音。表内线性插值。 */
static const int8_t s_vol_curve[11] = {
    -64,  /*   0% */
    -50,  /*  10% */
    -38,  /*  20% */
    -28,  /*  30% */
    -19,  /*  40% */
    -11,  /*  50% */
     -5,  /*  60% */
      0,  /*  70% */
     +2,  /*  80% */
     +4,  /*  90% */
     +6,  /* 100% */
};

static int vol_percent_to_alc_gain(int percent)
{
    if (percent <= 0) return -64;
    if (percent >= 100) return (int)s_vol_curve[10];
    int idx  = percent / 10;
    int frac = percent % 10;
    int a = (int)s_vol_curve[idx];
    int b = (int)s_vol_curve[idx + 1];
    return a + (b - a) * frac / 10;
}
static int cb_get_mute(void)   { return s_mute; }

/* ── 自定义 vol_set：映射 0-100 到 ALC 增益
 *    平方曲线：低音量时下降更慢，保留更多有效位
 *    vol=100 → 0dB, vol=50 → -7.5dB, vol=0 → -64dB（静音）
 */
static esp_err_t _my_vol_set(void *handle, int volume)
{
    if (!s_alc_el) {
        ESP_LOGW(TAG, "_my_vol_set: s_alc_el is NULL, volume=%d", volume);
        return ESP_ERR_INVALID_STATE;
    }
    int alc_gain = vol_percent_to_alc_gain(volume);
    esp_gmf_alc_set_gain_all(s_alc_el, (int8_t)alc_gain);
    ESP_LOGI(TAG, "vol=%d -> alc_gain=%d", volume, alc_gain);
    return ESP_OK;
}

static esp_err_t _my_vol_get(void *handle, int *volume)
{
    if (volume) *volume = s_vol;
    return ESP_OK;
}

/* ── 把音量 / 静音状态落到 ALC 并通知 GENA ── */
static void apply_volume_hw(void)
{
    int hw = s_mute ? 0 : s_vol;
    _my_vol_set(NULL, hw);
    audio_out_set_sw_volume(hw);  /* TTS/chime 同步 */
    custom_dlna_notify_rcs();
}

/* ── 按模式切配置：音乐源检测 + 模式切换 ── */

/* 不区分大小写的子串搜索 */
static bool str_has(const char *s, const char *sub)
{
    if (!s || !sub) return false;
    size_t slen = strlen(s), sublen = strlen(sub);
    if (sublen > slen) return false;
    for (size_t i = 0; i <= slen - sublen; i++) {
        if (strncasecmp(&s[i], sub, sublen) == 0) return true;
    }
    return false;
}

/* 从 URI + User-Agent + 签名检测音乐源，设置模式并切换 UI */
static void detect_and_apply_music_source(const char *uri)
{
    music_source_t src = MUSIC_SRC_NETEASE;  /* 默认网易云配置 */
    bool was_speaker = s_xiaomi_speaker_mode;

    if (uri && strstr(uri, ":8090")) {
        /* 小米音箱模式：HyperAll REMOTE_SUBMIX 流走 8090 端口 */
        src = MUSIC_SRC_SPEAKER;
        if (!was_speaker) {
            ESP_LOGI(TAG, "=== 小米音箱模式 ACTIVATED ===");
            lvgl_port_lock();
            lvgl_port_ui_set_speaker_mode(true);
            lvgl_port_unlock();
        }
        s_xiaomi_speaker_mode = true;
    } else {
        /* 非音箱模式，检测来源 */
        if (was_speaker) {
            ESP_LOGI(TAG, "=== 小米音箱模式 DEACTIVATED ===");
            lvgl_port_lock();
            lvgl_port_ui_set_speaker_mode(false);
            lvgl_port_unlock();
        }
        s_xiaomi_speaker_mode = false;

        /* 音乐指纹检测 — 参考反编译项目 FUN_000c74dc（User-Agent 链式匹配）
         * QQ系列: qqmusic / qqmusic.qq.com / aqqmusic.tc.qq.com / music.tc.qq.com / qq_music / qq_realtime
         * 网易云: cloudmusic / netease / netease_music
         * B站: bilibili / b23.tv
         * 酷狗: kugou / kugou.com
         * 酷我: kuwo / kuwo.cn
         * 喜马拉雅: ximalaya / ximalaya.com */
        const char *ua = custom_dlna_get_user_agent();
        if (str_has(uri, "qqmusic") || str_has(uri, "qq_music") || str_has(uri, "qq_realtime") ||
            str_has(uri, "tc.qq.com") ||
            str_has(ua, "qqmusic") || str_has(ua, "aqqmusic") || str_has(ua, "qq music")) {
            src = MUSIC_SRC_QQ;
            ESP_LOGI(TAG, "Music source: QQ (uri=%s ua=%s)", uri ? uri : "", ua ? ua : "");
        } else if (str_has(ua, "bilibili") || str_has(uri, "bilibili") || str_has(uri, "b23.tv")) {
            src = MUSIC_SRC_BILIBILI;
            ESP_LOGI(TAG, "Music source: Bilibili (ua=%s)", ua ? ua : "");
        } else if (str_has(ua, "kugou") || str_has(uri, "kugou.com") || str_has(uri, "kugou")) {
            src = MUSIC_SRC_KUGOU;
            ESP_LOGI(TAG, "Music source: Kugou (ua=%s)", ua ? ua : "");
        } else if (str_has(ua, "kuwo") || str_has(uri, "kuwo.cn") || str_has(uri, "kuwo")) {
            src = MUSIC_SRC_KUWO;
            ESP_LOGI(TAG, "Music source: Kuwo (ua=%s)", ua ? ua : "");
        } else if (str_has(ua, "ximalaya") || str_has(uri, "ximalaya.com") || str_has(uri, "ximalaya")) {
            src = MUSIC_SRC_XIMALAYA;
            ESP_LOGI(TAG, "Music source: Ximalaya (ua=%s)", ua ? ua : "");
        }
    }

    custom_dlna_set_music_source(src);
}

static int clamp_miplay_ms(int64_t value)
{
    if (value <= 0) return 0;
    if (value > INT_MAX) return INT_MAX;
    return (int)value;
}

static int get_miplay_position_ms(void)
{
    int64_t position = s_miplay_position_ms;
    if (s_miplay_state == PS_PLAYING && s_miplay_position_anchor_us > 0) {
        position += (esp_timer_get_time() - s_miplay_position_anchor_us) / 1000LL;
    }
    if (s_miplay_duration_ms > 0 && position > s_miplay_duration_ms)
        position = s_miplay_duration_ms;
    return clamp_miplay_ms(position);
}

static void reset_miplay_media_locked(void)
{
    s_miplay_id[0] = '\0';
    s_miplay_audio_id[0] = '\0';
    s_miplay_title[0] = '\0';
    s_miplay_artist[0] = '\0';
    s_miplay_album[0] = '\0';
    s_miplay_cover_url[0] = '\0';
    s_miplay_state = PS_STOPPED;
    s_miplay_position_ms = 0;
    s_miplay_duration_ms = 0;
    s_miplay_position_anchor_us = 0;
    lyrics_clear();
    lvgl_port_ui_lyrics_clear();
    lvgl_port_ui_clear_cover();
    lvgl_port_ui_set_title("Xiaomi Speaker");
    lvgl_port_ui_set_artist("Waiting...");
    /* 字段已清空，后续标题到达时必须补一次歌词抓取 */
    s_lyrics_refetch_pending = true;
}

/* 只在 UI 任务中调用；调用者已持有 LVGL 锁。 */
static void consume_miplay_media_events_locked(void)
{
    if (s_miplay_session_reset_pending) {
        s_miplay_session_reset_pending = false;
        reset_miplay_media_locked();
    }
    if (!s_miplay_media_queue) return;
    miplay_media_event_t *event = &s_miplay_media_event_work;

    /* 断开后只丢弃网络任务尚未消费的旧事件，不能把它带回普通 DLNA UI。 */
    if (!s_miplay_connected) {
        while (xQueueReceive(s_miplay_media_queue, event, 0) == pdTRUE) {}
        return;
    }

    while (xQueueReceive(s_miplay_media_queue, event, 0) == pdTRUE) {
        if ((event->changed & MIPLAY_MEDIA_CHANGED_FIRST_PACKET) && miplay_is_audio_paused()) {
            continue;
        }
        bool event_has_position = (event->changed & MIPLAY_MEDIA_CHANGED_POSITION) != 0;
        bool id_changed = (event->changed & MIPLAY_MEDIA_CHANGED_ID) &&
                          event->id[0] && strcmp(s_miplay_id, event->id) != 0;
        bool audio_id_changed = (event->changed & MIPLAY_MEDIA_CHANGED_AUDIO_ID) &&
                                event->audio_id[0] &&
                                strcmp(s_miplay_audio_id, event->audio_id) != 0;
        bool title_changed = (event->changed & MIPLAY_MEDIA_CHANGED_TITLE) &&
                             event->title[0] && strcmp(s_miplay_title, event->title) != 0;
        bool cover_changed = (event->changed & MIPLAY_MEDIA_CHANGED_COVER_URL) &&
                             event->cover_url[0] && s_miplay_cover_url[0] &&
                             strcmp(s_miplay_cover_url, event->cover_url) != 0;
        bool duration_changed = (event->changed & MIPLAY_MEDIA_CHANGED_DURATION) &&
                                event->duration_ms > 0 && s_miplay_duration_ms > 0 &&
                                clamp_miplay_ms(event->duration_ms) != s_miplay_duration_ms;
        /* id/封面/标题/时长变了才是切歌。
         * 车载蓝牙会把歌词行塞进标题（s_miplay_title 为空时收到首条标题），
         * 该场景由 (title_changed && !s_miplay_title[0]) 覆盖；
         * 正常投歌时标题变化本身就是切歌信号（同专辑切歌手机不上报新 id，
         * 只换 title/album/duration，实测 Cage↔Unti-L 互切全靠 title 判定）。 */
        bool new_track = id_changed || audio_id_changed || cover_changed ||
                         duration_changed || title_changed;
        bool lyric_as_title = title_changed && s_miplay_title[0] && !new_track;
        if (lyric_as_title)
            ESP_LOGI(TAG, "MiPlay lyric-as-title: %.48s", event->title);
        if (new_track)
            ESP_LOGI(TAG, "MiPlay new_track: id=%d audio_id=%d cover=%d dur=%d title=%d (%.24s)",
                     (int)id_changed, (int)audio_id_changed, (int)cover_changed,
                     (int)duration_changed, (int)title_changed, event->title);

        if (new_track) {
            /* 只有身份真正变化才清理旧歌；空字段不能把新收到的元数据抹掉。 */
            s_miplay_id[0] = '\0';
            s_miplay_audio_id[0] = '\0';
            s_miplay_title[0] = '\0';
            s_miplay_artist[0] = '\0';
            s_miplay_album[0] = '\0';
            s_miplay_cover_url[0] = '\0';
            s_miplay_duration_ms = 0;
            s_miplay_position_ms = 0;
            s_miplay_position_anchor_us = 0;
            lyrics_clear();
            lvgl_port_ui_lyrics_clear();
            s_album_art_gen++;
            lvgl_port_ui_clear_cover();
            lvgl_port_ui_set_title("Xiaomi Speaker");
            lvgl_port_ui_set_artist("Waiting...");
            s_lyrics_ui_clear_pending = false;
            /* 切歌清空后标题可能要等下一个事件才到，置位保证补抓 */
            s_lyrics_refetch_pending = true;
        }

        if ((event->changed & MIPLAY_MEDIA_CHANGED_ID) && event->id[0]) {
            strncpy(s_miplay_id, event->id, sizeof(s_miplay_id) - 1);
            s_miplay_id[sizeof(s_miplay_id) - 1] = '\0';
        }
        if ((event->changed & MIPLAY_MEDIA_CHANGED_AUDIO_ID) && event->audio_id[0]) {
            strncpy(s_miplay_audio_id, event->audio_id, sizeof(s_miplay_audio_id) - 1);
            s_miplay_audio_id[sizeof(s_miplay_audio_id) - 1] = '\0';
        }
        if ((event->changed & MIPLAY_MEDIA_CHANGED_TITLE) && event->title[0]) {
            strncpy(s_miplay_title, event->title, sizeof(s_miplay_title) - 1);
            s_miplay_title[sizeof(s_miplay_title) - 1] = '\0';
        }
        if ((event->changed & MIPLAY_MEDIA_CHANGED_ARTIST) && event->artist[0] &&
            (!lyric_as_title || !s_miplay_artist[0])) {
            strncpy(s_miplay_artist, event->artist, sizeof(s_miplay_artist) - 1);
            s_miplay_artist[sizeof(s_miplay_artist) - 1] = '\0';
        }
        if ((event->changed & MIPLAY_MEDIA_CHANGED_ALBUM) && event->album[0] &&
            (!lyric_as_title || !s_miplay_album[0])) {
            strncpy(s_miplay_album, event->album, sizeof(s_miplay_album) - 1);
            s_miplay_album[sizeof(s_miplay_album) - 1] = '\0';
        }
        bool cover_same = false;
        if ((event->changed & MIPLAY_MEDIA_CHANGED_COVER_URL) && event->cover_url[0]) {
            cover_same = s_miplay_cover_url[0] &&
                         strcmp(s_miplay_cover_url, event->cover_url) == 0;
            if (!cover_same) {
                strncpy(s_miplay_cover_url, event->cover_url, sizeof(s_miplay_cover_url) - 1);
                s_miplay_cover_url[sizeof(s_miplay_cover_url) - 1] = '\0';
            }
        }
        if ((event->changed & MIPLAY_MEDIA_CHANGED_DURATION) && event->duration_ms > 0)
            s_miplay_duration_ms = clamp_miplay_ms(event->duration_ms);
        if (event->changed & MIPLAY_MEDIA_CHANGED_POSITION) {
            s_miplay_position_ms = clamp_miplay_ms(event->position_ms);
            if (s_miplay_state == PS_PLAYING)
                s_miplay_position_anchor_us = esp_timer_get_time();
        }
        if (event->changed & MIPLAY_MEDIA_CHANGED_PLAYER_STATE) {
            /* 只在状态有效时采纳. 协议层可能给出 MIPLAY_PLAYER_STATE_UNKNOWN(-1),
             * 直接写入会让 s_miplay_state 落到 -1, 进而被 UI 的 (state != 0)
             * 判成"播放中", 使屏保永不触发. 无效值保持原状态不变. */
            if (event->player_state >= PS_STOPPED &&
                event->player_state <= PS_TRANSITIONING) {
                int frozen_position = get_miplay_position_ms();
                s_miplay_state = event->player_state;
                if (s_miplay_state == PS_PLAYING) {
                    s_miplay_position_anchor_us = esp_timer_get_time();
                } else {
                    if (!event_has_position) s_miplay_position_ms = frozen_position;
                    s_miplay_position_anchor_us = 0;
                }
            } else {
                ESP_LOGW(TAG, "MiPlay player_state invalid (%d), keep %d",
                         event->player_state, s_miplay_state);
            }
        }

        if (new_track && !event_has_position &&
            !(event->changed & MIPLAY_MEDIA_CHANGED_PLAYER_STATE)) {
            s_miplay_position_ms = 0;
            s_miplay_position_anchor_us = s_miplay_state == PS_PLAYING ?
                                           esp_timer_get_time() : 0;
        }
        if ((event->changed & MIPLAY_MEDIA_CHANGED_TITLE) && s_miplay_title[0])
            lvgl_port_ui_set_title(s_miplay_title);
        if ((event->changed & MIPLAY_MEDIA_CHANGED_ARTIST) && s_miplay_artist[0] && !lyric_as_title)
            lvgl_port_ui_set_artist(s_miplay_artist);
        if ((event->changed & MIPLAY_MEDIA_CHANGED_COVER_URL) && event->cover_url[0] && !cover_same) {
            s_album_art_gen++;
            fetch_album_art_async(s_miplay_cover_url);
        }

        /* 只要标题到位就该抓歌词：正常切歌走 new_track，
         * 中途投屏/字段被重置后靠 s_lyrics_refetch_pending 补触发。 */
        if (s_miplay_title[0] && (new_track || s_lyrics_refetch_pending)) {
            unsigned long song_id = 0;
            const char *id = s_miplay_id[0] ? s_miplay_id : s_miplay_audio_id;
            if (id[0]) song_id = strtoul(id, NULL, 10);
            s_lyrics_refetch_pending = false;
            lyrics_fetch_async(s_miplay_title, s_miplay_artist, song_id);
            if (!new_track) {
                ESP_LOGW(TAG, "Lyric refetch after reset (mid-playback cast): %.24s - %.16s",
                         s_miplay_title, s_miplay_artist);
            }
        } else if (new_track) {
            /* new_track 但标题为空 → 等 s_lyrics_refetch_pending 在标题到达时补抓 */
            ESP_LOGW(TAG, "new_track but title empty, defer lyric fetch "
                     "(id=%.16s audio_id=%.16s)", s_miplay_id, s_miplay_audio_id);
        }
    }
}

static void dlna_on_miplay_media(const miplay_media_event_t *event)
{
    if (!event || !s_miplay_media_queue) return;
    ESP_LOGI(TAG, "MiPlay media event: changed=0x%08lx title=%.32s artist=%.24s cover=%.96s dur=%lld pos=%lld state=%d",
             (unsigned long)event->changed, event->title, event->artist,
             event->cover_url, (long long)event->duration_ms,
             (long long)event->position_ms, event->player_state);
    if (xQueueSend(s_miplay_media_queue, event, 0) != pdPASS) {
        /* 位置通知可能连续到达，但不能让它覆盖尚未消费的元数据事件。 */
        (void)xQueueReceive(s_miplay_media_queue, &s_miplay_media_drop_work, 0);
        if (xQueueSend(s_miplay_media_queue, event, 0) != pdPASS)
            ESP_LOGW(TAG, "MiPlay media event queue is unavailable");
    }
}

/* MiPlay 媒体流开始/停止 → 启动/停止 GMF 管线（由 miplay 组件回调） */
static void dlna_on_miplay_media_start(bool start)
{
    if (start) {
        ESP_LOGW(TAG, "=== MiPlay media started → starting GMF pipeline ===");
        /* 新歌从 0 累计 */
        s_accumulated_ms = 0;
        pos_store_i64(&s_play_start_us, 0);
        miplay_pipeline_start();
        /* 管线起来后立刻把手机当前音量打到 ALC（NVS 恢复值或会话值） */
        on_miplay_vol_changed(miplay_get_volume());
    } else {
        ESP_LOGW(TAG, "=== MiPlay media stopped → stopping GMF pipeline ===");
        /* 冻结累计并复位起点 */
        if (pos_load_i64(&s_play_start_us) > 0) {
            s_accumulated_ms += (int)((esp_timer_get_time() - pos_load_i64(&s_play_start_us)) / 1000LL);
            pos_store_i64(&s_play_start_us, 0);
        }
        miplay_pipeline_stop();
    }
}

/* ── MiPlay 手机端音量变化 → 同步到 MiPlay 管线 ALC ──
 * 统一 GMF 后音量不再在 PCM 采样上软件相乘，
 * 改为 aud_alc 增益控制（与 DLNA 管线 _my_vol_set 同一条平方曲线）。 */
static void on_miplay_vol_changed(uint32_t vol_percent)
{
    if (!s_miplay_alc_el) return;
    int alc_gain = vol_percent_to_alc_gain((int)vol_percent);
    esp_gmf_alc_set_gain_all(s_miplay_alc_el, (int8_t)alc_gain);
    ESP_LOGI(TAG, "[MiPlay] Vol %lu%% → ALC gain %d", (unsigned long)vol_percent, alc_gain);
}

static void cb_set_uri(const char *uri)
{
    s_media_generation++;
    s_near_end_count = 0;
    /* 视频过滤 */
    if (uri && is_video_uri(uri)) {
        ESP_LOGW(TAG, "Rejected video URI: %.128s", uri);
        return;
    }

    /* 按模式切配置：检测音乐源 + 设置模式 */
    detect_and_apply_music_source(uri);

    if (s_state_mux) xSemaphoreTake(s_state_mux, portMAX_DELAY);
    /* 新 URI 不管是否同一首，进度都归零（新歌从头播，同首歌重播也从0开始） */
    s_saved_pos_sec = 0;
    free(s_track_uri);
    s_track_uri = uri ? strdup_psram(uri) : NULL;
    /* 新 URI → 重置时长缓存 + 歌词 */
    s_dur_cache_sec = 0;
    s_cur_title[0] = '\0';
    s_cur_artist[0] = '\0';
    lyrics_clear();
    s_lyrics_ui_clear_pending = true;  /* 通知 UI 任务清除歌词标签 */
    /* 状态转换：设置 URI 后从 NO_MEDIA → STOPPED */
    if (s_state == PS_NO_MEDIA && s_track_uri) {
        s_state = PS_STOPPED;
    }
    s_user_stopped = 0;
    if (s_state_mux) xSemaphoreGive(s_state_mux);
    ESP_LOGI(TAG, "SetURI: %s", s_track_uri ? s_track_uri : "(null)");
    /* 对齐 miair-next：SetAVTransportURI 只存储 URI，不自动播放。
     * Play 是独立的 SOAP 调用，手机必须显式发 Play 才开始播放。
     * 之前 auto-play 导致首次投屏时 SetURI→auto_play→Play→reset+run 重入，
     * HTTP 连接损坏 → 首次失败。 */
    dlna_detach_miplay_if_active();
}

/* ── 播完处理（参考 miair-next next_track()）──
 * FINISHED 事件 → 冻结位置 → 转交给 cb_next() 统一处理
 * 携带 generation 快照：新 URI 到来后旧任务自动失效 */
static void delayed_stop_notify(void *arg)
{
    finish_arg_t *fa = (finish_arg_t *)arg;
    int gen = fa ? fa->generation : -1;
    free(fa);

    if (gen != s_media_generation) {
        ESP_LOGI(TAG, "Finish notify stale (gen=%d, current=%d)", gen, s_media_generation);
        dlna_delete_current_task(); return;
    }

    /* 冻结最终位置 */
    if (pos_load_i64(&s_play_start_us) > 0) {
        s_accumulated_ms += (int)((esp_timer_get_time() - pos_load_i64(&s_play_start_us)) / 1000LL);
        pos_store_i64(&s_play_start_us, 0);
    }

    cb_next();
    dlna_delete_current_task();
}

static void _do_play(const char *uri_in, int seek_sec)
{
    s_media_generation++;
    s_near_end_count = 0;
    if (!s_pipe || !uri_in) return;

    const char *uri = uri_in;

    /* 宽限期：从 _do_play 入口就生效，覆盖管线重置→HTTP连接→run 全过程
     * 防止手机 poll 在此窗口内读到 STOPPED 中间状态（对齐 miair-next） */
    pos_store_i64(&s_grace_until, esp_timer_get_time() + 8000000LL);

    /* &amp; → & 解码：XML 实体只在送入 HTTP 管线时解码，
     * s_uri（GENA 通知用）保持原始 XML 编码不变 */
    char decoded_uri[2048];
    const char *p = uri;
    char *w = decoded_uri;
    while (*p && w < decoded_uri + sizeof(decoded_uri) - 2) {
        if (strncmp(p, "&amp;", 5) == 0) { *w++ = '&'; p += 5; }
        else { *w++ = *p++; }
    }
    *w = '\0';
    uri = decoded_uri;

    /* 如果管线已被 stop（如切歌），重置元素状态为 INITIALIZED 才能重新注册 job */
    esp_gmf_pipeline_reset(s_pipe);

    /* ── 按音乐源设置 HTTP User-Agent ──
     * QQ 音乐 CDN 拒绝默认的 "ESP32 HTTP Client/1.0"，返回 403。
     * 参考 miair-next：用浏览器 UA 防止远端拒绝。
     * 网易云和其他源保持默认，一个萝卜一个坑。 */
    esp_gmf_io_handle_t http_io = NULL;
    esp_gmf_pipeline_get_in(s_pipe, &http_io);
    if (http_io) {
        music_source_t src = custom_dlna_get_music_source();
        if (src == MUSIC_SRC_QQ) {
            esp_gmf_io_http_set_user_agent(http_io,
                "Mozilla/5.0 (Linux; Android 12) "
                "AppleWebKit/537.36 (KHTML, like Gecko) "
                "Chrome/120.0.0.0 Mobile Safari/537.36");
        } else {
            esp_gmf_io_http_set_user_agent(http_io, NULL);
        }
    }

    esp_gmf_pipeline_set_in_uri(s_pipe, uri);
    esp_gmf_pipeline_loading_jobs(s_pipe);
    esp_gmf_err_t err = esp_gmf_pipeline_run(s_pipe);
    if (err != ESP_GMF_ERR_OK) {
        /* 首次失败 → 重试一次（HTTP 连接偶发超时/CDN 拒绝后重连成功）
         * 对齐 miair-next：无内置重试，但我们作为嵌入式设备需要更鲁棒 */
        ESP_LOGW(TAG, "pipeline_run failed (%d), retrying...", err);
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_gmf_pipeline_reset(s_pipe);
        esp_gmf_pipeline_set_in_uri(s_pipe, uri);
        esp_gmf_pipeline_loading_jobs(s_pipe);
        err = esp_gmf_pipeline_run(s_pipe);
    }
    if (err == ESP_GMF_ERR_OK) {
        set_state(PS_PLAYING);
        s_accumulated_ms = seek_sec * 1000;
        pos_store_i64(&s_play_start_us, esp_timer_get_time());
        pos_store_i64(&s_grace_until, esp_timer_get_time() + 8000000LL);
        s_user_stopped = 0;
        free(s_playing_uri);
        /* 用解码前的原始指针，避免 decoded_uri（栈上缓冲）失效。
         * 口径与 s_track_uri 一致（都带 &amp;），cb_play 的 strcmp 才能正确
         * 识别"同一首歌恢复暂停"，否则暂停恢复永远误判为切歌。 */
        s_playing_uri = strdup_psram(uri_in);
        if (seek_sec > 0) {
            /* 延迟 seek：pipeline_run 后仍处于 OPENING 状态，立即 seek 会被拒绝。
             * 存到 s_pending_seek_sec，等 GMF_EVENT_STATE_RUNNING 回调再执行。 */
            s_pending_seek_sec = seek_sec;
            ESP_LOGI(TAG, "Seek deferred: %d s (waiting for RUNNING)", seek_sec);
        }
    } else {
        ESP_LOGE(TAG, "esp_gmf_pipeline_run failed: %d", err);
        set_state(PS_STOPPED);
    }
}

/* DLNA SOAP 动作到达 = 手机在用 DLNA 投屏 = 必须脱离 MiPlay 模式。
 * MiPlay App 退出时常不发 disconnect 事件，s_miplay_connected 残留 true，
 * cb_play 被劫持到 receiver-control 分支（会话已死，静默丢弃）→
 * DLNA 管线永不启动 → 无声 + 进度/时长恒 0。 */
static void dlna_detach_miplay_if_active(void)
{
    if (!s_miplay_connected) return;
    ESP_LOGW(TAG, "DLNA SOAP received while MiPlay mode → detaching MiPlay");
    s_miplay_connected = false;
    s_miplay_state = PS_STOPPED;
    s_miplay_position_anchor_us = 0;
    miplay_pipeline_stop();
    custom_dlna_set_ssdp_suppressed(false);
}

static void cb_play(void)
{
    dlna_detach_miplay_if_active();
    play_state_t cur = get_state();
    ESP_LOGI(TAG, "Play (state=%d, saved_uri=%s, saved_pos=%d)",
             cur, s_saved_uri ? s_saved_uri : "(null)", s_saved_pos_sec);

    if (cur == PS_PLAYING) {
        /* 正在播放中收到 Play：同 URL 忽略，新 URL 停旧播新 */
        if (s_playing_uri && s_track_uri && strcmp(s_playing_uri, s_track_uri) == 0) {
            ESP_LOGI(TAG, "Play while playing, same URL, ignored");
            return;
        }
        ESP_LOGI(TAG, "Play while playing, new URL, switching (saved_pos=%d)", s_saved_pos_sec);
        s_user_stopped = 0;
        pos_store_i64(&s_grace_until, esp_timer_get_time() + 1500000LL);
        esp_gmf_pipeline_stop(s_pipe);
        vTaskDelay(pdMS_TO_TICKS(300));
        _do_play(s_track_uri, s_saved_pos_sec);
        s_saved_pos_sec = 0;
        return;
    }

    if (cur == PS_PAUSED && s_pipe) {
        /* 检查暂停期间是否推了新 URL */
        bool uri_changed = s_playing_uri && s_track_uri
                          && strcmp(s_playing_uri, s_track_uri) != 0;
        if (uri_changed) {
            ESP_LOGI(TAG, "URI changed while paused, switching to new track (saved_pos=%d)", s_saved_pos_sec);
            s_user_stopped = 0;
            pos_store_i64(&s_grace_until, esp_timer_get_time() + 1500000LL);
            esp_gmf_pipeline_stop(s_pipe);
            vTaskDelay(pdMS_TO_TICKS(300));
            _do_play(s_track_uri, s_saved_pos_sec);
            s_saved_pos_sec = 0;
        } else {
            /* 同 URI 恢复暂停 */
            esp_gmf_pipeline_resume(s_pipe);
            set_state(PS_PLAYING);
            pos_store_i64(&s_play_start_us, esp_timer_get_time());
            ESP_LOGI(TAG, "Resumed from pause (pos=%d ms)", s_accumulated_ms);
        }
        pos_store_i64(&s_grace_until, esp_timer_get_time() + 8000000LL);
        s_user_stopped = 0;
        return;
    }

    /* 新播放 or 断点续播 */
    if (s_track_uri != NULL && s_pipe != NULL) {
        bool same_track = s_saved_uri && s_track_uri
                          && strcmp(s_saved_uri, s_track_uri) == 0
                          && s_saved_pos_sec > 0;
        _do_play(s_track_uri, same_track ? s_saved_pos_sec : 0);
    }
    s_saved_pos_sec = 0;
}

static void cb_pause(void)
{
    /* MiPlay 模式：转发 pause 给手机，不脱离 MiPlay */
    if (s_miplay_connected) {
        ESP_LOGI(TAG, "[MiPlay] -> pause");
        miplay_send_receiver_control("pause", 0);
        return;
    }
    play_state_t cur = get_state();
    ESP_LOGI(TAG, "Pause (state=%d)", cur);
    s_pending_seek_sec = 0;  /* 暂停时取消延迟 seek */
    if (s_pipe && cur == PS_PLAYING) {
        /* 冻结累计播放时间 */
        if (pos_load_i64(&s_play_start_us) > 0) {
            s_accumulated_ms += (int)((esp_timer_get_time() - pos_load_i64(&s_play_start_us)) / 1000LL);
            pos_store_i64(&s_play_start_us, 0);
        }
        s_saved_pos_sec = s_accumulated_ms / 1000;
        free(s_saved_uri);
        s_saved_uri = s_track_uri ? strdup_psram(s_track_uri) : NULL;
        esp_gmf_err_t err = esp_gmf_pipeline_pause(s_pipe);
        set_state(PS_PAUSED);
        s_user_stopped = 1;
        ESP_LOGI(TAG, "Paused at %d ms (err=%d)", s_accumulated_ms, err);
    }
}

/* ══ MiPlay 反控发送 worker ══
 * 与 DLNA 不同，MiPlay 切歌/暂停只是给手机发一条命令，接收端不本地切歌
 * （见记忆 miplay-reverse-control-protocol）。
 * 发送要抢 session/send 两把锁，控制任务持锁时可能等很久；若在按钮任务里
 * 同步发，按钮就会卡住。故按钮只投递动作，由本 worker 异步发送。 */
typedef enum {
    MIPLAY_CMD_PAUSE = 1,
    MIPLAY_CMD_PLAY,
    MIPLAY_CMD_PREV,
    MIPLAY_CMD_NEXT,
} miplay_cmd_t;

static QueueHandle_t s_miplay_cmd_queue;

static void miplay_cmd_worker(void *arg)
{
    (void)arg;
    miplay_cmd_t cmd;
    while (1) {
        if (xQueueReceive(s_miplay_cmd_queue, &cmd, portMAX_DELAY) != pdTRUE) continue;
        switch (cmd) {
            case MIPLAY_CMD_PAUSE: miplay_send_receiver_control("pause", 0); break;
            case MIPLAY_CMD_PLAY:  miplay_send_receiver_control("play", 0);  break;
            case MIPLAY_CMD_PREV:  miplay_send_receiver_control("prev", 0);  break;
            case MIPLAY_CMD_NEXT:  miplay_send_receiver_control("next", 0);  break;
            default: break;
        }
    }
}

static void miplay_cmd_post(miplay_cmd_t cmd)
{
    if (!s_miplay_cmd_queue) {
        s_miplay_cmd_queue = xQueueCreate(8, sizeof(miplay_cmd_t));
        if (s_miplay_cmd_queue) {
            dlna_create_task(miplay_cmd_worker, "miplay_cmd",
                             DLNA_UI_UPDATE_STACK_BYTES, NULL, 5, NULL, 0);
        }
    }
    if (s_miplay_cmd_queue) xQueueSend(s_miplay_cmd_queue, &cmd, 0);
}

/* ── 播放/暂停切换 ── */
static void cb_play_toggle(void)
{
    /* MiPlay 模式：只翻转本地状态镜像，UI 由 ui_update_task 串行刷新。
     * 绝不在这里调 lvgl_port_ui_set_state()——本函数运行在按钮任务，
     * 与持锁的 ui_update_task 并发改 LVGL 动画链表会让画面卡死。 */
    if (s_miplay_connected) {
        play_state_t cur = (play_state_t)s_miplay_state;
        if (cur == PS_PLAYING) {
            s_miplay_state = PS_PAUSED;
            ESP_LOGI(TAG, "[MiPlay] -> pause (local mirror)");
            miplay_cmd_post(MIPLAY_CMD_PAUSE);
        } else {
            s_miplay_state = PS_PLAYING;
            s_miplay_position_anchor_us = esp_timer_get_time()
                                          - (int64_t)s_miplay_position_ms * 1000LL;
            ESP_LOGI(TAG, "[MiPlay] -> play (local mirror)");
            miplay_cmd_post(MIPLAY_CMD_PLAY);
        }
        /* 唤醒 UI 任务立刻刷新图标（它自己持 LVGL 锁，线程安全） */
        if (s_ui_update_task) xTaskNotifyGive(s_ui_update_task);
        return;
    }
    play_state_t cur = get_state();
    if (cur == PS_PLAYING) {
        cb_pause();
    } else {
        cb_play();
    }
}

static void cb_stop(void)
{
    s_media_generation++;
    s_near_end_count = 0;
    ESP_LOGI(TAG, "Stop");

    /* 小米音箱模式：手机断开 → 回到普通网易云模式 */
    if (s_xiaomi_speaker_mode) {
        s_xiaomi_speaker_mode = false;
        ESP_LOGI(TAG, "=== 小米音箱模式 DEACTIVATED (stop) ===");
        lvgl_port_lock();
        lvgl_port_ui_set_speaker_mode(false);
        lvgl_port_unlock();
        custom_dlna_set_music_source(MUSIC_SRC_NETEASE);
    }

    /* 冻结累计播放时间 */
    if (pos_load_i64(&s_play_start_us) > 0) {
        s_accumulated_ms += (int)((esp_timer_get_time() - pos_load_i64(&s_play_start_us)) / 1000LL);
        pos_store_i64(&s_play_start_us, 0);
    }
    s_saved_pos_sec = s_accumulated_ms / 1000;
    free(s_saved_uri);
    s_saved_uri = s_track_uri ? strdup_psram(s_track_uri) : NULL;
    s_user_stopped = 1;
    /* 宽限期：抑制 pipeline_stop 触发的中间 STOPPED 事件
     * 网易云流程: Stop → SetAVTransportURI → Play，可能间隔很短 */
    pos_store_i64(&s_grace_until, esp_timer_get_time() + 2000000LL);
    if (s_pipe) esp_gmf_pipeline_stop(s_pipe);
    set_state(PS_STOPPED);
    free(s_next_uri); s_next_uri = NULL;
    free(s_next_metadata); s_next_metadata = NULL;
    ESP_LOGI(TAG, "Stopped at %d ms", s_accumulated_ms);
}

/* ── Seek：拖动进度条 ── */
static void cb_seek(int seconds)
{
    dlna_detach_miplay_if_active();
    s_media_generation++;
    s_near_end_count = 0;
    ESP_LOGI(TAG, "Seek %d s (dur=%d)", seconds, s_dur_cache_sec);
    if (!s_pipe) return;

    /* GMF seek 需要管线处于 PAUSED/STOPPED/FINISHED 状态 */
    play_state_t cur = get_state();
    bool was_playing = (cur == PS_PLAYING);
    if (was_playing) {
        esp_gmf_pipeline_pause(s_pipe);
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    /* 计算字节偏移：从 HTTP IO 获取文件大小 */
    uint64_t byte_pos = 0;
    esp_gmf_info_file_t file_info = {0};
    esp_gmf_io_handle_t in_io = ESP_GMF_PIPELINE_GET_IN_INSTANCE(s_pipe);
    if (in_io) {
        esp_gmf_io_get_info(in_io, &file_info);
    }
    if (file_info.size > 0 && s_dur_cache_sec > 0) {
        byte_pos = ((uint64_t)seconds * file_info.size) / s_dur_cache_sec;
        ESP_LOGI(TAG, "Seek: %d/%d s → byte %llu/%llu",
                 seconds, s_dur_cache_sec, byte_pos, file_info.size);
    } else {
        /* 回退：粗略估算 128kbps MP3 ≈ 16000 B/s */
        byte_pos = (uint64_t)seconds * 16000;
        ESP_LOGW(TAG, "Seek fallback: no file_size/duration, estimate byte=%llu", byte_pos);
    }

    esp_gmf_err_t err = esp_gmf_pipeline_seek(s_pipe, byte_pos);
    if (err != ESP_GMF_ERR_OK) {
        ESP_LOGE(TAG, "Seek failed: %d", err);
    }

    /* 更新位置追踪 */
    s_accumulated_ms = seconds * 1000;
    pos_store_i64(&s_play_start_us, esp_timer_get_time());

    if (was_playing) {
        vTaskDelay(pdMS_TO_TICKS(50));
        esp_gmf_pipeline_resume(s_pipe);
    }
}

/* 音量回控待发送值：本地调音量时记录，由 ui_update_task 在锁外发给手机。
 * 不能在 SOAP 回调里直接发——receiver_control 要抢 session/send 两把锁，
 * 在回调上下文发可能长时间阻塞（与 MiPlay 反控命令走异步 worker 同理）。 */
static volatile int s_miplay_pending_volume = -1;

static void cb_set_volume(int v)
{
    ESP_LOGI(TAG, "SetVolume: %d (was %d, mute=%d, alc_el=%p)", v, s_vol, s_mute, s_alc_el);
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    s_vol = v;
    if (s_mute) {
        s_mute = 0;
    }
    _my_vol_set(NULL, s_mute ? 0 : s_vol);
    /* 同步 TTS/chime 软件音量（audio_out_write 的 PCM 缩放） */
    audio_out_set_sw_volume(s_mute ? 0 : s_vol);
    /* MiPlay 管线有独立 ALC，也要同步 */
    if (s_miplay_alc_el) {
        esp_gmf_alc_set_gain_all(s_miplay_alc_el,
                                 (int8_t)vol_percent_to_alc_gain(v));
    }
    /* 音量记忆：无论是否投屏都落 NVS。
     * 以前只在 s_miplay_connected 时存，导致未投屏调的音量重启/下次投屏被
     * NVS 旧值（手机端上次的值）覆盖。 */
    miplay_set_volume((uint32_t)v);
    if (s_miplay_connected) {
        /* MiPlay 投屏时本地音量要同步给手机，否则手机端显示的还是旧值 */
        s_miplay_pending_volume = v;
    }
}

static void cb_set_mute(int m)
{
    s_mute = m ? 1 : 0;
    apply_volume_hw();
}

/* ── 视频过滤：检测 URI 是否指向视频文件 ──
 * 注意：网易云 DLNA 投屏用 video/flv MIME + object.item.videoItem，
 * 但实际是纯音频流通过本地代理转发。只检查明确的视频文件扩展名。 */
static bool is_video_uri(const char *uri)
{
    if (!uri) return false;
    /* 只过滤明确的视频容器格式，不包含 .flv（网易云用 FLV 封装音频） */
    const char *exts[] = { ".mp4", ".mov", ".avi", ".mkv", ".wmv",
                           ".m4v", ".3gp", ".ts", ".mts", ".m2ts", NULL };
    /* 找到 URI 的路径部分（跳过 scheme://host） */
    const char *path = strstr(uri, "://");
    if (path) path += 3; else path = uri;
    path = strchr(path, '/');  /* 找到第一个 / */
    if (!path) return false;
    int plen = strlen(path);
    for (int i = 0; exts[i]; i++) {
        int elen = strlen(exts[i]);
        if (plen >= elen) {
            const char *tail = path + plen - elen;
            if (strncasecmp(tail, exts[i], elen) == 0) return true;
        }
    }
    return false;
}

/* Next — 严格对齐 miair-next next_track() 流程 */
static void cb_next(void) {
    /* MiPlay 模式：转发 next 给手机，不脱离 MiPlay。
     * 本地镜像立刻进入 TRANSITIONING，避免 UI 停在旧歌进度上显得没反应。 */
    if (s_miplay_connected) {
        ESP_LOGI(TAG, "[MiPlay] -> key-next");
        s_miplay_state = PS_TRANSITIONING;
        s_miplay_position_ms = 0;
        s_miplay_duration_ms = 0;
        s_miplay_position_anchor_us = 0;
        miplay_cmd_post(MIPLAY_CMD_NEXT);
        if (s_ui_update_task) xTaskNotifyGive(s_ui_update_task);
        return;
    }
    ESP_LOGI(TAG, "Next (next_uri=%s) state=%d", s_next_uri ? s_next_uri : "(null)", (int)get_state());
    s_user_stopped = 0;
    s_accumulated_ms = 0;
    pos_store_i64(&s_play_start_us, 0);
    s_saved_pos_sec = 0;
    free(s_saved_uri); s_saved_uri = NULL;
    s_near_end_count = 0;
    s_media_generation++;

    if (s_next_uri && s_next_uri[0]) {
        /* ── 有 next_uri：stop → sleep 1.0s → promote → play ── */
        /* 设置宽限期，抑制 pipeline_stop 触发的中间 STOPPED 事件通知控制器
         * （参考项目 notify_state_change() 只在最终状态后调用） */
        pos_store_i64(&s_grace_until, esp_timer_get_time() + 1500000LL);
        if (s_pipe) {
            esp_gmf_pipeline_stop(s_pipe);
        }
        /* 300ms 足够清空硬件缓存，比 1s 更快响应切歌 */
        vTaskDelay(pdMS_TO_TICKS(300));

        /* 更新播放信息：next → current */
        free(s_track_uri);
        s_track_uri = s_next_uri;
        s_next_uri = NULL;
        char *next_meta = s_next_metadata;
        s_next_metadata = NULL;

        if (s_pipe) {
            /* _do_play 会探测格式→配置 I2S→reset→loading_jobs→run */
            _do_play(s_track_uri, 0);
        }
        custom_dlna_update_uri(s_track_uri, next_meta);
        free(next_meta);
    } else {
        /* ── 无 next_uri：TRANSITIONING 等待手机下发 SetNextAVTransportURI ──
         * QQ 音乐切歌前会先发 SetNextAVTransportURI，但可能延迟。
         * 设 TRANSITIONING 触发 UPnP 事件唤醒手机，最多等 5s。 */
        pos_store_i64(&s_grace_until, esp_timer_get_time() + 1000000LL);
        if (s_pipe) {
            esp_gmf_pipeline_stop(s_pipe);
        }
        vTaskDelay(pdMS_TO_TICKS(300));

        set_state(PS_TRANSITIONING);
        custom_dlna_notify_transport_state_async();
        ESP_LOGI(TAG, "TRANSITIONING: waiting for next URI (max 5s)...");

        int gen = s_media_generation;
        /* 记录本次切歌的按键序号：期间用户再按就放弃等待，让新命令立刻执行 */
        uint32_t my_seq = lvgl_port_ui_track_seq();
        int waited = 0;
        while (waited < 5000) {
            vTaskDelay(pdMS_TO_TICKS(100));
            waited += 100;
            /* 新 URI 到来（SetNextAVTransportURI 已写入 s_next_uri） */
            if (s_next_uri && s_next_uri[0]) {
                ESP_LOGI(TAG, "TRANSITIONING: got next URI after %dms", waited);
                break;
            }
            /* 检测是否有新媒体介入（generation 变了 = SetAVTransportURI 已触发播放） */
            if (gen != s_media_generation) {
                ESP_LOGI(TAG, "TRANSITIONING: generation changed (media intervened), abort");
                return;
            }
            /* 检测播放是否已被 SetAVTransportURI → cb_play 启动 */
            if (get_state() == PS_PLAYING) {
                ESP_LOGI(TAG, "TRANSITIONING: already playing (SetAVTransportURI), abort");
                return;
            }
            /* 用户又按了切歌键：放弃本次等待，让新命令立刻执行 */
            if (lvgl_port_ui_track_seq() != my_seq) {
                ESP_LOGI(TAG, "TRANSITIONING: superseded by new track press, abort");
                return;
            }
        }

        if (s_next_uri && s_next_uri[0]) {
            /* 收到下一曲 → 播放 */
            free(s_track_uri);
            s_track_uri = s_next_uri;
            s_next_uri = NULL;
            char *next_meta = s_next_metadata;
            s_next_metadata = NULL;
            if (s_pipe) {
                _do_play(s_track_uri, 0);
            }
            custom_dlna_update_uri(s_track_uri, next_meta);
            free(next_meta);
        } else if (gen != s_media_generation || get_state() == PS_PLAYING) {
            /* 超时期间有新媒体介入，不要覆盖播放状态 */
            ESP_LOGI(TAG, "TRANSITIONING: media intervened during wait, skip stop");
        } else {
            /* 超时无下一曲 → 模拟自然播完 */
            if (s_dur_cache_sec > 0) {
                s_accumulated_ms = s_dur_cache_sec * 1000;
            }
            pos_store_i64(&s_play_start_us, 0);
            set_state(PS_STOPPED);
            custom_dlna_update_uri(NULL, NULL);
            ESP_LOGI(TAG, "TRANSITIONING: timeout, stopped");
        }
    }
    custom_dlna_notify_transport_state_async();
}
static void cb_previous(void) {
    /* MiPlay 模式：转发 prev 给手机，不脱离 MiPlay */
    if (s_miplay_connected) {
        ESP_LOGI(TAG, "[MiPlay] -> key-prev");
        s_miplay_state = PS_TRANSITIONING;
        s_miplay_position_ms = 0;
        s_miplay_duration_ms = 0;
        s_miplay_position_anchor_us = 0;
        miplay_cmd_post(MIPLAY_CMD_PREV);
        if (s_ui_update_task) xTaskNotifyGive(s_ui_update_task);
        return;
    }
    s_media_generation++;
    s_near_end_count = 0;
    ESP_LOGI(TAG, "Previous");
    s_user_stopped = 0;
    s_accumulated_ms = 0;
    pos_store_i64(&s_play_start_us, 0);
    s_saved_pos_sec = 0;
    free(s_saved_uri); s_saved_uri = NULL;
    if (s_pipe && s_track_uri) {
        pos_store_i64(&s_grace_until, esp_timer_get_time() + 1000000LL);
        esp_gmf_pipeline_stop(s_pipe);
        vTaskDelay(pdMS_TO_TICKS(300));
        _do_play(s_track_uri, 0);
    } else {
        if (s_pipe) esp_gmf_pipeline_stop(s_pipe);
        set_state(PS_STOPPED);
    }
    custom_dlna_notify_transport_state_async();
}

static void cb_set_next_uri(const char *uri, const char *metadata)
{
    ESP_LOGI(TAG, "SetNextURI: %s", uri ? uri : "(null)");
    free(s_next_uri);
    s_next_uri = uri ? strdup_psram(uri) : NULL;
    free(s_next_metadata);
    s_next_metadata = metadata ? strdup_psram(metadata) : NULL;
}

static void fetch_album_art_async(const char *url);

/* 简易 HTML 实体解码：将 &#xxxxx; 转为 UTF-8 */
static void decode_html_entities(char *dst, size_t dst_size, const char *src)
{
    size_t pos = 0;
    while (*src && pos + 6 < dst_size) {
        if (*src == '&' && *(src + 1) == '#') {
            src += 2; /* 跳过 &# */
            unsigned long codepoint = 0;
            while (*src >= '0' && *src <= '9') {
                codepoint = codepoint * 10 + (*src - '0');
                src++;
            }
            if (*src == ';') src++; /* 跳过 ; */
            /* 将 Unicode code point 编码为 UTF-8 */
            if (codepoint < 0x80) {
                dst[pos++] = codepoint;
            } else if (codepoint < 0x800) {
                dst[pos++] = 0xC0 | (codepoint >> 6);
                dst[pos++] = 0x80 | (codepoint & 0x3F);
            } else if (codepoint < 0x10000) {
                dst[pos++] = 0xE0 | (codepoint >> 12);
                dst[pos++] = 0x80 | ((codepoint >> 6) & 0x3F);
                dst[pos++] = 0x80 | (codepoint & 0x3F);
            } else {
                dst[pos++] = 0xF0 | (codepoint >> 18);
                dst[pos++] = 0x80 | ((codepoint >> 12) & 0x3F);
                dst[pos++] = 0x80 | ((codepoint >> 6) & 0x3F);
                dst[pos++] = 0x80 | (codepoint & 0x3F);
            }
        } else {
            dst[pos++] = *src;
            src++;
        }
    }
    dst[pos] = '\0';
}

static void cb_set_metadata(const char *metadata)
{
    /* 小米音箱模式：跳过元数据/歌词/封面，专注接收稳定性 */
    if (s_xiaomi_speaker_mode) {
        ESP_LOGD(TAG, "Metadata skipped (小米音箱模式)");
        return;
    }
    /* MiPlay 模式：跳过 DLNA 元数据，防止覆盖 MiPlay 歌曲信息 */
    if (s_miplay_connected) {
        ESP_LOGD(TAG, "Metadata skipped (MiPlay active)");
        return;
    }

    ESP_LOGI(TAG, "Metadata: %s", metadata);
    parse_duration_from_metadata(metadata);

    char title[256] = "", artist[256] = "", album_art[256] = "";
    char music_id_str[32] = "";
    extract_tag(title, sizeof(title), metadata, "dc:title");
    extract_tag(artist, sizeof(artist), metadata, "upnp:artist");
    extract_tag(album_art, sizeof(album_art), metadata, "upnp:albumArtURI");
    extract_tag(music_id_str, sizeof(music_id_str), metadata, "netease:musicId");
    unsigned long music_id = music_id_str[0] ? strtoul(music_id_str, NULL, 10) : 0;
    ESP_LOGI(TAG, "Extracted: title='%s' artist='%s' musicId=%lu", title, artist, music_id);

    /* 音质切换检测：同 music_id 保留断点续播，不同则清除 */
    if (s_music_id && music_id && music_id != s_music_id) {
        s_saved_pos_sec = 0;
        free(s_saved_uri); s_saved_uri = NULL;
    }
    if (music_id) s_music_id = music_id;

    if (album_art[0]) {
        /* 按模式处理封面下载 */
        music_source_t src = custom_dlna_get_music_source();
        if (src == MUSIC_SRC_NETEASE) {
            /* 网易云 CDN 用 ?param=300y300 请求小图 */
            if (!strchr(album_art, '?')) {
                strncat(album_art, "?param=300y300", sizeof(album_art) - strlen(album_art) - 1);
            }
            ESP_LOGI(TAG, "AlbumArt URL: %s", album_art);
            fetch_album_art_async(album_art);
        }
        /* QQ 音乐等其他源：不下载封面（封面是网易云模式的东西） */
    }

    if (title[0] && (strcmp(title, s_cur_title) != 0 || strcmp(artist, s_cur_artist) != 0)) {
        decode_html_entities(s_cur_title, sizeof(s_cur_title), title);
        decode_html_entities(s_cur_artist, sizeof(s_cur_artist), artist);
        ESP_LOGI(TAG, "Song: %s - %s", s_cur_title, s_cur_artist);
        lvgl_port_lock();
        lvgl_port_ui_clear_cover();   /* 新歌先清旧封面 */
        lvgl_port_ui_set_title(s_cur_title);
        lvgl_port_ui_set_artist(s_cur_artist);
        lvgl_port_unlock();
        /* Lyrics: NetEase first, lyrics_fetch falls back to QQ/Kuwo */
        {
            unsigned long netease_id = 0;
            if (custom_dlna_get_music_source() == MUSIC_SRC_NETEASE) {
                netease_id = music_id;
            }
            ESP_LOGI(TAG, "Calling lyrics_fetch_async for: %s - %s (songId=%lu)",
                     s_cur_title, s_cur_artist, netease_id);
            lyrics_fetch_async(s_cur_title, s_cur_artist, netease_id);
        }
    }
}

/* ─────────────────────── 专辑封面下载与解码 ─────────────────────── */

/* ── HTTPS 封面下载（esp_http_client 支持 TLS）── */
/* ── 封面下载缓冲区（MiPlay 大封面可达数百 KB，初始给足避免频繁 realloc）── */
#define COVER_HTTP_INITIAL_CAP  (512 * 1024)   /* 初始 512KB */
#define COVER_HTTP_GROW_STEP    (512 * 1024)   /* 每次扩 512KB */
#define COVER_HTTP_MAX_CAP      (4 * 1024 * 1024) /* 上限 4MB，防止异常响应吃光 PSRAM */

static int https_get_cover(const char *url, uint8_t **out_data, int *out_len)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 15000,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return -1;

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "HTTPS open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return -1;
    }
    int content_length = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ESP_LOGW(TAG, "HTTPS status %d", status);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return -1;
    }

    /* 分配 PSRAM 缓冲区读取响应。必须带 MALLOC_CAP_8BIT——只给 SPIRAM 时
     * realloc 可能返回非字节可寻址的块，导致后续 JPEG 解码读到错位数据。 */
    int cap = (content_length > 0) ? content_length + 256 : COVER_HTTP_INITIAL_CAP;
    uint8_t *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return -1;
    }
    int total = 0;
    int r;
    while ((r = esp_http_client_read(client, (char *)buf + total, cap - total)) > 0) {
        total += r;
        if (total > cap - 4096) {
            if (cap >= COVER_HTTP_MAX_CAP) {
                ESP_LOGW(TAG, "Cover too large, truncated at %d bytes", total);
                break;
            }
            int new_cap = cap + COVER_HTTP_GROW_STEP;
            uint8_t *new_buf = heap_caps_realloc(buf, new_cap,
                                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!new_buf) break;
            buf = new_buf;
            cap = new_cap;
        }
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (total < 16) {
        ESP_LOGW(TAG, "HTTPS too small: %d bytes", total);
        heap_caps_free(buf);
        return -1;
    }

    *out_data = buf;
    *out_len = total;
    ESP_LOGI(TAG, "HTTPS cover downloaded: %d bytes", total);
    return 0;
}

/* ── 用原始 socket 下载封面，全部走 PSRAM，避免 esp_http_client 争抢内部 RAM ── */
static int simple_http_get(const char *url, uint8_t **out_data, int *out_len)
{
    /* 解析 URL: http://host[:port]/path */
    const char *p = url;
    if (strncmp(p, "http://", 7) == 0) {
        p += 7;
    } else if (strncmp(p, "https://", 8) == 0) {
        /* HTTPS → 委托给 esp_http_client（支持 TLS） */
        return https_get_cover(url, out_data, out_len);
    } else {
        ESP_LOGW(TAG, "Only http/https supported"); return -1;
    }

    char host[128] = "";
    int port = 80;
    const char *path = "/";
    int i = 0;
    while (*p && *p != '/' && *p != ':' && i < 127) host[i++] = *p++;
    host[i] = '\0';
    if (*p == ':') { p++; port = atoi(p); while (*p && *p != '/') p++; }
    if (*p == '/') path = p;

    /* DNS 解析 */
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res = NULL;
    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%d", port);
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        ESP_LOGW(TAG, "DNS failed: %s", host);
        return -1;
    }

    /* 创建 socket */
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) { freeaddrinfo(res); return -1; }

    /* 设置超时 */
    struct timeval tv = { .tv_sec = 10 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (connect(sock, res->ai_addr, res->ai_addrlen) < 0) {
        close(sock); freeaddrinfo(res);
        ESP_LOGW(TAG, "TCP connect failed: %s:%d", host, port);
        return -1;
    }
    freeaddrinfo(res);

    /* 发送 HTTP GET */
    char req[512];
    int req_len = snprintf(req, sizeof(req),
        "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n", path, host);
    send(sock, req, req_len, 0);

    /* 读取响应到 PSRAM 缓冲区（动态扩容，确保完整下载）。
     * 必须带 MALLOC_CAP_8BIT：只给 SPIRAM 时 realloc 可能返回非字节可寻址块。 */
    int cap = COVER_HTTP_INITIAL_CAP;
    uint8_t *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) { close(sock); return -1; }

    int total = 0, hdr_end = 0;
    for (;;) {
        int r = recv(sock, buf + total, cap - total - 1, 0);
        if (r <= 0) break;  /* 0=对端关闭, <0=错误 */
        total += r;
        /* 查找 HTTP 头结束标记 */
        if (!hdr_end) {
            for (int j = 0; j < total - 3; j++) {
                if (buf[j] == '\r' && buf[j+1] == '\n' && buf[j+2] == '\r' && buf[j+3] == '\n') {
                    hdr_end = j + 4;
                    break;
                }
            }
        }
        /* 缓冲区将满时扩容（PSRAM 有足够空间） */
        if (total > cap - 4096) {
            if (cap >= COVER_HTTP_MAX_CAP) {
                ESP_LOGW(TAG, "Cover too large, truncated at %d bytes", total);
                break;
            }
            int new_cap = cap + COVER_HTTP_GROW_STEP;
            uint8_t *new_buf = heap_caps_realloc(buf, new_cap,
                                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!new_buf) {
                ESP_LOGW(TAG, "Cover buffer grow failed at %d bytes", total);
                break;  /* 扩容失败，用已有数据 */
            }
            buf = new_buf;
            cap = new_cap;
        }
    }
    close(sock);

    if (!hdr_end || total - hdr_end < 4) {
        ESP_LOGW(TAG, "HTTP response too small: %d (hdr_end=%d)", total, hdr_end);
        heap_caps_free(buf);
        return -1;
    }

    int body_len = total - hdr_end;
    ESP_LOGI(TAG, "HTTP response: total=%d, headers=%d, body=%d", total, hdr_end, body_len);
    /* 分配干净的 body 缓冲区（PSRAM，必须带 8BIT） */
    uint8_t *body = heap_caps_malloc(body_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!body) { heap_caps_free(buf); return -1; }
    memcpy(body, buf + hdr_end, body_len);
    heap_caps_free(buf);

    *out_data = body;
    *out_len = body_len;
    ESP_LOGI(TAG, "Cover downloaded: %d bytes", body_len);
    return 0;
}

static bool is_http_cover_source(const char *source)
{
    return source && (strncasecmp(source, "http://", 7) == 0 ||
                      strncasecmp(source, "https://", 8) == 0);
}

/* FusionPlay normalizes Xiaomi mArt values to either an URL or a raw/data-URI
 * Base64 image.  Decode the latter locally so an embedded image is not
 * mistaken for an HTTP host name. */
static int decode_base64_cover(const char *source, uint8_t **out_data, int *out_len)
{
    if (!source || !out_data || !out_len) return -1;
    const char *encoded = source;
    if (strncasecmp(encoded, "data:", 5) == 0) {
        const char *comma = strchr(encoded, ',');
        if (!comma || !strstr(encoded, ";base64")) return -1;
        encoded = comma + 1;
    } else if (strncasecmp(encoded, "http://", 7) == 0 ||
               strncasecmp(encoded, "https://", 8) == 0 ||
               strncasecmp(encoded, "file://", 7) == 0) {
        return -1;
    }
    size_t encoded_len = strlen(encoded);
    if (encoded_len < 8 || encoded_len > MIPLAY_COVER_SOURCE_MAX) {
        ESP_LOGW(TAG, "Cover Base64 length invalid: %u (max=%u)",
                 (unsigned)encoded_len, (unsigned)MIPLAY_COVER_SOURCE_MAX);
        return -1;
    }
    size_t capacity = (encoded_len * 3) / 4 + 4;
    uint8_t *decoded = heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!decoded) return -1;
    size_t decoded_len = 0;
    int ret = mbedtls_base64_decode(decoded, capacity, &decoded_len,
                                    (const unsigned char *)encoded, encoded_len);
    if (ret != 0 || decoded_len < 4) {
        ESP_LOGW(TAG, "Cover Base64 decode failed: ret=%d encoded=%u decoded=%u",
                 ret, (unsigned)encoded_len, (unsigned)decoded_len);
        heap_caps_free(decoded);
        return -1;
    }
    *out_data = decoded;
    *out_len = (int)decoded_len;
    ESP_LOGI(TAG, "Cover Base64 decoded: %u bytes", (unsigned)decoded_len);
    return 0;
}

static void album_art_task(void *arg)
{
    (void)arg;
    char *url = NULL;
    while (1) {
        if (xQueueReceive(s_album_art_queue, &url, portMAX_DELAY) != pdTRUE) continue;
        if (!url) continue;
        int my_gen = s_album_art_gen;

        /* 等音频管线稳定（1 秒足够首帧解码 + I2S 配置） */
        vTaskDelay(pdMS_TO_TICKS(1000));

        /* 切歌后 gen 变化，放弃本次下载 */
        if (s_album_art_gen != my_gen) {
            ESP_LOGI(TAG, "Cover task cancelled (gen mismatch)");
            free(url); continue;
        }

        uint8_t *img_data = NULL;
        int img_len = 0;
        int cover_ret = is_http_cover_source(url) ?
                        simple_http_get(url, &img_data, &img_len) :
                        decode_base64_cover(url, &img_data, &img_len);
        if (cover_ret != 0 || !img_data || img_len < 4) {
            ESP_LOGW(TAG, "Cover load failed: len=%u %.160s",
                     (unsigned)strlen(url), url);
            lvgl_port_lock();
            lvgl_port_ui_clear_cover();
            lvgl_port_unlock();
            free(url); continue;
        }

        /* 再次检查：下载期间可能切歌了 */
        if (s_album_art_gen != my_gen) {
            ESP_LOGI(TAG, "Cover task cancelled after download");
            heap_caps_free(img_data); free(url); continue;
        }

    /* 检测图片格式并解码 */
    ESP_LOGI(TAG, "Image data: len=%d, first4=%02X %02X %02X %02X",
             img_len, img_data[0], img_data[1], img_data[2], img_data[3]);
    int out_w = 0, out_h = 0;
    uint16_t *out_buf = NULL;
    bool jpeg_aligned = false;  /* JPEG 用 jpeg_calloc_align 分配 */

    if (img_data[0] == 0xFF && img_data[1] == 0xD8) {
        /* ====== JPEG 解码（esp_new_jpeg，支持 progressive） ====== */
        jpeg_dec_config_t dec_cfg = DEFAULT_JPEG_DEC_CONFIG();
        dec_cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;  /* 小端序，CPU 直接读 */
        jpeg_dec_handle_t jpeg_dec = NULL;
        jpeg_error_t jerr = jpeg_dec_open(&dec_cfg, &jpeg_dec);
        if (jerr != JPEG_ERR_OK) {
            ESP_LOGW(TAG, "JPEG open failed: %d", jerr);
            heap_caps_free(img_data); free(url); continue;
        }

        /* 直接解码全尺寸（DEFAULT_JPEG_DEC_CONFIG 已禁用 scale） */

        jpeg_dec_io_t io = { .inbuf = img_data, .inbuf_len = img_len };
        jpeg_dec_header_info_t info;
        jerr = jpeg_dec_parse_header(jpeg_dec, &io, &info);
        if (jerr != JPEG_ERR_OK) {
            ESP_LOGW(TAG, "JPEG header parse failed: %d", jerr);
            jpeg_dec_close(jpeg_dec);
            heap_caps_free(img_data); free(url); continue;
        }
        out_w = info.width;
        out_h = info.height;

        int outbuf_len = 0;
        jpeg_dec_get_outbuf_len(jpeg_dec, &outbuf_len);
        uint8_t *raw_buf = (uint8_t *)jpeg_calloc_align(outbuf_len, 16);
        if (!raw_buf) {
            ESP_LOGW(TAG, "JPEG outbuf alloc failed (%d)", outbuf_len);
            jpeg_dec_close(jpeg_dec);
            heap_caps_free(img_data); free(url); continue;
        }

        /* 关键：parse_header 已消费头部字节，inbuf_remain 是剩余未用字节。
           必须把 inbuf 指针前移到 SOS 段位置再交给 process 解码 */
        int consumed = io.inbuf_len - io.inbuf_remain;
        io.outbuf = raw_buf;
        io.out_size = outbuf_len;
        io.inbuf = img_data + consumed;
        io.inbuf_len = io.inbuf_remain;
        jerr = jpeg_dec_process(jpeg_dec, &io);
        jpeg_dec_close(jpeg_dec);
        if (jerr != JPEG_ERR_OK) {
            ESP_LOGW(TAG, "JPEG decode failed: %d", jerr);
            jpeg_free_align(raw_buf);
            heap_caps_free(img_data); free(url); continue;
        }

        /* RGB565 + 中心裁剪 + 双线性缩放到 148x148 */
        int min_dim = out_w < out_h ? out_w : out_h;
        int crop_sz = min_dim;
        int crop_x = (out_w - crop_sz) / 2;
        int crop_y = (out_h - crop_sz) / 2;
        int sw = LVGL_PORT_COVER_SRC_SIZE, sh = LVGL_PORT_COVER_SRC_SIZE;
        uint16_t *resized = (uint16_t *)heap_caps_malloc(sw * sh * 2, MALLOC_CAP_SPIRAM);
        if (!resized) {
            ESP_LOGW(TAG, "JPEG resize alloc failed");
            jpeg_free_align(raw_buf);
            heap_caps_free(img_data); free(url); continue;
        }
        uint16_t *src = (uint16_t *)raw_buf;
        for (int y = 0; y < sh; y++) {
            float fy = crop_y + (float)y / sh * crop_sz;
            for (int x = 0; x < sw; x++) {
                float fx = crop_x + (float)x / sw * crop_sz;
                int ix = (int)fx, iy = (int)fy;
                if (ix >= out_w - 1) ix = out_w - 2;
                if (iy >= out_h - 1) iy = out_h - 2;
                float dx = fx - ix, dy = fy - iy;
                /* 四个邻近像素（JPEG 解码器输出 RGB565 little-endian） */
                uint16_t p00 = src[iy * out_w + ix];
                uint16_t p01 = src[iy * out_w + ix + 1];
                uint16_t p10 = src[(iy + 1) * out_w + ix];
                uint16_t p11 = src[(iy + 1) * out_w + ix + 1];
                /* 分通道双线性插值（RGB565: R=5bit, G=6bit, B=5bit） */
                int r = (int)((((p00>>11)&0x1F)*(1-dx) + ((p01>>11)&0x1F)*dx)*(1-dy) +
                              (((p10>>11)&0x1F)*(1-dx) + ((p11>>11)&0x1F)*dx)*dy);
                int g = (int)((((p00>>5)&0x3F)*(1-dx) + ((p01>>5)&0x3F)*dx)*(1-dy) +
                              (((p10>>5)&0x3F)*(1-dx) + ((p11>>5)&0x3F)*dx)*dy);
                int b = (int)(((p00&0x1F)*(1-dx) + (p01&0x1F)*dx)*(1-dy) +
                              ((p10&0x1F)*(1-dx) + (p11&0x1F)*dx)*dy);
                resized[y * sw + x] = ((r & 0x1F) << 11) |
                                      ((g & 0x3F) << 5) | (b & 0x1F);
            }
        }
        jpeg_free_align(raw_buf);
        out_buf = resized;
        jpeg_aligned = false;  /* resized 用 heap_caps_malloc，不用 jpeg_free_align */
        out_w = sw; out_h = sh;
        ESP_LOGI(TAG, "JPEG decoded: %dx%d -> crop %d -> %dx%d", info.width, info.height, crop_sz, sw, sh);

    } else if (img_data[0] == 0x89 && img_data[1] == 0x50) {
        /* ====== PNG 解码（lodepng） ======
         * 必须用 decode32：网易云等源常返回 RGBA PNG（IHDR color type 6），
         * 按 RGB(3B/px) 硬切 4B/px 的像素流会导致通道错位 → 彩虹纹。 */
        unsigned png_w = 0, png_h = 0;
        uint8_t *png_rgb = NULL;
        unsigned err = lodepng_decode32(&png_rgb, &png_w, &png_h, img_data, img_len);
        if (err) {
            ESP_LOGW(TAG, "PNG decode failed: %u (%s), w=%u h=%u", err, lodepng_error_text(err), png_w, png_h);
            heap_caps_free(img_data);
            free(url);
            continue;
        }
        /* LVGL 魔改版 lodepng (CONFIG_LV_USE_LODEPNG) 返回的 *out 实际是
         * lv_draw_buf_t*（PNGDBG 实证: 首字节 0x19=LV_IMAGE_HEADER_MAGIC）。
         * 真正的像素在 ->data，按 header.stride 取行距。 */
        lv_draw_buf_t *png_draw_buf = (lv_draw_buf_t *)png_rgb;
        if (png_draw_buf->header.magic != LV_IMAGE_HEADER_MAGIC) {
            /* 保险：非魔改版（标准 lodepng）则指针就是像素本身 */
            ESP_LOGW(TAG, "PNG: plain lodepng buffer (no draw_buf header)");
        } else {
            png_rgb = png_draw_buf->data;
            png_w = png_draw_buf->header.w;
            png_h = png_draw_buf->header.h;
            ESP_LOGI(TAG, "PNG: draw_buf w=%u h=%u stride=%u cf=%u",
                     png_w, png_h, png_draw_buf->header.stride, png_draw_buf->header.cf);
        }
        /* 下载缓冲区已无用，立即释放 */
        heap_caps_free(img_data);
        img_data = NULL;

        /* 中心裁剪 + 缩放到 148x148 */
        int min_dim = png_w < png_h ? png_w : png_h;
        int crop_sz = min_dim;
        int crop_x = (png_w - crop_sz) / 2;
        int crop_y = (png_h - crop_sz) / 2;
        int sw = LVGL_PORT_COVER_SRC_SIZE, sh = LVGL_PORT_COVER_SRC_SIZE;

        size_t out_buf_size = sw * sh * 2;
        out_buf = (uint16_t *)heap_caps_malloc(out_buf_size, MALLOC_CAP_SPIRAM);
        if (!out_buf) {
            ESP_LOGW(TAG, "PNG out_buf alloc failed (%zu)", out_buf_size);
            if (png_draw_buf->header.magic == LV_IMAGE_HEADER_MAGIC) {
                lv_draw_buf_destroy(png_draw_buf);
            } else {
                free(png_rgb);
            }
            free(url);
            continue;
        }
        /* 双线性缩放 + RGBA8888 -> RGB565（alpha 丢弃，封面图不透明）。
         * 魔改版 lodepng 输出 cf=ARGB8888 但实测字节序为 R,G,B,A
         *（实机验证: BGRA 读法颜色反, RGBA 读法正确），以实测为准。 */
        bool is_draw_buf = (png_draw_buf->header.magic == LV_IMAGE_HEADER_MAGIC);
        for (int y = 0; y < sh; y++) {
            float fy = crop_y + (float)y / sh * crop_sz;
            for (int x = 0; x < sw; x++) {
                float fx = crop_x + (float)x / sw * crop_sz;
                int ix = (int)fx, iy = (int)fy;
                if (ix >= png_w - 1) ix = png_w - 2;
                if (iy >= png_h - 1) iy = png_h - 2;
                float dx = fx - ix, dy = fy - iy;
                int base = iy * png_w + ix;
                int r = (int)((png_rgb[base*4]*(1-dx) + png_rgb[(base+1)*4]*dx)*(1-dy) +
                              (png_rgb[(base+png_w)*4]*(1-dx) + png_rgb[(base+png_w+1)*4]*dx)*dy);
                int g = (int)((png_rgb[base*4+1]*(1-dx) + png_rgb[(base+1)*4+1]*dx)*(1-dy) +
                              (png_rgb[(base+png_w)*4+1]*(1-dx) + png_rgb[(base+png_w+1)*4+1]*dx)*dy);
                int b = (int)((png_rgb[base*4+2]*(1-dx) + png_rgb[(base+1)*4+2]*dx)*(1-dy) +
                              (png_rgb[(base+png_w)*4+2]*(1-dx) + png_rgb[(base+png_w+1)*4+2]*dx)*dy);
                out_buf[y * sw + x] = ((r >> 3) << 11) |
                                      ((g >> 2) << 5) | (b >> 3);
            }
        }
        /* 释放：draw_buf 用 lv_draw_buf_destroy，纯 lodepng 用 free */
        if (is_draw_buf) {
            lv_draw_buf_destroy(png_draw_buf);
        } else {
            free(png_rgb);
        }
        out_w = sw; out_h = sh;
        ESP_LOGI(TAG, "PNG decoded: %ux%u -> %dx%d (crop=%d)", png_w, png_h, out_w, out_h, crop_sz);

    } else if (img_len >= 12 && memcmp(img_data, "RIFF", 4) == 0 &&
               memcmp(img_data + 8, "WEBP", 4) == 0) {
        int webp_w = 0, webp_h = 0;
        uint8_t *webp_rgb = WebPDecodeRGB(img_data, (size_t)img_len, &webp_w, &webp_h);
        if (!webp_rgb || webp_w <= 1 || webp_h <= 1) {
            ESP_LOGW(TAG, "WebP decode failed: %dx%d bytes=%d", webp_w, webp_h, img_len);
            if (webp_rgb) WebPFree(webp_rgb);
            heap_caps_free(img_data);
            free(url);
            continue;
        }
        heap_caps_free(img_data);
        img_data = NULL;

        int min_dim = webp_w < webp_h ? webp_w : webp_h;
        int crop_sz = min_dim;
        int crop_x = (webp_w - crop_sz) / 2;
        int crop_y = (webp_h - crop_sz) / 2;
        int sw = LVGL_PORT_COVER_SRC_SIZE, sh = LVGL_PORT_COVER_SRC_SIZE;
        size_t out_buf_size = (size_t)sw * (size_t)sh * 2;
        out_buf = (uint16_t *)heap_caps_malloc(out_buf_size, MALLOC_CAP_SPIRAM);
        if (!out_buf) {
            ESP_LOGW(TAG, "WebP out_buf alloc failed (%zu)", out_buf_size);
            WebPFree(webp_rgb);
            free(url);
            continue;
        }
        for (int y = 0; y < sh; y++) {
            float fy = crop_y + (float)y / sh * crop_sz;
            for (int x = 0; x < sw; x++) {
                float fx = crop_x + (float)x / sw * crop_sz;
                int ix = (int)fx, iy = (int)fy;
                if (ix >= webp_w - 1) ix = webp_w - 2;
                if (iy >= webp_h - 1) iy = webp_h - 2;
                float dx = fx - ix, dy = fy - iy;
                int base = iy * webp_w + ix;
                int r = (int)((webp_rgb[base*3]*(1-dx) + webp_rgb[(base+1)*3]*dx)*(1-dy) +
                              (webp_rgb[(base+webp_w)*3]*(1-dx) + webp_rgb[(base+webp_w+1)*3]*dx)*dy);
                int g = (int)((webp_rgb[base*3+1]*(1-dx) + webp_rgb[(base+1)*3+1]*dx)*(1-dy) +
                              (webp_rgb[(base+webp_w)*3+1]*(1-dx) + webp_rgb[(base+webp_w+1)*3+1]*dx)*dy);
                int b = (int)((webp_rgb[base*3+2]*(1-dx) + webp_rgb[(base+1)*3+2]*dx)*(1-dy) +
                              (webp_rgb[(base+webp_w)*3+2]*(1-dx) + webp_rgb[(base+webp_w+1)*3+2]*dx)*dy);
                out_buf[y * sw + x] = ((r >> 3) << 11) |
                                      ((g >> 2) << 5) | (b >> 3);
            }
        }
        WebPFree(webp_rgb);
        out_w = sw; out_h = sh;
        ESP_LOGI(TAG, "WebP decoded: %dx%d -> %dx%d (crop=%d)", webp_w, webp_h, out_w, out_h, crop_sz);
    } else {
        ESP_LOGW(TAG, "Unknown cover format: %02X %02X %02X %02X",
                 img_data[0], img_data[1], img_data[2], img_data[3]);
        heap_caps_free(img_data);
        free(url);
        continue;
    }

    /* 显示封面（数据通过 memcpy 到内部 RAM 静态缓冲区，无缓存问题） */
    lvgl_port_lock();
    lvgl_port_ui_set_cover(out_buf, out_w, out_h);
    lvgl_port_unlock();

    /* 清理 */
    if (jpeg_aligned) jpeg_free_align(out_buf);
    else heap_caps_free(out_buf);
    heap_caps_free(img_data);
    free(url);
    }
}

static void fetch_album_art_async(const char *url)
{
    if (!url || !s_album_art_queue) return;
    char *url_copy = strdup_psram(url);
    if (!url_copy) return;
    /* 覆盖式发送前必须先取出（并释放）队列里尚未被取走的旧指针。
     * xQueueOverwrite 会无声丢弃旧指针导致内存泄漏；更要紧的是切歌频繁时
     * 旧 URL 可能还没被 worker 取走就被覆盖，那次封面请求就彻底丢失了。 */
    char *stale = NULL;
    if (xQueueReceive(s_album_art_queue, &stale, 0) == pdTRUE) free(stale);
    s_album_art_gen++;  /* 递增代次，worker 检测到 gen 变化会放弃旧请求 */
    ESP_LOGI(TAG, "Cover queued: len=%u %.160s (gen=%d)",
             (unsigned)strlen(url), url, s_album_art_gen);
    /* 覆盖式发送：队列长度 1，新请求直接替换旧请求 */
    xQueueOverwrite(s_album_art_queue, &url_copy);
}

/* 创建封面 worker 任务：PSRAM 栈，避免内部 SRAM 碎片导致创建失败 */
static void album_art_worker_init(void)
{
    s_album_art_queue = xQueueCreate(ALBUM_ART_QUEUE_LEN, sizeof(char *));
    if (!s_album_art_queue) {
        ESP_LOGW(TAG, "album_art worker init failed");
        return;
    }
    if (dlna_create_task(album_art_task, "album_art",
                         ALBUM_ART_TASK_STACK_BYTES, NULL,
                         1, &s_album_art_task, 1) != pdPASS) {
        ESP_LOGW(TAG, "album_art worker create failed");
    }
}


/* ─────────────────────── Audio player init (GMF) ─────────────────────── */
static void audio_player_init(void)
{
    /* ── 1. 初始化 I2S + esp_codec_dev（PCM5102A 纯 I2S 输出）── */
    s_codec_dev = audio_out_init();
    if (!s_codec_dev) {
        ESP_LOGE(TAG, "audio_out_init failed!");
        return;
    }

    /* ── 2. 创建 GMF 池，注册所有默认元素 ── */
    esp_gmf_pool_init(&s_pool);
    gmf_loader_setup_io_default(s_pool);
    gmf_loader_setup_audio_codec_default(s_pool);
    gmf_loader_setup_audio_effects_default(s_pool);

    /* ── 3. 创建管线：io_http → aud_dec → aud_alc → io_codec_dev
     *    禁用重采样（aud_rate_cvt 不在管线中），I2S 跟随源采样率
     *    去掉 aud_ch_cvt / aud_bit_cvt（DLNA 源通常是 16-bit 立体声，PCM5102A 直接输出）
     */
    /* 播放前探测格式 → 预配置 I2S 时钟，管线中无需重采样 */
    const char *name[] = {"aud_dec", "aud_alc"};
    esp_gmf_err_t ret = esp_gmf_pool_new_pipeline(s_pool,
        "io_http", name, sizeof(name) / sizeof(char *), "io_codec_dev", &s_pipe);
    if (ret != ESP_GMF_ERR_OK) {
        ESP_LOGE(TAG, "esp_gmf_pool_new_pipeline failed: %d", ret);
        return;
    }

    /* ── 4. 注入 codec_dev handle ── */
    esp_gmf_io_codec_dev_set_dev(ESP_GMF_PIPELINE_GET_OUT_INSTANCE(s_pipe), s_codec_dev);

    /* ── 5. 获取解码器和 ALC 元素句柄 ── */
    esp_gmf_pipeline_get_el_by_name(s_pipe, "aud_dec", &s_dec_el);
    esp_gmf_pipeline_get_el_by_name(s_pipe, "aud_alc", &s_alc_el);

    /* ── 6. 创建 GMF 任务并绑定到管线 ── */
    esp_gmf_task_cfg_t task_cfg = DEFAULT_ESP_GMF_TASK_CONFIG();
    task_cfg.name = "dlna_audio";
    task_cfg.thread.stack = 24 * 1024;
    task_cfg.thread.prio = 8;
    task_cfg.thread.stack_in_ext = true;
    ret = esp_gmf_task_init(&task_cfg, &s_work_task);
    if (ret != ESP_GMF_ERR_OK) {
        ESP_LOGE(TAG, "esp_gmf_task_init failed: %d", ret);
        return;
    }
    esp_gmf_pipeline_bind_task(s_pipe, s_work_task);
    esp_gmf_task_set_timeout(s_work_task, 20000);
    /* 注意：不在 init 时 loading_jobs！否则首次 pipeline_run 会跑旧 job（无 URI）导致卡死。
     * 每次 _do_play 中 reset + set_in_uri + loading_jobs + run 即可。 */

    /* ── 7. 设置管线事件回调 ── */
    esp_gmf_pipeline_set_event(s_pipe, pipeline_event_cb, NULL);

    /* ── 8. 起手音量（从 NVS 加载持久化音量） ── */
    s_vol = (int)lvgl_port_ui_load_volume_from_nvs();
    s_last_applied_vol = s_vol;
    _my_vol_set(NULL, s_vol);
    audio_out_set_sw_volume(s_vol);  /* TTS/chime 初始音量 */

    ESP_LOGI(TAG, "GMF audio pipeline ready (io_http → aud_dec → aud_alc → ch_cvt → bit_cvt → io_codec_dev)");
}

/* ─────────────────────── MiPlay GMF 管线（音频层统一走 GMF） ───────────────────────
 * MiPlay 媒体任务只收 RTP/解密 → TS 写 ringbuf；
 * io_miplay → aud_dec(TS/AAC) → aud_alc → io_codec_dev 负责解码与输出。 */
static void miplay_pipeline_init(void)
{
    if (!s_codec_dev) {
        s_codec_dev = audio_out_init();
    }
    if (!s_pool) {
        ESP_LOGE(TAG, "[MiPlay] pool not ready");
        return;
    }

    /* 1. TS ring buffer：MiPlay 媒体任务 → io_miplay 的数据通道。
     *    64KB 给解码端偶发停顿更大吸收余量，配合 300ms 发送超时减少 ts_dropped。 */
    s_ts_ringbuf = xRingbufferCreate(64 * 1024, RINGBUF_TYPE_BYTEBUF);
    if (!s_ts_ringbuf) {
        ESP_LOGE(TAG, "[MiPlay] TS ring buffer create failed");
        return;
    }
    miplay_set_ts_ringbuf(s_ts_ringbuf);

    /* 2. 注册 io_miplay 到共享 pool */
    miplay_io_cfg_t miplay_cfg = ESP_GMF_IO_MIPLAY_CFG_DEFAULT();
    miplay_cfg.dir = ESP_GMF_IO_DIR_READER;
    esp_gmf_io_handle_t miplay_io = NULL;
    esp_gmf_err_t ret = esp_gmf_io_miplay_init(&miplay_cfg, &miplay_io);
    if (ret != ESP_GMF_ERR_OK || !miplay_io) {
        ESP_LOGE(TAG, "[MiPlay] esp_gmf_io_miplay_init failed: %d", ret);
        return;
    }
    esp_gmf_pool_register_io(s_pool, miplay_io, "io_miplay");

    /* 3. 管线：io_miplay → aud_dec → aud_alc → io_codec_dev */
    const char *name[] = {"aud_dec", "aud_alc"};
    ret = esp_gmf_pool_new_pipeline(s_pool,
        "io_miplay", name, sizeof(name) / sizeof(char *), "io_codec_dev", &s_miplay_pipe);
    if (ret != ESP_GMF_ERR_OK) {
        ESP_LOGE(TAG, "[MiPlay] pipeline create failed: %d", ret);
        return;
    }

    esp_gmf_io_codec_dev_set_dev(ESP_GMF_PIPELINE_GET_OUT_INSTANCE(s_miplay_pipe), s_codec_dev);
    /* pool 复制 io 时 ringbuf=NULL，需对管线内副本重新注入 */
    esp_gmf_io_miplay_set_ringbuf(ESP_GMF_PIPELINE_GET_IN_INSTANCE(s_miplay_pipe), s_ts_ringbuf);

    esp_gmf_pipeline_get_el_by_name(s_miplay_pipe, "aud_alc", &s_miplay_alc_el);

    /* 4. 独立 GMF 任务 */
    esp_gmf_task_cfg_t task_cfg = DEFAULT_ESP_GMF_TASK_CONFIG();
    task_cfg.name = "miplay_audio";
    task_cfg.thread.stack = 24 * 1024;
    task_cfg.thread.prio = 8;
    task_cfg.thread.stack_in_ext = true;
    ret = esp_gmf_task_init(&task_cfg, &s_miplay_task);
    if (ret != ESP_GMF_ERR_OK) {
        ESP_LOGE(TAG, "[MiPlay] task init failed: %d", ret);
        return;
    }
    esp_gmf_pipeline_bind_task(s_miplay_pipe, s_miplay_task);
    esp_gmf_task_set_timeout(s_miplay_task, 20000);
    esp_gmf_pipeline_set_event(s_miplay_pipe, miplay_pipeline_event_cb, NULL);

    ESP_LOGI(TAG, "MiPlay GMF pipeline ready (io_miplay → aud_dec → aud_alc → io_codec_dev)");
}

static void miplay_pipeline_start(void)
{
    if (!s_miplay_pipe) { ESP_LOGW(TAG, "[MiPlay] pipeline not initialized!"); return; }
    ESP_LOGW(TAG, "[MiPlay] >>> Starting GMF pipeline <<<");
    /* 清空 ring buffer 残留 */
    size_t dummy;
    void *item;
    while ((item = xRingbufferReceive(s_ts_ringbuf, &dummy, 0)) != NULL) {
        vRingbufferReturnItem(s_ts_ringbuf, item);
    }
    /* 先完整 stop 一次：触发 LOADING_JOB ACTION_STOP → 各元素 process_close →
     * 解码器 dec_hd 真正复位。否则 esp_gmf_pipeline_reset 只复位状态位/job_mask，
     * 不解码器内部状态（PTS/ADTS对齐/consumed 残留）→ 重连后从旧字节边界解码 → 卡顿。
     * 快速重连时旧 media task 被 generation 替换会跳过 miplay.c 的 stop 回调，
     * 必须在这里兜底复位。GMF task 作业队列保证 close(TIMES_ONCE) 先于后续 open。 */
    esp_gmf_pipeline_stop(s_miplay_pipe);
    /* 重连后元素状态残留 STOPPED，必须 reset 回 INITIALIZED 才能 loading_jobs */
    esp_gmf_pipeline_reset(s_miplay_pipe);
    esp_gmf_err_t r1 = esp_gmf_pipeline_loading_jobs(s_miplay_pipe);
    esp_gmf_err_t r2 = esp_gmf_pipeline_run(s_miplay_pipe);
    ESP_LOGI(TAG, "[MiPlay] jobs=%d run=%d", r1, r2);
}

static void miplay_pipeline_stop(void)
{
    if (!s_miplay_pipe) return;
    ESP_LOGI(TAG, "[MiPlay] Stopping GMF pipeline");
    esp_gmf_pipeline_stop(s_miplay_pipe);
    size_t dummy;
    void *item;
    while ((item = xRingbufferReceive(s_ts_ringbuf, &dummy, 0)) != NULL) {
        vRingbufferReturnItem(s_ts_ringbuf, item);
    }
}

static esp_gmf_err_t miplay_pipeline_event_cb(esp_gmf_event_pkt_t *event, void *ctx)
{
    (void)ctx;
    if (!event) return ESP_GMF_ERR_OK;

    if (event->type == ESP_GMF_EVT_TYPE_CHANGE_STATE) {
        esp_gmf_event_state_t st = (esp_gmf_event_state_t)event->sub;
        switch (st) {
            case ESP_GMF_EVENT_STATE_RUNNING:
                ESP_LOGI(TAG, "[MiPlay] Pipeline running");
                set_state(PS_PLAYING);
                if (pos_load_i64(&s_play_start_us) == 0)
                    pos_store_i64(&s_play_start_us, esp_timer_get_time());
                break;
            case ESP_GMF_EVENT_STATE_FINISHED:
                ESP_LOGI(TAG, "[MiPlay] Pipeline finished");
                break;
            case ESP_GMF_EVENT_STATE_STOPPED:
                ESP_LOGI(TAG, "[MiPlay] Pipeline stopped");
                if (get_state() == PS_PLAYING) set_state(PS_STOPPED);
                break;
            case ESP_GMF_EVENT_STATE_ERROR:
                ESP_LOGE(TAG, "[MiPlay] Pipeline error");
                set_state(PS_STOPPED);
                break;
            default:
                break;
        }
    } else if (event->type == ESP_GMF_EVT_TYPE_REPORT_INFO
               && event->sub == ESP_GMF_INFO_SOUND) {
        if (event->payload && event->payload_size >= sizeof(esp_gmf_info_sound_t)) {
            esp_gmf_info_sound_t info;
            memcpy(&info, event->payload, sizeof(info));
            int rate = info.sample_rates;
            int bits = info.bits;
            int ch   = info.channels;
            if (rate <= 0) rate = 48000;
            if (bits != 16 && bits != 24 && bits != 32) bits = 16;
            if (ch <= 0 || ch > 2) ch = 2;
            ESP_LOGI(TAG, "[MiPlay] Audio info: %d Hz, %d ch, %d bit", rate, ch, bits);
            audio_out_set_clk(NULL, rate, ch, bits);
        }
    }
    return ESP_GMF_ERR_OK;
}

/* IO7 歌词切换按键（软件消抖 300ms） */
static volatile bool s_lyrics_toggle_pending = false;
static volatile int64_t s_last_lyrics_btn_us = 0;

static void IRAM_ATTR btn_lyrics_isr(void *arg)
{
    (void)arg;
    int64_t now = esp_timer_get_time();
    if (now - s_last_lyrics_btn_us < 300000) return;  /* 300ms 消抖 */
    s_last_lyrics_btn_us = now;
    s_lyrics_toggle_pending = true;
}

static void lyrics_btn_setup(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << 7),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    gpio_config(&io);
    gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
    gpio_isr_handler_add(7, btn_lyrics_isr, NULL);
    ESP_LOGI(TAG, "Lyrics button ready (IO7)");
}

/* ─────────────────────── Start DLNA ─────────────────────── */
static void start_dlna(void)
{
    static const custom_dlna_config_t cfg = {
        .friendly_name     = "ESP-1.85c",
        .uuid              = DLNA_DEVICE_UUID,
        .port              = 8080,

        .get_transport_state = cb_get_transport_state,
        .get_uri             = cb_get_uri,
        .get_position_sec    = cb_get_position_sec,
        .get_position_ms     = cb_get_position_ms,
        .get_duration_sec    = cb_get_duration_sec,
        .get_volume          = cb_get_volume,
        .get_mute            = cb_get_mute,

        .on_set_uri       = cb_set_uri,
        .on_set_next_uri   = cb_set_next_uri,
        .on_set_metadata   = cb_set_metadata,
        .on_play           = cb_play,
        .on_pause          = cb_pause,
        .on_stop           = cb_stop,
        .on_seek           = cb_seek,
        .on_set_volume     = cb_set_volume,
        .on_set_mute       = cb_set_mute,
        .on_next           = cb_next,
        .on_previous       = cb_previous,
    };
    custom_dlna_init(&cfg);
    ESP_LOGI(TAG, "Custom DLNA started (host=ESP-1.85c)");
}

/* ─────────────────────── LVGL UI 更新任务 ── */

/* 获取当前播放位置（毫秒） */
static int get_position_ms(void)
{
    int64_t start = pos_load_i64(&s_play_start_us);
    if (start > 0) {
        return s_accumulated_ms +
               (int)((esp_timer_get_time() - start) / 1000LL);
    }
    return s_accumulated_ms;
}

/* ── UTF-8 字符数 → 字节偏移 ── */
static int utf8_byte_offset(const char *s, int char_idx)
{
    int count = 0, offset = 0;
    while (s[offset] && count < char_idx) {
        if ((s[offset] & 0xC0) != 0x80) count++;
        offset++;
    }
    return offset;
}

static int utf8_char_count(const char *s)
{
    int count = 0;
    while (*s) {
        if ((*s & 0xC0) != 0x80) count++;
        s++;
    }
    return count;
}

/* ── 末句时长估算（移植 MeloX：min(max(可唱字数*0.32s, 2s), 8s)）──
 * 整首歌末尾那句没有下句时间戳，若用总时长兜底会让滚动/高亮长时间停滞。
 * 按这句实际可唱字数估算其显示时长，长句给够、短句不白等。 */
static int estimate_last_line_duration_ms(const char *text)
{
    int chars = utf8_char_count(text);
    if (chars < 1) chars = 1;
    int est = chars * 320;            /* 0.32 s/字 */
    if (est < 2000) return 2000;      /* 下限 2s */
    if (est > 8000) return 8000;      /* 上限 8s */
    return est;
}

static void ui_update_task(void *arg)
{
    (void)arg;
    int tick = 0;
    int last_cur_line = -1;
    while (1) {
        /* 与下方 display_state 同判据: MiPlay 状态须在有效区间才采信,
         * 否则回退到本地(DLNA)状态, 避免协议层 UNKNOWN(-1) 污染 UI 状态. */
        play_state_t ui_state =
            (s_miplay_connected && s_miplay_state >= PS_STOPPED &&
             s_miplay_state <= PS_TRANSITIONING)
                ? (play_state_t)s_miplay_state
                : get_state();
        /* 统一按「有效 UI 播放态」刷新 Wi-Fi 省电档：
         * 覆盖 MiPlay 镜像状态切换（不走 set_state）与扫描任务复位 PS 后的恢复。 */
        wifi_ps_update(ui_state == PS_PLAYING || ui_state == PS_TRANSITIONING);
        /* 空闲态降频到 2Hz，播放态保持 25Hz。
         * 用 TaskNotify 等待：按钮按下时立刻唤醒刷新，不必等满 40ms。
         * 有待发送的音量回控时也保持 40ms，确保尽快发出。 */
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(
            (ui_state == PS_PLAYING || ui_state == PS_PAUSED ||
             s_miplay_pending_volume >= 0) ? 40 : 500));

        lvgl_port_lock();

        /* [DBG] 内存水位：每 5s 一次。投屏崩溃若与 PSRAM/内部堆耗尽相关，
         * 这里能看到崩前趋势（internal 碎片化时 largest 会远小于 free）。 */
        if ((tick % 125) == 0) {
            ESP_LOGW(TAG, "[DBG] mem: int_free=%u int_largest=%u psram_free=%u psram_largest=%u",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        }

        /* MiPlay 网络任务只投递事件，所有 LVGL 和歌词操作在本任务串行执行。 */
        consume_miplay_media_events_locked();

        /* 检查 IO7 歌词切换请求 */
        if (s_lyrics_toggle_pending) {
            s_lyrics_toggle_pending = false;
            lvgl_port_ui_toggle_lyrics();
        }
        /* 清除歌词标签（新歌/切歌时） */
        if (s_lyrics_ui_clear_pending) {
            s_lyrics_ui_clear_pending = false;
            lvgl_port_ui_lyrics_clear();
            last_cur_line = -1;
        }

        /* MiPlay 生效判据: 必须是"连接存在"且"播放状态有效".
         * 旧实现只看 s_miplay_connected, 而该标志只表示 TCP/协议连接存在,
         * 与是否在放歌是两个维度: 手机停在投屏页不动时连接仍在, 于是
         * s_miplay_state 的陈旧值(或协议层 UNKNOWN=-1)被当作有效状态上报,
         * 使 UI 的 s_playing_state 恒真, 屏保永不触发.
         * 现在同时要求 s_miplay_state 落在有效区间 [PS_STOPPED, PS_TRANSITIONING]. */
        bool miplay_state_valid = (s_miplay_state >= PS_STOPPED &&
                                   s_miplay_state <= PS_TRANSITIONING);
        bool miplay_active = s_miplay_connected && miplay_state_valid;
        int display_state = miplay_active ? s_miplay_state : (int)get_state();
        int pos_ms = miplay_active ? get_miplay_position_ms() : get_position_ms();
        int pos_sec = pos_ms / 1000;
        int duration_sec = miplay_active ?
                           ((s_miplay_duration_ms + 999) / 1000) : s_dur_cache_sec;
        ESP_LOGD(TAG, "UI: pos=%d dur=%d state=%d source=%s", pos_sec, duration_sec,
                 display_state, miplay_active ? "miplay" : "dlna");
        lvgl_port_ui_set_progress(pos_sec, duration_sec);
        lvgl_port_ui_set_state(display_state);
        /* MiPlay 音量双向同步：
         * 有本地待发送值 → 保持 40ms 节奏让它在锁外尽快发出；
         * 否则跟随手机端音量（手机调音量时同步回本地 UI 与硬件）。 */
        int pending_volume = -1;
        if (miplay_active) {
            pending_volume = s_miplay_pending_volume;
            s_miplay_pending_volume = -1;
            if (pending_volume < 0) {
                int miplay_vol = (int)miplay_get_volume();
                if (miplay_vol < 0) miplay_vol = 0;
                if (miplay_vol > 100) miplay_vol = 100;
                if (s_vol != miplay_vol) {
                    s_vol = miplay_vol;
                    if (s_mute && s_vol > 0) s_mute = 0;
                }
            }
        }
        /* 音量变化检测：滑动时 SOAP 排队，这里 40ms 检测一次，只应用最新值 */
        if (s_vol != s_last_applied_vol) {
            int hw = s_mute ? 0 : s_vol;
            _my_vol_set(NULL, hw);
            audio_out_set_sw_volume(hw);  /* TTS/chime 同步 */
            /* MiPlay 管线有独立 ALC，也要同步（airkan 遥控调音量也走这条） */
            if (s_miplay_alc_el) {
                esp_gmf_alc_set_gain_all(s_miplay_alc_el,
                                         (int8_t)vol_percent_to_alc_gain(s_vol));
            }
            s_last_applied_vol = s_vol;
        }
        lvgl_port_ui_set_volume(s_vol);

        /* 歌词界面可见时才更新（不可见时跳过，避免 label 在未加载屏幕上取错宽度） */
        static bool s_last_lyrics_visible = false;
        bool is_lyrics_vis = lvgl_port_ui_lyrics_is_visible();
        if (is_lyrics_vis && !s_last_lyrics_visible) {
            last_cur_line = -1;  /* 刚进入歌词界面立即强制刷新当前行 */
        }
        s_last_lyrics_visible = is_lyrics_vis;

        const lyric_data_t *lyr = lyrics_get_data();
        /* 歌词新加载完成（从未加载→已加载）时强制复位行跟踪，
         * 保证中途投屏后立刻定位到当前进度对应的那一行，
         * 而不是沿用上一首残留的 last_cur_line 导致跳过首次刷新。 */
        static bool s_lyr_was_loaded = false;
        bool lyr_now_loaded = lyr && lyr->loaded && lyr->count > 0;
        if (lyr_now_loaded && !s_lyr_was_loaded) {
            last_cur_line = -1;
            ESP_LOGI("LYRIC", "lyrics (re)loaded, forcing line resync at pos=%dms", pos_ms);
        }
        s_lyr_was_loaded = lyr_now_loaded;

        if (lyr && lyr->loaded && lyr->count > 0 && is_lyrics_vis) {
            int cur = lyrics_get_current_line(pos_ms);
            if (cur < 0 || cur >= lyr->count) {
                /* 歌曲开头还没到第一条时间戳时，不能访问 lines[-1]。 */
                if (last_cur_line != -1) {
                    last_cur_line = -1;
                    lvgl_port_ui_lyrics_clear();
                }
            } else {
                const char *prev = (cur > 0) ? lyr->lines[cur - 1].text : "";
                const char *curr = lyr->lines[cur].text;
                const char *next = (cur + 1 < lyr->count) ? lyr->lines[cur + 1].text : "";

                /* 行切换时才更新歌词文本（避免复位滚动位置） */
                if (cur != last_cur_line) {
                    int lrc_t = lyr->lines[cur].time_ms;
                    ESP_LOGI("LYRIC", "line %d->%d pos=%dms lrc_t=%dms diff=%+dms txt=%.20s",
                             last_cur_line, cur, pos_ms, lrc_t, pos_ms - lrc_t,
                             lyr->lines[cur].text);
                    last_cur_line = cur;
                    lvgl_port_ui_lyrics_update(cur, prev, curr, next);
                    /* 滚动速率与这句歌词时长相绑定（末句按字数估算，避免滚动停滞） */
                    int line_start = lyr->lines[cur].time_ms;
                    int line_end;
                    if (cur + 1 < lyr->count) {
                        line_end = lyr->lines[cur + 1].time_ms;
                    } else {
                        line_end = line_start + estimate_last_line_duration_ms(curr);
                    }
                    if (line_end <= line_start) line_end = line_start + 5000;
                    lvgl_port_ui_lyrics_scroll_to_end(line_end - line_start);
                }

                /* 每 tick 更新逐字高亮（karaoke） */
                if (curr[0]) {
                /* 优先用精确字节偏移（klyric/pseudo-klyric 逐字时间戳） */
                    int byte_idx = lyrics_get_karaoke_byte_idx(cur, curr, pos_ms);
                    if (byte_idx < 0) {
                        /* 回退到百分比估算 */
                        int total_chars = utf8_char_count(curr);
                        int line_start = lyr->lines[cur].time_ms;
                        int line_end;
                        if (cur + 1 < lyr->count) {
                            line_end = lyr->lines[cur + 1].time_ms;
                        } else {
                            line_end = line_start + estimate_last_line_duration_ms(curr);
                        }
                        if (line_end <= line_start) line_end = line_start + 5000;
                        int line_dur = line_end - line_start;
                        int est_sing = line_dur * 85 / 100;
                        if (est_sing < 600) est_sing = 600;
                        int progress = (pos_ms - line_start) * 100 / est_sing;
                        if (progress < 0) progress = 0;
                        if (progress > 100) progress = 100;
                        int char_idx = total_chars * progress / 100;
                        byte_idx = utf8_byte_offset(curr, char_idx);
                    }
                    lvgl_port_ui_lyrics_karaoke(byte_idx);
                }
            }
        } else if (!lyr || !lyr->loaded || lyr->count <= 0) {
            last_cur_line = -1;
        }

        /* ── 主动播完检测（参考 miair-next _check_play_status）──
         * 软件位置接近曲末但底层未触发 FINISHED 时的兜底。
         * 对齐参考项目：剩余 <1.0s，连续 2 次检测（≈2s 窗口，25Hz 下 50 tick）。 */
        if (!miplay_active && get_state() == PS_PLAYING && s_dur_cache_sec > 0) {
            int remain_ms = s_dur_cache_sec * 1000 - get_position_ms();
            if (remain_ms <= 0) {
                /* remain_ms <= 0 说明已到曲末或时长被下一首覆盖，跳过 */
                s_near_end_count = 0;
            } else if (remain_ms < 1000) {
                if (++s_near_end_count >= 50) {
                    s_near_end_count = 0;
                    ESP_LOGI(TAG, "Software near-end detected (remain=%d), forcing completion", remain_ms);
                    schedule_delayed_stop_notify();
                }
            } else {
                s_near_end_count = 0;
            }
        } else {
            s_near_end_count = 0;
        }

        /* ── 卡住暂停检测（参考 miair-next stuck-paused）──
         * 非用户暂停超过 30 秒 → 自动复位到 STOPPED */
        if (!miplay_active && get_state() == PS_PAUSED && !s_user_stopped) {
            if (s_stuck_paused_since == 0) {
                s_stuck_paused_since = esp_timer_get_time();
            } else if ((esp_timer_get_time() - s_stuck_paused_since) > 30000000LL) {
                ESP_LOGW(TAG, "Stuck paused for 30s, resetting to STOPPED");
                if (s_pipe) esp_gmf_pipeline_stop(s_pipe);
                set_state(PS_STOPPED);
                s_stuck_paused_since = 0;
            }
        } else {
            s_stuck_paused_since = 0;
        }

        /* 每 tick 缓慢左移当前行 */
        lvgl_port_ui_lyrics_tick_scroll();

        lvgl_port_unlock();

        /* 音量回控必须在 LVGL 锁外发送：receiver_control 要抢 session/send 两把锁，持 LVGL 锁等待会卡死画面刷新 */
        if (pending_volume >= 0) {
            miplay_send_receiver_control("volume", pending_volume);
        }

        if ((++tick % 125) == 0) ESP_LOGI(TAG, "UI tick alive");
    }
}

/* ── WiFi 事件组 ── */
static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0

/* 断连重连退避：未配网设备连不上会陷入「断连→立即重连→驱动停在 CONNECTING」
 * 的死循环，而 esp_wifi_scan_start() 与连接互斥（驱动报
 * "sta is connecting, return error"），导致配网页扫描永远 No networks found。
 * 退避用 esp_timer_start_once()：回调运行在独立定时器任务，
 * 用 vTaskDelay() 会阻塞整个 esp_event 事件循环。
 * 0.5s 起 ×2 递增，5s 封顶。 */
#define WIFI_RETRY_BASE_MS   500
#define WIFI_RETRY_MAX_MS    5000
static esp_timer_handle_t s_wifi_retry_timer = NULL;
static int                s_wifi_retry_ms      = WIFI_RETRY_BASE_MS;

static void wifi_retry_cb(void *arg)
{
    (void)arg;
    /* 退避期间可能已进入配网模式或已连上，此处需复核 */
    if (wifi_provision_is_running()) return;
    if (xEventGroupGetBits(s_wifi_event_group) & WIFI_CONNECTED_BIT) return;
    esp_wifi_connect();
}

static void wifi_retry_schedule(void)
{
    if (!s_wifi_retry_timer) {
        const esp_timer_create_args_t args = {
            .callback = wifi_retry_cb,
            .name     = "wifi_retry",
        };
        if (esp_timer_create(&args, &s_wifi_retry_timer) != ESP_OK) {
            ESP_LOGE(TAG, "wifi_retry timer create failed");
            return;
        }
    }
    /* 等价于「重建」：先停掉可能待触发的旧请求，避免重连风暴。
     * 指数退避 + 0~25% 随机抖动（exponential backoff with jitter）：
     * 多台设备/路由器重启后同时重连会撞在同一时刻，抖动可打散重试洪峰。 */
    (void)esp_timer_stop(s_wifi_retry_timer);
    uint32_t jitter_ms = esp_random() % (uint32_t)(s_wifi_retry_ms / 4 + 1);
    uint32_t delay_ms = (uint32_t)s_wifi_retry_ms + jitter_ms;
    if (esp_timer_start_once(s_wifi_retry_timer,
                             (uint64_t)delay_ms * 1000ULL) != ESP_OK) {
        ESP_LOGW(TAG, "wifi_retry start failed");
        return;
    }
    ESP_LOGI(TAG, "WiFi retry in %u ms (base=%d)", (unsigned)delay_ms, s_wifi_retry_ms);
    /* 指数退避封顶 */
    s_wifi_retry_ms *= 2;
    if (s_wifi_retry_ms > WIFI_RETRY_MAX_MS) s_wifi_retry_ms = WIFI_RETRY_MAX_MS;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "WiFi disconnected, reconnecting...");
        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        /* WiFi 断连时暂停播放（避免管线报错），重连后自动恢复 */
        if (s_pipe && get_state() == PS_PLAYING) {
            ESP_LOGW(TAG, "WiFi lost, pausing playback");
            esp_gmf_pipeline_pause(s_pipe);
            set_state(PS_PAUSED);
            s_user_stopped = 0;  /* 标记为非用户主动暂停 */
            s_stuck_paused_since = esp_timer_get_time();
        }
        /* 配网运行期间一律不自动重连——否则 STA 常驻 CONNECTING 会让
         * 配网页的 esp_wifi_scan_start() 全部被驱动拒绝。
         * 判据只要求「配网已启动」：wifi_provision_start() 把状态置为 IDLE
         * 而非 CONNECTING，若把 CONNECTING 也作为条件会覆盖不到
         * 「配网已起、用户尚未点连接」这段窗口。 */
        if (wifi_provision_is_running()) {
            ESP_LOGI(TAG, "Provisioning active, skip auto-reconnect");
            return;
        }
        wifi_retry_schedule();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "WiFi connected, IP: " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        /* 连上了就重置退避，下次断连从 0.5s 重新开始 */
        s_wifi_retry_ms = WIFI_RETRY_BASE_MS;
        /* 拿到 IP 后启动 SNTP 同步（内部幂等，重连不会重复创建） */
        sntp_time_start();
        /* WiFi 恢复后自动恢复播放 */
        if (s_pipe && get_state() == PS_PAUSED && !s_user_stopped) {
            ESP_LOGI(TAG, "WiFi restored, resuming playback");
            esp_gmf_pipeline_resume(s_pipe);
            set_state(PS_PLAYING);
            pos_store_i64(&s_play_start_us, esp_timer_get_time());
        }
    }
}

/* ─────────────── SNTP 时间同步 ───────────────
 * 状态栏时钟依赖本地 RTC；没同步时 time() 从 1970 起算，会显示错误时间。
 * 拿到 IP 后启动 SNTP，首次同步成功后设置时区为 CST-8（中国标准时间）。
 * 内部幂等：WiFi 重连重复调用不会重复创建。 */
static bool s_sntp_started = false;

static void sntp_time_sync_notification(struct timeval *tv)
{
    ESP_LOGI(TAG, "SNTP time synced");
}

void sntp_time_start(void)
{
    if (s_sntp_started) return;   /* esp_sntp_init() 会持续轮询，重连无需重启 */

    setenv("TZ", "CST-8", 1);
    tzset();

    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    /* 使用阿里云 NTP + 备用池，国内可达性更好 */
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_setservername(1, "pool.ntp.org");
    esp_sntp_set_time_sync_notification_cb(sntp_time_sync_notification);
    esp_sntp_init();
    s_sntp_started = true;
    ESP_LOGI(TAG, "SNTP started (TZ=CST-8)");
}

static void wifi_init(void)
{
    bat_monitor_init();
    s_wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler, NULL, &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler, NULL, &instance_got_ip));

    wifi_config_t wifi_config = {0};
    if (wifi_provision_load_sta_config(&wifi_config) != ESP_OK) {
        strncpy((char *)wifi_config.sta.ssid, CONFIG_WIFI_SSID, sizeof(wifi_config.sta.ssid) - 1);
        strncpy((char *)wifi_config.sta.password, CONFIG_WIFI_PASSWORD, sizeof(wifi_config.sta.password) - 1);
    }
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    wifi_config.sta.pmf_cfg.capable = false;
    wifi_config.sta.pmf_cfg.required = false;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    /* 等待连接（最多 15 秒） */
    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT,
                                           pdFALSE, pdFALSE, pdMS_TO_TICKS(15000));
    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "WiFi connected");
    } else {
        ESP_LOGW(TAG, "WiFi connection timeout, continuing...");
    }
}

/* ─────────────────────── mDNS 服务发现 ─────────────────────── */
static void mdns_service_init(void)
{
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns_init failed: %s", esp_err_to_name(err));
        return;
    }
    /* hostname 由 miplay_init() 统一设置为 device_id，这里不覆盖 */
    mdns_instance_name_set("MS01B");
    mdns_service_add(NULL, "_dlna", "_tcp", 8080, NULL, 0);
    ESP_LOGI(TAG, "mDNS: _dlna._tcp:8080 registered");
}

/* MiPlay 连接状态回调：暂停/恢复 DLNA SSDP + 停止音频管线 */
static void dlna_on_miplay_connected(bool connected)
{
    ESP_LOGW(TAG, "[DBG] miplay_connected_cb: connected=%d (was=%d) core=%d",
             (int)connected, (int)s_miplay_connected, xPortGetCoreID());
    s_miplay_connected = connected;
    s_miplay_state = PS_STOPPED;
    s_miplay_position_ms = 0;
    s_miplay_duration_ms = 0;
    s_miplay_position_anchor_us = 0;
    s_miplay_session_reset_pending = true;
    if (s_miplay_media_queue) xQueueReset(s_miplay_media_queue);
    custom_dlna_set_ssdp_suppressed(connected);
    if (connected) {
        ESP_LOGI(TAG, "=== MiPlay connected → stopping DLNA pipeline, arming MiPlay GMF ===");
        /* 连接建立时把本地音量推给手机侧，并丢弃遗留的回控请求 */
        miplay_set_volume((uint32_t)(s_mute ? 0 : s_vol));
        s_miplay_pending_volume = -1;
        /* 清除 DLNA 元数据，防止旧歌信息残留在 UI */
        s_cur_title[0] = '\0';
        s_cur_artist[0] = '\0';
        s_dur_cache_sec = 0;
        s_media_generation++;
        /* 停 DLNA 管线（两个管线共用 I2S/codec_dev，不能同时输出） */
        if (s_pipe) {
            esp_gmf_pipeline_stop(s_pipe);
            ESP_LOGI(TAG, "DLNA pipeline stopped");
        }
        /* MiPlay 媒体到达时 media_cb(true) → miplay_pipeline_start()；
         * 此时管线已就绪，只等 TS 数据流入 ringbuf。 */
        /* 打印内存状态 */
        ESP_LOGI(TAG, "Heap: %lu free, %lu min_free, PSRAM: %lu free",
                 (unsigned long)esp_get_free_heap_size(),
                 (unsigned long)esp_get_minimum_free_heap_size(),
                 (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    } else {
        /* MiPlay 断开 → 确保其管线停止并排空 ringbuf，恢复 DLNA 可投。
         * 此前 DLNA 失败常因：MiPlay 断开后残留会话占用 I2S/解码器，
         * DLNA 的 codec_dev open 抢不到输出。 */
        ESP_LOGI(TAG, "=== MiPlay disconnected → stopping MiPlay pipeline, resuming DLNA ===");
        miplay_pipeline_stop();
        lvgl_port_lock();
        lvgl_port_ui_set_speaker_mode(false);
        lvgl_port_unlock();
        ESP_LOGI(TAG, "=== DLNA ready again ===");
    }
}

/* ─────────────────────── Entry point ─────────────────────── */
/* ─────────────── 充电检测 → 提示音 + 屏保 ───────────────
 * 板子没有可用的充电 GPIO（TCA9555 的 CHRG_N 驱动未编译进工程），
 * 因此沿用电压判断。检测到"未充电 → 充电"的上升沿时播提示音。
 * 屏保由 UI 侧根据自身空闲计时自行进入，这里只负责提示音。 */
static bool dlna_audio_is_busy(void)
{
    /* 正在播放音乐时不播提示音，避免与 GMF 管线抢 I2S 爆音 */
    play_state_t st = get_state();
    return (st == PS_PLAYING || st == PS_TRANSITIONING);
}

/* 充电提示音：仅在「稳定确认插入充电」时播一次，直到稳定确认拔线才复位。
 * bat_monitor_is_charging() 靠电压趋势判定，插着 USB 时电压持平/波动会让状态
 * 在 true/false 间抖动；单次上升沿会因此反复触发 chime。这里用连续计数去抖 +
 * 单次锁存（announced）确保一次插入只弹一次，且必须真正拔线后才允许下次再弹。 */
static void charge_monitor_task(void *arg)
{
    const int ON_NEED  = 3;   /* 连续 3 次(6s)稳定充电 = 确认插入 */
    const int OFF_NEED = 2;   /* 连续 2 次(4s)未充电 = 确认拔线 */
    int confirm_on  = 0;
    int confirm_off = 0;
    bool announced  = false;  /* 本次插入已播报过 */

    while (1) {
        bool charging = bat_monitor_is_charging();
        if (charging) {
            confirm_on++;
            confirm_off = 0;
        } else {
            confirm_off++;
            confirm_on = 0;
        }

        if (confirm_on >= ON_NEED && !announced) {
            announced = true;
            ESP_LOGI(TAG, "Charger connected (stable) → chime once");
            chime_play_charge();
        }
        /* 拔线复位需电压真正跌破充电阈值(3850mV)：满电插着USB时电压在
         * 4000mV 附近，is_charging() 会因"满电"返回 false，但不能算拔线，
         * 否则会误解锁导致反复弹提示音。 */
        bool voltage_below_charger = (bat_monitor_get_volts() * 1000.0f) < 3850.0f;
        if (confirm_off >= OFF_NEED && voltage_below_charger) {
            announced = false;   /* 确认拔线，允许下次插入再播 */
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

static void start_charge_monitor(void)
{
    /* 常驻任务，PSRAM 静态栈（记忆：内部 SRAM 碎片化，运行时别动态建 task） */
    static StaticTask_t s_tcb;
    static StackType_t *s_stack = NULL;
    if (!s_stack) {
        s_stack = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    }
    if (!s_stack) {
        ESP_LOGE(TAG, "charge monitor stack alloc failed");
        return;
    }
    memset(&s_tcb, 0, sizeof(s_tcb));
    if (!xTaskCreateStaticPinnedToCore(charge_monitor_task, "charge_mon",
                                       4096 / sizeof(StackType_t), NULL,
                                       4, s_stack, &s_tcb, 0)) {
        ESP_LOGE(TAG, "charge monitor task create failed");
    }
}

void app_main(void)
{
    esp_log_level_set("*", ESP_LOG_INFO);
    esp_log_level_set(TAG, ESP_LOG_DEBUG);
    esp_log_level_set("ESP_GMF", ESP_LOG_WARN);
    esp_log_level_set("esp_http_client", ESP_LOG_DEBUG);
    esp_log_level_set("esp_netif_lwip", ESP_LOG_WARN);
    esp_log_level_set("LYRIC", ESP_LOG_DEBUG);

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* ★ 自动 Light Sleep（DFS + Tickless Idle）：空闲时 CPU 降到 XTAL 40MHz，
     *   无任务阻塞超过 idle_time 时自动进 Light Sleep（WiFi 保持连接，触摸/唤醒不受影响）。
     *   本项目有 8MB PSRAM，与 flash 共用供电脚，故不启用 POWER_DOWN_FLASH。
     *   系统含 20ms 触摸轮询 / 5ms 麦采集等周期任务，多数时间不会真正睡着，
     *   但 DFS 降频仍带来稳定省电；light_sleep_enable 在出现真实空闲窗口时生效。 */
    {
        esp_pm_config_t pm_cfg = {
            .max_freq_mhz = 240,
            .min_freq_mhz = CONFIG_XTAL_FREQ,
            .light_sleep_enable = true,
        };
        esp_err_t pm_ret = esp_pm_configure(&pm_cfg);
        if (pm_ret == ESP_OK) {
            ESP_LOGI(TAG, "Auto Light Sleep enabled (DFS 240<->%d MHz)", CONFIG_XTAL_FREQ);
        } else {
            ESP_LOGW(TAG, "esp_pm_configure failed: %s (DFS/LightSleep disabled)",
                     esp_err_to_name(pm_ret));
        }
    }

    /* ★ 开机恢复扫码登录换到的全部凭据（发布版无编译期硬编码）。
     *   此前 xiaomi_login_load_aivs_token 零调用点 → 重启后 RAM 缓存为空，
     *   扫码换到的 token 形同虚设。缓冲全部 static（BSS）避免 app_main 栈溢出。 */
    {
        static char aivs_acc[512];
        if (xiaomi_login_load_aivs_token(aivs_acc, sizeof(aivs_acc),
                                         NULL, 0, NULL, 0) && aivs_acc[0]) {
            xiaoai_aivs_set_token(aivs_acc);
            ESP_LOGI("DLNA_APP", "AIVS token restored from NVS (len=%d)",
                     (int)strlen(aivs_acc));
        }
    }
    {
        static char svc[1024], cuid[128];
        if (xiaomi_note_load_service_token(svc, sizeof(svc)) &&
            xiaomi_note_load_cuser_id(cuid, sizeof(cuid)) && svc[0] && cuid[0]) {
            xiaoai_aivs_set_agent_credentials(svc, cuid);
            ESP_LOGI("DLNA_APP", "miclaw agent credentials restored (svc=%d)",
                     (int)strlen(svc));
        }
    }
    {
        static char mijia_st[1024], mijia_ssec[256], cuid[128], uid[64];
        if (xiaomi_note_load_mijia_token(mijia_st, sizeof(mijia_st)) &&
            xiaomi_note_load_mijia_ssecurity(mijia_ssec, sizeof(mijia_ssec)) &&
            xiaomi_note_load_cuser_id(cuid, sizeof(cuid)) &&
            xiaomi_note_load_user_id(uid, sizeof(uid)) &&
            mijia_st[0] && mijia_ssec[0] && cuid[0] && uid[0]) {
            xiaoai_miot_set_credentials(mijia_st, mijia_ssec, cuid, uid);
            ESP_LOGI("DLNA_APP", "mijia credentials restored (st=%d)",
                     (int)strlen(mijia_st));
        }
    }
    {
        static char svc[1024], uid[64];
        if (xiaomi_note_load_service_token(svc, sizeof(svc)) &&
            xiaomi_note_load_user_id(uid, sizeof(uid)) && svc[0] && uid[0]) {
            /* device_id=NULL → A2A 层用 efuse MAC 运行时生成 pc_<32hex> */
            xiaoai_a2a_set_credentials(uid, svc, NULL);
            ESP_LOGI("DLNA_APP", "A2A credentials restored (uid=%s)", uid);
        }
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* ── 状态互斥锁（必须在其他组件之前创建）── */
    s_state_mux = xSemaphoreCreateMutex();

    /* ── WiFi（直接 ESP-IDF API，无 ADF esp_peripherals）── */
    wifi_init();

    /* ── 主机名 + WiFi 协议/功耗 ── */
    {
        esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (sta_netif) esp_netif_set_hostname(sta_netif, "ESP-1.85c");
    }
    /* 开机默认 modem-sleep 省电档；播放时由 wifi_ps_update() 切到 WIFI_PS_NONE 保实时 */
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    esp_wifi_set_protocol(ESP_IF_WIFI_STA,
                          WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
    /* 音频流码率 < 2 Mbps，限定 HT20：省电、降低 2.4G 邻道/共存干扰，穿墙更稳 */
    esp_wifi_set_bandwidth(ESP_IF_WIFI_STA, WIFI_BW_HT20);
    esp_wifi_set_max_tx_power(78);

    /* ── mDNS 服务发现（WiFi 已连接）── */
    mdns_service_init();

    /* ── 封面 worker 任务（PSRAM 栈，先于音频创建） ── */
    album_art_worker_init();

    /* ── 音频播放 ── */
    audio_player_init();

    /* ── MiPlay GMF 管线（音频层统一走 GMF）── */
    miplay_pipeline_init();
    miplay_set_media_start_cb(dlna_on_miplay_media_start);
    miplay_set_vol_changed_cb(on_miplay_vol_changed);

    /* ── 提示音（I2S 已在 audio_player_init 中初始化）── */
    chime_init();
    chime_set_busy_check(dlna_audio_is_busy);
    start_charge_monitor();

    /* ── DLNA 服务（SSDP + HTTP + SOAP）── */
    start_dlna();

    lyrics_btn_setup();

    /* ── TFT 显示 + LVGL ── */
    ESP_LOGI(TAG, "Initializing TFT display...");
    esp_err_t tft_ret = tft_init();
    if (tft_ret != ESP_OK) {
        ESP_LOGE(TAG, "TFT initialization failed: %s", esp_err_to_name(tft_ret));
    } else {
        /* 优先级 6（原 5）：减少 Core0 上 WiFi/协议任务对 LVGL 旋转刷新的抢占抖动，
         * 保持 148x148 封面 1:1 原分辨率不降清晰度；仍低于 Core1 音频管线(8)。 */
        ESP_ERROR_CHECK(lvgl_port_init(6));
    }

    /* ── 超级小爱 2.0 语音（必须在 LVGL 之后：避免挤占内部 SRAM 导致 lvgl_tick_task 创建失败黑屏）── */
    esp_err_t xret = xiaoai_voice_init(true);
    if (xret != ESP_OK) {
        ESP_LOGE(TAG, "xiaoai_voice_init failed: %s", esp_err_to_name(xret));
    }
    /* 独立云对话：录麦→AIVS(ASR+对话+TTS)→喇叭播回复，周期循环 */
    if (xret == ESP_OK) {
        esp_err_t cret = xiaoai_voice_cloud_start();
        if (cret != ESP_OK) {
            ESP_LOGE(TAG, "xiaoai_voice_cloud_start FAIL: %s", esp_err_to_name(cret));
        }
    }
    /* 串口命令任务：a2a / rec / tick / both 等调试命令 */
    {
        esp_err_t cmdret = xiaoai_voice_cmd_init();
        if (cmdret != ESP_OK) {
            ESP_LOGE(TAG, "xiaoai_voice_cmd_init FAIL: %s", esp_err_to_name(cmdret));
        }
    }

#if 0 /* #173: selftest 禁用（见文件头 a2a_selftest 处注释） */
    xTaskCreatePinnedToCoreWithCaps(a2a_selftest, "a2a_st", 8*1024, NULL, 2, NULL, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif

    /* 触控播放按钮 → 播放控制 */
    lvgl_port_ui_register_btn_prev_cb(cb_previous);
    lvgl_port_ui_register_btn_play_cb(cb_play_toggle);
    lvgl_port_ui_register_btn_next_cb(cb_next);
    lvgl_port_ui_register_volume_cb(cb_set_volume);

    lyrics_init();
    s_miplay_media_queue = xQueueCreateStatic(
        MIPLAY_MEDIA_QUEUE_LEN, sizeof(miplay_media_event_t),
        s_miplay_media_queue_storage, &s_miplay_media_queue_control);
    if (!s_miplay_media_queue) {
        ESP_LOGE(TAG, "MiPlay media event queue creation failed");
    }

    /* 在启动 MiPlay 网络任务前完成注册，避免握手太快导致首个事件丢失。 */
    miplay_set_connected_cb(dlna_on_miplay_connected);
    miplay_set_media_cb(dlna_on_miplay_media);
    esp_err_t miplay_ret = miplay_init();
    if (miplay_ret != ESP_OK) {
        ESP_LOGE(TAG, "miplay_init failed: %s", esp_err_to_name(miplay_ret));
    }
    dlna_create_task(ui_update_task, "ui_update",
                     DLNA_UI_UPDATE_STACK_BYTES, NULL, 3, &s_ui_update_task, 0);
}
