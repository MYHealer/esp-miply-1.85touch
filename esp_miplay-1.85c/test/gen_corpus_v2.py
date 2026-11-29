# -*- coding: utf-8 -*-
"""
gen_corpus_v2.py — 高质量3k语料 v2：按小爱 MCP 可查询能力构造「真实状态查询」+ 保留经典合理句。
替换 dialog_corpus.json（垃圾语料 v1 作废）。
字段: [{id, text, expected_domain, expected_route}]
规则: 每条都是真实可问的交互；expected_route 按 NLU 期望路由给。
"""
import sys, json, random
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

random.seed(20261103)

# ── 1) 手机/账号/设备「状态查询」语料（对齐 MCP 可查面）──
def q(template_parts, rte):
    """模板组合: parts 可含 {x} 槽，用 fill 表。"""
    pass

# 槽位表（对象/属性，全真实可查）
PHONE_OBJ = ["手机", "这台手机", "手机的电量", "这台设备的电量"]
QUERY_VERB = ["查一下", "看看", "帮我查", "问一下", "看一下", "现在", ""]

STATE_QUERIES = []  # (text, route)
A = STATE_QUERIES.append

# —— 手机状态 ——
batt = ["手机电量", "还剩多少电", "电量多少", "手机还有多少电", "这台手机电量"]
for v in QUERY_VERB:
    for b in batt:
        A((f"{v}{b}还有多少", "PHONE/query"))
        A((f"{v}{b}", "PHONE/query"))
A((f"查一下手机电量", "PHONE/query"))
A((f"手机快没电了吗", "PHONE/query"))
A((f"查一下手机存储空间", "PHONE/query"))
A((f"手机存储还剩多少", "PHONE/query"))
A((f"看一下手机音量", "PHONE/query"))
A((f"手机音量现在多少", "PHONE/query"))
A((f"查一下手机亮度", "PHONE/query"))
A((f"现在手机亮度多少", "PHONE/query"))
A((f"查一下手机网络", "PHONE/query"))
A((f"WiFi 连上了吗", "PHONE/query"))
A((f"蓝牙开着吗", "PHONE/query"))
A((f"查一下手机蓝牙状态", "PHONE/query"))
A((f"手机正在运行哪些应用", "PHONE/query"))
A((f"看看现在开着的应用", "PHONE/query"))
A((f"查一下手机内存", "PHONE/query"))
A((f"内存占用高吗", "PHONE/query"))

# —— 通知 / 短信 / 来电 ——
NQ = ["我有几条未读通知", "查一下通知", "看看手机通知", "有新的消息吗", "查一下未读消息",
      "看看有没有短信", "最近收到什么短信", "查一下未接来电", "看看通话记录", "谁给我打的电话"]
for n in NQ:
    A((n, "PHONE/query"))

# —— 健康 / 手环 ——
HQ = ["今天走了多少步", "查一下我的步数", "今天运动量怎么样", "看一下我的心率",
      "昨晚睡眠怎么样", "睡眠质量如何", "查一下我睡了几个小时", "今天消耗多少卡路里",
      "我的体重是多少", "查一下每天的心率", "这周走了多少步", "今天站立了多久"]
for h in HQ:
    A((h, "PHONE/query"))

# —— 账号 / 云 ——
CQ = [
    "我的笔记里有什么", "查一下我的云笔记", "看看我的备忘录", "我有哪些待办",
    "今天有什么日程", "查一下明天的日程", "我的日历上有什么安排", "最近的纪念日是什么",
    "我最近的联系人是谁", "查一下通讯录", "相册里有多少张照片", "看看我的云相册",
    "最近拍了什么照片", "我有哪些云端文件", "查一下云盘文件", "我的收藏有什么",
    "云存储用了多少", "查一下云空间用量", "我的云盘里有什么文件", "查看最近的云备份",
]
for c in CQ:
    A((c, "CLOUD"))

# —— 米家设备状态 ——
MQ = [
    "台灯开着吗", "客厅的灯亮不亮", "空气净化器在运行吗", "查一下净化器状态",
    "温度计现在多少度", "查一下室温湿度", "门磁感应器状态", "看看宿舍门是开是关",
    "人在传感器检测到人吗", "屋里有人吗", "插排的耗电情况", "看看风扇现在几档",
    "窗帘现在开合状态", "加湿器在开着吗", "查一下家里湿度", "空调现在多少度",
    "湿度多少", "查一下温度", "空气质量怎么样", "今天家里空气质量如何",
]
for m in MQ:
    A((m, "MIoT"))

# —— 音乐 / 媒体（真实检索）——
MX = ["放首歌", "播放周杰伦的歌", "来点轻音乐", "暂停播放", "下一首", "换一首歌",
      "来首周深的歌", "放点白噪音", "播放相声", "来一段新闻"]
for m in MX:
    A((m, "MEDIA"))

# —— 天气 / 时间 / 常识（真实有用）——
WX = [
    "今天天气怎么样", "明天会下雨吗", "查一下今天的天气", "现在几点", "今天是几号",
    "今天星期几", "明天气温多少", "有什么好的火锅店", "推荐一家川菜",
    "帮我规划北京三日游", "北京有什么景点", "上海天气怎么样",
]
for w in WX:
    A((w, "CHAT/agent"))

# ── 2) 经典合理交互（保留 v1 里语义完整的，去除梗/空句/矛盾混合）──
CLASSIC = [
    # 知识/学习
    ("为什么天是蓝色的", "CHAT/agent"),
    ("水的沸点是多少", "CHAT/agent"),
    ("怎么缓解焦虑", "CHAT/agent"),
    ("怎么学好英语", "CHAT/agent"),
    ("什么是微服务", "CHAT/agent"),
    ("帮我讲讲牛顿第一定律", "CHAT/agent"),
    ("怎么泡一壶好茶", "CHAT/agent"),
    ("热牛奶多长时间", "CHAT/agent"),
    ("怎么挑选西瓜", "CHAT/agent"),
    ("北京有哪些著名景点", "CHAT/agent"),
    ("推荐几本值得读的书", "CHAT/agent"),
    ("写一篇关于春天的作文", "CHAT/agent"),
    ("帮我写个请假理由", "CHAT/agent"),
    ("有哪些高效的健身动作", "CHAT/agent"),
    ("睡眠不好怎么改善", "CHAT/agent"),
    ("为什么人会打喷嚏", "CHAT/agent"),
    ("怎么快速入睡", "CHAT/agent"),
    ("一道简单的家常菜怎么做", "CHAT/agent"),
    ("帮我算一下房贷利息", "CHAT/agent"),
    ("今天有什么节日", "CHAT/agent"),
    # 对话/表达
    ("你好", "CHAT/agent"),
    ("谢谢", "CHAT/agent"),
    ("你是谁", "CHAT/agent"),
    ("你会做什么", "CHAT/agent"),
    ("今天心情不太好", "CHAT/agent"),
    ("讲个笑话", "CHAT/agent"),
    ("晚安", "CHAT/agent"),
    ("明天叫醒我", "PHONE/alarm"),
    # 手机操作
    ("设一个早上7点的闹钟", "PHONE/alarm"),
    ("倒计时5分钟", "PHONE/timer"),
    ("把音量调大", "PHONE/other"),
    ("帮我拍张照", "PHONE/other"),
    ("把屏幕亮点", "PHONE/other"),
    ("打开勿扰模式", "PHONE/other"),
    ("帮我连上蓝牙", "PHONE/other"),
    ("十点提醒我开会", "PHONE/alarm"),
    # 时间日期
    ("现在几点", "local/time"),
    ("今天星期几", "local/day"),
    ("今天是几号", "local/date"),
    # 家居控制（日常真实）
    ("打开台灯", "MIoT"),
    ("关闭台灯", "MIoT"),
    ("把台灯调亮一点", "MIoT"),
    ("把台灯调暗", "MIoT"),
    ("色温调到暖光", "MIoT"),
    ("打开客厅灯", "MIoT"),
    ("关灯", "MIoT"),
    ("打开空调", "MIoT"),
    ("空调调到26度", "MIoT"),
    ("打开风扇", "MIoT"),
]

# ── 3) 组装：人工金句（STATE_QUERIES + CLASSIC 去重）——
def build():
    seen = {}
    # 先注入人工金句（保质量）
    manual = STATE_QUERIES + CLASSIC
    for t, r in manual:
        if t not in seen:
            seen[t] = r
    # 另加手机状态细查（清晰模板，勿叠加壳）
    detail = [
        ("查一下手机电量", "PHONE/query"),
        ("手机还剩多少电", "PHONE/query"),
        ("查一下手机音量", "PHONE/query"),
        ("手机亮度多少", "PHONE/query"),
        ("查一下手机存储", "PHONE/query"),
        ("查一下手机内存", "PHONE/query"),
        ("看看哪些应用在运行", "PHONE/query"),
        ("蓝牙连上了吗", "PHONE/query"),
        ("WiFi 连接正常吗", "PHONE/query"),
        ("手电筒开着吗", "PHONE/query"),
        ("闹钟设了吗", "PHONE/query"),
        ("今天走了多少步", "PHONE/query"),
        ("昨晚睡了几个小时", "PHONE/query"),
        ("查一下我的心率", "PHONE/query"),
        ("昨天走了多少步", "PHONE/query"),
        ("我有哪些云笔记", "CLOUD"),
        ("看看我的待办", "CLOUD"),
        ("今天有什么日程", "CLOUD"),
        ("相册里有多少照片", "CLOUD"),
        ("云盘里有什么文件", "CLOUD"),
        ("我的音乐收藏是什么", "CLOUD"),
        ("查一下台灯状态", "MIoT"),
        ("净化器开着吗", "MIoT"),
        ("现在室内温度多少", "MIoT"),
        ("湿度多少", "MIoT"),
        ("门磁状态如何", "MIoT"),
        ("谁在屋里", "MIoT"),
        ("播放一首周杰伦的歌", "MEDIA"),
        ("来点轻音乐", "MEDIA"),
        ("放一段白噪音", "MEDIA"),
        ("讲个相声", "MEDIA"),
        ("播一集新闻", "MEDIA"),
    ]
    for t, r in detail:
        if t not in seen:
            seen[t] = r

    items = list(seen.items())
    # 过滤重复尾缀（如「还有多少还有多少」两遍）
    items = [(t, r) for t, r in items if t.count("还有多少") < 2]
    random.shuffle(items)
    corpus = []
    for i, (t, r) in enumerate(items, 1):
        corpus.append({"id": i, "text": t, "expected_domain": (r.split('/')[0] if '/' in r else r),
                       "expected_route": r})
    return corpus

corpus = build()
with open('dialog_corpus.json', 'w', encoding='utf-8') as f:
    json.dump(corpus, f, ensure_ascii=False, indent=1)

# 统计
from collections import Counter
routes = Counter(c['expected_route'] for c in corpus)
print(f"生成 {len(corpus)} 条 覆盖 {len(routes)} 路由")
for k, v in routes.most_common():
    print(f"  {k}: {v}")
print("\n前 15 条:")
for c in corpus[:15]:
    print(f"  [{c['id']}] ({c['expected_route']}) {c['text']}")