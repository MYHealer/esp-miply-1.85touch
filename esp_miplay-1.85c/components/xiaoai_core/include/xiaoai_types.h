/* xiaoai_types.h — 超级小爱 ESP32-S3 智能核心 · 公共类型
 *
 * 零依赖 · 无动态分配 · < 3KB ROM · < 1KB RAM
 * 对标 muse/小智五层架构，体验超越两者。
 */
#ifndef XIAOAI_TYPES_H
#define XIAOAI_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 域分类 ---- */
typedef enum {
    XIAOAI_CHAT    = 0,   /* Agent 直出（对话/知识/情感/翻译/数学） */
    XIAOAI_HOME    = 1,   /* 家居控制（灯/空调/窗帘/场景） */
    XIAOAI_PHONE   = 2,   /* 手机遥控（闹钟/音量/拍照/WiFi） */
    XIAOAI_CLOUD   = 3,   /* 云数据（笔记/日历/联系人/短信） */
    XIAOAI_MEDIA   = 4,   /* 音乐/有声/电台 */
    XIAOAI_UNKNOWN = 5,
} xiaoai_domain_t;

/* ---- 动作 ID（覆盖三大杀手锏全场景） ---- */
typedef enum {
    XIAOAI_ACT_NONE = 0,
    /* -- home -- */
    XIAOAI_ACT_LIGHT_ON = 100,
    XIAOAI_ACT_LIGHT_OFF,
    XIAOAI_ACT_SET_BRIGHTNESS,      /* value: 0-100 */
    XIAOAI_ACT_SET_COLOR_TEMP,      /* value: 2600-5000 K */
    XIAOAI_ACT_SET_TARGET_TEMP,     /* value: 16-30 ℃ */
    XIAOAI_ACT_SET_HVAC_MODE,       /* value: 0=cool 1=heat 2=dry 3=fan 4=auto */
    XIAOAI_ACT_SET_FAN_SPEED,       /* value: 1-5 */
    XIAOAI_ACT_SET_COVER_POS,       /* value: 0-100 */
    XIAOAI_ACT_SCENE_RUN,           /* device: scene name */
    XIAOAI_ACT_LIGHT_ALL_ON,
    XIAOAI_ACT_LIGHT_ALL_OFF,
    /* -- phone -- */
    XIAOAI_ACT_SET_ALARM = 200,
    XIAOAI_ACT_SET_REPEAT_ALARM,
    XIAOAI_ACT_SET_COUNTDOWN,       /* value: minutes */
    XIAOAI_ACT_SET_VOLUME,          /* value: 0-100 */
    XIAOAI_ACT_TAKE_PHOTO,
    XIAOAI_ACT_SCREENSHOT,
    XIAOAI_ACT_WIFI_ON,
    XIAOAI_ACT_WIFI_OFF,
    XIAOAI_ACT_BT_ON,
    XIAOAI_ACT_BT_OFF,
    XIAOAI_ACT_PLAY_MUSIC,
    XIAOAI_ACT_PAUSE_MUSIC,
    XIAOAI_ACT_NEXT_TRACK,
    XIAOAI_ACT_PREV_TRACK,
    XIAOAI_ACT_OPEN_APP,            /* device: app name */
    XIAOAI_ACT_DND_ON,
    XIAOAI_ACT_DND_OFF,
    XIAOAI_ACT_HOTSPOT_ON,
    XIAOAI_ACT_HOTSPOT_OFF,
    XIAOAI_ACT_FLASHLIGHT_ON,
    XIAOAI_ACT_FLASHLIGHT_OFF,
    /* -- cloud -- */
    XIAOAI_ACT_QUERY_NOTES = 300,
    XIAOAI_ACT_QUERY_CALENDAR,
    XIAOAI_ACT_QUERY_CONTACTS,      /* device: search keyword */
    XIAOAI_ACT_QUERY_CALL_LOG,
    XIAOAI_ACT_QUERY_SMS,
    XIAOAI_ACT_QUERY_ALBUM,
    XIAOAI_ACT_QUERY_TODO,
    /* -- media -- */
    XIAOAI_ACT_MUSIC_SEARCH = 400,  /* device: song/artist */
    XIAOAI_ACT_MUSIC_PLAY,
    XIAOAI_ACT_STATION_SEARCH,
    /* -- device info queries (xiaoai_phone: battery/storage/volume/…) -- */
    XIAOAI_ACT_QUERY_BATTERY = 500, /* "查电量"/"手机还有多少电" */
    XIAOAI_ACT_QUERY_STORAGE,       /* "查存储"/"内存多少" */
    XIAOAI_ACT_QUERY_VOLUME,        /* "音量多少" */
    XIAOAI_ACT_QUERY_BRIGHTNESS,    /* "亮度多少" */
    XIAOAI_ACT_QUERY_NOTIFICATIONS, /* "查通知"/"有什么通知" */
    XIAOAI_ACT_QUERY_WIFI_STATUS,   /* "WiFi状态"/"连了什么WiFi" */
    XIAOAI_ACT_QUERY_BT_STATUS,     /* "蓝牙状态" */
    XIAOAI_ACT_QUERY_RUNNING_APPS,  /* "运行的应用" */
    XIAOAI_ACT_QUERY_ALARM_LIST,    /* "查闹钟"/"闹钟列表" */
    XIAOAI_ACT_QUERY_DARK_MODE,     /* "深色模式开着吗" — #174 */
    XIAOAI_ACT_QUERY_CLIPBOARD,     /* "剪贴板里是什么" — #174 */
    XIAOAI_ACT_QUERY_MEDIA,         /* "在放什么" — #174 */
    /* -- phone ops (xiaoai_phone: call/sms/note/dark_mode/…) -- */
    XIAOAI_ACT_CALL = 520,          /* "打电话给XXX" */
    XIAOAI_ACT_SEND_SMS,            /* "发短信给XXX" */
    XIAOAI_ACT_SET_NOTE,            /* "记个笔记" */
    XIAOAI_ACT_SET_DARK_MODE,       /* "深色模式" */
    XIAOAI_ACT_SET_AIRPLANE,        /* "飞行模式" */
    XIAOAI_ACT_DELETE_ALARM,        /* "删闹钟" */
    /* -- find device (xiaoai_find_device_*) -- */
    XIAOAI_ACT_FIND_DEVICE = 540,   /* "查找手机"/"手机在哪" */
    XIAOAI_ACT_RING_DEVICE,         /* "让手机响铃" */
} xiaoai_action_t;

/* ---- 路由结果 ---- */
typedef struct {
    xiaoai_domain_t domain;
    xiaoai_action_t action;
    bool   is_refusal;      /* agent 拒答了 */
    bool   need_tool;       /* 需要工具兜底 */
    int    value;           /* 数值参数（亮度/温度/音量…） */
    char   param[64];       /* 文本参数（设备名/App 名/歌名…） */
} xiaoai_route_t;

/* ---- 人设 ---- */
typedef enum {
    XIAOAI_PERSONA_DEFAULT = 0,
    XIAOAI_PERSONA_COOL    = 1,
    XIAOAI_PERSONA_WARM    = 2,
    XIAOAI_PERSONA_CUSTOM  = 3,
} xiaoai_persona_id_t;

typedef struct {
    const char *name;
    float warmth;       /* 0.0-1.0 */
    float brevity;      /* 0.0-1.0，越高越简洁 */
    const char *opening;
    const char *error;
} xiaoai_persona_t;

/* ---- 版本 ---- */
#define XIAOAI_CORE_VERSION "1.0.0"

#ifdef __cplusplus
}
#endif

#endif /* XIAOAI_TYPES_H */
