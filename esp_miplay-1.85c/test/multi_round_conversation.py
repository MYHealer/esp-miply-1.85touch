"""
多轮对话测试：PC 扬声器发指令 → 音箱回答 → PC 麦验证。
目标：对答入流，每轮串口文本 == PC 麦听到的内容。

流程（每轮）：
  1. PC 扬声器播唤醒词「小爱同学」
  2. 等音箱回「唉/我在」（PC 麦可捕获）
  3. PC 扬声器播指令（问句）
  4. 等云端 ASR + NLP + TTS 回答
  5. PC 麦录回答音频，串口抓回答文本
  6. 对比：串口文本 vs 麦克风是否听到语音
"""
import sys, time, threading, wave, os, re, json
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

import serial
import winsound
import sounddevice as sd
import numpy as np

TEMP = os.environ.get('TEMP', '/tmp')
COM_PORT = 'COM37'
BAUD = 115200
SR = 44100

# ── 测试指令（多轮）──
COMMANDS = [
    ("wake",  os.path.join(TEMP, 'wake.wav'),  "唤醒词"),
    ("cmd",   os.path.join(TEMP, 'cmd5.wav'),  "讲个笑话"),
]

# 多轮对话：唤醒后连续问多个问题（用已有 cmd1-5 音频）
QUESTIONS = [
    (os.path.join(TEMP, 'cmd.wav'),  "Q1: 指令1"),
    (os.path.join(TEMP, 'cmd2.wav'), "Q2: 指令2"),
    (os.path.join(TEMP, 'cmd3.wav'), "Q3: 指令3"),
    (os.path.join(TEMP, 'cmd5.wav'), "Q4: 讲个笑话"),
]

# ── 串口 ──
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

def record_mic(duration, path):
    audio = sd.rec(int(duration * SR), samplerate=SR, channels=1, dtype='int16')
    sd.wait()
    with wave.open(path, 'wb') as wf:
        wf.setnchannels(1); wf.setsampwidth(2); wf.setframerate(SR)
        wf.writeframes(audio.tobytes())
    s = audio.flatten().astype(np.float64)
    rms = float(np.sqrt(np.mean(s**2)))
    peak = float(np.max(np.abs(s)))
    return rms, peak

def extract_texts(lines):
    """从串口日志提取 ASR/agent/TTS 文本 — 匹配 2026-11 真实日志格式"""
    result = {'asr': [], 'toast': [], 'tts': [], 'greeting': '', 'wake': False,
              'rec_bytes': 0, 'rec_rms': 0, 'tts_done': [], 'stream_done': [],
              'agent_answer': []}
    for l in lines:
        if 'WAKEWORD DETECTED' in l:
            result['wake'] = True
        # ASR FINAL: '讲个笑话'  或  ASR text: 讲个笑话
        m = re.search(r"ASR (?:FINAL|text): '?([^'\n]+?)'?\s*$", l)
        if m:
            t = m.group(1).strip()
            if t and t not in result['asr']:
                result['asr'].append(t)
        # cloud Toast: xxx
        m = re.search(r'cloud Toast: (.+)', l)
        if m: result['toast'].append(m.group(1).strip())
        # agent-api answer: xxx  或  agent-api answer [name] (123 B): xxx
        m = re.search(r'agent-api answer(?: \[[^\]]+\])?(?: \(\d+ B\))?: (.+)', l)
        if m:
            t = m.group(1).strip()
            if t: result['agent_answer'].append(t)
        # TTS text (cleaned): xxx
        m = re.search(r'TTS text \(cleaned\): (.+)', l)
        if m: result['tts'].append(m.group(1).strip())
        # 兼容旧格式 "text":"xxx".*codec
        if not result['tts']:
            m = re.search(r'"text":"([^"]+)".*codec', l)
            if m: result['tts'].append(m.group(1))
        # greeting: '唉' (formant 350ms)
        if 'greeting:' in l:
            result['greeting'] = l.split('greeting:')[-1].strip()
        # cloud[0]: rec=237568B(7.42s) RMS=437.6
        m = re.search(r'rec=(\d+)B.*RMS=([\d.]+)', l)
        if m:
            result['rec_bytes'] = int(m.group(1))
            result['rec_rms'] = float(m.group(2))
        if 'TTS audio done' in l:
            result['tts_done'].append(l)
        if 'stream playback done' in l:
            result['stream_done'].append(l)
    return result

def run_round(round_num, question_wav, question_label):
    """一轮完整对话"""
    print(f"\n{'='*60}")
    print(f"  ROUND {round_num}: {question_label}")
    print(f"{'='*60}")

    with serial_lock: serial_lines.clear()

    # Step 1: 唤醒（最多重试 2 次）
    print("  [1] Wake...")
    woke = False
    for attempt in range(3):
        play_wav(os.path.join(TEMP, 'wake.wav'), f"小爱同学(attempt {attempt+1})")
        time.sleep(4)
        with serial_lock:
            lines = [l for _, l in serial_lines]
        info = extract_texts(lines)
        if info['wake']:
            woke = True
            break
        print(f"    -> attempt {attempt+1} failed, retrying...")
        time.sleep(2)

    greet = info.get('greeting', '')
    print(f"    -> Woke={woke}, Greeting={greet or '(none)'}")

    if not woke:
        print("    -> SKIP this round (no wake)")
        return {'round': round_num, 'woke': False}

    # Step 2: PC 麦开始录 + 播指令
    print("  [2] Ask + record...")
    with serial_lock: serial_lines.clear()

    mic_data = {}
    def mic_worker():
        rms, peak = record_mic(16, os.path.join(TEMP, f'round{round_num}_mic.wav'))
        mic_data['rms'] = rms; mic_data['peak'] = peak

    mt = threading.Thread(target=mic_worker, daemon=True)
    mt.start()
    time.sleep(1)  # 让麦先开始录

    play_wav(question_wav, question_label)

    # Step 3: 等云端回答 + TTS 播完（poll stream playback done，上限 20s）
    print("  [3] Waiting for cloud answer + TTS playback done...")
    tts_played_done = False
    for wait_i in range(40):  # 40 × 500ms = 20s
        time.sleep(0.5)
        with serial_lock:
            lines = [l for _, l in serial_lines]
        if any('stream playback done' in l for l in lines):
            tts_played_done = True
            print(f"    -> stream playback done at {wait_i*0.5:.1f}s")
            break
        if any('TTS audio done' in l for l in lines) and wait_i > 10:
            # TTS 收完但播放未结束，再等一会
            pass
    if not tts_played_done:
        print("    -> (timeout, no 'stream playback done' — continuing)")
    time.sleep(1)  # 尾音缓冲

    # Step 4: 分析
    with serial_lock:
        all_lines = [l for _, l in serial_lines]
    info = extract_texts(all_lines)
    mic_rms = mic_data.get('rms', 0)

    # 合并回答来源：agent-api answer 优先，其次 toast，最后 tts text
    answers = info['agent_answer'] or info['toast'] or info['tts']

    print(f"  [4] Results:")
    print(f"    ASR heard:      {info['asr'] or '(none)'}")
    print(f"    Agent answer:   {info['agent_answer'] or '(none)'}")
    print(f"    Toast answer:   {info['toast'] or '(none)'}")
    print(f"    TTS text:       {info['tts'] or '(none)'}")
    print(f"    Rec:            {info['rec_bytes']}B RMS={info['rec_rms']:.1f}")
    print(f"    TTS done:       {len(info['tts_done'])} msgs")
    for l in info['tts_done']:
        print(f"      {l.split(']')[-1].strip() if ']' in l else l}")
    print(f"    Stream done:    {len(info['stream_done'])} msgs")
    print(f"    PC-Mic:         RMS={mic_rms:.1f} PEAK={mic_data.get('peak',0):.0f}")

    # 判断
    has_answer = bool(answers)
    mic_heard = mic_rms > 20
    tts_consumed = False
    for l in info['tts_done']:
        m = re.search(r'ring w=(\d+) r=(\d+)', l)
        if m and int(m.group(2)) > 0:
            tts_consumed = True
    # stream playback done 是真·播完信号
    if info['stream_done']:
        tts_consumed = True

    print(f"\n    >> Answer in log:  {'YES' if has_answer else 'NO'}")
    print(f"    >> TTS consumed:   {'YES' if tts_consumed else 'NO'}")
    print(f"    >> Stream played:  {'YES' if tts_played_done else 'NO'}")
    print(f"    >> PC-Mic heard:   {'YES' if mic_heard else 'NO'}")

    if has_answer and tts_consumed and mic_heard:
        print(f"    >> VERDICT: PASS (log + audio consistent)")
    elif has_answer and not tts_consumed:
        print(f"    >> VERDICT: PARTIAL (text in log but TTS not consumed)")
    elif has_answer and not mic_heard:
        print(f"    >> VERDICT: PARTIAL (text in log but mic didn't hear)")
    else:
        print(f"    >> VERDICT: FAIL")

    return {
        'round': round_num, 'woke': True, 'answer': has_answer,
        'tts_consumed': tts_consumed, 'mic_heard': mic_heard,
        'asr': info['asr'], 'toast': answers, 'tts': info['tts'],
        'agent': info['agent_answer'], 'mic_rms': mic_rms,
        'stream_played': tts_played_done,
    }

def main():
    global stop_serial
    print("=== Multi-Round Conversation Test ===")
    print("PC Speaker -> ESP32 -> PC Mic (verify consistency)\n")

    t = threading.Thread(target=serial_monitor, daemon=True)
    t.start()
    time.sleep(3)

    # 检查启动状态
    with serial_lock:
        boot = [l for _, l in serial_lines]
    if not any('WakeNet ready' in l for l in boot):
        print("[WARN] WakeNet not ready, waiting...")
        time.sleep(5)

    # 多轮测试
    results = []
    for i, (qwav, qlabel) in enumerate(QUESTIONS):
        r = run_round(i+1, qwav, qlabel)
        results.append(r)
        if i < len(QUESTIONS) - 1:
            print(f"\n  ... cooling down 5s before next round ...")
            time.sleep(5)

    # 总结
    print(f"\n{'='*60}")
    print(f"  MULTI-ROUND SUMMARY")
    print(f"{'='*60}")
    passed = 0
    for r in results:
        status = "PASS" if (r.get('answer') and r.get('tts_consumed') and r.get('mic_heard')) else \
                 "PARTIAL" if r.get('answer') else "FAIL"
        if status == "PASS": passed += 1
        print(f"  Round {r['round']}: {status} "
              f"(woke={r.get('woke')}, answer={r.get('answer')}, "
              f"tts={r.get('tts_consumed')}, mic={r.get('mic_heard',False)})")
        if r.get('toast'):
            print(f"    -> {r['toast'][0][:80]}")
    print(f"\n  Score: {passed}/{len(results)}")

    stop_serial = True

if __name__ == '__main__':
    main()
