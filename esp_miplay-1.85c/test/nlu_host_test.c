/*
 * nlu_host_test.c — xiaoai_nlu.c Host 回归驱动（零漂移：编译同一份源码）
 *
 * 编译:  gcc -O2 -I../../components/xiaoai_core/include nlu_host_test.c ../components/xiaoai_core/src/xiaoai_nlu.c -o nlu_host_test.exe
 * 运行:  ./nlu_host_test.exe
 *
 * 用例来源: 小爱 MCP xiaoai_local_nlu 金样 + 衍生 + 边界回归。
 * 期望:  domain 用 xiaoai_types.h 枚举值，action 用 xiaoai_actions 枚举值。
 */
#include "xiaoai_nlu.h"
#include <stdio.h>
#include <string.h>

static int s_pass = 0, s_fail = 0;

#define CHECK_D(text, expdom, msg)                                             \
    do {                                                                       \
        xiaoai_route_t r;                                                      \
        memset(&r, 0, sizeof(r));                                              \
        bool ok = xiaoai_nlu_parse((text), &r);                                \
        if (!ok || r.domain != (expdom)) {                                     \
            printf("FAIL [%s] dom=exp%d got%d ok=%d\n", (msg), (expdom), r.domain, ok); \
            s_fail++;                                                          \
        } else {                                                               \
            printf("PASS [%s] dom=%d\n", (msg), r.domain);                      \
            s_pass++;                                                          \
        }                                                                      \
    } while (0)

#define CHECK_DA(text, expdom, expact, msg)                                    \
    do {                                                                       \
        xiaoai_route_t r;                                                      \
        memset(&r, 0, sizeof(r));                                              \
        bool ok = xiaoai_nlu_parse((text), &r);                                \
        if (!ok || r.domain != (expdom) || r.action != (expact)) {              \
            printf("FAIL [%s] dom=exp%d got%d act=exp%d got%d ok=%d\n",        \
                   (msg), (expdom), r.domain, (expact), r.action, ok);          \
            s_fail++;                                                          \
        } else {                                                               \
            printf("PASS [%s] dom=%d act=%d\n", (msg), r.domain, r.action);     \
            s_pass++;                                                          \
        }                                                                      \
    } while (0)

#define CHECK_DAV(text, expdom, expact, expval, msg)                           \
    do {                                                                       \
        xiaoai_route_t r;                                                      \
        memset(&r, 0, sizeof(r));                                              \
        bool ok = xiaoai_nlu_parse((text), &r);                                \
        if (!ok || r.domain != (expdom) || r.action != (expact) ||              \
            r.value != (expval)) {                                             \
            printf("FAIL [%s] dom=exp%d got%d act=exp%d got%d val=exp%d got%d ok=%d\n", \
                   (msg), (expdom), r.domain, (expact), r.action,               \
                   (expval), r.value, ok);                                      \
            s_fail++;                                                          \
        } else {                                                               \
            printf("PASS [%s] dom=%d act=%d val=%d\n", (msg), r.domain, r.action, r.value); \
            s_pass++;                                                          \
        }                                                                      \
    } while (0)

int main(void)
{
    /* ── 家居命令（MCP 金样）── */
    CHECK_DA("关闭台灯", XIAOAI_HOME, XIAOAI_ACT_LIGHT_OFF, "关灯 台灯");
    CHECK_DA("打开台灯", XIAOAI_HOME, XIAOAI_ACT_LIGHT_ON,  "开灯 台灯");
    CHECK_DA("关闭灯",   XIAOAI_HOME, XIAOAI_ACT_LIGHT_OFF, "关 灯泛称");
    CHECK_DA("打开灯",   XIAOAI_HOME, XIAOAI_ACT_LIGHT_ON,  "开 灯泛称");
    CHECK_DA("关灯",     XIAOAI_HOME, XIAOAI_ACT_LIGHT_OFF, "关灯(短)");
    CHECK_DA("开灯",     XIAOAI_HOME, XIAOAI_ACT_LIGHT_ON,  "开灯(短)");
    CHECK_DA("把灯调亮一点", XIAOAI_HOME, XIAOAI_ACT_SET_BRIGHTNESS, "调亮");
    CHECK_DA("把灯调暗一点", XIAOAI_HOME, XIAOAI_ACT_SET_BRIGHTNESS, "调暗");
    CHECK_DAV("调暗一点", XIAOAI_HOME, XIAOAI_ACT_SET_BRIGHTNESS, 30, "调暗默认30");
    CHECK_DAV("调亮一点", XIAOAI_HOME, XIAOAI_ACT_SET_BRIGHTNESS, 80, "调亮默认80");
    CHECK_DA("亮度调到50",   XIAOAI_HOME, XIAOAI_ACT_SET_BRIGHTNESS, "亮度50");
    CHECK_DAV("把台灯亮度调到50%", XIAOAI_HOME, XIAOAI_ACT_SET_BRIGHTNESS, 50, "亮度50%");
    CHECK_DA("色温调到暖光", XIAOAI_HOME, XIAOAI_ACT_SET_COLOR_TEMP, "色温暖");
    CHECK_DA("色温调到冷光", XIAOAI_HOME, XIAOAI_ACT_SET_COLOR_TEMP, "色温冷");
    CHECK_DA("暖光",         XIAOAI_HOME, XIAOAI_ACT_SET_COLOR_TEMP, "暖光单独");
    CHECK_DA("冷光",         XIAOAI_HOME, XIAOAI_ACT_SET_COLOR_TEMP, "冷光单独");

    /* ── 手环其它域（金样 cross-check）── */
    CHECK_DA("设置一个明早7点的闹钟", XIAOAI_PHONE, XIAOAI_ACT_SET_ALARM, "闹钟");
    CHECK_DAV("倒计时5分钟", XIAOAI_PHONE, XIAOAI_ACT_SET_COUNTDOWN, 5, "倒计时");
    CHECK_DA("把音量调到30", XIAOAI_PHONE, XIAOAI_ACT_SET_VOLUME, "音量");
    CHECK_DAV("音量30", XIAOAI_PHONE, XIAOAI_ACT_SET_VOLUME, 30, "音量值");

    /* ── 云数据 ── */
    CHECK_DA("看一下我的笔记", XIAOAI_CLOUD, XIAOAI_ACT_QUERY_NOTES, "查笔记");
    CHECK_DA("明天的日程",     XIAOAI_CLOUD, XIAOAI_ACT_QUERY_CALENDAR, "查日程");

    /* ── 音乐 ── */
    CHECK_DA("播放周杰伦的歌", XIAOAI_MEDIA, XIAOAI_ACT_MUSIC_SEARCH, "播歌");
    CHECK_DA("下一首",         XIAOAI_MEDIA, XIAOAI_ACT_NEXT_TRACK, "下一首");

    /* ── 对话（应 CHAT，不入域命令误执行）── */
    CHECK_D("今天天气怎么样",    XIAOAI_CHAT, "天气问句→CHAT");
    CHECK_D("你好",              XIAOAI_CHAT, "寒暄→CHAT");
    CHECK_D("你是谁",            XIAOAI_CHAT, "问身份→CHAT");
    CHECK_D("你会做什么",        XIAOAI_CHAT, "问能力→CHAT");
    CHECK_D("谢谢",              XIAOAI_CHAT, "致谢→CHAT");
    CHECK_D("再见",              XIAOAI_CHAT, "告别→CHAT");
    CHECK_D("什么是微服务",      XIAOAI_CHAT, "知识→CHAT");
    CHECK_D("怎么调亮台灯",      XIAOAI_CHAT, "问方法→CHAT");
    CHECK_D("我想学做饭",        XIAOAI_CHAT, "愿望→CHAT");
    CHECK_D("写一首诗",          XIAOAI_CHAT, "创作→CHAT");
    CHECK_D("晚上吃什么好",      XIAOAI_CHAT, "建议→CHAT");

    /* ── 否定指令（应在域，但明确 off）── */
    CHECK_DA("不要开灯",       XIAOAI_HOME, XIAOAI_ACT_LIGHT_OFF, "不要开灯→关");
    CHECK_DA("别关灯",         XIAOAI_HOME, XIAOAI_ACT_LIGHT_ON,  "别关灯→开");
    CHECK_DA("别关台灯",       XIAOAI_HOME, XIAOAI_ACT_LIGHT_ON,  "别关台灯→开");
    CHECK_D("不要放歌",        XIAOAI_CHAT, "不要放歌→CHAT(现有)");

    /* ── 命令加"了/的/吧"口语 ── */
    CHECK_DA("帮我关一下灯",   XIAOAI_HOME, XIAOAI_ACT_LIGHT_OFF, "帮我关一下灯");
    CHECK_DA("把台灯打开吧",   XIAOAI_HOME, XIAOAI_ACT_LIGHT_ON,  "把台灯打开吧");
    CHECK_DA("开下灯",         XIAOAI_HOME, XIAOAI_ACT_LIGHT_ON,  "开下灯");
    CHECK_DA("把灯关了吧",     XIAOAI_HOME, XIAOAI_ACT_LIGHT_OFF, "把灯关了吧");

    /* ── 空调/风扇（HOME 更多设备）── */
    CHECK_DA("打开空调",       XIAOAI_HOME, XIAOAI_ACT_SET_TARGET_TEMP, "开空调(温度)");
    CHECK_DA("把空调调到26度", XIAOAI_HOME, XIAOAI_ACT_SET_TARGET_TEMP, "空调26");
    CHECK_DAV("空调调到26度",  XIAOAI_HOME, XIAOAI_ACT_SET_TARGET_TEMP, 26, "空调26值");
    CHECK_DA("风速调大点",     XIAOAI_HOME, XIAOAI_ACT_SET_FAN_SPEED, "风速");
    CHECK_DA("打开风扇",       XIAOAI_HOME, XIAOAI_ACT_SET_FAN_SPEED, "风扇(→风速)");

    /* ── 全屋/场景 ── */
    CHECK_DA("全屋关灯",       XIAOAI_HOME, XIAOAI_ACT_LIGHT_ALL_OFF, "全屋关");
    CHECK_DA("全屋开灯",       XIAOAI_HOME, XIAOAI_ACT_LIGHT_ALL_ON,  "全屋开");
    CHECK_DA("回家模式",       XIAOAI_HOME, XIAOAI_ACT_SCENE_RUN, "回家场景");

    /* ── 身份/寒暄仍 CHAT（防回归）── */
    CHECK_D("你好",   XIAOAI_CHAT, "你好→CHAT");
    CHECK_D("你是谁", XIAOAI_CHAT, "你是谁→CHAT");

    printf("\n== 结果: %d pass, %d fail ==\n", s_pass, s_fail);
    return s_fail > 0 ? 1 : 0;
}