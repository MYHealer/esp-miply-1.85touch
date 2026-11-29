/*
 * xiaoai_a2a.h — A2A/MiTalk 直连客户端（P1：端点/登录/sendMsg Text）
 *
 * 语义对齐 E:\逆向工程\08-porting\lib\mitalk_ws.py
 * 帧面的黄金参考 = pull_phone_command._send_env（已验证 code=0 通过）。
 */
#ifndef XIAOAI_A2A_H
#define XIAOAI_A2A_H

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A2A/MiTalk 长连端点（wss 直连，TLS）*/
#define XIAOAI_A2A_WS_URL  "wss://milink-claw.s.migames.com"

/* 动态设备发现结果上限 */
#define XIAOAI_A2A_MAX_DEVICES   16
#define XIAOAI_A2A_DEV_ID_LEN    96
#define XIAOAI_A2A_DEV_NAME_LEN  64

/** 设备档案（来自 claw.relation.getdevicelist，非硬编码） */
typedef struct {
    char id[XIAOAI_A2A_DEV_ID_LEN];
    char name[XIAOAI_A2A_DEV_NAME_LEN];
    char model[XIAOAI_A2A_DEV_NAME_LEN];
    int  type;      /* 0=phone 1=pad 2=iot 3=mac 4=pc 5=speaker 6=car 7=tv */
    bool online;
} xiaoai_a2a_device_t;

/**
 * @brief 注入账号身份与自身设备 ID（扫码登录后由内部 RAM 栈任务调用）。
 *        发布版无编译期回退：任一为空则 A2A 拒绝登录。
 * @param user_id   账号 userId（missologin 的 mid / getdevicelist 的 userId）
 * @param token     账号 serviceToken
 * @param device_id 自身 deviceId；NULL/空 = 由 efuse MAC 运行时生成（pc_<32hex>）
 */
void xiaoai_a2a_set_credentials(const char *user_id, const char *token,
                                const char *device_id);

/** @brief 当前自身 deviceId（内部静态缓冲，勿释放） */
const char *xiaoai_a2a_get_device_id(void);

/**
 * @brief 登录后刷新账号设备表（claw.relation.getdevicelist）。
 *        需在 xiaoai_a2a_login() 成功后调用。
 */
esp_err_t xiaoai_a2a_discover_devices(void);

/**
 * @brief 读取已发现设备表（内部静态数组，跨调用有效）。
 * @param out [out] 指向内部数组的指针
 * @return 设备数量；0 = 尚未 discover 或无设备
 */
int xiaoai_a2a_get_devices(const xiaoai_a2a_device_t **out);

/**
 * @brief 初始化 A2A 客户端（懒连：首次 send 才建 wss）
 * @return ESP_OK 成功（不代表已登录）
 */
esp_err_t xiaoai_a2a_init(void);

/**
 * @brief 登录 MiTalk（fastlogin → missologin），拿 uuid/service_token
 * @return ESP_OK 已登录；否则错误
 */
esp_err_t xiaoai_a2a_login(void);

/**
 * @brief 发一条 Text 消息到目标设备（完整 sendMsg 帧：A2A 信封 device_extra + from_suid/to_suid）
 * @param to_device  目标 deviceId（v1:0:ud:... 或短码）；NULL=空
 * @param text       消息正文（如 "把手机音量调到30%"）
 * @return ESP_OK 服务端 code=0 收包成功；否则失败
 */
esp_err_t xiaoai_a2a_send_text(const char *to_device, const char *text);

/**
 * @brief 武装回包累积（#173 查询类结果播报）
 *        send 前调用；此后 WS 收到的手机 chatMsg/ssedata 推送会被
 *        分片重组并累积到内部 8KB 缓冲（按 cid/hello 过滤干扰帧）。
 */
void xiaoai_a2a_arm_reply(void);

/**
 * @brief 停止回包累积（发送失败/不需要结果时调用，幂等）
 */
void xiaoai_a2a_disarm_reply(void);

/**
 * @brief 等待手机回包完成（先 arm + send，再调本函数）
 * @param timeout_ms 最长等待；完成判据 = lastChunk:true 后 400ms 静默，
 *                   或 humanReadableResult 出现后 1s 静默，否则等到超时
 * @return 累积回包 JSON（内部缓冲，含多帧 \n 拼接）；无回包返回 NULL。
 *         返回后自动 disarm。
 */
const char *xiaoai_a2a_wait_reply(uint32_t timeout_ms);

/** @brief 当前是否已登录 */
bool xiaoai_a2a_logged_in(void);

/** @brief 销毁并释放（复用资源用，先保留）*/
void xiaoai_a2a_deinit(void);

#ifdef __cplusplus
}
#endif

#endif /* XIAOAI_A2A_H */