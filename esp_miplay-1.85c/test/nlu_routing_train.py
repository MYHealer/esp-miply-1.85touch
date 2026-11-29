"""
NLU 智慧路由 PC 训练 — 千千万日常对话意图识别验证
用法: python nlu_routing_train.py
模拟 xiaoai_nlu_parse() 逻辑，验证域→工具派发正确
"""
import sys, re
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

# ── 模拟 NLU 分类逻辑（与 xiaoai_nlu.c DOMAIN_RULES 一致）──
DOMAIN_RULES = {
    "HOME":  ["台灯","灯","空调","窗帘","净化器","风扇","加湿器","插座",
              "扫地机","电视","门锁","门磁","传感器","温度","亮度","色温",
              "调亮","调暗","太亮","太暗","风速","风量","湿度"],
    "PHONE": ["闹钟","倒计时","计时","音量","声音","静音","拍照","拍一张",
              "拍个照","拍张照","照相","自拍","摄像头","截屏","截图","截个图",
              "wifi","WiFi","蓝牙","勿扰","免打扰","手电筒","手电",
              "热点","飞行模式","叫我","起床","喊我","叫醒",
              "相机","视频","录音","录像","护眼"],
    "CLOUD": ["笔记","备忘录","日程","日历","纪念日","短信","联系人",
              "通讯录","相册","照片","待办","通话记录","安排","要做什么",
              "任务","电话","记个事","记一下","来电","未接","已接","拨出"],
    "MEDIA": ["播放","放点","放首","放歌","暂停","下一首","上一首","换一首",
              "音乐","歌","相声","有声","播客","电台","白噪音","唱","听","曲",
              "小品","评书","戏曲","京剧","黄梅戏","广播剧","助眠"],
}

NEGATION_KW = ["不要","别","不想","不准","不许"]
QUESTION_KW = ["怎么","如何","为什么","为啥","推荐","哪个好","什么好","好不好","行不行","能不能","的速度","什么热点","什么歌","的温度","多少","没听清","吗"]
MIXED_KW = ["然后","接着","顺便","一边","先","再","之后"]

def is_conversational(text):
    if text.isascii(): return True
    if "别忘了" not in text and "别忘记" not in text:
        if any(k in text for k in NEGATION_KW): return True
    if any(k in text for k in QUESTION_KW): return True
    if any(k in text for k in MIXED_KW): return True
    le = text.find("了")
    if le >= 0:
        after = text[le+1:]
        if any(after.startswith(v) for v in ["开","关","调","放","播","帮我","给我","打开"]):
            return True
        if not after and not any(text.startswith(v) for v in ["开","关","调","放","播","帮我","给我","打开","把"]):
            return True
    return False

def classify(text):
    if is_conversational(text): return "CHAT"
    best, best_score = "CHAT", 0
    for domain, kws in DOMAIN_RULES.items():
        score = sum(1 for kw in kws if kw in text)
        if score > best_score:
            best, best_score = domain, score
    return best

def pick_agent(text):
    """天气→webpage，其他→deep-research"""
    weather_kw = ["天气","下雨","气温","穿什么","紫外线","限行","湿度","雾霾","台风"]
    if any(k in text for k in weather_kw): return "webpage(595534184632)"
    return "deep-research(febdfad6c119)"

def route_decision(text):
    """完整路由决策：NLU 域→工具"""
    domain = classify(text)
    if domain == "HOME":
        return ("MIoT 直连", "xiaoai_miot_try_control")
    if domain == "PHONE":
        if any(k in text for k in ["闹钟","提醒","叫我"]): return ("PHONE/alarm", "短答确认")
        if any(k in text for k in ["倒计时","计时"]): return ("PHONE/countdown", "短答确认")
        return ("PHONE/other", "短答确认")
    if domain == "MEDIA":
        return ("MEDIA/music", "短答确认")
    if domain == "CLOUD":
        return ("CLOUD/query", pick_agent(text))
    # CHAT 域
    if any(k in text for k in ["几点","时间"]): return ("local/time", "本地快答")
    if any(k in text for k in ["几号","日期"]): return ("local/date", "本地快答")
    if any(k in text for k in ["星期","礼拜"]): return ("local/day", "本地快答")
    return ("CHAT/agent", pick_agent(text))

# ── 千千万日常对话测试集 ──
TESTS = [
    # (问法, 期望域, 期望路由)
    # === 时间/日期/星期 ===
    ("现在几点了", "CHAT", "local/time"),
    ("今天几号", "CHAT", "local/date"),
    ("明天星期几", "CHAT", "local/day"),
    ("现在什么时间", "CHAT", "local/time"),
    # === 自我介绍/闲聊 ===
    ("你是谁", "CHAT", "CHAT/agent"),
    ("你叫什么名字", "CHAT", "CHAT/agent"),
    ("介绍一下你自己", "CHAT", "CHAT/agent"),
    ("今天心情不好", "CHAT", "CHAT/agent"),
    ("讲个笑话", "CHAT", "CHAT/agent"),
    ("你会做什么", "CHAT", "CHAT/agent"),
    ("早上好", "CHAT", "CHAT/agent"),
    ("晚安", "CHAT", "CHAT/agent"),
    ("谢谢你", "CHAT", "CHAT/agent"),
    ("再见", "CHAT", "CHAT/agent"),
    # === 知识/问答 ===
    ("为什么天空是蓝色的", "CHAT", "CHAT/agent"),
    ("什么是人工智能", "CHAT", "CHAT/agent"),
    ("地球到月球有多远", "CHAT", "CHAT/agent"),
    ("1加1等于几", "CHAT", "CHAT/agent"),
    ("中国的首都是哪里", "CHAT", "CHAT/agent"),
    ("水的化学式是什么", "CHAT", "CHAT/agent"),
    # === 翻译/创作 ===
    ("用英语说你好世界", "CHAT", "CHAT/agent"),
    ("翻译一下我爱你", "CHAT", "CHAT/agent"),
    ("写一首关于秋天的诗", "CHAT", "CHAT/agent"),
    ("帮我写一段自我介绍", "CHAT", "CHAT/agent"),
    # === 天气 ===
    ("今天天气怎么样", "CHAT", "CHAT/agent"),
    ("北京今天天气怎么样", "CHAT", "CHAT/agent"),
    ("明天会下雨吗", "CHAT", "CHAT/agent"),
    ("今天穿什么合适", "CHAT", "CHAT/agent"),
    # === 家居控制 ===
    ("打开台灯", "HOME", "MIoT 直连"),
    ("关灯", "HOME", "MIoT 直连"),
    ("打开客厅的灯", "HOME", "MIoT 直连"),
    ("把灯关掉", "HOME", "MIoT 直连"),
    ("把空调打开", "HOME", "MIoT 直连"),
    ("关闭空调", "HOME", "MIoT 直连"),
    ("亮度调到50", "HOME", "MIoT 直连"),
    ("把温度调到26度", "HOME", "MIoT 直连"),
    ("打开净化器", "HOME", "MIoT 直连"),
    ("窗帘打开", "HOME", "MIoT 直连"),
    # === 手机操作 ===
    ("帮我定一个明早7点的闹钟", "PHONE", "PHONE/alarm"),
    ("设个5分钟倒计时", "PHONE", "PHONE/countdown"),
    ("明天6点叫我起床", "PHONE", "PHONE/alarm"),
    ("音量调到50", "PHONE", "PHONE/other"),
    ("打开手电筒", "PHONE", "PHONE/other"),
    ("关闭WiFi", "PHONE", "PHONE/other"),
    # === 音乐 ===
    ("播放一首周杰伦的歌", "MEDIA", "MEDIA/music"),
    ("放首歌听", "MEDIA", "MEDIA/music"),
    ("我想听音乐", "MEDIA", "MEDIA/music"),
    ("听个相声", "MEDIA", "MEDIA/music"),
    # === 云数据 ===
    ("帮我看看笔记", "CLOUD", "CLOUD/query"),
    ("今天有什么日程", "CLOUD", "CLOUD/query"),
    ("查看我的待办", "CLOUD", "CLOUD/query"),
    ("查一下联系人张三", "CLOUD", "CLOUD/query"),
]

def main():
    print("=== NLU 智慧路由 PC 训练（千千万日常对话）===\n")
    total = len(TESTS)
    pass_count = 0
    fail_cases = []
    
    for text, expect_domain, expect_route in TESTS:
        domain = classify(text)
        route_str, tool = route_decision(text)
        route_label = f"{route_str}"
        
        # 判断是否通过（域和路由都对才算 PASS）
        domain_ok = (domain == expect_domain) or (expect_domain == "CHAT" and domain == "CHAT")
        route_ok = (route_label == expect_route)
        ok = domain_ok and route_ok
        if ok:
            pass_count += 1
        else:
            fail_cases.append((text, expect_domain, domain, expect_route, route_label))
        
        status = "PASS" if ok else "FAIL"
        print(f"  [{status}] {text}")
        print(f"         期望: {expect_domain}/{expect_route}")
        print(f"         实际: {domain}/{route_label} → {tool}")
    
    print(f"\n{'='*60}")
    print(f"  Score: {pass_count}/{total} ({100*pass_count//total}%)")
    
    if fail_cases:
        print(f"\n  FAIL 明细:")
        for text, ed, ad, er, ar in fail_cases:
            print(f"    {text}")
            print(f"      域: 期望={ed} 实际={ad}")
            print(f"      路由: 期望={er} 实际={ar}")
    
    print(f"\n  路由分布:")
    routes = {}
    for text, _, _ in TESTS:
        r, t = route_decision(text)
        routes[r] = routes.get(r, 0) + 1
    for r, c in sorted(routes.items(), key=lambda x: -x[1]):
        print(f"    {r}: {c} 次")

if __name__ == '__main__':
    main()
