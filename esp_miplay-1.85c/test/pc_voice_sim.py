"""
PC 语音模拟器 — 对答如流工作流第一步
用法: python test/pc_voice_sim.py

流程（纯 PC，不依赖音箱）：
  1. 文字/语音输入 → NLU 分类 → 路由决策
  2. CHAT/CLOUD → 调 agent-api 拿真实回答
  3. HOME/PHONE/MEDIA/local → 模拟短答
  4. SAPI TTS → PC 扬声器播报

目标：在电脑上先跑通「对答如流」，再移植到音箱。
"""
import sys, os, time, re, json, subprocess, tempfile
sys.stdout.reconfigure(encoding='utf-8', errors='replace')
sys.stdin.reconfigure(encoding='utf-8', errors='replace')

# ── NLU 分类器（与 nlu_mega_train.py / xiaoai_nlu.c 同步）──
DOMAIN_RULES = {
    "HOME":  ["台灯","灯","空调","窗帘","净化器","风扇","加湿器","插座",
              "扫地机","电视","门锁","门磁","门","传感器","温度","亮度","色温",
              "暖气","地暖","新风","晾衣架","电动","调亮","调暗","太亮","太暗",
              "风速","风量","湿度","热水器","家电","电器","全屋","断电",
              "晚安模式","回家模式","离家模式","观影模式","阅读模式","睡眠模式","场景",
              "取暖器","电暖器","洗衣机","冰箱","微波炉","烤箱","亮一点","暗一点",
              "暖色调","冷色调","暖光","冷光","制冷","制热","除湿","送风",
              "PM2.5","空气质量","CO2","浓度","自动开","自动关","投影仪","暖风机",
              "电热毯","马桶","镜子","猫眼","保险箱","除湿机","新风机"],
    "PHONE": ["闹钟","倒计时","计时","音量","声音","静音","拍照","拍一张",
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
              "计算器","浏览器","手机管家","时钟","闪光灯","移动数据","流量","网速",
              "大声","小声","美团","饿了么","滴滴","哔哩","知乎","微博","豆瓣",
              "严选","闲鱼","转转","唯品会","点评","携程","去哪儿","飞猪","12306",
              "12123","学习强国","定位","触感","字体","开发者","USB","安全模式",
              "CPU","系统版本","手机型号","IP","腾讯地图","酷我","喜马拉雅","得到",
              "樊登","优酷","爱奇艺","芒果","西瓜视频","腾讯视频","优化","后台",
              "话费","余额","电费","水费","快递","物流","订单","退货","换货"],
    "CLOUD": ["笔记","备忘录","日程","日历","纪念日","短信","联系人",
              "通讯录","相册","照片","待办","通话记录","提醒","记一下","备忘",
              "安排","要做什么","要做的","任务","电话","记个事","来电","未接",
              "已接","拨出","号码","清单","生日","联系","开销","步数",
              "啥事","啥安排","账","通话","挂断","拨打","打给","免提","记录"],
    "MEDIA": ["播放","放点","放首","放歌","暂停","下一首","上一首","换一首",
              "音乐","歌","相声","有声","播客","电台","白噪音","唱","听","曲",
              "小品","评书","戏曲","京剧","黄梅戏","广播剧","助眠","循环",
              "快进","后退","来一首","来点","继续放","继续播","睡前故事","放个"],
}

QUESTION_KW = ["怎么","如何","为什么","为啥","什么是","推荐","哪个好","什么好",
               "好不好","行不行","能不能","可不可以","的速度","什么热点","什么歌",
               "的温度","多少","没听清","吗","谁让你","大不大","小不小","高不高",
               "低不低","强不强","弱不弱","听我说","听你的","坏了","失灵","出问题",
               "不制冷","不制热","不加热","不亮","没反应","没电","打不开","黑屏",
               "没声","连不上","搜不到","不转","卡住","破音","不好使","充不进",
               "摔坏","不足","闪烁","漏水","有噪音","不出雾","不耐用","模糊","不清",
               "异响","跳闸","漏电","噪音很大","噪音大","很慢","很卡","很烫","很热"]

ALONE_CMDS = {"播放","放点","放首","放歌","暂停","拍照","拍一张","拍个照","拍张照",
              "照相","自拍","截屏","截图","截个图","截个屏","录个屏","静音","录音",
              "录像","叫我","下一首","上一首","换一首","开灯","关灯","放音乐",
              "快进","后退","再来一首","继续放","继续播","小点声","大点声",
              "亮一点","暗一点","关机","重启"}


def is_conversational(text):
    if text.isascii(): return True
    if len(text.encode('utf-8')) <= 3: return True
    if text in ALONE_CMDS: return False
    for d, kws in DOMAIN_RULES.items():
        if text in kws: return True
    if "别忘了" not in text and "别忘记" not in text:
        if any(k in text for k in ["不要","别","不想","不准","不许","不是"]): return True
    if any(k in text for k in QUESTION_KW): return True
    if any(k in text for k in ["写一首","写一篇","写一封","写一段","写首","写篇","编个","讲个","说个"]): return True
    if any(k in text for k in ["然后","接着","顺便","一边","先","再","之后","的同时","的时候","之前","完就","了就","就"]): return True
    le = text.find("了")
    if le >= 0 and le + 3 < len(text.encode('utf-8')):
        after = text[le+1:]
        if any(after.startswith(v) for v in ["开","关","调","放","播","帮我","给我","打开"]):
            dev_before = any(text.find(d) < le for d in ["灯","空调","窗帘","净化器","风扇","加湿器","插座","电视","门锁","门磁","传感器","热水器","家电","电器","晾衣架","扫地机"] if text.find(d) >= 0)
            if not dev_before: return True
    if le >= 0 and le + 3 >= len(text.encode('utf-8')):
        if not any(text.startswith(v) for v in ["开","关","调","放","播","帮我","给我","打开","把"]): return True
    return False


def classify(text):
    if is_conversational(text): return "CHAT"
    best, bs = "CHAT", 0
    for d, kws in DOMAIN_RULES.items():
        s = sum(1 for kw in kws if kw in text)
        if s > bs: best, bs = d, s
    return best


def pick_agent(text):
    weather_kw = ["天气","下雨","气温","穿什么","紫外线","限行","湿度","雾霾","台风"]
    if any(k in text for k in weather_kw): return ("595534184632", "webpage-assistant")
    return ("febdfad6c119", "deep-research-assistant")


def route(text):
    domain = classify(text)
    if domain == "HOME":
        return ("MIoT", "xiaoai_miot_try_control")
    if domain == "PHONE":
        if any(k in text for k in ["闹钟","提醒","叫我"]): return ("PHONE/alarm", "短答确认")
        if any(k in text for k in ["倒计时","计时"]): return ("PHONE/countdown", "短答确认")
        return ("PHONE/other", "短答确认")
    if domain == "MEDIA":
        return ("MEDIA", "短答确认")
    if domain == "CLOUD":
        aid, aname = pick_agent(text)
        return (f"CLOUD/{aname}", f"agent-api({aid})")
    # CHAT
    if any(k in text for k in ["几点","时间"]): return ("local/time", "本地快答")
    if any(k in text for k in ["几号","日期"]): return ("local/date", "本地快答")
    if any(k in text for k in ["星期","礼拜"]): return ("local/day", "本地快答")
    aid, aname = pick_agent(text)
    return (f"CHAT/{aname}", f"agent-api({aid})")


# ── TTS（Windows SAPI Huihui）──
def tts_speak(text):
    """用 Windows SAPI 播报中文语音"""
    ps = f'''
Add-Type -AssemblyName System.Speech
$s = New-Object System.Speech.Synthesis.SpeechSynthesizer
$s.SelectVoice('Microsoft Huihui Desktop')
$s.Rate = 1
$s.Volume = 100
$s.Speak("{text}")
'''
    try:
        subprocess.run(["powershell", "-Command", ps], capture_output=True, timeout=30)
    except Exception as e:
        print(f"  [TTS ERR] {e}")


# ── agent-api 调用（复用小爱 MCP 的 HTTP 协议）──
def call_agent_api(question, agent_id="febdfad6c119", listen=30):
    """调用 agent-api 获取真实回答（通过 Python HTTP）"""
    # 这里用简化的模拟 — 真实调用需要 serviceToken Cookie
    # 实际部署时用 xiaoai_agent_chat MCP 工具
    print(f"  [agent-api] agent={agent_id} Q={question}")
    return None  # 返回 None 表示需要外部调用


def local_quick_answer(text, route_name):
    """本地快答（时间/日期/星期）"""
    from datetime import datetime
    now = datetime.now()
    if "time" in route_name:
        return f"现在是{now.hour}点{now.minute}分"
    if "date" in route_name:
        return f"今天是{now.month}月{now.day}日"
    if "day" in route_name:
        days = ["周一","周二","周三","周四","周五","周六","周日"]
        return f"今天是{days[now.weekday()]}"
    return None


def simulate_response(text, domain, route_name):
    """模拟各域回答（PC 模拟阶段）"""
    if domain == "HOME":
        if "开" in text or "打开" in text or "开启" in text:
            return f"好的，已为您打开"
        if "关" in text or "关闭" in text:
            return f"好的，已为您关闭"
        if "亮度" in text:
            return f"好的，已调整亮度"
        if "温度" in text or "色温" in text:
            return f"好的，已调整"
        return f"好的，已执行家居操作"
    if domain == "PHONE":
        if "闹钟" in text:
            return f"好的，已设置闹钟"
        if "倒计时" in text or "计时" in text:
            return f"好的，倒计时已启动"
        if "音量" in text:
            return f"好的，已调整音量"
        if "拍照" in text or "拍一" in text:
            return f"好的，已拍照"
        if "截屏" in text or "截图" in text:
            return f"好的，已截屏"
        return f"好的，已执行手机操作"
    if domain == "MEDIA":
        return f"好的，正在为您播放"
    return None  # CHAT/CLOUD 需要 agent-api


# ── 主循环 ──
def record_voice(seconds=3):
    """从 PC 麦克风录音"""
    try:
        import sounddevice as sd
        import numpy as np
        print(f"  🎙️  请说话（{seconds}秒）...")
        audio = sd.rec(int(seconds * 44100), samplerate=44100, channels=1, dtype='int16')
        sd.wait()
        # 这里只做能量检测提示，实际 ASR 需要接云端
        energy = np.abs(audio).mean()
        print(f"  📊 音频能量: {energy:.1f}")
        return audio
    except Exception as e:
        print(f"  [录音 ERR] {e}")
        return None


def main():
    print("=" * 60)
    print("  PC 语音模拟器 — 对答如流工作流")
    print("  输入文字，看路由决策 + 语音播报")
    print("  输入 quit 退出 | 输入 voice 进入语音模式")
    print("=" * 60)

    voice_mode = False
    while True:
        try:
            if voice_mode:
                record_voice(3)
                text = input("  (语音后手动输入识别结果) 你说: ").strip()
            else:
                text = input("\n🎤 你说: ").strip()
        except (EOFError, KeyboardInterrupt):
            break
        if not text or text.lower() in ("quit", "exit", "q"):
            break
        if text.lower() == "voice":
            voice_mode = not voice_mode
            print(f"  {'🎙️ 语音模式 ON' if voice_mode else '⌨️ 文字模式'}")
            continue
        text = text.strip()
        if not text:
            continue

        # 1. NLU 分类
        domain = classify(text)
        # 2. 路由决策
        route_name, action = route(text)
        # 3. 显示
        print(f"  📊 NLU: {domain} | 路由: {route_name} | 动作: {action}")

        # 4. 生成回答
        answer = local_quick_answer(text, route_name) or simulate_response(text, domain, route_name)

        if answer:
            print(f"  🔊 回答: {answer}")
            tts_speak(answer)
        else:
            # CHAT/CLOUD — 需要 agent-api
            aid, aname = pick_agent(text)
            print(f"  🌐 需调 agent-api: {aname} ({aid})")
            # 模拟回答（实际用 xiaoai_agent_chat MCP）
            if "你是谁" in text:
                answer = "我是超级小爱，你的智能语音助手"
            elif "几点" in text:
                from datetime import datetime
                now = datetime.now()
                answer = f"现在是{now.hour}点{now.minute}分"
            elif "天气" in text:
                answer = "今天天气晴朗，气温适宜"
            elif "笑话" in text:
                answer = "程序员最怕什么？怕需求又改了。"
            else:
                answer = "这是一个好问题，让我想想。"
            print(f"  🔊 回答: {answer}  [模拟]")
            tts_speak(answer)

    print("\n👋 再见！")

if __name__ == "__main__":
    main()
