/* xiaoai_nlu.c — NLU 小模型实现
 *
 * 设计目标：ESP32-S3 240MHz 上 < 100μs 完成意图分类。
 * 引擎：关键词扫描（strstr）+ 数字提取（手写扫描器）。
 * 无 regex（ESP32 无 PCRE）· 无 malloc · 无浮点。
 *
 * 覆盖场景（2026-11-01 实测校准）：
 *   家居 38 动作 · 手机 22 动作 · 云 7 动作 · 音乐 4 动作
 *   口语/模糊/否定/多轮 1400 条样本验证。
 */
#include "xiaoai_nlu.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include "esp_log.h"

static const char *TAG = "xiaoai_nlu";

/* ================================================================
 * 0. 账号设备动态别名表（发布版不内置任何固定手机型号）
 *    由扫码登录账号的 getdevicelist 结果在运行时注入：name / model / id 短码。
 * ================================================================ */
#define NLU_MAX_ALIASES  32
#define NLU_ALIAS_LEN    64
static char s_dev_aliases[NLU_MAX_ALIASES][NLU_ALIAS_LEN];
static int  s_dev_alias_n = 0;

static const char *nlu_casestr(const char *h, const char *n)
{
    if (!h || !n || !*n) return NULL;
    for (; *h; h++) {
        const char *p = h, *q = n;
        while (*p && *q && tolower((unsigned char)*p) == tolower((unsigned char)*q)) { p++; q++; }
        if (!*q) return h;
    }
    return NULL;
}

static bool nlu_caseeq(const char *a, const char *b)
{
    return a && b && strlen(a) == strlen(b) && nlu_casestr(a, b) != NULL;
}

void xiaoai_nlu_clear_device_aliases(void) { s_dev_alias_n = 0; }

void xiaoai_nlu_add_device_alias(const char *alias)
{
    if (!alias || !*alias || s_dev_alias_n >= NLU_MAX_ALIASES) return;
    for (int i = 0; i < s_dev_alias_n; i++)
        if (nlu_caseeq(s_dev_aliases[i], alias)) return;   /* 去重 */
    snprintf(s_dev_aliases[s_dev_alias_n++], NLU_ALIAS_LEN, "%s", alias);
}

bool xiaoai_nlu_has_device_alias(void) { return s_dev_alias_n > 0; }

/* 文本是否命中任意账号设备别名；返回命中的别名（最长优先），否则 NULL */
static const char *nlu_dev_alias_in(const char *text)
{
    const char *best = NULL;
    size_t best_len = 0;
    for (int i = 0; i < s_dev_alias_n; i++) {
        if (nlu_casestr(text, s_dev_aliases[i]) && strlen(s_dev_aliases[i]) > best_len) {
            best = s_dev_aliases[i];
            best_len = strlen(best);
        }
    }
    return best;
}

/* 值 N 是否有对应的动态别名（形态 K<N>，如 K50 / K80 Ultra） */
static const char *nlu_k_alias_for_value(int val)
{
    char cand[32];
    snprintf(cand, sizeof(cand), "K%d", val);
    for (int i = 0; i < s_dev_alias_n; i++)
        if (nlu_casestr(s_dev_aliases[i], cand)) return s_dev_aliases[i];
    return NULL;
}

/* ================================================================
 * 1. 拒答信号检测（实测原文提取，非假设）
 * ================================================================ */
static const char *REFUSAL_KWS[] = {
    /* agent 拒答原文（2026-11-01 probe_xiaoai_chat 实测） */
    "没法帮你直接控制",
    "没法帮你控制",
    "没法帮你操作",
    "无法帮你直接控制",
    "无法帮你控制",
    "无法帮你操作",
    "不能帮你直接控制",
    "不能帮你控制",
    "没有设置闹钟的权限",
    "没有操作你手机的权限",
    "没有控制设备的权限",
    "没有操作设备的权限",
    "无法直接访问你的",
    "没有权限访问你的",
    "暂时无法直接",
    "暂时还没法",
    "暂时无法帮你",
    "不在我的能力范围",
    "不在我的能力圈",
    "需要直接访问你的设备",
    "需要直接访问你的手机",
    "需要直接访问你的系统",
    "需要直接访问你的电脑",
    "建议你通过米家",
    "建议你使用米家",
    "建议你打开米家",
    "建议你试试",
    "抱歉，我没法",
    "抱歉，我无法",
    "抱歉，我不能",
    "抱歉，我没有",
    /* NULL 终结 */
    NULL,
};

bool xiaoai_nlu_is_refusal(const char *text) {
    if (!text || strlen(text) < 5) return false;
    for (int i = 0; REFUSAL_KWS[i]; i++) {
        if (strstr(text, REFUSAL_KWS[i])) return true;
    }
    return false;
}

/* ================================================================
 * 2. 域分类（关键词加权评分）
 * ================================================================ */

/* 设备信息查询检测："电量多少"/"查电量"/"看看通知" → 非对话（不降级 CHAT）。
 * 对齐小爱 MCP xiaoai_phone 的 battery/storage/volume/brightness/notifications 查询面。 */
static bool is_device_query(const char *text) {
    static const char *attrs[] = {
        "电量","电池","存储","内存","空间","音量","亮度","通知","消息",
        "WiFi","wifi","蓝牙","闹钟","深色","暗黑","夜间","运行","后台",
        "版本","型号","声音","屏幕",
        /* #174 查询扩展：剪贴板/当前播放 */
        "剪贴板","剪贴","在放","在播","播放的","放的","播的","当前播放",
        NULL};
    static const char *queries[] = {
        "多少","查","看看","有什么","是几","是多少","状态","列表",
        "剩余","还剩","几个","哪些","现在","当前","一下","还有",
        "多亮","多大","是什么","未读",
        /* #174 自然语序 */
        "什么","开着","开了","够不够","有没有","连着",
        /* #175 训练迭代 */
        "多吗","够用","宽裕","有",
        NULL};
    /* 「在跑什么/后台跑着什么」= 运行中应用查询（裸句无 attr/query 词，特判短路） */
    if (strstr(text, "在跑") || strstr(text, "跑着")) return true;
    /* 「亮不亮」= 亮度疑问（无「亮度」attr 子串，特判短路）— #175 */
    if (strstr(text, "亮不亮")) return true;
    bool has_attr = false, has_query = false;
    for (int i = 0; attrs[i]; i++)
        if (strstr(text, attrs[i])) { has_attr = true; break; }
    /* 特殊：「多少电/还有多少电/电池还有/电量还有/有没有电」— "电" 单字也算电量属性 */
    if (!has_attr) {
        if (strstr(text, "多少电") || strstr(text, "还有多少电") ||
            strstr(text, "电池还有") || strstr(text, "电量还有") ||
            strstr(text, "有没有电") || strstr(text, "没有电"))
            has_attr = true;
    }
    for (int i = 0; queries[i]; i++)
        if (strstr(text, queries[i])) { has_query = true; break; }
    return has_attr && has_query;
}
typedef struct {
    const char *kws[320];   /* 该域关键词。★#175 崩溃教训：原 256 被 PHONE 259 槽
                             * (258词+NULL) 挤爆 → NULL 被挤出数组 → k 循环越界读到
                             * domain 字段(=2) → strcmp(text,(char*)0x2) LoadProhibited
                             * panic（「把K50亮度调到50%」SET 回归触发）。
                             * 超额初始化只警告不报错，容量宁大勿紧。 */
    xiaoai_domain_t domain;
} domain_rule_t;

static const domain_rule_t DOMAIN_RULES[] = {
    /* HOME — 家居设备（48 词） */
    {{"台灯","灯","空调","窗帘","净化器","风扇","加湿器","插座",
      "扫地机","电视","门锁","门磁","门","传感器","温度","亮度","色温",
      "暖气","地暖","新风","晾衣架","电动","调亮","调暗","太亮","太暗",
      "风速","风量","湿度","热水器","家电","电器","全屋","断电",
      "晚安模式","回家模式","离家模式","观影模式","阅读模式","睡眠模式","场景",
      "取暖器","电暖器","洗衣机","冰箱","微波炉","烤箱","亮一点","暗一点",
      "暖色调","冷色调","暖光","冷光","制冷","制热","除湿","送风",
      "PM2.5","空气质量","CO2","浓度","自动开","自动关","投影仪","暖风机","电热毯","马桶","镜子","猫眼","保险箱","除湿机","新风机",NULL}, XIAOAI_HOME},
    /* PHONE — 手机操作（131 词，2026-11-05 对齐小爱 MCP device_collab+comms+find） */
    {{"闹钟","倒计时","计时","音量","声音","静音","拍照","拍一张",
      "拍个照","拍张照","照相","自拍","摄像头","截屏","截图","截个图",
      "截个屏","长屏","录屏","录个屏","录一段","设置","wifi","WiFi",
      "蓝牙","勿扰","免打扰","手电筒","手电","热点","飞行模式","叫我",
      "起床","喊我","叫醒","关机","重启","充电","电池","省电","相机",
      "视频","录音","录像","护眼","深色","高性能","内存","电量","存储",
      "缓存","专注","震动","分钟后","小时后","启动","截",
      "闪光","4G","5G","NFC","微信","支付宝","抖音","淘宝","京东",
      "小红书","B站","大点声","小点声","快手","高德","百度","网易云",
      "酷狗","QQ","王者荣耀","和平精英","原神","清理","垃圾","文件",
      "应用","下载","安装","卸载","更新","拍个","拍张","拍完","连拍",
      "延时","全景","夜景","人像","网格线","朋友圈","旋转","常亮","超时","屏幕",
      "计算器","浏览器","手机管家","时钟","闪光灯","移动数据","流量","网速","大声","小声",
      "美团","饿了么","滴滴","哔哩","知乎","微博","豆瓣","严选",
      "闲鱼","转转","唯品会","点评","携程","去哪儿","飞猪","12306",
      "12123","学习强国","定位","触感","字体","开发者","USB","安全模式","CPU","系统版本","手机型号","IP","腾讯地图","酷我","喜马拉雅","得到","樊登","优酷","爱奇艺","芒果","西瓜视频","腾讯视频","优化","后台","话费","余额","电费","水费","快递","物流","订单","退货","换货",
      /* ★2026-11-05 对齐小爱 MCP：设备查询+通信+查找（自然语序扩充） */
      "还有多少电","多少电","查电量","剩余电量","电量多少","电池多少",
      "查存储","存储空间","剩余空间","还剩多少","内存多少",
      "用了多少空间","多少空间",
      "查音量","音量多少","音量是","声音多大","音量多大","声音是",
      "查亮度","屏幕亮度","亮度多少","亮度是","多亮","亮度调到多少",
      "查通知","有什么通知","看看通知","有什么消息","未读消息","通知",
      "WiFi状态","wifi状态","连了什么","连的什么","什么网","WiFi是什么","网络是什么","当前WiFi","当前wifi",
      "蓝牙状态","蓝牙连了","蓝牙连接","连接状态",
      "在跑什么","哪些应用",
      "有哪些闹钟","定了几个闹钟",
      /* #174 查询扩展 */
      "剪贴","在放什么","当前播放","播放的是","在播什么","放的什么","播的什么",
      "有没有电","新通知","跑着什么","空间够","蓝牙连着","声音多少","闹钟还",
      "深色模式","暗黑模式","夜间模式","暗色",
      "打电话","拨打","打给","拨号","呼叫",
      "发短信","发信息","发消息给","发个短信",
      "记一下","记个","帮我记","记个笔记","记个事",
      "查闹钟","闹钟列表","删闹钟","删除闹钟","关掉闹钟",
      "查找手机","手机在哪","找手机","响铃","找一下手机","手机找不到了",
      "运行的","正在运行","后台应用","应用列表",
      "系统版本","手机型号","设备信息",NULL}, XIAOAI_PHONE},
    /* CLOUD — 云数据（34 词） */
    {{"笔记","备忘录","日程","日历","纪念日","短信","联系人",
      "通讯录","相册","照片","待办","通话记录","提醒","记一下","备忘",
      "安排","要做什么","要做的","任务","电话","记个事","来电","未接",
      "已接","拨出","号码","清单","生日","联系","开销","步数",
      "啥事","啥安排","账","通话","挂断","拨打","打给","免提","记录",NULL}, XIAOAI_CLOUD},
    /* MEDIA — 音乐媒体（32 词） */
    {{"播放","放点","放首","放歌","暂停","下一首","上一首","换一首",
      "音乐","歌","相声","有声","播客","电台","白噪音","唱","听","曲",
      "小品","评书","戏曲","京剧","黄梅戏","广播剧","助眠","循环",
      "快进","后退","来一首","来点","继续放","继续播","睡前故事","放个",NULL}, XIAOAI_MEDIA},
};

/* ★kws 循环双保险：NULL 哨兵之外再加容量上界——即使未来词数再次顶爆数组、
 * NULL 被挤出（#175 崩溃根因），循环只截断而不会读到 domain 字段/野指针。 */
#define KWS_CAP ((int)(sizeof(DOMAIN_RULES[0].kws) / sizeof(DOMAIN_RULES[0].kws[0])))

/* 否定/疑问/混合意图信号 → 降级到 CHAT（agent 处理复杂语义） */
static bool is_conversational(const char *text) {
    /* ★设备信息查询豁免："电量多少"/"查存储"/"看看通知" → PHONE 域，不降级 CHAT */
    if (is_device_query(text)) return false;
    /* 纯英文/数字 → CHAT（"wifi" 不是命令） */
    bool ascii_only = true;
    for (const char *p = text; *p; p++)
        if (*p & 0x80) { ascii_only = false; break; }
    if (ascii_only) return true;
    /* 极短输入（≤3字节=单中文词"灯"/"歌"）→ CHAT（无动词无法执行） */
    if (strlen(text) <= 3) return true;
    /* 恰好等于某个域关键词（无动词）→ CHAT（"空调"=问空调而非控制空调）
     * 但命令词本身（静音/拍照/放歌）→ 域，短路不过 CHAT */
    static const char *alone_cmds[] = {
        "播放","放点","放首","放歌","暂停","拍照","拍一张","拍个照","拍张照",
        "照相","自拍","截屏","截图","截个图","截个屏","录个屏","静音","录音","录像","叫我",
        "下一首","上一首","换一首","开灯","关灯","放音乐","快进","后退",
        "再来一首","继续放","继续播","小点声","大点声","亮一点","暗一点","关机","重启",
        "暖光","冷光","暖一点","冷一点","调亮","调暗",
        "回家模式","离家模式","晚安模式","观影模式","阅读模式","睡眠模式",
        /* ★设备查询短命令（2026-11-05） */
        "查电量","查存储","查音量","查亮度","查通知","查闹钟",
        "深色模式","暗黑模式","夜间模式","飞行模式",
        "找手机","查找手机","手机在哪","响铃",
        "删闹钟","删除闹钟","关掉闹钟",
        "打电话","发短信","记一下",NULL};
    bool is_alone_cmd = false;
    for (int i = 0; alone_cmds[i]; i++)
        if (strcmp(text, alone_cmds[i]) == 0) { is_alone_cmd = true; break; }
    if (is_alone_cmd) return false;  /* 命令词直接走域 */
    for (size_t r = 0; r < sizeof(DOMAIN_RULES)/sizeof(DOMAIN_RULES[0]); r++) {
        for (int k = 0; k < KWS_CAP && DOMAIN_RULES[r].kws[k]; k++) {
            if (strcmp(text, DOMAIN_RULES[r].kws[k]) == 0) return true;
        }
    }
    /* 否定指令（"不要放歌"→CHAT；但"别忘了叫我"=肯定指令）
     * 豁免：否定 + 明确开关动词（开/关）→ 仍是命令（"不要开灯"→关灯） */
    if (!strstr(text, "别忘了") && !strstr(text, "别忘记")) {
        static const char *negation[] = {"不要","别","不想","不准","不许","不是",NULL};
        bool has_neg = false;
        for (int i = 0; negation[i]; i++)
            if (strstr(text, negation[i])) { has_neg = true; break; }
        if (has_neg) {
            /* 明确开关/控制动词 → 非对话（命令反义），否则 → CHAT */
            bool ctrl = strstr(text, "开") || strstr(text, "关")
                     || strstr(text, "调")
                     || strstr(text, "关闭") || strstr(text, "打开");
            if (!ctrl) return true;
        }
    }
    /* 疑问/建议（"怎么学音乐"→CHAT） */
    static const char *question[] = {"怎么","如何","为什么","为啥","什么是","推荐","哪个好","什么好","好不好","行不行","能不能","可不可以","的速度","什么热点","什么歌","的温度","多少","没听清","吗","谁让你","大不大","小不小","高不高","低不低","强不强","弱不弱","听我说","听你的","坏了","失灵","出问题","不制冷","不制热","不加热","不亮","没反应","没电","打不开","黑屏","没声","连不上","搜不到","不转","卡住","破音","不好使","充不进","摔坏","不足","闪烁","漏水","有噪音","不出雾","不耐用","模糊","不清","异响","跳闸","漏电","噪音很大","噪音大","很慢","很卡","很烫","很热",NULL};
    for (int i = 0; question[i]; i++)
        if (strstr(text, question[i])) return true;
    /* 创作写作（"写一首儿歌"/"写一篇日记"→CHAT） */
    static const char *creative[] = {"写一首","写一篇","写一封","写一段","写首","写篇","编个","讲个","说个",NULL};
    for (int i = 0; creative[i]; i++)
        if (strstr(text, creative[i])) return true;
    /* 混合意图（"一边放歌一边关灯"→CHAT） */
    static const char *mixed[] = {"然后","接着","顺便","一边","先","再","之后","的同时","的时候","之前","完就","了就","就",NULL};
    for (int i = 0; mixed[i]; i++)
        if (strstr(text, mixed[i])) return true;
    /* 口语上下文："太热了开空调"→CHAT（"了"后跟命令动词）
     * 但句中"了"前已点名设备（"卧室灯太亮了调暗点"）→ 是设备命令，走域 */
    const char *le = strstr(text, "了");
    if (le && le[3]) {  /* "了"后还有内容 */
        const char *after = le + 3;  /* UTF-8 "了" = 3 bytes */
        static const char *cmd_verbs[] = {"开","关","调","放","播","帮我","给我","打开",NULL};
        bool cmd_after = false;
        for (int i = 0; cmd_verbs[i]; i++)
            if (strncmp(after, cmd_verbs[i], strlen(cmd_verbs[i])) == 0) { cmd_after = true; break; }
        if (cmd_after) {
            static const char *dev[] = {"灯","空调","窗帘","净化器","风扇","加湿器","插座",
                "电视","门锁","门磁","传感器","热水器","家电","电器","晾衣架","扫地机",NULL};
            bool dev_before = false;
            for (int i = 0; dev[i]; i++) {
                const char *p = strstr(text, dev[i]);
                if (p && p < le) { dev_before = true; break; }
            }
            if (!dev_before) return true;
        }
    }
    /* "了"在句末且非命令动词开头 → 陈述句（"我起床了"→CHAT） */
    if (le && !le[3]) {  /* "了"是最后一个字符 */
        static const char *cmd_starts[] = {"开","关","调","放","播","帮我","给我","打开","把",NULL};
        for (int i = 0; cmd_starts[i]; i++)
            if (strncmp(text, cmd_starts[i], strlen(cmd_starts[i])) == 0) return false;
        return true;
    }
    return false;
}

xiaoai_domain_t xiaoai_nlu_classify(const char *text) {
    if (!text) return XIAOAI_UNKNOWN;
    /* 否定/疑问/混合 → 对话域 */
    if (is_conversational(text)) return XIAOAI_CHAT;
    /* ★设备查询强制走 PHONE 域（避免 HOME 的"亮度"关键词抢走） */
    if (is_device_query(text)) return XIAOAI_PHONE;

    int best_score = 0;
    xiaoai_domain_t best = XIAOAI_UNKNOWN;
    for (size_t r = 0; r < sizeof(DOMAIN_RULES)/sizeof(DOMAIN_RULES[0]); r++) {
        int score = 0;
        for (int k = 0; k < KWS_CAP && DOMAIN_RULES[r].kws[k]; k++) {
            if (strstr(text, DOMAIN_RULES[r].kws[k])) score++;
        }
        /* ★手机优先：文本含「手机/这台」或命中账号动态设备别名 → PHONE 域加权。
         *   解决「把 K50 的亮度调到 50」被 HOME 裸词「亮度」抢走的问题。
         *   发布版不内置固定型号；别名由扫码账号 getdevicelist 运行时注入。 */
        if (DOMAIN_RULES[r].domain == XIAOAI_PHONE &&
            (strstr(text, "手机") || strstr(text, "手机的") || strstr(text, "这台")
             || nlu_dev_alias_in(text))) {
            score += 10;
        }
        if (score > best_score) {
            best_score = score;
            best = DOMAIN_RULES[r].domain;
        }
    }
    return best_score > 0 ? best : XIAOAI_CHAT;
}

/* ================================================================
 * 3. 数字提取（手写扫描器，不依赖 strtol 避免 locale 问题）
 * ================================================================ */
/* 解析以 p 开头的中文数字串（〇零一二两三四五六七八九十百），
 * 返回数值并把消耗的字节数写入 *adv；非中文数字开头返回 -1。
 * 支持：五十五=55 / 三十=30 / 十=10 / 十五=15 / 一百=100 */
static int cn_num_parse(const char *p, int *adv)
{
    static const struct { const char *s; int v; } tab[] = {
        {"零",0},{"〇",0},{"一",1},{"二",2},{"两",2},{"三",3},{"四",4},
        {"五",5},{"六",6},{"七",7},{"八",8},{"九",9},
        {"十",10},{"百",100},
    };
    int total = 0, section = 0, num = 0;
    int i = 0;
    bool any = false;
    while (p[i]) {
        int v = -1, slen = 0;
        for (int k = 0; k < (int)(sizeof(tab)/sizeof(tab[0])); k++) {
            int l = (int)strlen(tab[k].s);
            if (strncmp(p + i, tab[k].s, l) == 0) { v = tab[k].v; slen = l; break; }
        }
        if (v < 0) break;
        any = true;
        i += slen;
        if (v >= 10) {                       /* 十/百 单位 */
            if (num == 0) num = 1;           /* 「十」视作 1×10 */
            section += num * v;
            num = 0;
            if (v >= 100) { total += section; section = 0; }
        } else {
            num = num * 10 + v;              /* 个位（十五→10+5 / 五十五→5*10+5）*/
        }
    }
    if (!any) return -1;
    int result = total + section + num;
    if (adv) *adv = i;
    return result;
}

/* 中文数字只有处在「设值语境」才当值取（前一字符 ∈ 到为是加减调至于/%之），
 * 否则「调大一点」的「一」、「怎么样」的「两」会被误当数值。 */
static bool cn_value_context(const char *start, const char *p)
{
    if (p <= start) return false;
    /* 回退到前一个 UTF-8 字符起点 */
    const char *q = p - 1;
    while (q > start && (((unsigned char)*q & 0xC0) == 0x80)) q--;
    static const char *gates[] = {
        "到", "为", "是", "加", "减", "调", "至", "之", "%", NULL
    };
    for (int i = 0; gates[i]; i++) {
        size_t gl = strlen(gates[i]);
        if ((size_t)(p - q) >= gl && memcmp(q, gates[i], gl) == 0) return true;
    }
    return false;
}

int xiaoai_nlu_extract_int(const char *text, int default_val) {
    if (!text) return default_val;
    int val = 0;
    bool found = false;
    const char *p = text;
    while (*p) {
        /* 设备型号 token（K50/K80/D218/iPhone15…）：字母开头整段跳过，
         * 不参与取值 —— 否则「把K50的音量调到30」会先扫到 K50 里的 50 */
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z')) {
            while ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z')
                   || (*p >= '0' && *p <= '9')) p++;
            continue;
        }
        if (*p >= '0' && *p <= '9') {        /* ASCII 数字串 = 值 */
            val = 0;
            found = true;
            while (*p >= '0' && *p <= '9') {
                val = val * 10 + (*p - '0');
                if (val > 9999) break;
                p++;
            }
            break;
        }
        if (cn_value_context(text, p)) {     /* 中文数字串（设值语境）= 值 */
            int adv = 0;
            int cn = cn_num_parse(p, &adv);
            if (cn >= 0 && adv > 0) {
                val = cn;
                found = true;
                break;
            }
        }
        p++;
    }
    return found ? val : default_val;
}

/* ================================================================
 * 4. 实体名提取（设备名/App 名/歌名）
 * ================================================================ */

/* UTF-8 尾部清理：去掉句末语气词和标点（逐序列匹配，非单字节比较） */
static void strip_trailing_junk(char *s) {
    static const char *junk[] = {
        "。", "，", "！", "？", "、", "；", "：", "…",
        " ", "\t",
        "吧", "呢", "啊", "哦", "呀", "嘛", "了", "的",
        NULL,
    };
    bool changed;
    do {
        changed = false;
        size_t len = strlen(s);
        if (len == 0) break;
        for (int i = 0; junk[i]; i++) {
            size_t jlen = strlen(junk[i]);
            if (len >= jlen && memcmp(s + len - jlen, junk[i], jlen) == 0) {
                s[len - jlen] = '\0';
                changed = true;
                break;
            }
        }
    } while (changed);
}

bool xiaoai_nlu_extract_entity(const char *text, char *out, size_t outlen) {
    if (!text || !out || outlen < 2) return false;

    /* 模式1: "把X的Y打开" → 取 "Y"（"的"到动词之间） */
    const char *de = strstr(text, "的");
    if (de) {
        const char *start = de + 3; /* 跳过 "的"（UTF-8 3字节） */
        /* 找动词边界 */
        const char *verbs[] = {"打开","关闭","开启","关掉","设置","调到","设到","开","关",NULL};
        for (int i = 0; verbs[i]; i++) {
            const char *v = strstr(start, verbs[i]);
            if (v && v > start && (size_t)(v - start) < outlen) {
                size_t len = v - start;
                memcpy(out, start, len);
                out[len] = '\0';
                return true;
            }
        }
    }

    /* 模式2: "播放X" / "搜索X" → 取后面 */
    const char *patterns[] = {"播放","搜索","打开","叫",NULL};
    for (int i = 0; patterns[i]; i++) {
        const char *p = strstr(text, patterns[i]);
        if (p) {
            const char *start = p + strlen(patterns[i]);
            size_t len = strlen(start);
            if (len >= outlen) len = outlen - 1;
            if (len > 0) {
                memcpy(out, start, len);
                out[len] = '\0';
                /* 清理尾部标点/语气词（UTF-8 安全） */
                strip_trailing_junk(out);
                return out[0] != '\0';
            }
        }
    }

    out[0] = '\0';
    return false;
}

/* ================================================================
 * 5. 动作识别（域内关键词 → action 映射）
 * ================================================================ */
typedef struct {
    const char *trigger;        /* 触发关键词 */
    xiaoai_action_t action;
    bool  extract_value;        /* 是否提取数值 */
    bool  extract_param;        /* 是否提取实体名 */
} action_rule_t;

/* HOME 域动作表（按优先级排列，最具体的在前） */
static const action_rule_t HOME_ACTIONS[] = {
    {"全屋关",   XIAOAI_ACT_LIGHT_ALL_OFF,  false, false},
    {"全屋开",   XIAOAI_ACT_LIGHT_ALL_ON,   false, false},
    {"全部关",   XIAOAI_ACT_LIGHT_ALL_OFF,  false, false},
    {"全部开",   XIAOAI_ACT_LIGHT_ALL_ON,   false, false},
    {"晚安模式", XIAOAI_ACT_SCENE_RUN,      false, true },
    {"回家模式", XIAOAI_ACT_SCENE_RUN,      false, true },
    {"离家模式", XIAOAI_ACT_SCENE_RUN,      false, true },
    {"观影模式", XIAOAI_ACT_SCENE_RUN,      false, true },
    {"阅读模式", XIAOAI_ACT_SCENE_RUN,      false, true },
    {"场景",     XIAOAI_ACT_SCENE_RUN,      false, true },
    {"色温",     XIAOAI_ACT_SET_COLOR_TEMP, true,  false},
    {"暖光",     XIAOAI_ACT_SET_COLOR_TEMP, false, false},
    {"冷光",     XIAOAI_ACT_SET_COLOR_TEMP, false, false},
    {"亮度",     XIAOAI_ACT_SET_BRIGHTNESS, true,  false},
    {"调亮",     XIAOAI_ACT_SET_BRIGHTNESS, true,  false},
    {"调暗",     XIAOAI_ACT_SET_BRIGHTNESS, true,  false},
    {"风速",     XIAOAI_ACT_SET_FAN_SPEED,  true,  false},
    {"风量",     XIAOAI_ACT_SET_FAN_SPEED,  true,  false},
    {"温度",     XIAOAI_ACT_SET_TARGET_TEMP, true, false},
    {"窗帘",     XIAOAI_ACT_SET_COVER_POS,  true,  false},
    {"空调",     XIAOAI_ACT_SET_TARGET_TEMP, true, false},
    {"风扇",     XIAOAI_ACT_SET_FAN_SPEED,   true, false},
    {"加湿器",   XIAOAI_ACT_SET_FAN_SPEED,   true, false},
    {"模式",     XIAOAI_ACT_SET_HVAC_MODE,  true,  false},
    {"关掉",     XIAOAI_ACT_LIGHT_OFF,      false, true },
    {"关闭",     XIAOAI_ACT_LIGHT_OFF,      false, true },
    {"关了",     XIAOAI_ACT_LIGHT_OFF,      false, true },
    {"关上",     XIAOAI_ACT_LIGHT_OFF,      false, true },
    {"关灯",     XIAOAI_ACT_LIGHT_OFF,      false, false},
    {"开灯",     XIAOAI_ACT_LIGHT_ON,       false, false},
    {"打开",     XIAOAI_ACT_LIGHT_ON,       false, true },
    {"开启",     XIAOAI_ACT_LIGHT_ON,       false, true },
    {"开一下",   XIAOAI_ACT_LIGHT_ON,       false, true },
    {"开",       XIAOAI_ACT_LIGHT_ON,       false, true },
    {"关",       XIAOAI_ACT_LIGHT_OFF,      false, true },
    {NULL, 0, false, false},
};

/* PHONE 域动作表（2026-11-05 对齐小爱 MCP：查询/通信/查找） */
static const action_rule_t PHONE_ACTIONS[] = {
    /* ── 设备信息查询（xiaoai_phone battery/storage/volume/…）──
     * ★自然语序优先：查询触发词必须排在设置类「音量/亮度」通用词之前 */
    {"还有多少电", XIAOAI_ACT_QUERY_BATTERY,    false, false},
    {"多少电",     XIAOAI_ACT_QUERY_BATTERY,    false, false},
    {"查电量",     XIAOAI_ACT_QUERY_BATTERY,    false, false},
    {"电量多少",   XIAOAI_ACT_QUERY_BATTERY,    false, false},
    {"电池多少",   XIAOAI_ACT_QUERY_BATTERY,    false, false},
    {"剩余电量",   XIAOAI_ACT_QUERY_BATTERY,    false, false},
    {"电池还有",   XIAOAI_ACT_QUERY_BATTERY,    false, false},
    {"电量还有",   XIAOAI_ACT_QUERY_BATTERY,    false, false},
    {"电量",       XIAOAI_ACT_QUERY_BATTERY,    false, false},
    {"电池还够",   XIAOAI_ACT_QUERY_BATTERY,    false, false},  /* #175 电池还够用吗 */
    {"查存储",     XIAOAI_ACT_QUERY_STORAGE,    false, false},
    {"存储空间",   XIAOAI_ACT_QUERY_STORAGE,    false, false},
    {"剩余空间",   XIAOAI_ACT_QUERY_STORAGE,    false, false},
    {"用了多少空间", XIAOAI_ACT_QUERY_STORAGE,  false, false},
    {"多少空间",   XIAOAI_ACT_QUERY_STORAGE,    false, false},
    {"内存多少",   XIAOAI_ACT_QUERY_STORAGE,    false, false},
    {"还剩多少",   XIAOAI_ACT_QUERY_STORAGE,    false, false},
    {"还宽裕",     XIAOAI_ACT_QUERY_STORAGE,    false, false},  /* #175 存储还宽裕吗 */
    {"查音量",     XIAOAI_ACT_QUERY_VOLUME,     false, false},
    {"音量多少",   XIAOAI_ACT_QUERY_VOLUME,     false, false},
    {"音量是",     XIAOAI_ACT_QUERY_VOLUME,     false, false},
    {"声音多大",   XIAOAI_ACT_QUERY_VOLUME,     false, false},
    {"音量多大",   XIAOAI_ACT_QUERY_VOLUME,     false, false},
    {"声音是",     XIAOAI_ACT_QUERY_VOLUME,     false, false},
    {"音量开到",   XIAOAI_ACT_QUERY_VOLUME,     false, false},  /* #175 音量开到多少了 */
    {"查亮度",     XIAOAI_ACT_QUERY_BRIGHTNESS, false, false},
    {"屏幕亮度",   XIAOAI_ACT_QUERY_BRIGHTNESS, false, false},
    {"亮度多少",   XIAOAI_ACT_QUERY_BRIGHTNESS, false, false},
    {"亮度是",     XIAOAI_ACT_QUERY_BRIGHTNESS, false, false},  /* 「亮度是多少」自然语序 */
    {"有多亮",     XIAOAI_ACT_QUERY_BRIGHTNESS, false, false},
    {"多亮",       XIAOAI_ACT_QUERY_BRIGHTNESS, false, false},
    {"亮度调到多少", XIAOAI_ACT_QUERY_BRIGHTNESS, false, false},
    {"亮不亮",     XIAOAI_ACT_QUERY_BRIGHTNESS, false, false},  /* #175 K50亮不亮 */
    {"查通知",     XIAOAI_ACT_QUERY_NOTIFICATIONS, false, false},
    {"有什么通知", XIAOAI_ACT_QUERY_NOTIFICATIONS, false, false},
    {"看看通知",   XIAOAI_ACT_QUERY_NOTIFICATIONS, false, false},
    {"有什么消息", XIAOAI_ACT_QUERY_NOTIFICATIONS, false, false},
    {"未读消息",   XIAOAI_ACT_QUERY_NOTIFICATIONS, false, false},
    {"有通知",     XIAOAI_ACT_QUERY_NOTIFICATIONS, false, false},  /* #175 有没有通知 */
    {"通知多",     XIAOAI_ACT_QUERY_NOTIFICATIONS, false, false},  /* #175 K50通知多吗 */
    /* 蓝牙查询必须排在「连了什么」(WiFi) 之前，否则「蓝牙连了什么」误判 WiFi */
    {"蓝牙状态",   XIAOAI_ACT_QUERY_BT_STATUS,  false, false},
    {"蓝牙连了",   XIAOAI_ACT_QUERY_BT_STATUS,  false, false},
    {"蓝牙连接",   XIAOAI_ACT_QUERY_BT_STATUS,  false, false},
    {"蓝牙开着",   XIAOAI_ACT_QUERY_BT_STATUS,  false, false},  /* #175 WiFi「连着哪个」之前 */
    {"连了什么",   XIAOAI_ACT_QUERY_WIFI_STATUS, false, false},
    {"连的什么",   XIAOAI_ACT_QUERY_WIFI_STATUS, false, false},
    {"什么网",     XIAOAI_ACT_QUERY_WIFI_STATUS, false, false},
    {"WiFi状态",   XIAOAI_ACT_QUERY_WIFI_STATUS, false, false},
    {"wifi状态",   XIAOAI_ACT_QUERY_WIFI_STATUS, false, false},
    {"WiFi是什么", XIAOAI_ACT_QUERY_WIFI_STATUS, false, false},
    {"网络是什么", XIAOAI_ACT_QUERY_WIFI_STATUS, false, false},
    {"连着哪个",   XIAOAI_ACT_QUERY_WIFI_STATUS, false, false},  /* #175 蓝牙行之后 */
    {"运行的",     XIAOAI_ACT_QUERY_RUNNING_APPS, false, false},
    {"正在运行",   XIAOAI_ACT_QUERY_RUNNING_APPS, false, false},
    {"在跑什么",   XIAOAI_ACT_QUERY_RUNNING_APPS, false, false},
    {"应用列表",   XIAOAI_ACT_QUERY_RUNNING_APPS, false, false},
    {"哪些应用",   XIAOAI_ACT_QUERY_RUNNING_APPS, false, false},
    {"有什么应用", XIAOAI_ACT_QUERY_RUNNING_APPS, false, false},  /* #175 后台有什么应用 */
    {"查闹钟",     XIAOAI_ACT_QUERY_ALARM_LIST, false, false},
    {"闹钟列表",   XIAOAI_ACT_QUERY_ALARM_LIST, false, false},
    {"有哪些闹钟", XIAOAI_ACT_QUERY_ALARM_LIST, false, false},
    {"定了几个闹钟", XIAOAI_ACT_QUERY_ALARM_LIST, false, false},
    {"几点的闹钟", XIAOAI_ACT_QUERY_ALARM_LIST, false, false},  /* #175 现在是几点的闹钟 */
    /* ── #174 自然语序补强（既有查询动作）── */
    {"有没有电",   XIAOAI_ACT_QUERY_BATTERY,    false, false},
    {"新通知",     XIAOAI_ACT_QUERY_NOTIFICATIONS, false, false},
    {"跑着什么",   XIAOAI_ACT_QUERY_RUNNING_APPS, false, false},
    {"空间够",     XIAOAI_ACT_QUERY_STORAGE,    false, false},
    {"蓝牙连着",   XIAOAI_ACT_QUERY_BT_STATUS,  false, false},  /* 在 WiFi「连了什么」前 */
    {"声音多少",   XIAOAI_ACT_QUERY_VOLUME,     false, false},
    {"闹钟还",     XIAOAI_ACT_QUERY_ALARM_LIST, false, false},
    /* ── #174 新查询动作（必须在下方 SET「深色模式」/「播放」之前，first-match）── */
    {"深色模式开", XIAOAI_ACT_QUERY_DARK_MODE,  false, false},
    {"深色模式状态", XIAOAI_ACT_QUERY_DARK_MODE, false, false},
    {"深色模式吗", XIAOAI_ACT_QUERY_DARK_MODE,  false, false},
    {"是不是深色", XIAOAI_ACT_QUERY_DARK_MODE,  false, false},
    {"有没有深色", XIAOAI_ACT_QUERY_DARK_MODE,  false, false},
    {"深色模式怎么样", XIAOAI_ACT_QUERY_DARK_MODE, false, false},
    {"暗色模式开", XIAOAI_ACT_QUERY_DARK_MODE,  false, false},
    {"暗色模式状态", XIAOAI_ACT_QUERY_DARK_MODE, false, false},
    {"夜间模式开", XIAOAI_ACT_QUERY_DARK_MODE,  false, false},
    {"夜间模式状态", XIAOAI_ACT_QUERY_DARK_MODE, false, false},
    {"剪贴",       XIAOAI_ACT_QUERY_CLIPBOARD,  false, false},
    {"在放什么",   XIAOAI_ACT_QUERY_MEDIA,      false, false},
    {"在播什么",   XIAOAI_ACT_QUERY_MEDIA,      false, false},
    {"播的什么",   XIAOAI_ACT_QUERY_MEDIA,      false, false},
    {"放的什么",   XIAOAI_ACT_QUERY_MEDIA,      false, false},
    {"当前播放",   XIAOAI_ACT_QUERY_MEDIA,      false, false},
    {"播放的是",   XIAOAI_ACT_QUERY_MEDIA,      false, false},
    {"正在播放",   XIAOAI_ACT_QUERY_MEDIA,      false, false},
    /* ── #175 「查一下X」norm 后仍缺的「查X」行（补全家族，必须在 SET
     * 裸词「蓝牙/WiFi/亮度…」之前，否则 norm 文本会落到开关 SET）── */
    {"查WiFi",     XIAOAI_ACT_QUERY_WIFI_STATUS, false, false},
    {"查wifi",     XIAOAI_ACT_QUERY_WIFI_STATUS, false, false},
    {"查蓝牙",     XIAOAI_ACT_QUERY_BT_STATUS,  false, false},
    {"查内存",     XIAOAI_ACT_QUERY_STORAGE,    false, false},
    {"查空间",     XIAOAI_ACT_QUERY_STORAGE,    false, false},
    {"查运行",     XIAOAI_ACT_QUERY_RUNNING_APPS, false, false},
    {"查应用",     XIAOAI_ACT_QUERY_RUNNING_APPS, false, false},
    /* ── 通信（xiaoai_phone call/sms/note）── */
    {"打电话",     XIAOAI_ACT_CALL,             false, true },
    {"拨打",       XIAOAI_ACT_CALL,             false, true },
    {"打给",       XIAOAI_ACT_CALL,             false, true },
    {"呼叫",       XIAOAI_ACT_CALL,             false, true },
    {"发短信",     XIAOAI_ACT_SEND_SMS,         false, true },
    {"发信息",     XIAOAI_ACT_SEND_SMS,         false, true },
    {"发消息给",   XIAOAI_ACT_SEND_SMS,         false, true },
    {"记一下",     XIAOAI_ACT_SET_NOTE,         false, true },
    {"记个",       XIAOAI_ACT_SET_NOTE,         false, true },
    {"帮我记",     XIAOAI_ACT_SET_NOTE,         false, true },
    /* ── 查找设备（xiaoai_find_device_*）── */
    {"查找手机",   XIAOAI_ACT_FIND_DEVICE,      false, false},
    {"手机在哪",   XIAOAI_ACT_FIND_DEVICE,      false, false},
    {"找手机",     XIAOAI_ACT_FIND_DEVICE,      false, false},
    {"找一下手机", XIAOAI_ACT_FIND_DEVICE,      false, false},
    {"手机找不到", XIAOAI_ACT_FIND_DEVICE,      false, false},
    {"响铃",       XIAOAI_ACT_RING_DEVICE,      false, false},
    /* ── 系统开关 ── */
    {"删闹钟",     XIAOAI_ACT_DELETE_ALARM,     false, false},
    {"删除闹钟",   XIAOAI_ACT_DELETE_ALARM,     false, false},
    {"关掉闹钟",   XIAOAI_ACT_DELETE_ALARM,     false, false},
    {"深色模式",   XIAOAI_ACT_SET_DARK_MODE,    false, false},
    {"暗黑模式",   XIAOAI_ACT_SET_DARK_MODE,    false, false},
    {"夜间模式",   XIAOAI_ACT_SET_DARK_MODE,    false, false},
    {"飞行模式",   XIAOAI_ACT_SET_AIRPLANE,     false, false},
    /* ── 原有动作 ── */
    {"手电筒",   XIAOAI_ACT_FLASHLIGHT_ON, false, false},
    {"热点",     XIAOAI_ACT_HOTSPOT_ON,   false, false},
    {"勿扰",     XIAOAI_ACT_DND_ON,       false, false},
    {"闹钟",     XIAOAI_ACT_SET_ALARM,    true,  true },
    {"倒计时",   XIAOAI_ACT_SET_COUNTDOWN, true,  false},
    {"计时器",   XIAOAI_ACT_SET_COUNTDOWN, true,  false},
    {"音量",     XIAOAI_ACT_SET_VOLUME,   true,  false},
    {"亮度",     XIAOAI_ACT_SET_BRIGHTNESS, true, false},
    {"拍照",     XIAOAI_ACT_TAKE_PHOTO,   false, false},
    {"照片",     XIAOAI_ACT_TAKE_PHOTO,   false, false},
    {"截屏",     XIAOAI_ACT_SCREENSHOT,   false, false},
    {"截图",     XIAOAI_ACT_SCREENSHOT,   false, false},
    {"wifi",     XIAOAI_ACT_WIFI_ON,      false, false},
    {"WiFi",     XIAOAI_ACT_WIFI_ON,      false, false},
    {"蓝牙",     XIAOAI_ACT_BT_ON,        false, false},
    {"播放",     XIAOAI_ACT_PLAY_MUSIC,   false, true },
    {"暂停",     XIAOAI_ACT_PAUSE_MUSIC,  false, false},
    {"下一首",   XIAOAI_ACT_NEXT_TRACK,   false, false},
    {"上一首",   XIAOAI_ACT_PREV_TRACK,   false, false},
    {"打开",     XIAOAI_ACT_OPEN_APP,     false, true },
    {NULL, 0, false, false},
};

/* CLOUD 域动作表 */
static const action_rule_t CLOUD_ACTIONS[] = {
    {"笔记",     XIAOAI_ACT_QUERY_NOTES,    false, false},
    {"备忘录",   XIAOAI_ACT_QUERY_NOTES,    false, false},
    {"日程",     XIAOAI_ACT_QUERY_CALENDAR, false, false},
    {"日历",     XIAOAI_ACT_QUERY_CALENDAR, false, false},
    {"纪念日",   XIAOAI_ACT_QUERY_CALENDAR, false, false},
    {"联系人",   XIAOAI_ACT_QUERY_CONTACTS, false, true },
    {"通讯录",   XIAOAI_ACT_QUERY_CONTACTS, false, true },
    {"通话记录", XIAOAI_ACT_QUERY_CALL_LOG, false, false},
    {"短信",     XIAOAI_ACT_QUERY_SMS,      false, false},
    {"相册",     XIAOAI_ACT_QUERY_ALBUM,    false, false},
    {"照片",     XIAOAI_ACT_QUERY_ALBUM,    false, false},
    {"待办",     XIAOAI_ACT_QUERY_TODO,     false, false},
    {NULL, 0, false, false},
};

/* MEDIA 域动作表 */
static const action_rule_t MEDIA_ACTIONS[] = {
    {"暂停",     XIAOAI_ACT_PAUSE_MUSIC,  false, false},
    {"下一首",   XIAOAI_ACT_NEXT_TRACK,   false, false},
    {"上一首",   XIAOAI_ACT_PREV_TRACK,   false, false},
    {"播放",     XIAOAI_ACT_MUSIC_SEARCH, false, true },
    {"放",       XIAOAI_ACT_MUSIC_SEARCH, false, true },
    {"来一首",   XIAOAI_ACT_MUSIC_SEARCH, false, true },
    {"来点",     XIAOAI_ACT_MUSIC_SEARCH, false, true },
    {NULL, 0, false, false},
};

static const action_rule_t *get_action_table(xiaoai_domain_t d) {
    switch (d) {
        case XIAOAI_HOME:  return HOME_ACTIONS;
        case XIAOAI_PHONE: return PHONE_ACTIONS;
        case XIAOAI_CLOUD: return CLOUD_ACTIONS;
        case XIAOAI_MEDIA: return MEDIA_ACTIONS;
        default: return NULL;
    }
}

/* WiFi/蓝牙/手电筒等开关类动作：明确关指令→OFF，明确开指令→ON，否则 ON */
static xiaoai_action_t resolve_toggle(const char *text, xiaoai_action_t base_on) {
    /* "开关" 是名词（switch），不能用单字 "关/开" 判断 */
    bool off = strstr(text, "关闭") || strstr(text, "关掉")
            || strstr(text, "关上") || strstr(text, "关了")
            || strstr(text, "断开") || strstr(text, "停掉")
            || strstr(text, "关一下") || strstr(text, "取消");
    bool on  = strstr(text, "打开") || strstr(text, "开启")
            || strstr(text, "开一下") || strstr(text, "启用")
            || strstr(text, "开个")  || strstr(text, "开启");

    if (off && !on) {
        switch (base_on) {
            case XIAOAI_ACT_WIFI_ON:       return XIAOAI_ACT_WIFI_OFF;
            case XIAOAI_ACT_BT_ON:         return XIAOAI_ACT_BT_OFF;
            case XIAOAI_ACT_HOTSPOT_ON:    return XIAOAI_ACT_HOTSPOT_OFF;
            case XIAOAI_ACT_DND_ON:        return XIAOAI_ACT_DND_OFF;
            case XIAOAI_ACT_FLASHLIGHT_ON: return XIAOAI_ACT_FLASHLIGHT_OFF;
            default: return base_on;
        }
    }
    return base_on;
}

/* ================================================================
 * 6. 核心解析入口
 * ================================================================ */
/* 否定反义：对「不要/别/勿/莫」类明确的开关命令做动作翻转。
 * 注意：is_conversational 已把无明确命令的否定（"不要放歌"）拦到 CHAT，
 * 能到这里的有明确开关动词（"不要开灯"），翻转意义正确。 */
static void apply_negation(const char *text, xiaoai_route_t *r)
{
    bool neg = strstr(text, "不要") || strstr(text, "别")
            || strstr(text, "勿") || strstr(text, "莫");
    if (!neg) return;
    switch (r->action) {
    case XIAOAI_ACT_LIGHT_ON:   r->action = XIAOAI_ACT_LIGHT_OFF; break;
    case XIAOAI_ACT_LIGHT_OFF:  r->action = XIAOAI_ACT_LIGHT_ON;  break;
    case XIAOAI_ACT_WIFI_ON:    r->action = XIAOAI_ACT_WIFI_OFF;  break;
    case XIAOAI_ACT_WIFI_OFF:   r->action = XIAOAI_ACT_WIFI_ON;   break;
    case XIAOAI_ACT_BT_ON:      r->action = XIAOAI_ACT_BT_OFF;    break;
    case XIAOAI_ACT_BT_OFF:     r->action = XIAOAI_ACT_BT_ON;     break;
    default: break;
    }
}

/* ═══ ASR 文本润色 + 音近纠偏 ═══
 * 云端 ASR 常把型号说成「五十/80」等。NLU 仅做保守纠偏：
 *   数字/中文数字 + 「的」→「K<数字>」，且仅在账号动态别名存在对应 K<数字> 时替换。
 *   例：账号有 K80 →「把八十的音量调到50」→「把K80的音量调到50」。
 * 发布版不内置任何固定型号；无别名时整段不动作。 */
static void polish_asr_text(const char *in, char *out, size_t cap)
{
    snprintf(out, cap, "%s", in);

    /* 设备控制上下文判断 */
    bool has_device_ctx = strstr(out, "音量") || strstr(out, "亮度")
                       || strstr(out, "闹钟") || strstr(out, "存储")
                       || strstr(out, "电量") || strstr(out, "通知")
                       || strstr(out, "蓝牙") || strstr(out, "WiFi")
                       || strstr(out, "wifi") || strstr(out, "截屏");

    /* ── 数字串 + 「的」→「K<数字>的」：依赖动态别名 K<数字> 存在 ──
     * 必须后跟「的」且前面非字母数字，避免把值 50% / 已有 K50 重复改掉。 */
    if (has_device_ctx && s_dev_alias_n > 0) {
        char tmp[256];
        snprintf(tmp, sizeof(tmp), "%s", out);
        size_t len = strlen(tmp);
        size_t i = 0;
        while (i < len) {
            size_t start = i, end = i;
            int val = -1;
            if (tmp[i] >= '0' && tmp[i] <= '9') {
                val = 0;
                while (end < len && tmp[end] >= '0' && tmp[end] <= '9') {
                    val = val * 10 + (tmp[end] - '0');
                    if (val > 9999) break;
                    end++;
                }
                if (end == start) val = -1;
            } else {
                int adv = 0;
                int cn = cn_num_parse(tmp + i, &adv);
                if (cn >= 0 && adv > 0) { val = cn; end = i + adv; }
            }
            if (val < 0 || end <= start) { i++; continue; }
            /* 后跟「的」(UTF-8: E7 9A 84) */
            if (end + 3 > len || (unsigned char)tmp[end] != 0xE7
                || (unsigned char)tmp[end+1] != 0x9A
                || (unsigned char)tmp[end+2] != 0x84) { i = end; continue; }
            /* 前面非字母数字（避免 K50 / A50 二次处理） */
            if (start > 0 && ((tmp[start-1] >= 'A' && tmp[start-1] <= 'Z')
                || (tmp[start-1] >= 'a' && tmp[start-1] <= 'z')
                || (tmp[start-1] >= '0' && tmp[start-1] <= '9'))) { i = end; continue; }
            if (!nlu_k_alias_for_value(val)) { i = end; continue; }

            char rep[24];
            int rlen = snprintf(rep, sizeof(rep), "K%d", val);
            if (len - (end - start) + rlen >= sizeof(tmp)) break;
            memmove(tmp + start + rlen, tmp + end, len - end + 1);
            memcpy(tmp + start, rep, rlen);
            len = strlen(tmp);
            i = start + rlen;
        }
        snprintf(out, cap, "%s", tmp);
    }

    /* ── 中文数字 → 阿拉伯数字（保守映射，只处理多字组合）──
     * ★不映射单字「零/十」：「五十」「五十五」等由 extract_int 的
     * cn_num_parse 整体解析；polish 阶段拆成「五10」反而毁掉组合。 */
    struct { const char *cn; const char *ar; } num_map[] = {
        {"百分之", "%"}, {"一半", "50%"}, {"满格", "100%"},
        {NULL, NULL}
    };
    for (int i = 0; num_map[i].cn; i++) {
        char *p = strstr(out, num_map[i].cn);
        if (p) {
            char after = p[strlen(num_map[i].cn)];
            if (after == '%' || after == '格' || after == '个' || after == '分'
                || after == '级' || after == '度' || after == 0) {
                char tmp[256];
                snprintf(tmp, sizeof(tmp), "%s", out);
                char *pos = strstr(tmp, num_map[i].cn);
                if (pos) {
                    size_t before = pos - tmp;
                    snprintf(out, cap, "%.*s%s%s", (int)before, tmp,
                             num_map[i].ar, pos + strlen(num_map[i].cn));
                }
            }
        }
    }
}

/* 设备提示提取：命中账号动态别名（最长优先），否则通用「手机」→ param */
static void extract_device_hint(const char *text, char *out, size_t cap)
{
    const char *alias = nlu_dev_alias_in(text);
    if (alias) {
        snprintf(out, cap, "%s", alias);
        return;
    }
    if (strstr(text, "这台手机") || strstr(text, "手机")) {
        snprintf(out, cap, "手机");
    }
}

/* ★「查一下X」归一化（#175）：QUERY 触发词是连续子串（如「查亮度」），
 * ASR/口语常插「一下」（「查一下亮度」）→ QUERY miss → 落到 SET 裸词
 * 「亮度」→ 误发 A2A「调到80%」+ 播「已发送指令」。
 * 只把「查一下」替换为「查」，不碰「记一下/找一下手机/开一下」等含
 * 「一下」的 trigger（这些文本里没有「查一下」子串，norm 与原文相同）。 */
static void norm_query_text(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    const char *p = in;
    while (*p && o + 1 < cap) {
        if (strncmp(p, "查一下", 9) == 0) {   /* UTF-8: 查(3)+一(3)+下(3)=9B */
            if (o + 4 > cap) break;          /* 需 3B 字符 + NUL */
            memcpy(out + o, "查", 3);
            o += 3;
            p += 9;
        } else {
            out[o++] = *p++;
        }
    }
    out[o] = 0;
}

bool xiaoai_nlu_parse(const char *text, xiaoai_route_t *result) {
    if (!text || !result) return false;

    memset(result, 0, sizeof(*result));

    /* ★ASR 润色 + 音近纠偏（「打开五十的音量调到百分之五」→「把K50的音量调到50%」） */
    char polished[256];
    polish_asr_text(text, polished, sizeof(polished));
    if (strcmp(text, polished) != 0) {
        ESP_LOGI(TAG, "ASR polish: '%s' → '%s'", text, polished);
    }

    result->domain = xiaoai_nlu_classify(polished);

    /* 提取设备提示（K80U/K80/手机等）→ param（用润色后文本） */
    extract_device_hint(polished, result->param, sizeof(result->param));

    /* 无域线索 → chat（agent 直出） */
    if (result->domain == XIAOAI_UNKNOWN) {
        result->domain = XIAOAI_CHAT;
        result->action = XIAOAI_ACT_NONE;
        result->need_tool = false;
        return true;
    }

    result->need_tool = true;

    /* 域内动作匹配（按表顺序，首个命中即返回）
     * ★全链使用 polished：polish 修过的触发词（如「五十的音量」→「K50的音量」）
     * 必须能被本表命中，否则润色成果被丢弃。
     * ★#175：norm=「查一下→查」归一化文本，norm/原文任一命中即算
     * （norm 先验使「查一下亮度」在 QUERY「查亮度」行命中，赶在
     *  SET 裸词「亮度」之前）。 */
    const action_rule_t *table = get_action_table(result->domain);
    if (table) {
        char norm[256];
        norm_query_text(polished, norm, sizeof(norm));
        if (strcmp(norm, polished) != 0) {
            ESP_LOGI(TAG, "NLU norm(查一下→查): '%s' → '%s'", polished, norm);
        }
        for (int i = 0; table[i].trigger; i++) {
            if (strstr(norm, table[i].trigger) || strstr(polished, table[i].trigger)) {
                result->action = table[i].action;

                /* WiFi/蓝牙等开关类：resolve_toggle */
                if (table[i].action == XIAOAI_ACT_WIFI_ON
                    || table[i].action == XIAOAI_ACT_BT_ON
                    || table[i].action == XIAOAI_ACT_HOTSPOT_ON
                    || table[i].action == XIAOAI_ACT_DND_ON
                    || table[i].action == XIAOAI_ACT_FLASHLIGHT_ON) {
                    result->action = resolve_toggle(polished, table[i].action);
                }

                if (table[i].extract_value) {
                    /* 设定值：找 "到" / "设到" / "为" / "是" 后面的数字 */
                    const char *p = polished;
                    int def;
                    switch (result->action) {
                    case XIAOAI_ACT_SET_TARGET_TEMP: def = 26; break;
                    case XIAOAI_ACT_SET_COVER_POS:   def = 50; break;
                    case XIAOAI_ACT_SET_COUNTDOWN:   def = 5;  break;
                    case XIAOAI_ACT_SET_ALARM:       def = 7;  break;
                    case XIAOAI_ACT_SET_FAN_SPEED:   def = 3;  break;
                    case XIAOAI_ACT_SET_BRIGHTNESS:
                        /* 无数字时按语义：调暗→30，调亮→80，中性→50 */
                        if (strstr(polished, "暗") || strstr(polished, "暗一点") || strstr(polished, "调暗"))
                            def = 30;
                        else if (strstr(polished, "亮") || strstr(polished, "亮一点") || strstr(polished, "调亮"))
                            def = 80;
                        else
                            def = 50;
                        break;
                    case XIAOAI_ACT_SET_VOLUME:
                        /* 无数字时按语义：调大→70，调小→30，中性→50 */
                        if (strstr(polished, "调大") || strstr(polished, "大声") || strstr(polished, "大一点"))
                            def = 70;
                        else if (strstr(polished, "调小") || strstr(polished, "小声") || strstr(polished, "小一点")
                                 || strstr(polished, "调低") || strstr(polished, "调轻"))
                            def = 30;
                        else
                            def = 50;
                        break;
                    default:                        def = 50; break;
                    }
                    result->value = xiaoai_nlu_extract_int(p, def);
                }
                if (table[i].extract_param) {
                    xiaoai_nlu_extract_entity(polished, result->param, sizeof(result->param));
                }
                /* 否定反义（"不要开灯"→关灯） */
                apply_negation(polished, result);
                return true;
            }
        }
    }

    /* 有域但没匹配到具体动作 — 仍然返回域信息 */
    result->action = XIAOAI_ACT_NONE;
    return true;
}
