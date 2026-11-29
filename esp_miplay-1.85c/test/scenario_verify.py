"""
场景封装验证脚本（晚上封装进音箱后跑）— 有声版多轮对答
用法: python.exe scenario_verify.py
前置: 音箱已烧录新固件，COM37，PC 扬声器/麦克风可用
"""
import sys, time, threading, re, os, wave
sys.stdout.reconfigure(encoding='utf-8', errors='replace')
import serial, winsound, sounddevice as sd, numpy as np

COM_PORT = 'COM37'
BAUD = 115200
SR = 44100
TEMP = os.environ.get('TEMP', '/tmp')

# ── 场景清单（对照 findings_silent_scenarios.md）──
# (类别, 问法WAV路径或None=用TTS生成, 期望关键词, 路由通道)
SCENARIOS = [
    ("time",     "现在几点了",        ["点", "分", "时间"],           "agent"),
    ("date",     "明天星期几",        ["星期", "周二", "周三"],       "agent"),
    ("joke",     "讲个笑话",          ["程序员", "笑", "面试"],       "agent"),
    ("math",     "一加一等于几",      ["2", "二"],                    "agent"),
    ("identity", "你是谁",            ["超级小爱", "助手", "智能"],   "agent"),
    ("weather",  "今天天气怎么样",    ["晴", "雨", "温", "度", "云"], "agent-web"),
    ("device",   "打开台灯",          ["好的", "开", "已", "成功"],   "miot"),
    ("music",    "播放周杰伦的歌",    ["播放", "周杰伦", "歌"],       "music"),
    ("farewell", "再见",              ["再见", "拜拜", "顺利", "欢"], "agent"),
]

serial_lines = []
serial_lock = threading.Lock()
stop_serial = False

def serial_monitor():
    global stop_serial
    try:
        ser = serial.Serial(COM_PORT, BAUD, timeout=1)
    except Exception as e:
        print(f"[ERR] {COM_PORT}: {e}")
        return
    while not stop_serial:
        try:
            raw = ser.readline()
            if raw:
                line = raw.decode('utf-8', errors='replace').strip()
                with serial_lock:
                    serial_lines.append((time.time(), line))
        except Exception:
            pass
    ser.close()

def play_wav(path, label=""):
    if not os.path.exists(path):
        print(f"    [MISS] {path}")
        return False
    print(f"    [PLAY] {label or os.path.basename(path)}")
    winsound.PlaySound(path, winsound.SND_FILENAME)
    return True

def ensure_wav(text, filename):
    """用 SAPI 生成 WAV（已有的复用）"""
    path = os.path.join(TEMP, filename)
    if os.path.exists(path):
        return path
    import subprocess
    ps = f'''
Add-Type -AssemblyName System.Speech
$s = New-Object System.Speech.Synthesis.SpeechSynthesizer
$s.SelectVoice('Microsoft Huihui Desktop')
$stream = New-Object System.IO.MemoryStream
$s.SetOutputToWaveStream($stream)
$s.Speak('{text}')
[System.IO.File]::WriteAllBytes('{path}', $stream.ToArray())
'''
    ps_path = os.path.join(TEMP, f'gen_{filename}.ps1')
    with open(ps_path, 'w', encoding='utf-8') as f:
        f.write(ps)
    subprocess.run(['powershell', '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', ps_path],
                   capture_output=True, timeout=30)
    return path

def extract(lines):
    r = {'asr': [], 'answer': [], 'tts': [], 'wake': False, 'stream_done': False,
         'greeting': '', 'route': ''}
    for l in lines:
        if 'WAKEWORD DETECTED' in l: r['wake'] = True
        m = re.search(r"ASR FINAL: '?([^'\n]+?)'?\s*$", l)
        if m: r['asr'].append(m.group(1).strip())
        m = re.search(r'agent-api answer(?: \[[^\]]+\])?(?: \(\d+ B\))?: (.+)', l)
        if m: r['answer'].append(m.group(1).strip())
        m = re.search(r'cloud Toast: (.+)', l)
        if m: r['answer'].append(m.group(1).strip())
        m = re.search(r'TTS text \(cleaned\): (.+)', l)
        if m: r['tts'].append(m.group(1).strip())
        if 'stream playback done' in l: r['stream_done'] = True
        if 'greeting:' in l: r['greeting'] = l.split('greeting:')[-1].strip()
        if 'miot' in l.lower() or 'route' in l.lower(): r['route'] += l + ' | '
    return r

def run_scenario(idx, category, question, expect_kw, channel):
    print(f"\n{'='*60}")
    print(f"  [{idx}] {category}: {question}  (期望通道: {channel})")
    print(f"{'='*60}")

    with serial_lock: serial_lines.clear()

    # 唤醒
    wake_path = ensure_wav('小爱同学', 'wake.wav')
    woke = False
    for att in range(3):
        play_wav(wake_path, f'唤醒(att {att+1})')
        time.sleep(3.5)
        with serial_lock:
            info = extract([l for _, l in serial_lines])
        if info['wake']:
            woke = True
            print(f"    ✅ 唤醒成功 greeting={info['greeting'] or '?'}")
            break
        print(f"    ⚠️ 唤醒失败 att {att+1}")
        time.sleep(1.5)
    if not woke:
        print("    ❌ SKIP (未唤醒)")
        return {'cat': category, 'ok': False, 'reason': 'no_wake'}

    # 问句
    with serial_lock: serial_lines.clear()
    q_path = ensure_wav(question, f'q_{idx}.wav')
    time.sleep(0.8)
    play_wav(q_path, question)

    # 等回答（最多 25s，轮询 stream playback done）
    got = False
    for i in range(50):
        time.sleep(0.5)
        with serial_lock:
            lines = [l for _, l in serial_lines]
        info = extract(lines)
        if info['stream_done'] and (info['answer'] or info['tts']):
            got = True
            break
        if info['answer'] and i > 30:
            got = True
            break

    info = extract([l for _, l in serial_lines])
    ans = info['answer'] or info['tts']
    ans_text = ans[0][:100] if ans else '(none)'
    hit = any(k in ans_text for k in expect_kw) if ans else False

    print(f"    ASR:   {info['asr'] or '(none)'}")
    print(f"    ANS:   {ans_text}")
    print(f"    播完:  {'YES' if info['stream_done'] else 'NO'}")
    print(f"    关键词: {'✅ 命中' if hit else '⚠️ 未命中'} {expect_kw}")

    ok = got and info['stream_done']
    print(f"    VERDICT: {'PASS' if ok and hit else 'PARTIAL' if ok else 'FAIL'}")
    return {'cat': category, 'ok': ok, 'hit': hit, 'asr': info['asr'], 'ans': ans_text,
            'stream': info['stream_done'], 'greeting': info['greeting']}

def main():
    global stop_serial
    print("=== 场景封装验证（有声多轮）===\n")
    t = threading.Thread(target=serial_monitor, daemon=True)
    t.start()
    time.sleep(3)

    results = []
    for i, (cat, q, kw, ch) in enumerate(SCENARIOS, 1):
        r = run_scenario(i, cat, q, kw, ch)
        results.append(r)
        if i < len(SCENARIOS):
            print("  ... cool down 6s ...")
            time.sleep(6)

    print(f"\n{'='*60}\n  SUMMARY\n{'='*60}")
    p = sum(1 for r in results if r.get('ok'))
    for r in results:
        st = 'PASS' if r.get('ok') and r.get('hit') else 'PARTIAL' if r.get('ok') else 'FAIL'
        print(f"  {r['cat']:10s} {st:8s} asr={r.get('asr','')} ans={r.get('ans','')[:50]}")
    print(f"\n  Score: {p}/{len(results)}")
    stop_serial = True

if __name__ == '__main__':
    main()
