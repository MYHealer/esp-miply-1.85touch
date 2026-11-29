"""
PC 语音模拟批量验证 — 对答如流工作流验收
用法: python test/pc_batch_verify.py

对每条指令：NLU 分类 → 路由决策 → 模拟/真实回答 → 统计正确率
"""
import sys, os
sys.stdout.reconfigure(encoding='utf-8', errors='replace')
sys.path.insert(0, os.path.dirname(__file__))

from pc_voice_sim import classify, route, local_quick_answer, simulate_response, pick_agent

# ── 场景清单：(指令, 期望域, 期望路由前缀) ──
SCENARIOS = [
    # HOME 域
    ("打开台灯",        "HOME", "MIoT"),
    ("关灯",            "HOME", "MIoT"),
    ("把空调调到26度",   "HOME", "MIoT"),
    ("打开窗帘",        "HOME", "MIoT"),
    ("调暗一点",        "HOME", "MIoT"),
    ("全屋关灯",        "HOME", "MIoT"),
    ("打开净化器",      "HOME", "MIoT"),
    ("色温调到暖光",    "HOME", "MIoT"),
    # PHONE 域
    ("设个明早7点的闹钟", "PHONE", "PHONE"),
    ("5分钟倒计时",     "PHONE", "PHONE"),
    ("打开WiFi",        "PHONE", "PHONE"),
    ("拍照",            "PHONE", "PHONE"),
    ("截屏",            "PHONE", "PHONE"),
    ("调大音量",        "PHONE", "PHONE"),
    ("打开手电筒",      "PHONE", "PHONE"),
    # MEDIA 域
    ("播放周杰伦的歌",  "MEDIA", "MEDIA"),
    ("放点轻音乐",      "MEDIA", "MEDIA"),
    ("暂停",            "MEDIA", "MEDIA"),
    ("下一首",          "MEDIA", "MEDIA"),
    # CLOUD 域
    ("今天有什么安排",  "CLOUD", "CLOUD"),
    ("帮我记一下笔记",  "CLOUD", "CLOUD"),
    ("查看日程",        "CLOUD", "CLOUD"),
    # CHAT 域
    ("现在几点了",      "CHAT", "local/time"),
    ("今天几号",        "CHAT", "local/date"),
    ("明天星期几",      "CHAT", "local/day"),
    ("你是谁",          "CHAT", "CHAT"),
    ("讲个笑话",        "CHAT", "CHAT"),
    ("你好吗",          "CHAT", "CHAT"),
    ("今天天气怎么样",  "CHAT", "CHAT"),
    ("推荐一部电影",    "CHAT", "CHAT"),
    # 否定/疑问 → CHAT
    ("不要关灯",        "CHAT", "CHAT"),
    ("灯开着吗",        "CHAT", "CHAT"),
    ("怎么学音乐",      "CHAT", "CHAT"),
]


def main():
    print("=" * 60)
    print("  PC 语音模拟 — 批量场景验证")
    print("=" * 60)

    total = len(SCENARIOS)
    domain_ok = 0
    route_ok = 0
    fails = []

    for text, exp_domain, exp_route in SCENARIOS:
        domain = classify(text)
        route_name, action = route(text)

        d_match = domain == exp_domain
        r_match = route_name.startswith(exp_route) or exp_route in route_name

        if d_match: domain_ok += 1
        if r_match: route_ok += 1

        status = "✅" if (d_match and r_match) else "❌"
        if not (d_match and r_match):
            fails.append((text, exp_domain, domain, exp_route, route_name))

        print(f"  {status} 「{text}」 域:{domain}(期望{exp_domain}) 路由:{route_name}(期望{exp_route})")

    print(f"\n{'=' * 60}")
    print(f"  域分类: {domain_ok}/{total} ({100*domain_ok//total}%)")
    print(f"  路由决策: {route_ok}/{total} ({100*route_ok//total}%)")

    if fails:
        print(f"\n  ❌ 失败 {len(fails)} 条:")
        for text, ed, ad, er, ar in fails:
            print(f"    「{text}」 域:{ad}(期望{ed}) 路由:{ar}(期望{er})")

    print(f"{'=' * 60}")
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
