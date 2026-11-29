# -*- coding: utf-8 -*-
"""nlu_device_query_test.py — NLU 设备信息查询静态沙盒测试（不出声）

对齐小爱 MCP xiaoai_phone 的 battery/storage/volume/brightness/notifications 查询面。
测试 NLU 域分类 + 动作提取 + 参数提取。

用法:
  python nlu_device_query_test.py
"""
import sys
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

# ── NLU 模拟引擎（与 xiaoai_nlu.c 逻辑一致）──

DOMAIN_KEYWORDS = {
    'HOME': ["台灯","灯","空调","窗帘","净化器","风扇","加湿器","插座",
             "扫地机","电视","门锁","门磁","门","传感器","温度","亮度","色温",
             "暖气","地暖","新风","晾衣架","电动","调亮","调暗","太亮","太暗",
             "风速","风量","湿度","热水器","家电","电器","全屋","断电",
             "晚安模式","回家模式","离家模式","观影模式","阅读模式","睡眠模式","场景",
             "取暖器","电暖器","洗衣机","冰箱","微波炉","烤箱","亮一点","暗一点",
             "暖色调","冷色调","暖光","冷光","制冷","制热","除湿","送风"],
    'PHONE': ["闹钟","倒计时","计时","音量","声音","静音","拍照","拍一张",
              "拍个照","拍张照","照相","自拍","摄像头","截屏","截图","截个图",
              "截个屏","长屏","录屏","录个屏","录一段","设置","wifi","WiFi",
              "蓝牙","勿扰","免打扰","手电筒","手电","热点","飞行模式","叫我",
              "起床","喊我","叫醒","关机","重启","充电","电池","省电","相机",
              "视频","录音","录像","护眼","深色","高性能","内存","电量","存储",
              "缓存","专注","震动","分钟后","小时后","启动","截",
              "闪光","4G","5G","NFC","微信","支付宝","抖音","淘宝","京东",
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
              # #174 查询扩展
              "剪贴","在放什么","当前播放","播放的是","在播什么","放的什么","播的什么",
              "有没有电","新通知","跑着什么","空间够","蓝牙连着","声音多少","闹钟还",
              "深色模式","暗黑模式","夜间模式","暗色",
              "打电话","拨打","打给","拨号","呼叫",
              "发短信","发信息","发消息给","发个短信",
              "记一下","记个","帮我记","记个笔记","记个事",
              "查闹钟","闹钟列表","删闹钟","删除闹钟","关掉闹钟",
              "查找手机","手机在哪","找手机","响铃","找一下手机","手机找不到了",
              "运行的","正在运行","后台应用","应用列表",
              "应用",  # C DOMAIN_RULES PHONE 裸词（查应用→PHONE 域）
              "系统版本","手机型号","设备信息"],
    'CLOUD': ["笔记","备忘录","日程","日历","纪念日","短信","联系人",
              "通讯录","相册","照片","待办","通话记录","提醒","记一下","备忘",
              "安排","要做什么","要做的","任务","电话","记个事","来电","未接",
              "已接","拨出","号码","清单","生日","联系","开销","步数",
              "啥事","啥安排","账","通话","挂断","拨打","打给","免提","记录"],
    'MEDIA': ["播放","放点","放首","放歌","暂停","下一首","上一首","换一首",
              "音乐","歌","相声","有声","播客","电台","白噪音","唱","听","曲",
              "小品","评书","戏曲","京剧","黄梅戏","广播剧","助眠","循环",
              "快进","后退","来一首","来点","继续放","继续播","睡前故事","放个"],
}

DEVICE_QUERY_ATTRS = ["电量","电池","存储","内存","空间","音量","亮度","通知","消息",
                      "WiFi","wifi","蓝牙","闹钟","运行","后台","版本","型号",
                      "深色","暗黑","夜间","声音","屏幕",
                      # #174 查询扩展：剪贴板/当前播放
                      "剪贴板","剪贴","在放","在播","播放的","放的","播的","当前播放"]
DEVICE_QUERY_QUERIES = ["多少","查","看看","有什么","是几","是多少","状态","列表",
                        "剩余","还剩","几个","哪些","现在","当前","一下","还有",
                        "多亮","多大","是什么","未读",
                        # #174 自然语序
                        "什么","开着","开了","够不够","有没有","连着",
                        # #175 训练迭代
                        "多吗","够用","宽裕","有"]

ALONE_CMDS = ["播放","放点","放首","放歌","暂停","拍照","拍一张","拍个照","拍张照",
              "照相","自拍","截屏","截图","截个图","截个屏","录个屏","静音","录音","录像","叫我",
              "下一首","上一首","换一首","开灯","关灯","放音乐","快进","后退",
              "再来一首","继续放","继续播","小点声","大点声","亮一点","暗一点","关机","重启",
              "暖光","冷光","暖一点","冷一点","调亮","调暗",
              "回家模式","离家模式","晚安模式","观影模式","阅读模式","睡眠模式",
              "查电量","查存储","查音量","查亮度","查通知","查闹钟",
              "深色模式","暗黑模式","夜间模式","飞行模式",
              "找手机","查找手机","手机在哪","响铃",
              "删闹钟","删除闹钟","关掉闹钟",
              "打电话","发短信","记一下"]

QUESTION_WORDS = ["怎么","如何","为什么","为啥","什么是","推荐","哪个好","什么好",
                  "好不好","行不行","能不能","可不可以","的速度","什么热点","什么歌",
                  "的温度","多少","没听清","吗","谁让你","大不大","小不小"]

# PHONE 动作表（仅查询类，只读手机状态，不触发任何操作/放歌/查找设备）
# ★与 xiaoai_nlu.c PHONE_ACTIONS 查询段同步（2026-11-05 #171）：
#   自然语序触发词 + 蓝牙行必须在「连了什么」(WiFi) 之前
PHONE_ACTIONS = [
    ("还有多少电", "QUERY_BATTERY"), ("多少电", "QUERY_BATTERY"),
    ("查电量", "QUERY_BATTERY"), ("电量多少", "QUERY_BATTERY"),
    ("电池多少", "QUERY_BATTERY"), ("剩余电量", "QUERY_BATTERY"),
    ("电池还有", "QUERY_BATTERY"), ("电量还有", "QUERY_BATTERY"),
    ("电量", "QUERY_BATTERY"),  # 兜底：查一下手机电量
    ("电池还够", "QUERY_BATTERY"),           # #175 电池还够用吗
    ("查存储", "QUERY_STORAGE"), ("存储空间", "QUERY_STORAGE"),
    ("剩余空间", "QUERY_STORAGE"), ("内存多少", "QUERY_STORAGE"),
    ("还剩多少", "QUERY_STORAGE"), ("存储还有", "QUERY_STORAGE"),
    ("用了多少空间", "QUERY_STORAGE"), ("多少空间", "QUERY_STORAGE"),
    ("还宽裕", "QUERY_STORAGE"),             # #175 存储还宽裕吗
    ("查音量", "QUERY_VOLUME"), ("音量多少", "QUERY_VOLUME"),
    ("音量是几", "QUERY_VOLUME"), ("音量是", "QUERY_VOLUME"),
    ("声音多大", "QUERY_VOLUME"), ("音量多大", "QUERY_VOLUME"),
    ("声音是", "QUERY_VOLUME"),
    ("音量开到", "QUERY_VOLUME"),            # #175 音量开到多少了
    ("查亮度", "QUERY_BRIGHTNESS"), ("屏幕亮度", "QUERY_BRIGHTNESS"),
    ("亮度多少", "QUERY_BRIGHTNESS"),
    ("亮度是几", "QUERY_BRIGHTNESS"), ("亮度是", "QUERY_BRIGHTNESS"),
    ("多亮", "QUERY_BRIGHTNESS"), ("亮度调到多少", "QUERY_BRIGHTNESS"),
    ("亮不亮", "QUERY_BRIGHTNESS"),          # #175 K50亮不亮
    ("查通知", "QUERY_NOTIFICATIONS"), ("有什么通知", "QUERY_NOTIFICATIONS"),
    ("看看通知", "QUERY_NOTIFICATIONS"), ("有什么消息", "QUERY_NOTIFICATIONS"),
    ("未读消息", "QUERY_NOTIFICATIONS"),
    ("通知有", "QUERY_NOTIFICATIONS"),
    ("有通知", "QUERY_NOTIFICATIONS"),       # #175 有没有通知/有通知吗
    ("通知多", "QUERY_NOTIFICATIONS"),       # #175 K50通知多吗
    # ★蓝牙查询必须在「连了什么」(WiFi) 之前，否则「蓝牙连了什么」误判 WIFI
    ("蓝牙状态", "QUERY_BT_STATUS"), ("蓝牙连了", "QUERY_BT_STATUS"),
    ("蓝牙连接", "QUERY_BT_STATUS"),
    ("蓝牙开着", "QUERY_BT_STATUS"),         # #175 蓝牙开着吗（WiFi「连着哪个」之前）
    ("连了什么", "QUERY_WIFI_STATUS"), ("连的什么", "QUERY_WIFI_STATUS"),
    ("什么网", "QUERY_WIFI_STATUS"),
    ("WiFi状态", "QUERY_WIFI_STATUS"), ("wifi状态", "QUERY_WIFI_STATUS"),
    ("WiFi是什么", "QUERY_WIFI_STATUS"), ("网络是什么", "QUERY_WIFI_STATUS"),
    ("当前WiFi", "QUERY_WIFI_STATUS"),
    ("连着哪个", "QUERY_WIFI_STATUS"),       # #175 连着哪个WiFi（蓝牙行之后）
    ("运行的", "QUERY_RUNNING_APPS"), ("正在运行", "QUERY_RUNNING_APPS"),
    ("在跑什么", "QUERY_RUNNING_APPS"),
    ("应用列表", "QUERY_RUNNING_APPS"), ("哪些应用", "QUERY_RUNNING_APPS"),
    ("有什么应用", "QUERY_RUNNING_APPS"),    # #175 后台有什么应用
    ("查闹钟", "QUERY_ALARM_LIST"), ("闹钟列表", "QUERY_ALARM_LIST"),
    ("有哪些闹钟", "QUERY_ALARM_LIST"), ("定了几个闹钟", "QUERY_ALARM_LIST"),
    ("几点的闹钟", "QUERY_ALARM_LIST"),      # #175 现在是几点的闹钟
    # ── #174 自然语序补强（既有查询动作）──
    ("有没有电", "QUERY_BATTERY"),
    ("新通知", "QUERY_NOTIFICATIONS"),
    ("跑着什么", "QUERY_RUNNING_APPS"),
    ("空间够", "QUERY_STORAGE"),
    ("蓝牙连着", "QUERY_BT_STATUS"),   # 在 WiFi「连了什么」前
    ("声音多少", "QUERY_VOLUME"),
    ("闹钟还", "QUERY_ALARM_LIST"),
    # ── #174 新查询动作（与 xiaoai_nlu.c PHONE_ACTIONS 同步，first-match 同序）──
    ("深色模式开", "QUERY_DARK_MODE"), ("深色模式状态", "QUERY_DARK_MODE"),
    ("深色模式吗", "QUERY_DARK_MODE"), ("是不是深色", "QUERY_DARK_MODE"),
    ("有没有深色", "QUERY_DARK_MODE"), ("深色模式怎么样", "QUERY_DARK_MODE"),
    ("暗色模式开", "QUERY_DARK_MODE"), ("暗色模式状态", "QUERY_DARK_MODE"),
    ("夜间模式开", "QUERY_DARK_MODE"), ("夜间模式状态", "QUERY_DARK_MODE"),
    ("剪贴", "QUERY_CLIPBOARD"),
    ("在放什么", "QUERY_MEDIA"), ("在播什么", "QUERY_MEDIA"),
    ("播的什么", "QUERY_MEDIA"), ("放的什么", "QUERY_MEDIA"),
    ("当前播放", "QUERY_MEDIA"), ("播放的是", "QUERY_MEDIA"),
    ("正在播放", "QUERY_MEDIA"),
    # ── #175 「查一下X」norm 后仍缺的「查X」行（与 xiaoai_nlu.c 611-619 同序）──
    ("查WiFi", "QUERY_WIFI_STATUS"), ("查wifi", "QUERY_WIFI_STATUS"),
    ("查蓝牙", "QUERY_BT_STATUS"),
    ("查内存", "QUERY_STORAGE"), ("查空间", "QUERY_STORAGE"),
    ("查运行", "QUERY_RUNNING_APPS"), ("查应用", "QUERY_RUNNING_APPS"),
]

DEVICE_HINTS = ["REDMI K80 Ultra","K80 Ultra","红米K80","红米 K80",
                "K80U","K80","k80u","k80",
                "REDMI K50","红米K50","红米 K50","K50","k50",
                "D218B830","D218","这台手机","手机"]


def is_device_query(text):
    # 「在跑什么/后台跑着什么」= 运行中应用查询（裸句特判，防精确匹配降级 CHAT）
    if "在跑" in text or "跑着" in text:
        return True
    # 「亮不亮」= 亮度疑问（无「亮度」attr 子串，特判短路）
    if "亮不亮" in text:
        return True
    # 「电量/电池/存储/音量/亮度/通知/…」+ 查询词组合 → 设备查询
    has_attr = any(a in text for a in DEVICE_QUERY_ATTRS)
    has_query = any(q in text for q in DEVICE_QUERY_QUERIES)
    # 特殊：「多少电/还有多少电/电池还有/电量还有/有没有电」— "电" 单字也算电量属性
    if not has_attr:
        if any(x in text for x in ["多少电", "还有多少电", "电池还有", "电量还有",
                                   "有没有电", "没有电"]):
            has_attr = True
    return has_attr and has_query


def is_conversational(text):
    if is_device_query(text):
        return False
    ascii_only = all(ord(c) < 128 for c in text)
    if ascii_only:
        return True
    if len(text.encode('utf-8')) <= 3:
        return True
    if text in ALONE_CMDS:
        return False
    # 检查是否恰好等于某个域关键词
    for kws in DOMAIN_KEYWORDS.values():
        if text in kws:
            return True
    # 否定
    if not any(x in text for x in ["别忘了","别忘记"]):
        if any(x in text for x in ["不要","别","不想","不准","不许","不是"]):
            ctrl = any(x in text for x in ["开","关","调","关闭","打开"])
            if not ctrl:
                return True
    # 疑问
    if any(q in text for q in QUESTION_WORDS):
        return True
    # 创作
    if any(c in text for c in ["写一首","写一篇","写一封","写一段","写首","写篇","编个","讲个","说个"]):
        return True
    # 混合
    if any(m in text for m in ["然后","接着","顺便","一边","先","再","之后","的同时","的时候","之前","完就","了就","就"]):
        return True
    return False


def classify(text):
    if is_conversational(text):
        return 'CHAT'
    # 设备查询强制走 PHONE 域（避免 HOME 的"亮度"关键词抢走）
    if is_device_query(text):
        return 'PHONE'
    best_score, best = 0, 'UNKNOWN'
    for domain, kws in DOMAIN_KEYWORDS.items():
        score = sum(1 for kw in kws if kw in text)
        # ★与 xiaoai_nlu.c classify 同步（2026-11-05）：设备型号提示同样加权，
        #   否则「把K50的亮度调到50」HOME 裸词「亮度」+1 抢走 → 不发 A2A

        if domain == 'PHONE' and ('手机' in text or '这台' in text
                                  or 'K50' in text or 'k50' in text
                                  or 'K80' in text or 'k80' in text
                                  or 'D218' in text or '红米' in text
                                  or 'REDMI' in text):
            score += 10
        if score > best_score:
            best_score = score
            best = domain
    return best if best_score > 0 else 'CHAT'


def extract_action(text, domain):
    if domain != 'PHONE':
        return 'NONE'
    # ★#175 与 C norm_query_text 同步：「查一下」→「查」归一化后再匹配，
    #   norm/原文任一命中即算（norm 先使「查一下亮度」在「查亮度」行命中）
    norm = text.replace('查一下', '查')
    for trigger, action in PHONE_ACTIONS:
        if trigger in norm or trigger in text:
            return action
    return 'NONE'


def extract_device_hint(text):
    for hint in DEVICE_HINTS:
        if hint in text:
            return hint
    return ''


_CN_TAB = [("零",0),("〇",0),("一",1),("二",2),("两",2),("三",3),("四",4),
           ("五",5),("六",6),("七",7),("八",8),("九",9),("十",10),("百",100)]


def _cn_num_parse(s, i):
    """与 C cn_num_parse 同步：返回 (value, end_index) 或 None"""
    total = section = num = 0
    any_hit = False
    while i < len(s):
        v, slen = -1, 0
        for t, tv in _CN_TAB:
            if s.startswith(t, i):
                v, slen = tv, len(t)
                break
        if v < 0:
            break
        any_hit = True
        i += slen
        if v >= 10:
            if num == 0:
                num = 1
            section += num * v
            num = 0
            if v >= 100:
                total += section
                section = 0
        else:
            num = num * 10 + v
    if not any_hit:
        return None
    return total + section + num, i


def _cn_value_context(s, pos):
    """中文数字须处于设值语境（前一字符 ∈ 到为是加减调至于/%之）"""
    if pos <= 0:
        return False
    return s[pos - 1] in '到为是加减调至于/%之'


def extract_int(text, default=50):
    """与 C xiaoai_nlu_extract_int 同步（#171）：
    - 字母开头 token 整段跳过（K50 里的 50 不参与取值）
    - ASCII 数字串 = 值
    - 中文数字仅在设值语境取值（「调到五十」✓ /「调大一点」的一 ✗）"""
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        if c.isascii() and c.isalpha():
            while i < n and text[i].isascii() and text[i].isalnum():
                i += 1
            continue
        if c.isdigit() and c.isascii():
            j = i
            while j < n and text[j].isascii() and text[j].isdigit():
                j += 1
            return int(text[i:j])
        if _cn_value_context(text, i):
            parsed = _cn_num_parse(text, i)
            if parsed and parsed[1] > i:
                return parsed[0]
        i += 1
    return default


def nlu_parse(text):
    domain = classify(text)
    action = extract_action(text, domain)
    hint = extract_device_hint(text)
    value = extract_int(text, 50)
    return {'domain': domain, 'action': action, 'param': hint, 'value': value}


# ── 测试用例 ──

TESTS = [
    # (输入, 期望域, 期望动作, 说明)
    # ── 设备状态查询（核心，只读）──
    ("查电量",                "PHONE", "QUERY_BATTERY",      "短命令查电量"),
    ("手机还有多少电",        "PHONE", "QUERY_BATTERY",      "口语查电量"),
    ("电量多少",              "PHONE", "QUERY_BATTERY",      "疑问句查电量"),
    ("K50电量多少",           "PHONE", "QUERY_BATTERY",      "指定设备查电量"),
    ("查一下手机电量",        "PHONE", "QUERY_BATTERY",      "礼貌查电量"),
    ("电池还有多少",          "PHONE", "QUERY_BATTERY",      "查电池"),
    ("查存储",                "PHONE", "QUERY_STORAGE",      "短命令查存储"),
    ("手机内存多少",          "PHONE", "QUERY_STORAGE",      "查内存"),
    ("存储空间还剩多少",      "PHONE", "QUERY_STORAGE",      "查剩余空间"),
    ("查音量",                "PHONE", "QUERY_VOLUME",       "查音量"),
    ("音量多少",              "PHONE", "QUERY_VOLUME",       "疑问查音量"),
    ("查亮度",                "PHONE", "QUERY_BRIGHTNESS",   "查亮度"),
    ("亮度多少",              "PHONE", "QUERY_BRIGHTNESS",   "疑问查亮度"),
    ("K50现在亮度是多少",     "PHONE", "QUERY_BRIGHTNESS",   "K50自然语序查亮度"),
    ("查通知",                "PHONE", "QUERY_NOTIFICATIONS","查通知"),
    ("有什么通知",            "PHONE", "QUERY_NOTIFICATIONS","查通知"),
    ("看看通知",              "PHONE", "QUERY_NOTIFICATIONS","看看通知"),
    ("WiFi状态",              "PHONE", "QUERY_WIFI_STATUS",  "查WiFi状态"),
    ("蓝牙状态",              "PHONE", "QUERY_BT_STATUS",    "查蓝牙状态"),
    ("查闹钟",                "PHONE", "QUERY_ALARM_LIST",   "查闹钟列表"),
    ("闹钟列表",              "PHONE", "QUERY_ALARM_LIST",   "闹钟列表"),
    # ── #171 自然语序查询（2026-11-05 参照小爱 MCP 扩充）──
    ("声音多大",              "PHONE", "QUERY_VOLUME",       "自然语序查音量"),
    ("屏幕亮度是多少",        "PHONE", "QUERY_BRIGHTNESS",   "屏幕亮度自然语序"),
    ("蓝牙连了什么",          "PHONE", "QUERY_BT_STATUS",    "蓝牙查询不被WiFi抢"),
    ("现在连的什么网",        "PHONE", "QUERY_WIFI_STATUS",  "自然语序查WiFi"),
    ("用了多少空间",          "PHONE", "QUERY_STORAGE",      "自然语序查存储"),
    ("有哪些闹钟",            "PHONE", "QUERY_ALARM_LIST",   "自然语序查闹钟"),
    ("K50现在屏幕多亮",       "PHONE", "QUERY_BRIGHTNESS",   "K50屏幕多亮"),
    ("在跑什么",              "PHONE", "QUERY_RUNNING_APPS", "自然语序查运行"),
    ("未读消息",              "PHONE", "QUERY_NOTIFICATIONS","未读消息"),
    # ── 设置类（2026-11-05 根因：HOME 裸词「亮度」抢走 → 不发 A2A）──
    # 沙盒 PHONE_ACTIONS 仅查询类，设置类 action 断言 NONE，域断言才是关键
    ("把K50的亮度调到50",     "PHONE", "NONE",               "K50亮度设置→PHONE"),
    ("把K80的亮度调到80",     "PHONE", "NONE",               "K80亮度设置→PHONE"),
    ("把K50的音量调到50%",    "PHONE", "NONE",               "K50音量设置→PHONE"),
    ("把手机亮度调到50",      "PHONE", "NONE",               "手机亮度设置→PHONE"),
    # ── 数值提取（#171 extract_int：K50 token 跳过 + 中文数字）──
    ("把K50的音量调到30",     "PHONE", "NONE",               "K50 token不取值", 30),
    ("把K50的亮度调到五十",   "PHONE", "NONE",               "中文数字五十=50", 50),
    ("把亮度调到三十",        "HOME",  "NONE",               "中文数字三十=30", 30),
    # ── #180 0-值陷阱（extract_int 对 "0" 是合法 found；aivs 禁三元兜50）──
    ("把K80U的亮度调到0",     "PHONE", "NONE",               "亮度0是合法真值", 0),
    ("把K50的音量调到0",      "PHONE", "NONE",               "音量0=静音合法", 0),
    ("把手机亮度调到0",       "PHONE", "NONE",               "手机亮度0合法", 0),
    # ── #174 新查询（深色模式/剪贴板/当前播放 + 自然语序补强）──
    ("深色模式状态",          "PHONE", "QUERY_DARK_MODE",    "深色模式状态查询"),
    ("深色模式开着吗",        "PHONE", "QUERY_DARK_MODE",    "深色模式疑问"),
    ("夜间模式开了吗",        "PHONE", "QUERY_DARK_MODE",    "夜间模式疑问"),
    ("打开深色模式",          "PHONE", "NONE",               "深色设置不误判(沙盒无SET表)"),
    ("剪贴板里是什么",        "PHONE", "QUERY_CLIPBOARD",    "剪贴板查询"),
    ("读一下剪贴板",          "PHONE", "QUERY_CLIPBOARD",    "剪贴板自然语序"),
    ("在放什么",              "PHONE", "QUERY_MEDIA",        "当前播放查询"),
    ("现在播放的是什么",      "PHONE", "QUERY_MEDIA",        "播放自然语序"),
    ("播放音乐",              "MEDIA", "NONE",               "播放指令不误判为查询"),
    ("手机有没有电",          "PHONE", "QUERY_BATTERY",      "有没有电自然语序"),
    ("有没有新通知",          "PHONE", "QUERY_NOTIFICATIONS","新通知自然语序"),
    ("后台跑着什么",          "PHONE", "QUERY_RUNNING_APPS", "跑着什么"),
    ("空间够不够",            "PHONE", "QUERY_STORAGE",      "空间够不够"),
    ("蓝牙连着谁",            "PHONE", "QUERY_BT_STATUS",    "蓝牙连着不被WiFi抢"),
    ("现在声音多少",          "PHONE", "QUERY_VOLUME",       "声音多少"),
    ("闹钟还有几个",          "PHONE", "QUERY_ALARM_LIST",   "闹钟还"),
    # ── #175 训练迭代（口语自然语序 15 条，2026-11-05 二轮）──
    ("有没有通知",            "PHONE", "QUERY_NOTIFICATIONS","有没有通知"),
    ("手机有通知吗",          "PHONE", "QUERY_NOTIFICATIONS","有通知吗"),
    ("屏幕现在多亮",          "PHONE", "QUERY_BRIGHTNESS",   "屏幕现在多亮"),
    ("手机音量开到多少了",    "PHONE", "QUERY_VOLUME",       "音量开到多少了"),
    ("蓝牙开着吗",            "PHONE", "QUERY_BT_STATUS",    "蓝牙开着不被WiFi抢"),
    ("蓝牙连着耳机吗",        "PHONE", "QUERY_BT_STATUS",    "蓝牙连着耳机"),
    ("连着哪个WiFi",          "PHONE", "QUERY_WIFI_STATUS",  "连着哪个WiFi"),
    ("现在是几点的闹钟",      "PHONE", "QUERY_ALARM_LIST",   "几点的闹钟"),
    ("后台有什么应用",        "PHONE", "QUERY_RUNNING_APPS", "有什么应用"),
    ("内存还剩多少",          "PHONE", "QUERY_STORAGE",      "内存还剩多少"),
    ("K50亮不亮",             "PHONE", "QUERY_BRIGHTNESS",   "K50亮不亮特判"),
    ("K50音量多大",           "PHONE", "QUERY_VOLUME",       "K50音量多大"),
    ("K50通知多吗",           "PHONE", "QUERY_NOTIFICATIONS","通知多吗"),
    ("电池还够用吗",          "PHONE", "QUERY_BATTERY",      "电池还够用"),
    ("存储还宽裕吗",          "PHONE", "QUERY_STORAGE",      "存储还宽裕"),
    # ── #175 「查一下X」norm 归一化（本轮误判 SET_BRIGHTNESS 根因回归）──
    ("查一下亮度",            "PHONE", "QUERY_BRIGHTNESS",   "查一下亮度→QUERY(原误判SET)"),
    ("查一下音量",            "PHONE", "QUERY_VOLUME",       "查一下音量→QUERY"),
    ("查一下通知",            "PHONE", "QUERY_NOTIFICATIONS","查一下通知→QUERY"),
    ("查一下闹钟",            "PHONE", "QUERY_ALARM_LIST",   "查一下闹钟→QUERY"),
    ("查一下电量",            "PHONE", "QUERY_BATTERY",      "查一下电量→QUERY"),
    ("查一下存储",            "PHONE", "QUERY_STORAGE",      "查一下存储→QUERY"),
    ("查一下蓝牙",            "PHONE", "QUERY_BT_STATUS",    "查一下蓝牙→查蓝牙"),
    ("查一下WiFi",            "PHONE", "QUERY_WIFI_STATUS",  "查一下WiFi→查WiFi"),
    ("查WiFi",                "PHONE", "QUERY_WIFI_STATUS",  "查WiFi新行"),
    ("查蓝牙",                "PHONE", "QUERY_BT_STATUS",    "查蓝牙新行"),
    ("查内存",                "PHONE", "QUERY_STORAGE",      "查内存新行"),
    ("查空间",                "PHONE", "QUERY_STORAGE",      "查空间新行"),
    ("查运行",                "PHONE", "QUERY_RUNNING_APPS", "查运行新行"),
    ("查应用",                "PHONE", "QUERY_RUNNING_APPS", "查应用新行"),
    # ── 不应误分类（纯聊天/创作/家居/媒体）──
    ("今天天气怎么样",        "CHAT",  "NONE",               "闲聊"),
    ("帮我写一首诗",          "CHAT",  "NONE",               "创作"),
    ("开灯",                  "HOME",  "NONE",               "家居控制"),
    ("关空调",                "HOME",  "NONE",               "家居控制"),
]


def main():
    print("=" * 70)
    print("NLU 设备信息查询静态沙盒测试（对齐小爱 MCP）")
    print("=" * 70)

    passed, failed = 0, 0
    for case in TESTS:
        text, exp_domain, exp_action, desc = case[:4]
        exp_value = case[4] if len(case) > 4 else None
        r = nlu_parse(text)
        domain_ok = r['domain'] == exp_domain
        action_ok = (exp_action == 'NONE' or r['action'] == exp_action)
        value_ok = (exp_value is None or r['value'] == exp_value)
        status = "PASS" if (domain_ok and action_ok and value_ok) else "FAIL"
        if status == "PASS":
            passed += 1
        else:
            failed += 1
        extra = f" exp_val={exp_value}" if exp_value is not None else ""
        print(f"[{status}] {desc:20s} | '{text}' → {r['domain']}/{r['action']} "
              f"(期望 {exp_domain}/{exp_action}) param='{r['param']}' val={r['value']}{extra}")

    print(f"\n{'=' * 70}")
    print(f"RESULT: {passed} PASS / {failed} FAIL / {len(TESTS)} TOTAL")
    if failed == 0:
        print("★ 全部通过！NLU 设备查询对齐小爱 MCP。")
    else:
        print(f"⚠ {failed} 条失败，需检查。")
    return 0 if failed == 0 else 1


if __name__ == '__main__':
    raise SystemExit(main())
