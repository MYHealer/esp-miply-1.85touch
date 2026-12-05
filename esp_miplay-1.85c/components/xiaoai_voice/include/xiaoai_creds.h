/*
 * xiaoai_creds.h — 超级小爱 2.0 公开常量
 *
 * 发布版不含任何默认账号令牌/身份。所有 serviceToken / userId / cUserId /
 * ssecurity / AIVS token 均由扫码登录后在运行时注入（NVS → setter），
 * 详见 xiaoai_aivs_set_token / xiaoai_aivs_set_agent_credentials /
 * xiaoai_miot_set_credentials。
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* 公开的设备 App ID（非账号凭据） */
#define XIAOAI_DEV_APP_ID           "2882303761517233197"

#ifdef __cplusplus
}
#endif
