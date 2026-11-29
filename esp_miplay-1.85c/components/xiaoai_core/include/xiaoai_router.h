/* xiaoai_router.h — Agent-first 路由引擎 */
#ifndef XIAOAI_ROUTER_H
#define XIAOAI_ROUTER_H

#include "xiaoai_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 路由回调：调用云端 API，返回结果文本 */
typedef int (*xiaoai_agent_fn)(const char *question, char *reply, size_t len, void *user);
typedef int (*xiaoai_tool_fn)(xiaoai_domain_t domain, xiaoai_action_t action,
                              const xiaoai_route_t *route, char *reply, size_t len, void *user);

typedef struct {
    xiaoai_agent_fn agent_ask;   /* agent-api 问答 */
    xiaoai_tool_fn  tool_exec;   /* 工具执行器 */
    xiaoai_persona_id_t persona; /* 当前人设 */
    void *user;                  /* 用户数据 */
} xiaoai_router_cfg_t;

/**
 * @brief Agent-first 路由主入口
 *
 * 流程: agent_ask() → is_refusal? → classify → tool_exec() → persona → 输出
 *
 * @param cfg   路由配置
 * @param input 用户输入
 * @param out   最终 TTS 文本
 * @param outlen 缓冲区大小
 * @param result 路由结果（可选，输出详细信息）
 * @return 0=成功
 */
int xiaoai_route(xiaoai_router_cfg_t *cfg, const char *input,
                 char *out, size_t outlen, xiaoai_route_t *result);

#ifdef __cplusplus
}
#endif

#endif /* XIAOAI_ROUTER_H */
