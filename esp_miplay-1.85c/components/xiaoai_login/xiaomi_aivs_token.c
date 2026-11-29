// xiaomi_aivs_token.c — 由扫码凭据换取超级小爱 AIVS access_token (V3_)。
//
// 路径 B（实证唯一可行，见 03-实测证据/aivs-token-exchange.json）：
//   1. 用 passToken 换 sid=oauth2.0 / sid=mijia 的 serviceToken（复用 QR 的 Phase1/2）
//   2. GET account.xiaomi.com/oauth2/user-credentials/scopes?client_id=288...197&sid=oauth2.0
//      Cookie: oauth2.0_serviceToken=<ST> → code
//   3. RC4 签名 POST api.mijia.tech/app/miclaw/v2/oauth/get_token
//      body {service_token:b64(oauth2.0 ST), code:b64(scope code), pt:0, scope_data:"", refresh_token:""}
//      → result.access_token = "V3_..." + mac_key + refresh_token
//   4. 存 NVS (xiaoai_login namespace)
//
// RC4 / session_key / encrypt_form 与 xiaoai_miot.c 逐字同源，凭据改为 NVS 注入。
#include "xiaomi_aivs_token.h"
#include "xiaomi_login_store.h"
#include "cJSON.h"
#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "mbedtls/base64.h"
#include "mbedtls/sha1.h"
#include "mbedtls/sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *TAG = "aivs_token";
static const char *SCOPE_CLIENT_ID = "2882303761517233197";

/* ── base64 (mbedtls) ── */
static size_t b64enc(const uint8_t *in, size_t len, char *out, size_t cap)
{
    size_t olen = 0;
    if (mbedtls_base64_encode((unsigned char *)out, cap, &olen, in, len) != 0) return 0;
    out[olen] = 0;
    return olen;
}

/* ── RC4（含 drop1024），与 xiaoai_miot.c 同源 ── */
typedef struct { uint8_t s[256]; int i, j; } rc4_ctx;
static void rc4_init(rc4_ctx *r, const uint8_t *key, size_t klen)
{
    for (int i = 0; i < 256; i++) r->s[i] = (uint8_t)i;
    int j = 0;
    for (int i = 0; i < 256; i++) {
        j = (j + r->s[i] + key[i % klen]) & 255;
        uint8_t t = r->s[i]; r->s[i] = r->s[j]; r->s[j] = t;
    }
    r->i = 0; r->j = 0;
    uint8_t drop[1024];
    for (int n = 0; n < 1024; n++) {
        r->i = (r->i + 1) & 255;
        r->j = (r->j + r->s[r->i]) & 255;
        uint8_t t = r->s[r->i]; r->s[r->i] = r->s[r->j]; r->s[r->j] = t;
        drop[n] = r->s[(r->s[r->i] + r->s[r->j]) & 255];
    }
    (void)drop;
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

static void sha1_b64(const uint8_t *in, size_t len, char *out, size_t cap)
{
    uint8_t h[20];
    mbedtls_sha1(in, len, h);
    b64enc(h, 20, out, cap);
}

/* session_key = SHA256(b64dec(ssec) || b64dec(nonce)) */
static int b64dec(const char *in, size_t len, uint8_t *out, size_t cap)
{
    size_t olen = 0;
    if (mbedtls_base64_decode(out, cap, &olen, (const unsigned char *)in, len) != 0) return 0;
    return (int)olen;
}
static void session_key(const char *ssec, const char *nonce, uint8_t out[32])
{
    uint8_t dec[128];
    int d1 = b64dec(ssec, strlen(ssec), dec, sizeof(dec));
    int d2 = b64dec(nonce, strlen(nonce), dec + d1, sizeof(dec) - d1);
    mbedtls_sha256((const unsigned char *)dec, d1 + d2, out, 0);
}

static void gen_nonce(char *out, size_t cap)
{
    uint8_t raw[12];
    uint32_t n = (uint32_t)(time(NULL) / 60);
    for (int i = 0; i < 8; i++) raw[i] = (uint8_t)esp_random();
    raw[8] = (n >> 24) & 255; raw[9] = (n >> 16) & 255;
    raw[10] = (n >> 8) & 255; raw[11] = n & 255;
    b64enc(raw, 12, out, cap);
}

/* '+' → %2B（b64 唯一需转义字符，同 xiaoai_miot.c） */
static void form_encode(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (const char *p = in; *p && o + 2 < cap; p++) {
        if (*p == '+') { out[o++] = '%'; out[o++] = '2'; out[o++] = 'B'; }
        else out[o++] = *p;
    }
    out[o] = 0;
}

/* encrypt_form（oauth/get_token 专用）→ urlencoded body。
 * ★ 与 PC miot_client.post_api 逐字节对齐（2026-11-28 新鲜凭据在线验证 SUCCESS）：
 *   u = {"data": <紧凑JSON>, "rc4_hash__": sign(POST,path,{data},ss)}
 *   ★ 不是平铺 5 字段——平铺在线恒返 invalid signature（已对拍证实）。
 *   单 RC4 流按 key 字母序(data < rc4_hash__)加密 → signature=sign(POST,path,enc,ss)
 *   body 中所有 base64 值的 '+' 必须转 %2B（对齐 urllib.urlencode），
 *   否则 ssecurity/nonce/signature 里的 '+' 被服务端当空格 → session_key 错。
 * data_json 由调用方构造，插入顺序固定：
 *   {"service_token":..,"code":..,"pt":0,"scope_data":"","refresh_token":""} */
static void encrypt_form(const char *sign_path,
                         const char *data_json,
                         char *body, size_t bodycap, char *nonce_out, size_t noncecap,
                         const char *ssecurity)
{
    char nonce[64];
    gen_nonce(nonce, sizeof(nonce));
    snprintf(nonce_out, noncecap, "%s", nonce);
    uint8_t key[32];
    session_key(ssecurity, nonce, key);
    char key_b64[64];
    b64enc(key, 32, key_b64, sizeof(key_b64));

    /* u = {data} → rc4_hash__ = sign(POST, path, {data}, ss) */
    static EXT_RAM_BSS_ATTR char sign_in[2400];
    static char hash_out[64];
    sign_in[0] = 0;
    strlcat(sign_in, "POST&", sizeof(sign_in));
    strlcat(sign_in, sign_path, sizeof(sign_in));
    strlcat(sign_in, "&data=", sizeof(sign_in));
    strlcat(sign_in, data_json, sizeof(sign_in));
    strlcat(sign_in, "&", sizeof(sign_in));
    strlcat(sign_in, key_b64, sizeof(sign_in));
    sha1_b64((const unsigned char *)sign_in, strlen(sign_in), hash_out, sizeof(hash_out));

    /* 单 RC4 流按字母序 data < rc4_hash__ 加密 → base64 */
    static const char *plain[2];
    plain[0] = data_json;
    plain[1] = hash_out;
    static const char *knames[2] = {"data", "rc4_hash__"};
    rc4_ctx rc;
    rc4_init(&rc, key, 32);
    static EXT_RAM_BSS_ATTR uint8_t enc[2][1200];
    static EXT_RAM_BSS_ATTR char enc_b64[2][1600];
    for (int i = 0; i < 2; i++) {
        size_t n = strlen(plain[i]);
        rc4_crypt(&rc, (const uint8_t *)plain[i], enc[i], n);
        b64enc(enc[i], n, enc_b64[i], sizeof(enc_b64[i]));
    }

    /* signature = sign(POST, path, enc{data,rc4_hash__}, ss) */
    static EXT_RAM_BSS_ATTR char sig_in[9600];
    static char sig_b64[64];
    sig_in[0] = 0;
    strlcat(sig_in, "POST&", sizeof(sig_in));
    strlcat(sig_in, sign_path, sizeof(sig_in));
    for (int i = 0; i < 2; i++) {
        strlcat(sig_in, "&", sizeof(sig_in));
        strlcat(sig_in, knames[i], sizeof(sig_in));
        strlcat(sig_in, "=", sizeof(sig_in));
        strlcat(sig_in, enc_b64[i], sizeof(sig_in));
    }
    strlcat(sig_in, "&", sizeof(sig_in));
    strlcat(sig_in, key_b64, sizeof(sig_in));
    sha1_b64((const unsigned char *)sig_in, strlen(sig_in), sig_b64, sizeof(sig_b64));

    /* body：所有 base64 值的 '+' → %2B（对齐 urllib.parse.urlencode） */
    static EXT_RAM_BSS_ATTR char enc_form[2][2200];
    body[0] = 0;
    for (int i = 0; i < 2; i++) {
        form_encode(enc_b64[i], enc_form[i], sizeof(enc_form[i]));
        if (i) strlcat(body, "&", bodycap);
        strlcat(body, knames[i], bodycap);
        strlcat(body, "=", bodycap);
        strlcat(body, enc_form[i], bodycap);
    }
    static EXT_RAM_BSS_ATTR char sig_form[64], nonce_form[64], ssec_form[128];
    form_encode(sig_b64, sig_form, sizeof(sig_form));
    form_encode(nonce, nonce_form, sizeof(nonce_form));
    form_encode(ssecurity, ssec_form, sizeof(ssec_form));
    strlcat(body, "&signature=", bodycap); strlcat(body, sig_form, bodycap);
    strlcat(body, "&_nonce=", bodycap); strlcat(body, nonce_form, bodycap);
    strlcat(body, "&ssecurity=", bodycap); strlcat(body, ssec_form, bodycap);
}

/* ── HTTP 响应收集 ── */
typedef struct { char *buf; size_t cap; size_t len; } http_ctx;
static esp_err_t http_event(esp_http_client_event_t *e)
{
    if (e->event_id == HTTP_EVENT_ON_DATA) {
        http_ctx *c = (http_ctx *)e->user_data;
        if (c && c->buf && e->data) {
            size_t room = c->cap - 1 - c->len;
            size_t n = e->data_len < room ? e->data_len : room;
            memcpy(c->buf + c->len, e->data, n);
            c->len += n;
            c->buf[c->len] = 0;
        }
    }
    return ESP_OK;
}

static int http_do(const char *url, const char *cookie, const char *post_body,
                   char *out, size_t outcap)
{
    http_ctx ctx = { .buf = out, .cap = outcap, .len = 0 };
    out[0] = 0;
    esp_http_client_config_t cfg = {
        .url = url, .method = post_body ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .event_handler = http_event, .user_data = &ctx,
        .timeout_ms = 20000, .buffer_size = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return -1;
    if (cookie) esp_http_client_set_header(c, "Cookie", cookie);
    esp_http_client_set_header(c, "User-Agent", "MiClaw/1.0");
    if (post_body) {
        esp_http_client_set_header(c, "Content-Type", "application/x-www-form-urlencoded");
        esp_http_client_set_header(c, "MIOT-ENCRYPT-ALGORITHM", "ENCRYPT-RC4");
        esp_http_client_set_header(c, "x-xiaomi-protocal-flag-cli", "PROTOCAL-HTTP2");
        esp_http_client_set_post_field(c, post_body, strlen(post_body));
    }
    esp_err_t err = esp_http_client_perform(c);
    int st = esp_http_client_get_status_code(c);
    esp_http_client_cleanup(c);
    ESP_LOGI(TAG, "HTTP %s status=%d len=%d err=%s", post_body ? "POST" : "GET",
             st, (int)ctx.len, esp_err_to_name(err));
    return st;
}

/* ── 公开：由扫码凭据换 AIVS token ── */
bool xiaomi_aivs_token_exchange(const char *oauth_st, const char *mijia_st,
                                const char *mijia_ssec, const char *user_id, const char *cuid,
                                char *access_out, size_t access_cap,
                                char *refresh_out, size_t refresh_cap,
                                char *mackey_out, size_t mackey_cap)
{
    static EXT_RAM_BSS_ATTR char scope_code[256];
    static EXT_RAM_BSS_ATTR char resp[6144];
    static EXT_RAM_BSS_ATTR char nonce[64];
    static EXT_RAM_BSS_ATTR char st_b64[1400];
    static EXT_RAM_BSS_ATTR char code_b64[512];
    static EXT_RAM_BSS_ATTR char body[4096];
    static EXT_RAM_BSS_ATTR char dbg[256];
    int st;
    xiaomi_login_set_aivs_step("BEGIN");
    if (!oauth_st[0] || !mijia_st[0] || !mijia_ssec[0]) {
        ESP_LOGE(TAG, "oauth2/mijia 凭据为空");
        xiaomi_login_set_aivs_step("E:no_creds");
        return false;
    }
    if (access_out) access_out[0] = 0;
    if (refresh_out) refresh_out[0] = 0;
    if (mackey_out) mackey_out[0] = 0;

    // Step 1: scope code（Cookie: oauth2.0_serviceToken）
    static EXT_RAM_BSS_ATTR char url[512];
    static EXT_RAM_BSS_ATTR char cookie[1200];
    snprintf(url, sizeof(url),
             "https://account.xiaomi.com/oauth2/user-credentials/scopes?client_id=%s&sid=oauth2.0",
             SCOPE_CLIENT_ID);
    snprintf(cookie, sizeof(cookie), "oauth2.0_serviceToken=%s", oauth_st);
    st = http_do(url, cookie, NULL, resp, sizeof(resp));
    snprintf(dbg, sizeof(dbg), "E:scope_http%d:%.80s", st, resp);
    xiaomi_login_set_aivs_step(dbg);
    if (st != 200) {
        ESP_LOGE(TAG, "scope code 请求失败");
        return false;
    }
    cJSON *root = cJSON_Parse(resp);
    const cJSON *code = root ? cJSON_GetObjectItem(root, "code") : NULL;
    if (!code || !cJSON_IsString(code)) {
        snprintf(dbg, sizeof(dbg), "E:scope_parse:%.80s", resp);
        xiaomi_login_set_aivs_step(dbg);
        ESP_LOGE(TAG, "scope code 解析失败: %.200s", resp);
        if (root) cJSON_Delete(root);
        return false;
    }
    snprintf(scope_code, sizeof(scope_code), "%s", code->valuestring);
    cJSON_Delete(root);
    xiaomi_login_set_aivs_step("OK:scope_got");
    ESP_LOGI(TAG, "scope code len=%d", (int)strlen(scope_code));

    // Step 2: RC4 签名 get_token（data 包装，与 PC miot_client.post_api 逐字节对齐）
    b64enc((const uint8_t *)oauth_st, strlen(oauth_st), st_b64, sizeof(st_b64));
    b64enc((const uint8_t *)scope_code, strlen(scope_code), code_b64, sizeof(code_b64));
    // 紧凑 JSON，插入顺序固定（对齐 PC json.dumps separators=(",",":")）
    static EXT_RAM_BSS_ATTR char data_json[2048];
    snprintf(data_json, sizeof(data_json),
             "{\"service_token\":\"%s\",\"code\":\"%s\",\"pt\":0,"
             "\"scope_data\":\"\",\"refresh_token\":\"\"}", st_b64, code_b64);
    encrypt_form("/miclaw/v2/oauth/get_token", data_json, body, sizeof(body),
                 nonce, sizeof(nonce), mijia_ssec);

    static EXT_RAM_BSS_ATTR char cookie2[1400];
    snprintf(cookie2, sizeof(cookie2),
             "cUserId=%s; userId=%s; serviceToken=%s", cuid ? cuid : "", user_id, mijia_st);
    st = http_do("https://api.mijia.tech/app/miclaw/v2/oauth/get_token",
                 cookie2, body, resp, sizeof(resp));
    snprintf(dbg, sizeof(dbg), "E:gettoken_http%d:%.90s", st, resp);
    xiaomi_login_set_aivs_step(dbg);
    if (st != 200) {
        ESP_LOGE(TAG, "get_token 请求失败: %.200s", resp);
        return false;
    }

    // Step 3: 响应 = b64(RC4(明文JSON))，用同一 session key 解密
    static EXT_RAM_BSS_ATTR uint8_t dec[4096];
    int dl = b64dec(resp, strlen(resp), dec, sizeof(dec));
    if (dl <= 0) {
        snprintf(dbg, sizeof(dbg), "E:b64dec:%.80s", resp);
        xiaomi_login_set_aivs_step(dbg);
        ESP_LOGE(TAG, "get_token 响应 base64 解码失败: %.200s", resp);
        return false;
    }
    uint8_t sk[32];
    session_key(mijia_ssec, nonce, sk);
    rc4_ctx rc;
    rc4_init(&rc, sk, 32);
    rc4_crypt(&rc, dec, dec, (size_t)dl);
    dec[dl] = 0;
    snprintf(dbg, sizeof(dbg), "OK:dec:%.90s", (char *)dec);
    xiaomi_login_set_aivs_step(dbg);
    ESP_LOGI(TAG, "get_token 明文: %.160s", (char *)dec);

    root = cJSON_Parse((char *)dec);
    const cJSON *result = root ? cJSON_GetObjectItem(root, "result") : NULL;
    const cJSON *tok = result ? cJSON_GetObjectItem(result, "access_token") : NULL;
    if (!tok || !cJSON_IsString(tok)) {
        snprintf(dbg, sizeof(dbg), "E:no_token:%.90s", (char *)dec);
        xiaomi_login_set_aivs_step(dbg);
        ESP_LOGE(TAG, "get_token 响应无 access_token: %.200s", (char *)dec);
        if (root) cJSON_Delete(root);
        return false;
    }
    if (access_out) snprintf(access_out, access_cap, "%s", tok->valuestring);
    const cJSON *rtok = cJSON_GetObjectItem(result, "refresh_token");
    if (refresh_out && rtok && cJSON_IsString(rtok))
        snprintf(refresh_out, refresh_cap, "%s", rtok->valuestring);
    const cJSON *mac = cJSON_GetObjectItem(result, "mac_key");
    if (mackey_out && mac && cJSON_IsString(mac))
        snprintf(mackey_out, mackey_cap, "%s", mac->valuestring);
    /* ★ 长度必须在 cJSON_Delete 之前算：tok->valuestring 随 root 一起被释放，
     *   delete 后再 strlen 会 use-after-free 直接 core dump（实测兑换成功却崩溃）。 */
    int tok_len = access_out ? (int)strlen(access_out) : 0;
    cJSON_Delete(root);
    snprintf(dbg, sizeof(dbg), "SUCCESS:len=%d", tok_len);
    xiaomi_login_set_aivs_step(dbg);
    ESP_LOGI(TAG, "AIVS token exchange OK (len=%d)", tok_len);
    return true;
}
