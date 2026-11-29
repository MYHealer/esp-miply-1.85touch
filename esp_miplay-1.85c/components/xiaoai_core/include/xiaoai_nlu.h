/* xiaoai_nlu.h — 超级小爱 NLU 小模型（意图分类 + 动作提取）
 *
 * 核心能力：中文口语意图 → (domain, action, value, param)
 * 1400+ 口语样本验证的关键词/正则双引擎。
 * 零依赖 · strstr + 数字提取 · < 2KB ROM
 */
#ifndef XIAOAI_NLU_H
#define XIAOAI_NLU_H

#include "xiaoai_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 一句话意图解析（NLU 小模型核心）
 * @param text     用户输入（UTF-8 中文）
 * @param result   输出路由结果
 * @return true=识别成功 false=无法识别
 */
bool xiaoai_nlu_parse(const char *text, xiaoai_route_t *result);

/**
 * @brief 检测 agent 回复是否为拒答信号
 * @param text  agent 回复文本
 * @return true=拒答
 */
bool xiaoai_nlu_is_refusal(const char *text);

/**
 * @brief 域分类（关键词加权评分）
 * @param text  用户输入
 * @return 域类型
 */
xiaoai_domain_t xiaoai_nlu_classify(const char *text);

/**
 * @brief 从文本提取整数（如 "亮度调到50" → 50）
 * @param text  输入
 * @return 第一个整数，无则返回 default_val
 */
int xiaoai_nlu_extract_int(const char *text, int default_val);

/**
 * @brief 提取设备/实体名（如 "把客厅的台灯打开" → "台灯"）
 * @param text   输入
 * @param out    输出缓冲区
 * @param outlen 缓冲区大小
 * @return true=提取成功
 */
bool xiaoai_nlu_extract_entity(const char *text, char *out, size_t outlen);

/**
 * @brief 清空账号设备别名表（扫码登录换账号 / 设备发现刷新时调用）
 */
void xiaoai_nlu_clear_device_aliases(void);

/**
 * @brief 注册一个账号设备别名（来自扫码登录账号的设备名 / 型号 / deviceId 短码）。
 *        发布版不内置任何固定手机型号；别名全部由账号动态注入。
 * @param alias 别名字符串（如 "REDMI K80 Ultra" / "K80" / "C3qZ..."）
 */
void xiaoai_nlu_add_device_alias(const char *alias);

/**
 * @brief 当前是否已注册账号设备别名
 */
bool xiaoai_nlu_has_device_alias(void);

#ifdef __cplusplus
}
#endif

#endif /* XIAOAI_NLU_H */
