"""语音测试: 小爱同学 → 把K50音量调到50% → 全链路日志抓取"""
import sys, os, time, threading, serial, winsound, wave, subprocess
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

COM_PORT = 'COM37'
BAUD = 115200
TOOLS = r'E:\ESP\esp-miply-1.85touch\esp_miplay-1.85c\tools'
WAKE_WAV = os.path.join(TOOLS, 'wakeword.wav')       # 真人录音，WakeNet 识别率高
CMD_WAV = os.path.join(TOOLS, 'tts_k50_vol50.wav')   # 小爱 TTS「把K50的音量调到百分之五十」
TEMP = os.environ.get('TEMP', '.')

lines = []
stop_flag = False
wake_event = threading.Event()
rec_event = threading.Event()
ready_event = threading.Event()   # WakeNet 真正就绪（非启动日志误报）

def serial_monitor():
    global stop_flag
    try:
        ser = serial.Serial(COM_PORT, BAUD, timeout=0.3)
        ser.reset_input_buffer()
        print(f"[SERIAL] {COM_PORT} OK")
    except Exception as e:
        print(f"[ERR] serial: {e}")
        return
    while not stop_flag:
        try:
            raw = ser.readline()
            if raw:
                line = raw.decode('utf-8', errors='replace').strip()
                ts = time.strftime('%H:%M:%S')
                print(f"[{ts}] {line}")
                lines.append(line)
                # ★精确匹配：只认真正的唤醒检测行。
                # 旧版 'wake' in line 会命中 "WakeNet active — say 小爱同学 to start"
                # 这类启动日志 → 假 TRIGGERED（上轮失败根因之一）。
                if 'WAKEWORD DETECTED' in line:
                    wake_event.set()
                # WakeNet 模型就绪（可开始播唤醒词了）
                if 'WakeNet active' in line:
                    ready_event.set()
                # 板子已运行（心跳）= voice init 早已完成，WakeNet 一样可用
                if 'LVGL_TICK' in line or 'UI: pos=' in line:
                    ready_event.set()
                # 真正进入录音（cloud_task 唤醒分支）
                if 'mic started' in line or 'WAKE → start mic' in line:
                    rec_event.set()
        except Exception:
            pass
    ser.close()

# 1. 验证音频存在
for f, desc in [(WAKE_WAV, 'wakeword (真人)'), (CMD_WAV, 'cmd_k50_vol50 (小爱TTS)')]:
    if not os.path.exists(f):
        print(f"[ERR] {desc} not found: {f}")
        sys.exit(1)
    with wave.open(f) as w:
        dur = w.getnframes() / w.getframerate()
        print(f"[WAV] {desc}: {dur:.2f}s {w.getframerate()}Hz")

# 2. 启动串口监听
print(f"[START] serial monitor on {COM_PORT}...")
t = threading.Thread(target=serial_monitor, daemon=True)
t.start()
time.sleep(1)

# ★先等 WakeNet 真正就绪再播唤醒词（板子 boot→voice init≈7s，
# 旧版直接播会撞上 WakeNet 未 ready → 白播 + 启动日志误报 TRIGGERED）
print("[WAIT] waiting for WakeNet ready (max 30s)...")
if not ready_event.wait(timeout=30):
    print("[WARN] WakeNet ready line not seen in 30s, proceeding anyway")

# 3. 播放唤醒词
print(f"[PLAY] wakeword.wav ({os.path.getsize(WAKE_WAV)} bytes)...")
winsound.PlaySound(WAKE_WAV, winsound.SND_FILENAME)
print("[PLAY] wakeword done")

# 4. 等待唤醒（只认 WAKEWORD DETECTED）
print("[WAIT] waiting for WakeNet (max 8s)...")
if wake_event.wait(timeout=8):
    print("[OK] WakeNet TRIGGERED!")
    rec_event.wait(timeout=5)   # 等真正进入录音
    time.sleep(0.3)
    # 5. 播放指令（录音/greeting 已开）
    print(f"[PLAY] cmd_k50_vol50.wav LOUD...")
    winsound.PlaySound(CMD_WAV, winsound.SND_FILENAME)
    print("[PLAY] cmd done")
    # 6. 等待处理
    print("[WAIT] waiting 20s for ASR+NLU+A2A+TTS...")
    time.sleep(20)
else:
    print("[FAIL] WakeNet did NOT trigger in 8s, retrying...")
    winsound.PlaySound(WAKE_WAV, winsound.SND_FILENAME)
    if wake_event.wait(timeout=8):
        print("[OK] WakeNet triggered on retry!")
        rec_event.wait(timeout=5)
        time.sleep(0.3)
        winsound.PlaySound(CMD_WAV, winsound.SND_FILENAME)
        time.sleep(20)
    else:
        print("[FAIL] WakeNet still not triggered")

# 7. 结果分析
print("\n" + "=" * 70)
print("VOICE TEST RESULTS: 小爱同学, 把K50音量调到50%")
print("=" * 70)

def filter_lines(*keywords):
    return [l for l in lines if any(k.lower() in l.lower() for k in keywords)]

categories = {
    'WAKE':  ['WAKEWORD', 'DETECTED', 'wake', 'Wake', 'WN9', 'wakenet'],
    'ASR':   ['ASR', 'asr', 'recognize', 'speech', 'text', 'audiotask'],
    'NLU':   ['NLU', 'nlu', 'domain', 'route', 'intent', 'PHONE', 'HOME', 'classify'],
    'A2A':   ['A2A', 'a2a', 'sendMsg', 'K50', 'K80', 'device', 'volume', '音量'],
    'TTS':   ['TTS', 'tts', 'speak', 'Synthesize', '播报'],
    'ERROR': ['error', 'fail', 'ERROR', 'FAIL', '对不起'],
}

for cat, kws in categories.items():
    found = filter_lines(*kws)
    if found:
        print(f"\n--- {cat} ({len(found)}) ---")
        for l in found[-8:]:
            print(f"  {l}")

print(f"\nTotal serial lines: {len(lines)}")
stop_flag = True
time.sleep(0.5)
print("[DONE]")
