/*
 * xiaoai_miot.h — MIoT 设备直连控制（set_props）
 * 智能家居意图本地解析 → POST api.mijia.tech/v2/device/set_props → 结果文本
 */
#pragma once
#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 注入米家/MIoT 凭据（扫码登录后由内部 RAM 栈任务调用）。
 *        发布版无编译期回退：任一为空则 MiIoT 请求被拒绝。
 * @param service_token mijia serviceToken
 * @param ssecurity     mijia ssecurity（RC4 签名用）
 * @param c_user_id     cUserId
 * @param user_id       userId
 */
void xiaoai_miot_set_credentials(const char *service_token, const char *ssecurity,
                                 const char *c_user_id, const char *user_id);

/* 解析智能家居意图并执行。返回 true = 已处理（answer 填结果文本），false = 非智能家居意图 */
bool xiaoai_miot_try_control(const char *asr_text, char *answer, size_t anslen);

#ifdef __cplusplus
}
#endif
