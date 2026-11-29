// 由扫码凭据换取超级小爱 AIVS access_token (V3_)——路径 B（miot_get_token，实证唯一可行）。
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// 用 oauth2.0 ST 换 scope code → RC4 签名 get_token → 输出 V3_ access_token/mac_key/refresh_token。
// 凭据由扫码流程在内存中传入（此时尚未存 NVS）。任一输出可为 NULL（不关心该项）。
// ★ 须在内部 RAM 栈任务调用（内部有 TLS + cJSON，且调用方随后会写 NVS）。
bool xiaomi_aivs_token_exchange(const char *oauth_st, const char *mijia_st,
                                const char *mijia_ssec, const char *user_id, const char *cuid,
                                char *access_out, size_t access_cap,
                                char *refresh_out, size_t refresh_cap,
                                char *mackey_out, size_t mackey_cap);

#ifdef __cplusplus
}
#endif
