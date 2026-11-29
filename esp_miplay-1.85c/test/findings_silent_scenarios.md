# 静音场景对话模拟 — PC 预跑结果（2026-11-02 下午）

> 工作流：电脑静音模拟对话 → 晚上封装进音箱。不碰扬声器。
> 通道：`xiaoai_cloud_ask` agent_id=`febdfad6c119`（deep-research-assistant，即固件 agent-api 同款）

## 场景分类总表

| # | 场景 | 问法 | 云端 agent 回答质量 | 固件侧路由 |
|---|------|------|---------------------|-----------|
| 1 | 时间 | 「现在几点了」 | ✅ 「2026年11月2日 13:44 周一下午」 | agent-api |
| 2 | 日期 | 「明天星期几」 | ✅ 「明天（11月3日）是星期二」 | agent-api |
| 3 | 笑话 | 「讲个笑话」 | ✅ 程序员面试笑话，结构完整 | agent-api |
| 4 | 算术 | 「1加1等于几」 | ✅ 「等于 **2**」 | agent-api |
| 5 | 自我介绍 | 「你是谁」 | ✅ 「超级小爱，深度研究/检索/报告」 | agent-api |
| 6 | 简短自介 | 「用一句话介绍你自己」 | ✅ 一句话概括 | agent-api |
| 7 | 天气 | 「今天天气怎么样」 | ⚠️ 无实时天气，引导用手机 | **需设备侧 weather 直连** |
| 8 | 播歌 | 「播放一首周杰伦的歌」 | ⚠️ 无播放能力，引导音乐App | **需设备侧 music/play_music** |
| 9 | 开灯 | 「把客厅的灯打开」 | ⚠️ 无设备控制能力 | **需设备侧 MIoT 直连** |
| 10 | 闹钟 | 「帮我定一个明早7点的闹钟」 | ⚠️ 无闹钟能力 | **需设备侧 phone_command/set_alarm** |
| 11 | 翻译 | 「用英语说你好世界」 | ✅ 「Hello, World!」 | agent-api |
| 12 | 知识 | 「为什么天空是蓝色的」 | ✅ 瑞利散射完整长文（可截断） | agent-api |
| 13 | 告别 | 「谢谢你，再见」 | ✅ 「再见，随时欢迎回来」 | agent-api |
| 14 | 多轮续话 | session 续「把刚才那个笑话再说一遍」 | ✅ 同 session 上下文生效 | agent-api + session_id |
| 15 | 创作 | 「写一首关于秋天的五言绝句」 | ✅ 两首完整五言绝句 | agent-api |
| 16 | 天气(换agent) | 「北京今天天气怎么样」 | ✅ **webpage-assistant 完整天气** | **agent_id=595534184632** |
| 17 | 空输入/语气词 | 「嗯」 | ✅ 友好反问「有什么可以帮你的」 | agent-api |
| 18 | 情感闲聊 | 「今天心情不好」 | ✅ 共情回应，无工具调用 | agent-api |
| 19 | 常识 | 「中国有多少个省份」 | ✅ 34 省级行政区（23省+5区+4市+2特区） | agent-api |

## ★★★ 关键发现：天气要换 agent

- `febdfad6c119` (deep-research)：❌ 无实时天气
- `595534184632` (webpage-assistant)：✅ 完整天气（气温/湿度/限行/穿衣）

**固件 NLP 路由修正**：
```
天气类 → agent-api 用 595534184632 (webpage-assistant)
其他文本 → agent-api 用 febdfad6c119 (deep-research)
```

## ★ 多轮上下文

`xiaoai_cloud_ask` 传 `session_id` 可续上文（实测「再说一遍」命中上一轮笑话）。
固件侧可把 ASR 文本 + 上次 session_id 一起发 agent-api 实现多轮。

## ★ 长回答问题（封装注意）

「为什么天空是蓝色」返回 1000+ 字 markdown，TTS 不适合全文播。
**建议**：TTS 前截断到 80-120 字，或只取第一段。`xiaoai_aivs.c` 的 `tts_clean_text` 可加长度上限。

## 结论（对晚上封装的关键指引）

### ✅ 可直接走 agent-api 的场景（文本问答类）
- 时间 / 日期 / 问候 / 自我介绍 / 算术 / 笑话 / 知识问答 / 翻译 / 写作
- 特点：**纯文本生成**，云端 LLM 强项

### ⚠️ 必须在设备侧拦截、不能发给 agent-api 的场景
- **天气** → 设备侧 `xiaoai_weather_live` 或 AIVS NLP 天气域
- **播歌/音乐** → 设备侧 `play_music` / AIVS 音乐域
- **开灯/关灯/设备控制** → 设备侧 MIoT 直连（`xiaoai_miot.c`）
- **闹钟/倒计时** → 设备侧 `set_alarm` / phone_command

### 固件路由优先级（与 `xiaoai_aivs.c` 现有逻辑对齐）
```
语音 → ASR → 本地意图分类
  ├─ 设备控制(灯/空调/窗帘) → MIoT 直连 → 短语音回答「好的」
  ├─ 闹钟/定时/倒计时 → phone_command
  ├─ 天气 → 本地/云天气 API
  ├─ 音乐 → 播放通道
  └─ 其他 → agent-api (febdfad6c119) → TTS
```

## 意图关键词表（封装时做正则/关键词路由）

| 意图 | 触发词 | 目标通道 |
|------|--------|---------|
| device_on | 打开/开 + 灯/台灯/空调/风扇 | MIoT |
| device_off | 关闭/关 + 灯/台灯/空调/风扇 | MIoT |
| device_set | 调/设 + 亮度/音量/温度 | MIoT |
| alarm | 闹钟/叫醒/几点叫我/提醒 | phone_command |
| timer | 倒计时/计时/几分钟 | phone_command |
| weather | 天气/温度/下雨/穿什么 | weather API |
| music | 播放/放/听 + 歌/音乐/唱 | music |
| joke | 笑话/段子/逗我 | agent-api |
| time | 几点/时间/日期/星期 | agent-api |
| identity | 你是谁/你叫什么/介绍 | agent-api |
| math | 等于/计算/加/减/乘除 | agent-api |
| fallback | 其他全部 | agent-api |

## 金样回答摘录（对照用）

- 时间: 「现在是 **2026年11月2日 13:44**，周一下午。」
- 日期: 「2026年11月2日是**星期一**，所以明天（11月3日）是**星期二**。」
- 自介: 「我是超级小爱，你的智能助手，擅长深度研究、信息检索和报告生成」
- 算术: 「1 加 1 等于 **2**。」
- 笑话: 程序员面试系列（五年经验/一年学一门语言）

## ★★★ 设备控制实测（2026-11-02 下午静音）

- `turn_on_device` → did=313344343 (台灯) code=0 **verified_ok=true**
- `miot_device_status_all` → 2 台在线：
  - 台灯 yeelink.light.lamp4 did=313344343 (on, bri=50, ct=3900)
  - 空气净化器 cuco.plug.cp1d did=631748084 (on)
- 固件侧 `xiaoai_miot.c` 控灯路径已验证可用

## 晚上封装：固件路由伪代码（贴进 xiaoai_aivs.c）

```c
/* 在 xiaoai_aivs_recognize_and_speak() 拿到 ASR 文本后、调 agent-api 前插入 */
static const struct { const char *kw; int act; } s_route[] = {
    /* 设备控制 → MIoT 短答 */
    {"开灯",   ACT_MIOT_ON},  {"打开灯", ACT_MIOT_ON},  {"打开台灯", ACT_MIOT_ON},
    {"关灯",   ACT_MIOT_OFF}, {"关闭灯", ACT_MIOT_OFF}, {"关台灯",   ACT_MIOT_OFF},
    /* 闹钟 → phone_command */
    {"闹钟", ACT_ALARM}, {"提醒", ACT_ALARM}, {"叫我", ACT_ALARM},
    /* 天气 → webpage-assistant 或 weather_live */
    {"天气", ACT_WEATHER}, {"温度", ACT_WEATHER}, {"下雨", ACT_WEATHER},
    /* 音乐 → 播放通道 */
    {"放首", ACT_MUSIC}, {"播放", ACT_MUSIC}, {"听歌", ACT_MUSIC},
};
/* 伪代码流程：
 * 1. 见 ASR 文本
 * 2. 匹配 s_route 表 → 命中则走本地通道，TTS 只说「好的」/「已打开」
 * 3. 未命中 → agent-api febdfad6c119 通用问答
 * 4. 天气类 → 改 agent_id=595534184632 (webpage-assistant)
 * 5. agent 回答 >80 字 → tts_clean_text 截断（TTS 只播首段）
 */
```

## 待晚上做（封装清单）
1. `xiaoai_aivs.c` 加意图关键词路由表（上表）
2. 设备控制走 MIoT 短答「好的」，不发 agent-api
3. 天气 agent_id 切 595534184632
4. `tts_clean_text` 加 80-120 字截断
5. 多轮 session_id 透传（可选）
6. 编译烧录后跑 `test/scenario_verify.py`（9 场景一键验证）
