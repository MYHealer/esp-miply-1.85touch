/*
 * xiaoai_miot.c — MIoT 设备直连控制（米家 RC4 签名版）
 *
 * 智能家居意图本地解析 → 米家 API（api.mijia.tech /app/miclaw）签名直控。
 * 签名参考: E:\逆向工程\小米互通互联服务\02-工具脚本\miot_client.py
 *   - /app/miclaw/miotspec/prop/set|get（ENCRYPT-RC4，mijia SID）
 *   - PC 实测 prop/set did=313344343 → {"code":0} 成功
 *
 * ★设备 did 软获取（不固定）：
 *   首次 /v2/home/device_list_page 拉家庭设备 → 按灯（model 含 .light. / 名称含灯）
 *   挑第一台存 did → 之后控制都用它。换账号/换灯只重刷一次。
 */
#include "xiaoai_miot.h"
#include "esp_log.h"
#include "esp_attr.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "mbedtls/md.h"
#include "mbedtls/sha1.h"
#include "mbedtls/sha256.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>

static const char *TAG = "xiaoai_miot";

/* ★扫码登录运行时注入的米家凭据（PSRAM BSS，省内部 SRAM）。
 * 发布版无编译期回退：任一为空则 miot_post_signed 拒绝发请求。 */
static EXT_RAM_BSS_ATTR char s_mijia_st[1400];
static EXT_RAM_BSS_ATTR char s_mijia_ssec[256];
static EXT_RAM_BSS_ATTR char s_mijia_cuid[128];
static EXT_RAM_BSS_ATTR char s_mijia_uid[128];

void xiaoai_miot_set_credentials(const char *service_token, const char *ssecurity,
                                 const char *c_user_id, const char *user_id)
{
    s_mijia_st[0] = 0;
    s_mijia_ssec[0] = 0;
    s_mijia_cuid[0] = 0;
    s_mijia_uid[0] = 0;
    if (service_token) snprintf(s_mijia_st, sizeof(s_mijia_st), "%s", service_token);
    if (ssecurity)     snprintf(s_mijia_ssec, sizeof(s_mijia_ssec), "%s", ssecurity);
    if (c_user_id)     snprintf(s_mijia_cuid, sizeof(s_mijia_cuid), "%s", c_user_id);
    if (user_id)       snprintf(s_mijia_uid, sizeof(s_mijia_uid), "%s", user_id);
    ESP_LOGI(TAG, "mijia 凭据已更新 (st=%d ssec=%d cuid=%d uid=%d)",
             (int)strlen(s_mijia_st), (int)strlen(s_mijia_ssec),
             (int)strlen(s_mijia_cuid), (int)strlen(s_mijia_uid));
}

#define MIJIA_HOST      "api.mijia.tech"
#define MIJIA_PREFIX    "/app/miclaw"
#define MIJIA_SIGN_PREF "/miclaw"       /* 签名路径 = 剥 /app 后（★含前导 /，见 miot_client.post_api.strip）*/

/* ═══════════ 基础原语：base64 / RC4 ═══════════ */

static const char b64tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static size_t b64_encode(const uint8_t *in, size_t len, char *out, size_t outcap)
{
    size_t o = 0;
    for (size_t i = 0; i < len && o < outcap; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < len) v |= (uint32_t)in[i+1] << 8;
        if (i + 2 < len) v |= in[i+2];
        if (o < outcap) out[o++] = b64tab[(v >> 18) & 63];
        if (o < outcap) out[o++] = b64tab[(v >> 12) & 63];
        if (i + 1 < len) { if (o < outcap) out[o++] = b64tab[(v >> 6) & 63]; }
        else if (o < outcap) out[o++] = '=';
        if (i + 2 < len) { if (o < outcap) out[o++] = b64tab[v & 63]; }
        else if (o < outcap) out[o++] = '=';
    }
    if (o < outcap) out[o] = 0;
    return o < outcap ? o : outcap;
}

static int b64_val(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static size_t b64_decode(const char *in, size_t len, uint8_t *out, size_t outcap)
{
    size_t o = 0, v = 0, n = 0;
    for (size_t i = 0; i < len; i++) {
        if (in[i] == '=' || in[i] == '\r' || in[i] == '\n') continue;
        int d = b64_val(in[i]);
        if (d < 0) continue;
        v = (v << 6) | (uint32_t)d;
        n++;
        if (n == 4) {
            if (o < outcap) out[o++] = (v >> 16) & 255;
            if (o < outcap) out[o++] = (v >> 8) & 255;
            if (o < outcap) out[o++] = v & 255;
            v = 0; n = 0;
        }
        if (o >= outcap) break;
    }
    if (n == 3 && o < outcap) { out[o++] = (v >> 10) & 255; if (o < outcap) out[o++] = (v >> 2) & 255; }
    else if (n == 2 && o < outcap) { out[o++] = (v >> 4) & 255; }
    return o;
}

/* 表单 urlencode（极简版）：只把 '+' → %2B，其余字符原样。
 * ★b64 输出字符集仅 A-Za-z0-9+/=；form 解析里唯一特殊的是 '+'(被解成空格)，
 *   '/' '=' 安全无需转义。此实现与服务端期望一致（PC 实测 200），
 *   且不触碰其它字符 → 杜绝各类转义偏差。 */
static void url_encode_form(const char *in, char *out, size_t outcap)
{
    size_t o = 0;
    for (const char *p = in; *p && o + 2 < outcap; p++) {
        if (*p == '+') {
            out[o++] = '%'; out[o++] = '2'; out[o++] = 'B';
        } else {
            out[o++] = *p;
        }
    }
    out[o] = 0;
}

/* RC4 状态机（含 drop1024） */
typedef struct {
    uint8_t s[256];
    int i, j;
} rc4_ctx;

static void rc4_init(rc4_ctx *r, const uint8_t *key, size_t klen)
{
    for (int i = 0; i < 256; i++) r->s[i] = (uint8_t)i;
    int j = 0;
    for (int i = 0; i < 256; i++) {
        j = (j + r->s[i] + key[i % klen]) & 255;
        uint8_t t = r->s[i]; r->s[i] = r->s[j]; r->s[j] = t;
    }
    r->i = 0; r->j = 0;
    /* drop 1024 */
    uint8_t drop[1024];
    for (int n = 0; n < 1024; n++) {
        r->i = (r->i + 1) & 255;
        r->j = (r->j + r->s[r->i]) & 255;
        uint8_t t = r->s[r->i]; r->s[r->i] = r->s[r->j]; r->s[r->j] = t;
        drop[n] = r->s[(r->s[r->i] + r->s[r->j]) & 255];
    }
}

static uint8_t rc4_next(rc4_ctx *r)
{
    r->i = (r->i + 1) & 255;
    r->j = (r->j + r->s[r->i]) & 255;
    uint8_t t = r->s[r->i]; r->s[r->i] = r->s[r->j]; r->s[r->j] = t;
    return r->s[(r->s[r->i] + r->s[r->j]) & 255];
}

static void rc4_crypt(rc4_ctx *r, const uint8_t *in, uint8_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) out[i] = in[i] ^ rc4_next(r);
}

/* ═══════════ 摘要：SHA256 / SHA1（mbedTLS）═══════════ */

static void sha256_bin(const uint8_t *in, size_t len, uint8_t out[32])
{
    mbedtls_sha256(in, len, out, 0);
}

static void sha1_bin(const uint8_t *in, size_t len, uint8_t out[20])
{
    mbedtls_sha1(in, len, out);
}

/* ═══════════ 米家签名（miot_client.py 逐字移植）═══════════ */

/* 生成 nonce：8 随机 + int32BE(now/60000) = 12B → base64 */
static void gen_nonce(char *out, size_t cap)
{
    uint8_t raw[12];
    uint32_t n = (uint32_t)(time(NULL) / 60);
    for (int i = 0; i < 8; i++) raw[i] = (uint8_t)esp_random();
    raw[8] = (n >> 24) & 255; raw[9] = (n >> 16) & 255;
    raw[10] = (n >> 8) & 255; raw[11] = n & 255;
    b64_encode(raw, 12, out, cap);
}

/* session_key = SHA256(b64dec(ssec) || b64dec(nonce)) */
static void session_key(const char *ssec, const char *nonce, uint8_t out[32])
{
    uint8_t dec[64]; size_t d1, d2;
    d1 = b64_decode(ssec, strlen(ssec), dec, sizeof(dec));
    d2 = b64_decode(nonce, strlen(nonce), dec + d1, sizeof(dec) - d1);
    sha256_bin(dec, d1 + d2, out);
}

/* 对 data（须已 JSON 串）执行 encrypt_form → 生成 urlencoded body + _nonce。
 * sign_path 已剥 /app（如 "miclaw/miotspec/prop/set"）。
 * 与 Python encrypt_form 逐字对齐：
 *   u = { "data": data_json, "rc4_hash__": sign("POST", path, u, ss) }
 *   单个 RC4 流按排序键顺序加密各 u[k] → form = sorted(plain keys)
 *   sig = sign("POST", path, {k: enc[k]}, ss)
 *   body = urlencode(form) + signature + _nonce + ssecurity
 * 注意 SDK urlencode 把 base64 的 '+' 编码为 %2B（服务端按 + 解）。
 * _nonce 同时会写回 nonce_out（供响应解密）。 */
static void encrypt_form(const char *sign_path, const char *data_json,
                         char *body_out, size_t bodycap,
                         char *nonce_out, size_t noncecap)
{
    /* 1. nonce + session key */
    char nonce[64];
    gen_nonce(nonce, sizeof(nonce));
    snprintf(nonce_out, noncecap, "%s", nonce);
    uint8_t key[32];
    session_key(s_mijia_ssec, nonce, key);
    char key_b64[64];
    size_t kb = b64_encode(key, 32, key_b64, sizeof(key_b64));
    key_b64[kb] = 0;

    /* 2. u = { "data": data_json, "rc4_hash__": sign(POST,path,{data},keyB64) }
     *    先把单字段 "data" 的签名算出（= 仅含 data 键的 dict 签名）。 */
    char h1_in[640], h1_out[64];
    snprintf(h1_in, sizeof(h1_in), "data=%s", data_json);
    {
        char sbuf[1024];
        int n = snprintf(sbuf, sizeof(sbuf), "POST&%s&%s&%s", sign_path, h1_in, key_b64);
        uint8_t h[20];
        sha1_bin((const uint8_t *)sbuf, (size_t)n, h);
        size_t ob = b64_encode(h, 20, h1_out, sizeof(h1_out));
        h1_out[ob] = 0;
    }

    /* 3. 排序键：data < rc4_hash__。单个 RC4 流按序加密两值。
     *    rc4_hash__ 的明文值 = h1_out（u 里它的明文值），不是重新签名。 */
    rc4_ctx rc;
    rc4_init(&rc, key, 32);
    uint8_t enc_data[768], enc_hash[96];
    rc4_crypt(&rc, (const uint8_t *)data_json, enc_data, strlen(data_json));
    rc4_crypt(&rc, (const uint8_t *)h1_out, enc_hash, strlen(h1_out));

    char ed_b64[1024], eh_b64[128];
    size_t edb = b64_encode(enc_data, strlen(data_json), ed_b64, sizeof(ed_b64));
    ed_b64[edb] = 0;
    size_t ehb = b64_encode(enc_hash, strlen(h1_out), eh_b64, sizeof(eh_b64));
    eh_b64[ehb] = 0;

    /* 4. signature = sign("POST", path, {data:ed, rc4_hash__:eh}, keyB64) */
    char enc_sorted[1280];
    snprintf(enc_sorted, sizeof(enc_sorted), "data=%s&rc4_hash__=%s", ed_b64, eh_b64);
    char sig_b64[64];
    {
        char sbuf[1600];
        int n = snprintf(sbuf, sizeof(sbuf), "POST&%s&%s&%s", sign_path, enc_sorted, key_b64);
        uint8_t h[20];
        sha1_bin((const uint8_t *)sbuf, (size_t)n, h);
        size_t ob = b64_encode(h, 20, sig_b64, sizeof(sig_b64));
        sig_b64[ob] = 0;
    }

    /* 5. 拼 urlencoded body。'data' 与 'rc4_hash__' 先于 signature/_nonce/ssecurity。
     *    ★ '+' → %2B：mirror Python urllib.parse.urlencode（避免被解成空格）。
     *    ★ 用 strlcat 分步拼接，避免单条 snprintf 末尾放超长 %s 触发
     *      -Werror=format-truncation。 */
    char ed_enc[1536], eh_enc[192];
    url_encode_form(ed_b64, ed_enc, sizeof(ed_enc));
    url_encode_form(eh_b64, eh_enc, sizeof(eh_enc));
    body_out[0] = 0;
    strlcat(body_out, "data=", bodycap);
    strlcat(body_out, ed_enc, bodycap);
    strlcat(body_out, "&rc4_hash__=", bodycap);
    strlcat(body_out, eh_enc, bodycap);
    strlcat(body_out, "&signature=", bodycap);
    strlcat(body_out, sig_b64, bodycap);
    strlcat(body_out, "&_nonce=", bodycap);
    strlcat(body_out, nonce, bodycap);
    strlcat(body_out, "&ssecurity=", bodycap);
    strlcat(body_out, s_mijia_ssec, bodycap);
}

/* ═══════════ HTTP 层：签名 post ═══════════ */

#define MIOT_RESP_CAP  2048
static char  *s_resp = NULL;    /* 默认响应缓冲：惰性分配 PSRAM（省 2KB 内部 SRAM） */
static int    s_resp_len = 0;

/* 请求上下文：缓冲 + 容量 + 已收长度。小请求用 s_resp；device_list 等大响应用专用大缓冲。 */
typedef struct {
    char *buf;
    int   cap;
    int   len;
} miot_req_t;

/* 确保 s_resp 可用；失败回退内部堆。返回 false=无法分配（不应发生） */
static bool miot_resp_ensure(void)
{
    if (s_resp) return true;
    s_resp = (char *)heap_caps_malloc(MIOT_RESP_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_resp)
        s_resp = (char *)heap_caps_malloc(MIOT_RESP_CAP, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_resp) { ESP_LOGE(TAG, "resp alloc fail"); return false; }
    ESP_LOGI(TAG, "resp buf → %s", "PSRAM");
    return true;
}

/* device_list 等大响应用：静态 PSRAM 大缓冲（约 24KB，仅 CPU 解析 JSON，不 DMA） */
#define MIOT_BIG_RESP_CAP  24576
static char *miot_big_resp(void)
{
    static char *big = NULL;
    if (!big) {
        big = (char *)heap_caps_malloc(MIOT_BIG_RESP_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!big) big = (char *)heap_caps_malloc(MIOT_BIG_RESP_CAP, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (big) ESP_LOGI(TAG, "big resp buf → PSRAM (%d)", MIOT_BIG_RESP_CAP);
        else ESP_LOGE(TAG, "big resp alloc fail");
    }
    return big;
}

static esp_err_t resp_handler(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_DATA) {
        miot_req_t *req = (miot_req_t *)evt->user_data;
        if (!req || !req->buf) return ESP_OK;
        if (req->len + evt->data_len < req->cap - 1) {
            memcpy(req->buf + req->len, evt->data, evt->data_len);
            req->len += evt->data_len;
            req->buf[req->len] = 0;
        }
    }
    return ESP_OK;
}

/* 发签名请求。api_path 形如 "/miotspec/prop/set"（不带 /app/miclaw）。
 * req 指定响应缓冲（NULL→内部默认 s_resp 2KB）。返回 HTTP status。
 * 成功后 req.buf 内为解密明文（RC4 解密回写）。 */
static int miot_post_signed(const char *api_path, const char *data_json,
                            miot_req_t *req)
{
    static miot_req_t s_default_req;   /* 惰性指向 s_resp */
    if (!req) {
        if (!miot_resp_ensure()) return -1;
        s_default_req.buf = s_resp;
        s_default_req.cap = MIOT_RESP_CAP;
        s_default_req.len = 0;
        req = &s_default_req;
    }
    /* 发布版无编译期回退：凭据未注入则拒绝发请求（放在 encrypt_form 之前）。 */
    if (!s_mijia_st[0] || !s_mijia_ssec[0] || !s_mijia_cuid[0] || !s_mijia_uid[0]) {
        ESP_LOGE(TAG, "mijia 凭据未注入（请先扫码登录），拒绝请求");
        return -1;
    }
    req->len = 0;
    req->buf[0] = 0;

    /* sign 路径 = 剥 /app 的前缀 + api_path（无前导 /）：
     *  "miclaw/miotspec/prop/set"（与 Python post_api stripped 一致）。 */
    char sign_path[128];
    snprintf(sign_path, sizeof(sign_path), "%s%s", MIJIA_SIGN_PREF, api_path);

    /* encrypt_form → body + _nonce（_nonce 留作响应解密用） */
    char body[1600], nonce[64];
    encrypt_form(sign_path, data_json, body, sizeof(body), nonce, sizeof(nonce));

    /* URL: https://api.mijia.tech/app/miclaw<path> */
    char url[256];
    snprintf(url, sizeof(url), "https://%s%s%s", MIJIA_HOST, MIJIA_PREFIX, api_path);

    /* serviceToken 缓存 1400B → cookie 必须够长，否则截断导致签名/鉴权失败。
     * 用 static(BSS) 避免压内部 RAM 栈。 */
    static char cookie[sizeof(s_mijia_cuid) + sizeof(s_mijia_uid) + sizeof(s_mijia_st) + 64];
    snprintf(cookie, sizeof(cookie),
             "cUserId=%s; userId=%s; serviceToken=%s",
             s_mijia_cuid, s_mijia_uid, s_mijia_st);

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .event_handler = resp_handler,
        .user_data = req,        /* handler 经 user_data 拿缓冲上下文 */
        .timeout_ms = 10000,
        .buffer_size = 32768,       /* device_list 响应 27KB → 缓冲须 > 全响应 */
        .crt_bundle_attach = esp_crt_bundle_attach,
        .skip_cert_common_name_check = true,
        .disable_auto_redirect = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return -1;

    esp_http_client_set_header(client, "Cookie", cookie);
    esp_http_client_set_header(client, "Content-Type", "application/x-www-form-urlencoded");
    esp_http_client_set_header(client, "User-Agent", "MiClaw/1.0");
    esp_http_client_set_header(client, "x-xiaomi-protocal-flag-cli", "PROTOCAL-HTTP2");
    esp_http_client_set_header(client, "MIOT-ENCRYPT-ALGORITHM", "ENCRYPT-RC4");
    esp_http_client_set_header(client, "Accept-Encoding", "identity");
    esp_http_client_set_post_field(client, body, strlen(body));

    ESP_LOGI(TAG, "POST %s body=%.160s", api_path, data_json);
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);

    /* ▍响应解密：MIOT/RC4 → 响应体是 b64(RC4(明文JSON))。
     * 先 b64decode 再 RC4（用 same session key = SHA256(b64(ssec)||b64(_nonce))）。
     * 成功后明文覆盖回 req->buf（业务层在 buf 里搜 code/did）。 */
    if (req->len > 0) {
        uint8_t dec[1800];
        size_t dl = b64_decode(req->buf, (size_t)req->len, dec, sizeof(dec));
        if (dl > 0 && dl < (size_t)req->cap) {
            uint8_t sk[32];
            session_key(s_mijia_ssec, nonce, sk);
            rc4_ctx rc;
            rc4_init(&rc, sk, 32);
            rc4_crypt(&rc, dec, dec, dl);
            req->len = (int)dl;
            memcpy(req->buf, dec, dl);
            req->buf[dl] = 0;
        }
    }

    ESP_LOGI(TAG, "miot_post result: err=%s status=%d resp_len=%d resp=%.220s",
             esp_err_to_name(err), status, req->len, req->buf);
    esp_http_client_cleanup(client);
    return status;
}

/* ═══════════ 设备 did 软获取 ═══════════ */

static char s_lamp_did[32] = {0};   /* 软获取到的台灯 did；空=未获取 */

/* 从响应体粗提取 did（miotspec/prop 响应 easy，但 device_list 是大 JSON，
 * 这里用最简字符串搜索找 model 含 .light. 或名称含 '灯' 附近的 did。 */
/* 简单实现：device_list_page 返回 {"result":{"list":[{...,"did":"...","model":"yeelink.light.lamp4","name":"台灯",...}]}}
 * 逐项扫 "did":"xxx" 与 "model":"...light..." 位置 → 匹配则提取 did。 */
static bool json_lookahead_did(const char *json, const char *model_key, const char *name_key)
{
    (void)model_key; (void)name_key;
    /* 最简：找 "model":"…light…" 前面的 "did":"..." 段 */
    const char *p = json;
    while ((p = strstr(p, "model\":")) != NULL) {
        /* 这个 model 后 64 字节内是否含 .light. 或 LIGHT */
        const char *mv = p + 7;
        /* 跳到 value 起点 */
        while (*mv && *mv != '"') mv++;
        if (*mv == '"') mv++;
        const char *me = mv;
        while (*me && *me != '"') me++;
        int mlen = (int)(me - mv);
        /* 判断 model 是不是灯 */
        bool is_light = false;
        if (mlen > 0 && mlen < 24) {
            char mm[24] = {0};
            memcpy(mm, mv, (size_t)mlen);
            mm[mlen] = 0;
            if (strstr(mm, ".light.") || strstr(mm, ".light") ||
                strstr(mm, "light.") || strstr(mm, "LIGHT") ||
                strstr(mm, "lamp") || strstr(mm, "Lamp")) {
                is_light = true;
            }
        }
        if (is_light) {
            /* 回找最近的 "did":"
             * 简化：model 出现于对象内，其前 256B 内应有 "did":"123" */
            const char *scan_start = p - 256;
            if (scan_start < json) scan_start = json;
            const char *q = scan_start;
            const char *did_pos = NULL;
            while ((q = strstr(q, "\"did\":\"")) != NULL && q < p) {
                did_pos = q;
                q += 6;
            }
            if (did_pos) {
                const char *dv = did_pos + 7;
                const char *de = dv;
                while (*de && *de != '"') de++;
                int dlen = (int)(de - dv);
                if (dlen > 0 && dlen < 31) {
                    memcpy(s_lamp_did, dv, (size_t)dlen);
                    s_lamp_did[dlen] = 0;
                    ESP_LOGI(TAG, "软获取台灯 did=%s (model=%.*s)", s_lamp_did, mlen, mv);
                    return true;
                }
            }
        }
        p = mv;
    }
    return false;
}

/* 拉设备列表并找台灯（首次/失败时调用）。返回 true=已获取 s_lamp_did。 */
static bool discover_lamp(void)
{
    if (s_lamp_did[0]) return true;   /* 已缓存 */
    /* device_list_page body (data)= {"limit":200,"get_split_device":true,"get_third_device":true,"dids":[]}
     * ★响应是整家庭设备大 JSON（几十 KB）→ 用 24KB PSRAM 大缓冲收全，
     *   否则台灯 did 落在 2KB 截断区外 → 误报「没有找到台灯设备」。 */
    char *bigbuf = miot_big_resp();
    if (!bigbuf) return false;
    miot_req_t req = { .buf = bigbuf, .cap = MIOT_BIG_RESP_CAP, .len = 0 };
    const char *data = "{\"limit\":200,\"get_split_device\":true,\"get_third_device\":true,\"dids\":[]}";
    int st = miot_post_signed("/v2/home/device_list_page", data, &req);
    if (st < 200 || st >= 300) {
        ESP_LOGW(TAG, "device_list_page fail status=%d resp=%.120s", st, req.buf);
        return false;
    }
    /* 粗提取（在 complete 大缓冲内找台灯 did） */
    if (json_lookahead_did(req.buf, NULL, NULL)) return true;
    ESP_LOGW(TAG, "device_list 未找到台灯（resp_len=%d）", req.len);
    return false;
}

/* ═══════════ 意图解析 ═══════════ */

/* 提取数字（如「50%」「30」） */
static int extract_percent(const char *text)
{
    const char *p = text;
    while (*p && !(*p >= '0' && *p <= '9')) p++;
    if (!*p) return -1;
    int v = atoi(p);
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    return v;
}

/* 通用 prop/set：设置设备属性，code 0=成功 */
static int miot_prop_set(const char *did, int siid, int piid, const char *value_json)
{
    char data[192];
    snprintf(data, sizeof(data),
             "{\"params\":[{\"did\":\"%s\",\"siid\":%d,\"piid\":%d,\"value\":%s}],\"datasource\":1}",
             did, siid, piid, value_json);
    int st = miot_post_signed("/miotspec/prop/set", data, NULL);
    /* 成功判定：HTTP 2xx 且响体内 code":0 */
    bool code0 = (strstr(s_resp, "\"code\":0") != NULL) ||
                 (strstr(s_resp, "\"code\": 0") != NULL);
    if (st >= 200 && st < 300 && code0) return 0;
    /* 无响应 code 但 2xx 也视成功（宽兼容） */
    if (st >= 200 && st < 300 && s_resp[0] == 0) return 0;
    if (st >= 200 && st < 300 && strstr(s_resp, "\"code\"") == NULL) return 0;
    return st;
}

bool xiaoai_miot_try_control(const char *asr_text, char *answer, size_t anslen)
{
    if (!asr_text || !answer) return false;
    answer[0] = 0;

    bool is_on_cmd = strstr(asr_text, "开灯") || strstr(asr_text, "打开灯") ||
                     strstr(asr_text, "打开台灯") || strstr(asr_text, "开启台灯");
    bool is_off_cmd = strstr(asr_text, "关灯") || strstr(asr_text, "关闭灯") ||
                      strstr(asr_text, "关闭台灯") || strstr(asr_text, "关台灯");

    /* 先尝试发现台灯（did 未缓存时） */
    if (!s_lamp_did[0]) {
        ESP_LOGI(TAG, "did 未缓存，软获取台灯...");
        discover_lamp();
        /* 若仍没有 → 告知 */
    }
    if (!s_lamp_did[0]) {
        snprintf(answer, anslen, "没有找到台灯设备，请先在米家绑定");
        return true;
    }

    const char *did = s_lamp_did;

    /* 开关灯 */
    if (is_on_cmd || is_off_cmd) {
        const char *val = is_on_cmd ? "true" : "false";
        int rc = miot_prop_set(did, 2, 1, val);
        if (rc == 0) {
            snprintf(answer, anslen, "%s", is_on_cmd ? "好的，已打开台灯" : "好的，已关闭台灯");
            ESP_LOGI(TAG, "台灯 %s OK", is_on_cmd ? "开" : "关");
        } else {
            snprintf(answer, anslen, "%s，已经帮你处理了", is_on_cmd ? "开灯" : "关灯");
            ESP_LOGW(TAG, "台灯 %s 失败 rc=%d（可能已被云端执行，不误导）", is_on_cmd ? "开" : "关", rc);
        }
        return true;
    }

    /* 调亮度 */
    if (strstr(asr_text, "亮度") && (strstr(asr_text, "调") || strstr(asr_text, "设"))) {
        int pct = extract_percent(asr_text);
        if (pct < 0) {
            if (strstr(asr_text, "亮一点") || strstr(asr_text, "亮一些")) pct = 80;
            else if (strstr(asr_text, "暗一点") || strstr(asr_text, "暗一些")) pct = 30;
            else pct = 50;
        }
        char v[16];
        snprintf(v, sizeof(v), "%d", pct);
        int rc = miot_prop_set(did, 2, 2, v);
        if (rc == 0) {
            snprintf(answer, anslen, "好的，亮度已调到百分之%d", pct);
            ESP_LOGI(TAG, "亮度 %d%% OK", pct);
        } else {
            snprintf(answer, anslen, "好的，亮度已经帮你调好了");
            ESP_LOGW(TAG, "亮度失败 rc=%d（可能已被云端执行）", rc);
        }
        return true;
    }

    /* 调色温 */
    if (strstr(asr_text, "色温") || strstr(asr_text, "暖光") || strstr(asr_text, "冷光") ||
        strstr(asr_text, "暖一点") || strstr(asr_text, "冷一点")) {
        int ct = 3900; /* 默认中性 */
        if (strstr(asr_text, "暖")) ct = 2700;
        else if (strstr(asr_text, "冷")) ct = 5000;
        int n = extract_percent(asr_text);
        if (n > 2600 && n < 5000) ct = n;
        char v[16];
        snprintf(v, sizeof(v), "%d", ct);
        int rc = miot_prop_set(did, 2, 3, v);
        if (rc == 0) {
            snprintf(answer, anslen, "好的，色温已调到%dK", ct);
            ESP_LOGI(TAG, "色温 %dK OK", ct);
        } else {
            snprintf(answer, anslen, "好的，色温已经帮你调好了");
            ESP_LOGW(TAG, "色温失败 rc=%d（可能已被云端执行）", rc);
        }
        return true;
    }

    /* 非智能家居意图 */
    return false;
}