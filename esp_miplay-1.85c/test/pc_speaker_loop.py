"""
PC 麦克风/扬声器 ↔ 音箱 联合测试
用法: python test/pc_speaker_loop.py

流程：
  1. 你对着音箱喊「小爱同学」（真人语音，PC 不参与唤醒）
  2. 音箱回「诶」→ 进入录音
  3. 本脚本用 PC 扬声器播指令（TTS）
  4. 音箱 ASR→NLU→路由→回答→TTS 播放
  5. PC 麦克风录回答 + 串口抓日志
  6. 对比：串口文本 vs 麦克风是否听到语音
"""
import sys, os, time, threading, serial, winsound, subprocess, wave, json
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

COM_PORT = 'COM37'
BAUD = 115200
SR = 44100
TEMP = os.environ.get('TEMP', '/tmp')

# ── 测试指令 ──
COMMANDS = [
    "现在几点了",
    "今天天气怎么样",
    "打开台灯",
    "讲个笑话",
    "你是谁",
    "播放周杰伦的歌",
    "设个7点的闹钟",
    "明天星期几",
]

# ── 串口监听 ──
serial_lines = []
serial_lock = threading.Lock()
stop_serial = False

def serial_monitor():
    global stop_serial
    try:
        ser = serial.Serial(COM_PORT, BAUD, timeout=0.5)
        ser.reset_input_buffer()
    except Exception as e:
        print(f"[ERR] 串口 {COM_PORT}: {e}")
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

# ── TTS 播放指令（PC 扬声器）──
def tts_play(text):
    ps = f'''
Add-Type -AssemblyName System.Speech
$s = New-Object System.Speech.Synthesis.SpeechSynthesizer
$s.SelectVoice('Microsoft Huihui Desktop')
$s.Rate = 1
$s.Volume = 100
$s.Speak('{text}')
'''
    subprocess.run(['powershell', '-Command', ps], capture_output=True)

# ── PC 麦克风录音（录音箱回答）──
def mic_record(seconds=6):
    try:
        import sounddevice as sd
        import numpy as np
        audio = sd.rec(int(seconds * SR), samplerate=SR, channels=1, dtype='int16')
        sd.wait()
        energy = float(np.abs(audio).mean())
        # 保存 WAV
        path = os.path.join(TEMP, 'spk_response.wav')
        with wave.open(path, 'w') as wf:
            wf.setnchannels(1)
            wf.setsampwidth(2)
            wf.setframerate(SR)
            wf.writeframes(audio.tobytes())
        return energy, path
    except Exception as e:
        print(f"  [录音 ERR] {e}")
        return 0, None

def get_serial_since(ts):
    with serial_lock:
        return [l for t, l in serial_lines if t >= ts]

def main():
    global stop_serial

    print("=" * 60)
    print("  PC ↔ 音箱 联合测试")
    print("  流程: 你喊「小爱同学」→ 脚本播指令 → 录回答 → 抓日志")
    print("=" * 60)

    # 启动串口监听
    t = threading.Thread(target=serial_monitor, daemon=True)
    t.start()
    time.sleep(0.5)

    results = []

    for i, cmd in enumerate(COMMANDS):
        print(f"\n{'─'*50}")
        print(f"  [{i+1}/{len(COMMANDS)}] 指令: {cmd}")
        print(f"  👉 请对音箱喊「小爱同学」唤醒...")
        input("  按回车继续（已唤醒后）...")

        ts = time.time()
        print(f"  🔊 PC 扬声器播指令: {cmd}")
        tts_play(cmd)

        # 等音箱处理 + 播回答
        print(f"  ⏳ 等待回答 6 秒...")
        energy, wav_path = mic_record(6)

        # 收集串口日志
        logs = get_serial_since(ts)
        # 提取关键日志
        key_logs = [l for _, l in [(0, l) for l in logs]
                    if any(k in l for k in ['asr','ASR','nlu','NLU','tts','TTS','agent',
                    'answer','route','domain','cloud','wake','WAKE','text','xiaoai'])]

        print(f"  📊 麦克风能量: {energy:.1f}  串口关键日志: {len(key_logs)} 行")
        for l in key_logs[-10:]:
            print(f"    >> {l}")

        ok = energy > 5  # 有声音
        results.append((cmd, energy, ok, len(key_logs)))

    stop_serial = True

    # 汇总
    print(f"\n{'='*60}")
    print(f"  测试汇总:")
    passed = sum(1 for _, _, ok, _ in results if ok)
    for cmd, energy, ok, nlogs in results:
        status = "✅" if ok else "❌"
        print(f"  {status} 「{cmd}」 能量={energy:.1f} 日志={nlogs}行")
    print(f"\n  有声回答: {passed}/{len(results)}")
    print(f"{'='*60}")

if __name__ == "__main__":
    main()
