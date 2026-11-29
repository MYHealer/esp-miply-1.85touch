/* xiaoai_persona.h — 语音人格层 */
#ifndef XIAOAI_PERSONA_H
#define XIAOAI_PERSONA_H

#include "xiaoai_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 获取预设人设 */
const xiaoai_persona_t *xiaoai_persona_get(xiaoai_persona_id_t id);

/** 风格化回复文本
 *  @param out      输出缓冲区
 *  @param outlen   缓冲区大小
 *  @param text     原始回复
 *  @param source   "agent" 或 "tool"
 *  @param domain   域
 *  @param persona  人设
 *  @return 输出长度
 */
size_t xiaoai_persona_format(char *out, size_t outlen, const char *text,
                             const char *source, xiaoai_domain_t domain,
                             const xiaoai_persona_t *persona);

/** 生成 TTS 参数 JSON 字符串 */
size_t xiaoai_persona_tts_json(char *out, size_t outlen,
                               const xiaoai_persona_t *persona);

#ifdef __cplusplus
}
#endif

#endif /* XIAOAI_PERSONA_H */
