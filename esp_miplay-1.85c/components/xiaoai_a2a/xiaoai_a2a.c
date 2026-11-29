/*
 * xiaoai_a2a.c — A2A/MiTalk 直连客户端（P1）
 *
 * 语义对齐 E:\逆向工程\08-porting\lib\mitalk_ws.py
 *   + sendMsg 用 pull_phone_command._send_env 黄金帧（已验证 code=0）。
 *
 * 链路：
 *   1. esp_websocket_client wss://milink-claw.s.migames.com
 *   2. login: milink.fastlogin.websocket → mitalksdk.account.missologin
 *   3. sendMsg: mitalksdk.chat.sendMsg（Text，A2A 信封 device_extra + from_suid/to_suid）
 *
 * 回执匹配：按响应 `seq == 请求 seq` 配对；`code==0` 判成功。
 */
#include "xiaoai_a2a.h"
#include "esp_websocket_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "esp_mac.h"
#include "mbedtls/md5.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char *TAG = "xiaoai_a2a";

#define WS_TIMEOUT_MS   8000

/* ---------- 状态 ---------- */
static esp_websocket_client_handle_t s_ws = NULL;
static volatile bool s_ws_ready = false;
static bool s_logged_in = false;

/* 登录态（登录流程用）— 全部运行时注入，发布版无编译期凭据 */
static char s_miuin[32] = {0};          /* 账号 userId（missologin mid / getdevicelist userId）*/
static char s_uuid[32] = {0};           /* 会话 uuid（missologin 返回 → 工作 miuin）*/
static char s_device_id[64] = {0};      /* 自身 deviceId，运行时由 efuse MAC 或注入生成 */
/* ★★ 陷阱：.ext_ram.bss 是 NOBITS 段（NOLOAD），静态初始化器会被链接器丢弃，
   运行时永远是空串 → missologin 必返 5002 / fastlogin 返 100 / 登录是假的。
   必须在 xiaoai_a2a_set_credentials() 里运行时灌入。 */
static EXT_RAM_BSS_ATTR char s_token[512];   /* 当前 service_token */

static uint32_t s_seq = 17000;          /* 幅度递增 seq */

/* 动态设备表（claw.relation.getdevicelist）— 静态 PSRAM，避免大栈 */
static EXT_RAM_BSS_ATTR xiaoai_a2a_device_t s_devices[XIAOAI_A2A_MAX_DEVICES];
static int s_device_count = 0;

/* getdevicelist 响应可能分片且 >2KB，独立累积缓冲（不复用 s_last_json 的 2KB cap）*/
#define S_DISCOVER_CAP 8192
static char *s_discover_buf = NULL;
static volatile int s_discover_len = 0;
static volatile bool s_discover_active = false;
static volatile bool s_discover_done = false;

/* 由 efuse MAC 生成合法自身 deviceId：pc_ + md5(mac)[32hex]（协议 §11.2） */
static void gen_own_device_id(char *out, size_t cap)
{
    uint8_t mac[6] = {0};
    esp_efuse_mac_get_default(mac);
    unsigned char digest[16];
    mbedtls_md5(mac, sizeof(mac), digest);
    snprintf(out, cap, "pc_");
    for (int i = 0; i < 16; i++) {
        char h[3];
        snprintf(h, sizeof(h), "%02x", digest[i]);
        strlcat(out, h, cap);
    }
}

void xiaoai_a2a_set_credentials(const char *user_id, const char *token,
                                const char *device_id)
{
    /* 先清空再灌入：避免部分注入导致半凭据状态 */
    s_miuin[0] = 0;
    s_uuid[0] = 0;
    s_token[0] = 0;
    s_device_id[0] = 0;
    s_logged_in = false;

    if (user_id && user_id[0])
        snprintf(s_miuin, sizeof(s_miuin), "%.31s", user_id);
    if (token && token[0])
        snprintf(s_token, sizeof(s_token), "%.511s", token);
    if (device_id && device_id[0])
        snprintf(s_device_id, sizeof(s_device_id), "%.63s", device_id);
    else
        gen_own_device_id(s_device_id, sizeof(s_device_id));

    ESP_LOGI(TAG, "credentials injected: userId=%s token_len=%d device=%s",
             s_miuin, (int)strlen(s_token), s_device_id);
}

const char *xiaoai_a2a_get_device_id(void)
{
    return s_device_id;
}

/* ---------- 轻量 JSON 值提取（不做全解析；用途窄）---------- */
static const char *json_str_field(const char *j, const char *key, char *out, size_t cap)
{
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(j, pat);
    if (!p) return NULL;
    p += strlen(pat);
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < cap) { out[n++] = *p++; }
    out[n] = 0;
    return out[0] ? out : NULL;
}

static int json_int_field(const char *j, const char *key)
{
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(j, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '-') {
        return (int)strtol(p, NULL, 10);
    }
    if (*p >= '0' && *p <= '9')
        return (int)strtol(p, NULL, 10);
    /* 也可能 "123" (string number) */
    char sp[24];
    if (*p == '"') {
        size_t i = 0; p++;
        while (*p && *p != '"' && i + 1 < sizeof(sp)) sp[i++] = *p++;
        sp[i] = 0;
        return (int)strtol(sp, NULL, 10);
    }
    return -1;
}

/* esp_websocket_client 事件数据回调：把最近一次 JSON 存到 s_last_json */
static char *s_last_json = NULL;  /* PSRAM 分配，2KB */
#define S_LAST_JSON_CAP 2048

/* ── #173 查询类回包累积（分片重组 + 多帧拼接）──
 * WS 大帧以 data_offset/data_len 分片投递；旧逻辑每 chunk 覆盖 s_last_json
 * → 回包只能看到最后一截 260 字符。这里独立累积：s_frame 拼当前消息，
 * 完成后按过滤规则追加进 s_reply（8KB），供 wait_reply/提取用。 */
#define S_FRAME_CAP 4096
#define S_REPLY_CAP 8192
static char *s_frame_buf = NULL;   /* PSRAM：当前消息分片重组 */
static char *s_reply_buf = NULL;   /* PSRAM：已完成消息累积（查询结果） */
static volatile bool s_reply_armed = false;
static volatile int  s_frame_len = 0;
static volatile bool s_frame_open = false;
static volatile int  s_reply_len = 0;
static volatile bool s_reply_any = false;
static volatile bool s_reply_last_chunk = false;
static volatile bool s_reply_has_hr = false;
static volatile int64_t s_reply_last_us = 0;
static char s_expect_cid[40] = {0};  /* 本任务 cid（gt-...），过滤其它任务回包 */

/* 帧相关性过滤：只收手机任务回包，丢 login/sendMsg ack 与 dlna hello 干扰 */
static bool reply_frame_relevant(const char *f)
{
    if (!strstr(f, "chatMsg") && !strstr(f, "ssedata") &&
        !strstr(f, "humanReadableResult"))
        return false;
    if (strstr(f, "hello from ESP"))           /* dlna.c 开机自检回包 */
        return false;
    /* 带 gt- 任务 cid 的帧必须属于本任务（防串台）；无 cid 的通用帧放行 */
    if (strstr(f, "gt-") && s_expect_cid[0] && !strstr(f, s_expect_cid))
        return false;
    return true;
}

/* 当前消息重组完成 → 过滤后追加进 s_reply */
static void reply_on_frame(const char *f, int len)
{
    if (!s_reply_armed || !s_reply_buf) return;
    if (!reply_frame_relevant(f)) {
        ESP_LOGI(TAG, "reply frame filtered (len=%d)", len);
        return;
    }
    /* ★#175 答案帧优先：手机先推一串 msg_body=" " 进度帧（~8KB）塞满
     * 缓冲 → 真答案帧（带 lastChunk:true，内容自包含）到达被丢 → hr=0。
     * 此时若已收帧不含 hr（说明满buf里全是进度噪音），清空重收答案帧。 */
    bool is_last = strstr(f, "lastChunk\":true") != NULL;
    int room = S_REPLY_CAP - 1 - s_reply_len;
    if ((room <= 0 || room < len) && is_last && !s_reply_has_hr) {
        ESP_LOGW(TAG, "reply buf full, drop progress frames for lastChunk answer (%d→0)",
                 s_reply_len);
        s_reply_len = 0;
        s_reply_buf[0] = 0;
        room = S_REPLY_CAP - 1;
    }
    if (room <= 0) { ESP_LOGW(TAG, "reply buf full (%d)", s_reply_len); return; }
    int n = (len < room) ? len : room;
    memcpy(s_reply_buf + s_reply_len, f, n);
    s_reply_len += n;
    if (s_reply_len < S_REPLY_CAP - 1) s_reply_buf[s_reply_len++] = '\n';
    s_reply_buf[s_reply_len] = 0;
    s_reply_any = true;
    s_reply_last_us = esp_timer_get_time();
    if (strstr(f, "lastChunk\":true")) s_reply_last_chunk = true;
    if (strstr(f, "humanReadableResult")) s_reply_has_hr = true;
    ESP_LOGI(TAG, "reply frame +len=%d total=%d lastChunk=%d hr=%d",
             len, s_reply_len, s_reply_last_chunk, s_reply_has_hr);
}

static void ws_event_data(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base;
    if (id != WEBSOCKET_EVENT_DATA) return;
    if (!s_last_json) return;
    esp_websocket_event_data_t *d = (esp_websocket_event_data_t *)data;
    /* 文本帧（opcode 1）len>0 */
    if (d->data_len <= 0) return;
    size_t copylen = d->data_len;
    if (copylen >= S_LAST_JSON_CAP) copylen = S_LAST_JSON_CAP - 1;
    memcpy(s_last_json, d->data_ptr, copylen);
    s_last_json[copylen] = 0;
    ESP_LOGI(TAG, "<- %.*s", (int)(copylen > 260 ? 260 : copylen), s_last_json);

    /* getdevicelist 响应累积（分片：payload_offset==0 开新消息，到 payload_len 收尾）。
     * 只收含 deviceInfos/devices/getdevicelist 的帧，避免把 login ack 混进来。 */
    if (s_discover_active && s_discover_buf) {
        bool hit = strstr(s_last_json, "deviceInfos") || strstr(s_last_json, "\"devices\"") ||
                   strstr(s_last_json, "getdevicelist");
        if (hit && d->payload_offset == 0) { s_discover_len = 0; s_discover_done = false; }
        if (hit && s_discover_len < S_DISCOVER_CAP - 1) {
            int left = S_DISCOVER_CAP - 1 - s_discover_len;
            int n = (d->data_len < left) ? d->data_len : left;
            memcpy(s_discover_buf + s_discover_len, d->data_ptr, n);
            s_discover_len += n;
            s_discover_buf[s_discover_len] = 0;
            bool done = (d->payload_len <= 0) ||
                        (d->payload_offset + d->data_len >= d->payload_len);
            if (done) s_discover_done = true;
        }
    }

    /* 回包分片重组（#173）：payload_offset==0 开新消息；到 payload_len 收尾
     * （esp_websocket_client 字段名是 payload_offset/data_len/payload_len，
     *  大帧被拆成多条 DATA 事件，payload_offset 为帧内偏移） */
    if (s_reply_armed && s_frame_buf) {
        if (d->payload_offset == 0) {
            s_frame_len = 0;
            s_frame_open = true;
        }
        if (s_frame_open) {
            int left = S_FRAME_CAP - 1 - s_frame_len;
            if (left > 0) {
                int n = (d->data_len < left) ? d->data_len : left;
                memcpy(s_frame_buf + s_frame_len, d->data_ptr, n);
                s_frame_len += n;
            }
            bool done = (d->payload_len <= 0) ||
                        (d->payload_offset + d->data_len >= d->payload_len);
            if (done) {
                s_frame_open = false;
                s_frame_buf[s_frame_len] = 0;
                reply_on_frame(s_frame_buf, s_frame_len);
                s_frame_len = 0;
            }
        }
    }
}

/* ---------- WSS 事件 ---------- */
/* P1 不解析推送；只跟踪连接就绪 + 缓存数据帧回执。 */
static void ws_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base;
    if (id == WEBSOCKET_EVENT_CONNECTED) {
        s_ws_ready = true;
        ESP_LOGI(TAG, "WS connected");
    } else if (id == WEBSOCKET_EVENT_DISCONNECTED) {
        s_ws_ready = false;
        s_logged_in = false;
        ESP_LOGW(TAG, "WS disconnected");
    } else if (id == WEBSOCKET_EVENT_DATA) {
        ws_event_data(arg, base, id, data);
    }
}

static esp_err_t a2a_connect(void)
{
    if (!s_last_json) {
        s_last_json = heap_caps_malloc(S_LAST_JSON_CAP, MALLOC_CAP_SPIRAM);
        if (!s_last_json) { ESP_LOGE(TAG, "s_last_json alloc fail"); return ESP_ERR_NO_MEM; }
    }
    if (s_ws && s_ws_ready) return ESP_OK;
    if (s_ws) { esp_websocket_client_destroy(s_ws); s_ws = NULL; }
    s_ws_ready = false;

    esp_websocket_client_config_t cfg = {
        .uri = XIAOAI_A2A_WS_URL,
        .network_timeout_ms = WS_TIMEOUT_MS,
        .disable_auto_reconnect = true,
        /* MiTalk 只用 JSON 无认证 header */
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    s_ws = esp_websocket_client_init(&cfg);
    if (!s_ws) { ESP_LOGE(TAG, "ws init fail"); return ESP_ERR_NO_MEM; }
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event, NULL);
    esp_websocket_client_start(s_ws);
    for (int i = 0; i < WS_TIMEOUT_MS / 100; i++) {
        if (s_ws_ready) break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (!s_ws_ready) {
        ESP_LOGE(TAG, "wss connect timeout");
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

/* ---------- 收发 primitive ---------- */

/* 发送一段 JSON 文本帧 */
static esp_err_t a2a_send_json(const char *json, size_t len)
{
    if (!s_ws || !s_ws_ready) return ESP_ERR_INVALID_STATE;
    ESP_LOGI(TAG, "-> %.*s", (int)(len > 300 ? 300 : len), json);
    int ret = esp_websocket_client_send_text(s_ws, json, len, pdMS_TO_TICKS(3000));
    return (ret > 0) ? ESP_OK : ESP_FAIL;
}

/* 同步收一段文本内容：累积直到含完整 '}'（P1 每帧都是平 JSON）*/
/* (P1 未用——回执经 ws_event_data 缓存在 s_last_json) */

/* ---------- 外部 API 上方：sendMsg 构造 ---------- */

/* ---------- RPC：包 seq 回执配对 ---------- */
/* 发 req 且等待 seq 匹配的响应（带 timeout）。成功填入 code/busi/err */
static esp_err_t a2a_rpc(const char *req_json, uint32_t expect_seq, uint32_t wait_ms)
{
    esp_err_t ret = a2a_send_json(req_json, strlen(req_json));
    if (ret != ESP_OK) return ret;

    /* 等 seq 匹配的响应：轮询 s_last_json (由 ws_event_data 写) */
    uint32_t start = esp_timer_get_time() / 1000;
    while ((esp_timer_get_time() / 1000 - start) < wait_ms) {
        char *last = s_last_json;
        if (!last) { vTaskDelay(pdMS_TO_TICKS(60)); continue; }
        /* 检查 s_last_json 是否有 "seq":expect_seq */
        char pat[32];
        snprintf(pat, sizeof(pat), "\"seq\":%lu", (unsigned long)expect_seq);
        if (strstr(last, pat)) {
            ESP_LOGI(TAG, "got seq=%lu rsp: %.*s", (unsigned long)expect_seq,
                     (int)(strlen(last) > 300 ? 300 : strlen(last)), last);
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(60));
    }
    ESP_LOGW(TAG, "timeout waiting seq=%lu", (unsigned long)expect_seq);
    return ESP_ERR_TIMEOUT;
}

/* ---------- 帧构造 ---------- */

/* RPC 请求 env：appid/seq/upstream/miuin = 请求外层 */
static void build_req_head(char *buf, size_t cap, const char *service,
                            const char *miuin, uint32_t seq)
{
    snprintf(buf, cap,
             "{\"appid\":21029,\"service\":\"%s\",\"miuin\":%s,\"seq\":%lu,"
             "\"upstream\":{\"qua\":\"v0.0.11-web-im.js\","
             "\"device_info\":\"uniquedeviceid=%s&supportpushack=true\","
             "\"extra\":\"\",\"flag\":0},"
             "\"body\":",
             service, miuin, (unsigned long)seq, s_device_id);
}

/* login: fastlogin.websocket */
static esp_err_t a2a_fastlogin(void)
{
    s_seq++;
    /* ★修复F：用会话工作身份 s_miuin（missologin 后=回包 uuid），对齐 Python */
    char miuin[32];
    snprintf(miuin, sizeof(miuin), "%s", s_miuin);
    /* 请求 JSON */
    char buf[1536];
    build_req_head(buf, sizeof(buf), "milink.fastlogin.websocket", miuin, s_seq);
    size_t bl = strlen(buf);
    /* escape token 中的 " \ 需要，先原始拼（token 无引号）*/
    snprintf(buf + bl, sizeof(buf) - bl,
             "{\"serviceToken\":\"%s\",\"suid\":\"\",\"onoff\":true,"
             "\"extra\":\"\",\"passportLogin\":true}}",
             s_token);
    esp_err_t ret = a2a_rpc(buf, s_seq, 6000);
    if (ret != ESP_OK) return ret;
    /* fastlogin code=100 正常（允许继续 missologin）：
       不强制 code==0。ec: seq 匹配即通。 */
    return ESP_OK;
}

/* login: missologin（登录成功关键，code=0）*/
static esp_err_t a2a_missologin(void)
{
    s_seq++;
    char miuin[32];
    snprintf(miuin, sizeof(miuin), "%s", s_miuin);
    char buf[1536];
    build_req_head(buf, sizeof(buf), "mitalksdk.account.missologin", miuin, s_seq);
    size_t bl = strlen(buf);
    /* body {mid:miuin, miServiceToken: s_token, sid:"miclaw"} */
    snprintf(buf + bl, sizeof(buf) - bl,
             "{\"mid\":%s,\"miServiceToken\":\"%s\",\"sid\":\"miclaw\"}}",
             miuin, s_token);
    esp_err_t ret = a2a_rpc(buf, s_seq, 6000);
    if (ret != ESP_OK) return ret;

    /* uuid 解析：missologin 回包里 "uuid":109500 是【数字】，
     * json_str_field 找 `"uuid":"` 会失败；不能 || 短路后直接用未初始化的 v（曾致日志乱码）。 */
    char *last = s_last_json;
    char v[512];
    if (json_str_field(last, "uuid", v, sizeof(v))) {
        snprintf(s_uuid, sizeof(s_uuid), "%.15s", v);   /* 字符串形态 */
    } else {
        int u = json_int_field(last, "uuid");
        if (u > 0) snprintf(s_uuid, sizeof(s_uuid), "%d", u);   /* 数字形态（真实路径） */
        else ESP_LOGW(TAG, "missologin uuid not found");
    }
    /* ★修复F：missologin 回包 body.uuid=109500 是【会话工作身份】，
       对齐 Python _login(): cli.uuid = body.uuid。此后 fastlogin/sendMsg 的
       miuin/from/to 必须用它；继续用账号初值 2287884510 会导致服务端
       code=0 收下但消息不进会话流、手机 agent 永远收不到（A/B 已证）。 */
    if (s_uuid[0]) {
        strlcpy(s_miuin, s_uuid, sizeof(s_miuin));
        ESP_LOGI(TAG, "working miuin switched to uuid=%s", s_miuin);
    }
    if (json_str_field(last, "serviceToken", v, sizeof(v))) {
        snprintf(s_token, sizeof(s_token), "%.500s", v);
        ESP_LOGI(TAG, "missologin issued new service_token (len=%d)", (int)strlen(s_token));
    }
    /* code 判定：外层 code==0 */
    int code = json_int_field(last, "code");
    if (code != 0 && code != -1) {
        ESP_LOGW(TAG, "missologin code=%d (expect 0)", code);
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

/* ---------- sendMsg Text（黄金帧：_send_env）---------- */

/* UTF-8 → JSON ASCII 转义（对齐 Python json.dumps ensure_ascii=True）。
 * 非 ASCII 码点 → \uXXXX（BMP）或 \uXXXX\uXXXX（代理对，U+10000+）。
 * ASCII 可打印直通，" → \"，\ → \\，控制符 → \u00XX。
 * 返回写入 out 的字节数（不含 NUL）。out 需至少 4*in_len+1 字节（最坏 3字节UTF-8→6字节\uXXXX）。 */
static size_t utf8_to_json_ascii(const char *in, char *out, size_t out_cap)
{
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)in;
    while (*p && o + 8 < out_cap) {
        unsigned char c = *p;
        if (c < 0x80) {
            /* ASCII */
            if (c == '"') { out[o++] = '\\'; out[o++] = '"'; }
            else if (c == '\\') { out[o++] = '\\'; out[o++] = '\\'; }
            else if (c == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
            else if (c == '\r') { out[o++] = '\\'; out[o++] = 'r'; }
            else if (c == '\t') { out[o++] = '\\'; out[o++] = 't'; }
            else if (c < 0x20) {
                o += snprintf(out + o, out_cap - o, "\\u%04x", c);
            } else {
                out[o++] = (char)c;
            }
            p++;
        } else if ((c & 0xE0) == 0xC0) {
            /* 2-byte UTF-8 → U+0080..U+07FF */
            uint32_t cp = ((c & 0x1F) << 6) | (p[1] & 0x3F);
            o += snprintf(out + o, out_cap - o, "\\u%04x", (unsigned)cp);
            p += 2;
        } else if ((c & 0xF0) == 0xE0) {
            /* 3-byte UTF-8 → U+0800..U+FFFF（BMP，含全部 CJK）*/
            uint32_t cp = ((c & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            o += snprintf(out + o, out_cap - o, "\\u%04x", (unsigned)cp);
            p += 3;
        } else if ((c & 0xF8) == 0xF0) {
            /* 4-byte UTF-8 → U+10000+，需 UTF-16 代理对 */
            uint32_t cp = ((c & 0x07) << 18) | ((p[1] & 0x3F) << 12) |
                          ((p[2] & 0x3F) << 6) | (p[3] & 0x3F);
            cp -= 0x10000;
            unsigned hi = 0xD800 + (cp >> 10);
            unsigned lo = 0xDC00 + (cp & 0x3FF);
            o += snprintf(out + o, out_cap - o, "\\u%04x\\u%04x", hi, lo);
            p += 4;
        } else {
            /* 非法 UTF-8，跳过 */
            p++;
        }
    }
    out[o] = 0;
    return o;
}

/* ISO 8601 时间戳格式（对齐 MCP _ae）：2026-11-04T20:00:00.000+08:00 */
static void iso8601_now(char *buf, size_t cap, int64_t offset_ms)
{
    /* ★必须用墙钟时间（time NULL），不能用 esp_timer_get_time（开机微秒）。
       开机时间做 deadline 会变成 1970 年，手机 agent 校验过期直接拒收。 */
    int64_t ms = (int64_t)time(NULL) * 1000 + offset_ms;
    time_t sec = (time_t)(ms / 1000);
    struct tm tmv;
    gmtime_r(&sec, &tmv);
    int ms_frac = (int)(ms % 1000);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
    snprintf(buf, cap, "%04d-%02d-%02dT%02d:%02d:%02d.%03d+08:00",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             (tmv.tm_hour + 8) % 24, tmv.tm_min, tmv.tm_sec, ms_frac);
#pragma GCC diagnostic pop
}

static esp_err_t a2a_send_msg_text(const char *target_device, const char *text)
{
    s_seq++;
    /* ★Unicode 转义：text 中文 → \uXXXX（对齐 Python json.dumps ensure_ascii=True）。
     * 手机 agent 的 JSON 解析器可能不接受原始 UTF-8 多字节，只认 \uXXXX。 */
    static EXT_RAM_BSS_ATTR char text_esc[512];
    utf8_to_json_ascii(text, text_esc, sizeof(text_esc));
    /* A2A GroupTask 信封（device_extra 内嵌）— 对齐 xiaoai_mcp._build_group_assign 黄金帧
     * ★关键：metadata 必须同时放 message.metadata 和 params.metadata 两层，
     *   手机 agent 的 A2AMessage 接收层（bs/a0.extractFrom）只读 message.metadata。 */
    /* ★墙钟时间（time NULL），不是开机微秒。cid/messageId/deadline 全靠它。 */
    int64_t now_ms = (int64_t)time(NULL) * 1000;
    char ts_deadline[40];
    iso8601_now(ts_deadline, sizeof(ts_deadline), 60000);
    char cid[32];
    snprintf(cid, sizeof(cid), "gt-%llx", (long long)now_ms);
    strlcpy(s_expect_cid, cid, sizeof(s_expect_cid));  /* #173 回包按本任务 cid 过滤 */
    /* traceparent: 00-<32hex>-<8hex>-01 */
    char traceparent[52];
    snprintf(traceparent, sizeof(traceparent), "00-%08x%08x%08x%08x-%08x-01",
             (unsigned)esp_random(), (unsigned)esp_random(),
             (unsigned)esp_random(), (unsigned)esp_random(),
             (unsigned)esp_random());
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
    /* metadata JSON 片段（两层嵌入）— static PSRAM，避免栈溢出 */
    static EXT_RAM_BSS_ATTR char meta[700];
    snprintf(meta, sizeof(meta),
             "\"subtaskId\":\"st0\",\"contextId\":\"%s\","
             "\"agentInstruction\":\"%s\",\"contextHint\":\"\","
             "\"leaderDeviceId\":\"%s\",\"deadline\":\"%s\","
             "\"nestingDepth\":0,\"traceparent\":\"%s\","
             "\"targetDevices\":[\"%s\"],"
             "\"leaderTaskDir\":\"\",\"leaderDeviceName\":\"ESP32\"",
             cid, text_esc, s_device_id, ts_deadline, traceparent, target_device);
    static EXT_RAM_BSS_ATTR char de[1800];
    snprintf(de, sizeof(de),
             "{\"linkType\":\"a2a-task\",\"envelope\":"
             "{\"jsonrpc\":\"2.0\",\"id\":%lld,"
             "\"method\":\"message/stream\","
             "\"params\":{\"message\":{\"kind\":\"message\",\"role\":\"user\","
             "\"parts\":[{\"kind\":\"text\",\"text\":\"%s\"}],"
             "\"messageId\":\"%llx-abcd1\",\"taskId\":\"%s/st0\",\"contextId\":\"%s\","
             "\"metadata\":{%s}},"
             "\"metadata\":{%s}}}"
             ",\"mid\":\"cid-%lld\",\"fromDevice\":\"%s\",\"toDevices\":[\"%s\"]}",
             (long long)(now_ms % 2000000000),
             text_esc,
             (long long)now_ms, cid, cid,
             meta, meta,
             (long long)(now_ms % 10000000 + 1700000),
             s_device_id, target_device);
#pragma GCC diagnostic pop

    /* sendMsg 请求 — static PSRAM，避免栈溢出 */
    static EXT_RAM_BSS_ATTR char req[3200];
    /* msg_body 必须是 "A2A message/stream"（手机 agent 用它识别 GroupTask 任务而非普通聊天） */
    int n = snprintf(req, sizeof(req),
        "{\"appid\":21029,\"service\":\"mitalksdk.chat.sendMsg\",\"miuin\":%s,\"seq\":%lu,"
        "\"upstream\":{\"qua\":\"v0.0.11-web-im.js\","
        "\"device_info\":\"uniquedeviceid=%s&supportpushack=true\","
        "\"extra\":\"\",\"flag\":0},"
        "\"body\":{\"from\":%s,\"to\":%s,\"cid\":%lld,\"msg_type\":1,"
        "\"msg_body\":\"A2A message/stream\","
        "\"msg_ext\":{\"message_config\":{"
        "\"from_device_id\":\"%s\",\"to_device_id_list\":[\"%s\"],"
        "\"device_extra\":\"",
        /* ★修复F：miuin/from/to 三处必须用工作身份 s_miuin（missologin 回包 uuid），
           用账号 userId 会 code=0 假成功但手机收不到 */
        s_miuin, (unsigned long)s_seq,
        s_device_id,
        s_miuin,
        s_miuin, (long long)now_ms,
        s_device_id, target_device);
    /* 接 device_extra：需把 de 的 " 转义成 \"（内嵌 string） */
    if (n > 0 && n < (int)sizeof(req)) {
        char *p = req + n;
        size_t left = sizeof(req) - n;
        /* JSON 转义 de 里的 " → \" 和 \ → \\（外层嵌入 string 值） */
        for (char *q = de; *q && left > 3; q++) {
            if (*q == '"') { *p++ = '\\'; *p++ = '"'; left -= 2; }
            else if (*q == '\\') { *p++ = '\\'; *p++ = '\\'; left -= 2; }
            else { *p++ = *q; left--; }
        }
        /* 收尾：先关 message_config+msg_ext，再在 body 层放 msg_status 等（对齐 Python 黄金帧） */
        if (left > 70) {
            snprintf(p, left, "\"}},\"msg_status\":0,\"recaller\":0,\"refMsg\":null,"
                     "\"from_suid\":\"%s\",\"to_suid\":\"\"}}",
                     s_device_id);
        } else {
            ESP_LOGE(TAG, "req buffer overrun");
            return ESP_ERR_NO_MEM;
        }
    } else {
        ESP_LOGE(TAG, "req head build fail");
        return ESP_ERR_INVALID_ARG;
    }
    ESP_LOGI(TAG, "sendMsg total len=%d", (int)strlen(req));
    /* ★对比日志：dump 完整 device_extra 和 req，供 PC 侧逐字节对比黄金帧 */
    ESP_LOGI(TAG, "TEXT_ESC: %s", text_esc);
    ESP_LOGI(TAG, "DE_JSON(%d): %s", (int)strlen(de), de);
    ESP_LOGI(TAG, "REQ_FULL(%d): %s", (int)strlen(req), req);

    esp_err_t ret = a2a_rpc(req, s_seq, 6000);
    if (ret != ESP_OK) return ret;

    /* 回执 code==0 判成功（外层的 code）*/
    int code = json_int_field(s_last_json, "code");
    if (code != 0) {
        /* 兼容 busi_code 放置 */
        int busi = json_int_field(s_last_json, "busi_code");
        ESP_LOGW(TAG, "sendMsg code=%d busi=%d (expect 0)", code, busi);
        return ESP_ERR_INVALID_RESPONSE;
    }
    ESP_LOGI(TAG, "sendMsg code=0 OK");

    /* ★pullOld 已禁用（2026-11-05 实测）：sendMsg 成功后 ~70ms 服务端
     * 主动掐断 WS（esp-tls read error :-0x7100），pullOld 的 2s delay+RPC
     * 疑似触发服务端踢线，导致后续收不到任何回包。pullOld 纯属诊断用途，
     * 主链路（发送指令给手机）不依赖它——保留会破坏 WS 存活。
     * 如需回包，参考 Python pull_phone_command._pull_envs 走独立通道重做。 */
    return ESP_OK;
}

/* ---------- 对外 API ---------- */

esp_err_t xiaoai_a2a_init(void)
{
    if (!s_last_json) {
        s_last_json = heap_caps_malloc(S_LAST_JSON_CAP, MALLOC_CAP_SPIRAM);
        if (!s_last_json) {
            ESP_LOGE(TAG, "s_last_json PSRAM alloc fail");
            return ESP_ERR_NO_MEM;
        }
    }
    ESP_LOGI(TAG, "a2a init (endpoint=%s miuin=%s device=%s)",
             XIAOAI_A2A_WS_URL, s_miuin, s_device_id);
    return ESP_OK;
}

bool xiaoai_a2a_logged_in(void)
{
    return s_logged_in && s_ws_ready;
}

esp_err_t xiaoai_a2a_login(void)
{
    /* 发布版无编译期回退：凭据必须已由扫码登录运行时注入 */
    if (!s_miuin[0] || !s_token[0] || !s_device_id[0]) {
        ESP_LOGE(TAG, "A2A 凭据未注入（请先扫码登录），拒绝登录");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t r = a2a_connect();
    if (r != ESP_OK) return r;
    if (s_logged_in) return ESP_OK;

    /* ★登录顺序必须对齐 Python _login()：missologin 先行（拿新 serviceToken），
       再 fastlogin（用新 token）。顺序反了会导致会话状态不对，手机 agent 拒收。 */
    r = a2a_missologin();
    if (r != ESP_OK) {
        ESP_LOGE(TAG, "missologin fail");
        return r;
    }
    r = a2a_fastlogin();
    if (r != ESP_OK) {
        ESP_LOGE(TAG, "fastlogin fail");
        return r;
    }
    s_logged_in = true;
    ESP_LOGI(TAG, "MiTalk logged in (miuin=%s uuid=%s)", s_miuin, s_uuid);
    return ESP_OK;
}

/* ---------- 动态设备发现（claw.relation.getdevicelist）---------- */
/* 从设备对象片段提取 deviceId/name/model/type/online（片段是 JSON 对象子串） */
static void parse_one_device(const char *obj, xiaoai_a2a_device_t *dev)
{
    char v[160];
    memset(dev, 0, sizeof(*dev));
    if (json_str_field(obj, "deviceId", v, sizeof(v)))
        strlcpy(dev->id, v, sizeof(dev->id));
    if (json_str_field(obj, "name", v, sizeof(v)) ||
        json_str_field(obj, "deviceName", v, sizeof(v)))
        strlcpy(dev->name, v, sizeof(dev->name));
    if (json_str_field(obj, "model", v, sizeof(v)))
        strlcpy(dev->model, v, sizeof(dev->model));

    int t = json_int_field(obj, "deviceType");
    if (t < 0) {
        /* deviceId 第二段数字兜底：v1:0:ud:... → 0=phone */
        const char *c1 = strchr(obj, ':');
        if (c1) { c1++; t = (int)strtol(c1, NULL, 10); }
    }
    dev->type = t;

    /* online: (isOnline|online|clientip!=0) || mipushOnline in (true,1) */
    bool on = false;
    const char *p = strstr(obj, "\"isOnline\":true");
    if (p) on = true;
    p = strstr(obj, "\"online\":true");
    if (p) on = true;
    int ip = json_int_field(obj, "clientip");
    if (ip > 0) on = true;
    p = strstr(obj, "\"mipushOnline\":true");
    if (p) on = true;
    int mp = json_int_field(obj, "mipushOnline");
    if (mp == 1) on = true;
    dev->online = on;
}

esp_err_t xiaoai_a2a_discover_devices(void)
{
    if (!s_miuin[0] || !s_device_id[0])
        return ESP_ERR_INVALID_STATE;
    if (!s_logged_in) {
        esp_err_t r = xiaoai_a2a_login();
        if (r != ESP_OK) return r;
    }
    if (!s_discover_buf) {
        s_discover_buf = heap_caps_malloc(S_DISCOVER_CAP, MALLOC_CAP_SPIRAM);
        if (!s_discover_buf) { ESP_LOGE(TAG, "discover buf alloc fail"); return ESP_ERR_NO_MEM; }
    }

    s_seq++;
    char req[512];
    snprintf(req, sizeof(req),
             "{\"appid\":21029,\"service\":\"claw.relation.getdevicelist\","
             "\"miuin\":%s,\"seq\":%lu,"
             "\"upstream\":{\"qua\":\"v0.0.11-web-im.js\","
             "\"device_info\":\"uniquedeviceid=%s&supportpushack=true\","
             "\"extra\":\"\",\"flag\":0},"
             "\"body\":{\"userId\":%s}}",
             s_miuin, (unsigned long)s_seq, s_device_id, s_miuin);

    s_discover_active = true;
    s_discover_done = false;
    s_discover_len = 0;
    s_discover_buf[0] = 0;
    esp_err_t ret = a2a_send_json(req, strlen(req));
    if (ret != ESP_OK) {
        s_discover_active = false;
        ESP_LOGE(TAG, "getdevicelist send fail");
        return ret;
    }
    /* 等响应（最大 8s，条件轮询）*/
    uint32_t start = esp_timer_get_time() / 1000;
    while ((esp_timer_get_time() / 1000 - start) < 8000) {
        if (s_discover_done && s_discover_len > 0) break;
        vTaskDelay(pdMS_TO_TICKS(80));
    }
    s_discover_active = false;
    if (s_discover_len <= 0) {
        ESP_LOGW(TAG, "getdevicelist timeout/no response");
        return ESP_ERR_TIMEOUT;
    }
    ESP_LOGI(TAG, "getdevicelist rsp len=%d", s_discover_len);

    /* 轻量对象扫描：找每个 "deviceId" 键，回退到最近的 '{' 起点，扫到匹配 '}' */
    s_device_count = 0;
    const char *p = s_discover_buf;
    while ((p = strstr(p, "\"deviceId\"")) != NULL && s_device_count < XIAOAI_A2A_MAX_DEVICES) {
        /* 回退到包含该键的对象起点 */
        const char *end = strchr(p, '}');
        if (!end) break;
        const char *start_obj = p;
        while (start_obj > s_discover_buf && *start_obj != '{') start_obj--;
        if (*start_obj == '{') {
            size_t olen = (size_t)(end - start_obj + 1);
            static EXT_RAM_BSS_ATTR char obj[1024];
            if (olen >= sizeof(obj)) olen = sizeof(obj) - 1;
            memcpy(obj, start_obj, olen);
            obj[olen] = 0;
            xiaoai_a2a_device_t dev;
            parse_one_device(obj, &dev);
            if (dev.id[0]) {
                s_devices[s_device_count++] = dev;
                ESP_LOGI(TAG, "device[%d]: %s | %s | type=%d online=%d",
                         s_device_count - 1, dev.id, dev.name, dev.type, dev.online);
            }
        }
        p = end + 1;
    }
    ESP_LOGI(TAG, "discovered %d devices", s_device_count);
    return s_device_count > 0 ? ESP_OK : ESP_ERR_NOT_FOUND;
}

int xiaoai_a2a_get_devices(const xiaoai_a2a_device_t **out)
{
    if (out) *out = s_devices;
    return s_device_count;
}

esp_err_t xiaoai_a2a_send_text(const char *to_device, const char *text)
{
    if (!to_device || !to_device[0]) return ESP_ERR_INVALID_ARG;
    if (!s_logged_in) {
        esp_err_t r = xiaoai_a2a_login();
        if (r != ESP_OK) return r;
    }
    return a2a_send_msg_text(to_device, text);
}

/* ── #173 回包 arm / disarm / wait-reply ── */

void xiaoai_a2a_arm_reply(void)
{
    if (!s_reply_buf) s_reply_buf = heap_caps_malloc(S_REPLY_CAP, MALLOC_CAP_SPIRAM);
    if (!s_frame_buf) s_frame_buf = heap_caps_malloc(S_FRAME_CAP, MALLOC_CAP_SPIRAM);
    if (!s_reply_buf || !s_frame_buf) {
        ESP_LOGE(TAG, "reply buf alloc fail (frame=%p reply=%p)",
                 (void *)s_frame_buf, (void *)s_reply_buf);
        s_reply_armed = false;
        return;
    }
    s_reply_len = 0;
    s_reply_buf[0] = 0;
    s_frame_len = 0;
    s_frame_open = false;
    s_reply_any = false;
    s_reply_last_chunk = false;
    s_reply_has_hr = false;
    s_reply_last_us = 0;
    s_expect_cid[0] = 0;   /* send 内会重填 */
    s_reply_armed = true;
    ESP_LOGI(TAG, "reply armed");
}

void xiaoai_a2a_disarm_reply(void)
{
    s_reply_armed = false;
    s_frame_open = false;
}

const char *xiaoai_a2a_wait_reply(uint32_t timeout_ms)
{
    if (!s_reply_armed || !s_reply_buf) {
        ESP_LOGW(TAG, "wait_reply: not armed");
        return NULL;
    }
    int64_t start = esp_timer_get_time();
    int64_t t_out = (int64_t)timeout_ms * 1000;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(50));
        int64_t now = esp_timer_get_time();
        int64_t deadline = start + t_out;
        /* ★#175 有帧续命：手机 agent 执行时长 10~21s 波动，固定 20s 会在
         * 答案帧前 1s 砍线（实测 44071 超时 / 45251 答案帧差 1.1s）。
         * 有回包帧活跃时 deadline 顺延到「末帧+8s」（进度思考静默上限），
         * 总硬上限 35s 防挂死。 */
        if (s_reply_last_us > 0) {
            int64_t ext = s_reply_last_us + 8LL * 1000 * 1000;
            if (ext > deadline) deadline = ext;
            int64_t hard = start + 35LL * 1000 * 1000;
            if (deadline > hard) deadline = hard;
        }
        if (now >= deadline) break;
        if (!s_reply_any) continue;
        int64_t quiet = now - s_reply_last_us;
        /* 完成判据：lastChunk 后 400ms 收尾；或人话答案 HR 后 1s 静默。
           ★进度帧(progressText)后思考静默可达 ~8s，不能按静默早退。 */
        if (s_reply_last_chunk && quiet >= 400 * 1000) break;
        if (s_reply_has_hr && quiet >= 1000 * 1000) break;
    }
    s_reply_armed = false;
    s_frame_open = false;
    if (!s_reply_any) {
        ESP_LOGW(TAG, "wait_reply timeout (%lums, no reply)", (unsigned long)timeout_ms);
        return NULL;
    }
    ESP_LOGI(TAG, "wait_reply done len=%d lastChunk=%d hr=%d",
             s_reply_len, s_reply_last_chunk, s_reply_has_hr);
    return s_reply_buf;
}

void xiaoai_a2a_deinit(void)
{
    if (s_ws) {
        esp_websocket_client_destroy(s_ws);
        s_ws = NULL;
        s_ws_ready = false;
    }
    s_logged_in = false;
}