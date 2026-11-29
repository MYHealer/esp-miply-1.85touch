// 小爱登录凭据 NVS 适配层 —— 替换墨水屏项目 xiaomi_note_state.h 的凭据函数。
// 只保留 QR 登录流程实际用到的 5 个凭据读写，NVS namespace 独立 (xiaoai_login)，
// 不碰目标项目已有的 wifi_cfg / display / xdev 命名空间。
#pragma once

#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

bool xiaomi_note_save_service_token(const char *value);
bool xiaomi_note_save_ssecurity(const char *value);
bool xiaomi_note_save_cuser_id(const char *value);
bool xiaomi_note_save_pass_token(const char *value);
bool xiaomi_note_save_user_id(const char *value);

bool xiaomi_note_load_service_token(char *buf, size_t buf_size);
bool xiaomi_note_load_ssecurity(char *buf, size_t buf_size);
bool xiaomi_note_load_cuser_id(char *buf, size_t buf_size);
bool xiaomi_note_load_pass_token(char *buf, size_t buf_size);
bool xiaomi_note_load_user_id(char *buf, size_t buf_size);

// 多 sid serviceToken（扫码后用同一 passToken 换取，供 RC4 换票 / 云能力）
bool xiaomi_note_save_oauth2_token(const char *value);
bool xiaomi_note_load_oauth2_token(char *buf, size_t buf_size);
bool xiaomi_note_save_mijia_token(const char *value);
bool xiaomi_note_load_mijia_token(char *buf, size_t buf_size);
bool xiaomi_note_save_mijia_ssecurity(const char *value);
bool xiaomi_note_load_mijia_ssecurity(char *buf, size_t buf_size);

// AIVS token（经 RC4 /v2/oauth/get_token 换取，替代编译期硬编码）
bool xiaomi_login_save_aivs_token(const char *access, const char *refresh, const char *mac_key);
bool xiaomi_login_load_aivs_token(char *access, size_t access_size,
                                  char *refresh, size_t refresh_size,
                                  char *mac_key, size_t mac_size);

// 换票诊断状态（写入 NVS，供 dump flash 读取，不依赖串口日志）
void xiaomi_login_set_aivs_step(const char *step);

#ifdef __cplusplus
}
#endif
