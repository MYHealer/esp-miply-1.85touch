/* xiaoai_router.c — Agent-first 路由引擎实现
 *
 * 核心机制: 先甩 agent，agent 拒了才走工具兜底。
 * 超越 xiaozhi/muse 的关键：拒答信号驱动的智能路由。
 */
#include "xiaoai_router.h"
#include "xiaoai_nlu.h"
#include "xiaoai_persona.h"
#include <string.h>
#include <stdio.h>

int xiaoai_route(xiaoai_router_cfg_t *cfg, const char *input,
                 char *out, size_t outlen, xiaoai_route_t *result) {
    if (!cfg || !input || !out || outlen < 2) return -1;

    xiaoai_route_t local;
    if (!result) result = &local;

    /* Step 1: NLU 预解析（快速判断是否工具域） */
    xiaoai_nlu_parse(input, result);

    /* Step 2: agent 直出优先（chat 域不需要工具） */
    if (result->domain == XIAOAI_CHAT) {
        if (cfg->agent_ask) {
            char agent_reply[2048];
            int rc = cfg->agent_ask(input, agent_reply, sizeof(agent_reply), cfg->user);
            if (rc == 0 && agent_reply[0]) {
                const xiaoai_persona_t *p = xiaoai_persona_get(cfg->persona);
                xiaoai_persona_format(out, outlen, agent_reply, "agent",
                                      XIAOAI_CHAT, p);
                return 0;
            }
        }
        /* agent 不可用 → 兜底提示 */
        const xiaoai_persona_t *p = xiaoai_persona_get(cfg->persona);
        snprintf(out, outlen, "%s", p->error);
        return -1;
    }

    /* Step 3: 工具域 → 先试 agent（可能 agent 现在能答） */
    if (cfg->agent_ask) {
        char agent_reply[2048];
        int rc = cfg->agent_ask(input, agent_reply, sizeof(agent_reply), cfg->user);
        if (rc == 0 && agent_reply[0] && !xiaoai_nlu_is_refusal(agent_reply)) {
            /* agent 能答 → 直出 */
            const xiaoai_persona_t *p = xiaoai_persona_get(cfg->persona);
            xiaoai_persona_format(out, outlen, agent_reply, "agent",
                                  result->domain, p);
            return 0;
        }
        /* agent 拒答 → 记录到 result */
        if (agent_reply[0]) {
            result->is_refusal = true;
        }
    }

    /* Step 4: 工具兜底 */
    result->need_tool = true;
    if (cfg->tool_exec) {
        char tool_reply[1024];
        int rc = cfg->tool_exec(result->domain, result->action,
                                result, tool_reply, sizeof(tool_reply), cfg->user);
        if (rc == 0 && tool_reply[0]) {
            const xiaoai_persona_t *p = xiaoai_persona_get(cfg->persona);
            xiaoai_persona_format(out, outlen, tool_reply, "tool",
                                  result->domain, p);
            return 0;
        }
    }

    /* Step 5: 兜底失败 */
    const xiaoai_persona_t *p = xiaoai_persona_get(cfg->persona);
    snprintf(out, outlen, "%s", p->error);
    return -1;
}
