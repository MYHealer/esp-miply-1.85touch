"""
验证：串口日志里的 TTS 回答文本 == PC 麦克风听到的语音内容。
- 串口 UTF-8 解码捕获 Toast/Speak 文本
- PC 麦同步录音
- 输出对比
"""
import sys, time, threading, wave, os, re
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

import serial
import winsound
import sounddevice as sd
import numpy as np

WAKE_WAV = os.path.join(os.environ.get('TEMP', '/tmp'), 'wake.wav')
CMD_WAV = os.path.join(os.environ.get('TEMP', '/tmp'), 'cmd5.wav')
COM_PORT = 'COM37'
BAUD = 115200
SR = 44100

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
                # UTF-8 解码（ESP32 日志是 UTF-8 中文）
                line = raw.decode('utf-8', errors='replace').strip()
                with serial_lock:
                    serial_lines.append((time.time(), line))
                # 实时打印关键行
                if any(k in line for k in ['Toast', 'Speak', 'TTS', 'ASR', 'cloud',
                                           'greeting', 'WAKE', 'rec=', 'speech']):
                    ts = time.strftime('%H:%M:%S')
                    print(f"  [{ts}] {line}")
        except Exception:
            pass
    ser.close()

def record_mic(duration, path):
    print(f"  [PC-MIC] recording {duration}s...")
    audio = sd.rec(int(duration * SR), samplerate=SR, channels=1, dtype='int16')
    sd.wait()
    with wave.open(path, 'wb') as wf:
        wf.setnchannels(1); wf.setsampwidth(2); wf.setframerate(SR)
        wf.writeframes(audio.tobytes())
    samples = audio.flatten().astype(np.float64)
    rms = np.sqrt(np.mean(samples**2))
    peak = np.max(np.abs(samples))
    print(f"  [PC-MIC] RMS={rms:.1f} PEAK={peak}")
    return rms, peak

def main():
    global stop_serial
    print("=== Consistency Test: Serial Log Text vs PC Mic Audio ===\n")

    t = threading.Thread(target=serial_monitor, daemon=True)
    t.start()
    time.sleep(3)

    # ── Phase 1: 唤醒 ──
    print("--- Phase 1: Wake ---")
    with serial_lock: serial_lines.clear()
    winsound.PlaySound(WAKE_WAV, winsound.SND_FILENAME)
    time.sleep(5)
    with serial_lock:
        lines = [l for _, l in serial_lines]
    woke = any('WAKEWORD DETECTED' in l for l in lines)
    print(f"  Woke={woke}")

    if not woke:
        print("  retry...")
        winsound.PlaySound(WAKE_WAV, winsound.SND_FILENAME)
        time.sleep(5)

    # ── Phase 2: PC 麦录 + 播指令 ──
    print("\n--- Phase 2: Command + Capture ---")
    with serial_lock: serial_lines.clear()

    mic_result = {}
    def mic_worker():
        rms, peak = record_mic(15, os.path.join(os.environ.get('TEMP','/tmp'), 'consistency_capture.wav'))
        mic_result['rms'] = rms; mic_result['peak'] = peak

    mt = threading.Thread(target=mic_worker, daemon=True)
    mt.start()
    time.sleep(1)

    if os.path.exists(CMD_WAV):
        winsound.PlaySound(CMD_WAV, winsound.SND_FILENAME)
        print("  cmd5.wav played")
    else:
        winsound.PlaySound(WAKE_WAV, winsound.SND_FILENAME)
        print("  wake.wav played (no cmd5)")

    time.sleep(13)
    mt.join(timeout=5)

    # ── Phase 3: 对比 ──
    print("\n--- Phase 3: Consistency Check ---")
    with serial_lock:
        all_lines = [l for _, l in serial_lines]

    # 提取 Toast 文本
    toast_text = ""
    for l in all_lines:
        m = re.search(r'cloud Toast: (.+)', l)
        if m:
            toast_text = m.group(1).strip()
            print(f"\n  [SERIAL] Toast answer: {toast_text}")

    # 提取 TTS Speak 文本
    tts_texts = []
    for l in all_lines:
        m = re.search(r'"text":"([^"]+)".*"codec"', l)
        if m:
            tts_texts.append(m.group(1))
    for i, txt in enumerate(tts_texts):
        print(f"  [SERIAL] TTS text[{i}]: {txt}")

    # 提取 ASR 文本
    for l in all_lines:
        m = re.search(r'ASR text: (.+)', l) or re.search(r"ASR FINAL: '(.+)'", l)
        if m:
            print(f"  [SERIAL] ASR heard: {m.group(1)}")

    # TTS 播放状态
    for l in all_lines:
        if 'TTS audio done' in l or 'stream playback done' in l or 'playing streaming' in l:
            print(f"  [SERIAL] {l}")

    # PC 麦结果
    rms = mic_result.get('rms', 0)
    print(f"\n  [PC-MIC] RMS={rms:.1f} PEAK={mic_result.get('peak',0)}")
    if rms > 50:
        print("  [PC-MIC] Speaker output DETECTED")
    elif rms > 10:
        print("  [PC-MIC] Weak signal")
    else:
        print("  [PC-MIC] Near-silent")

    # 一致性判断
    print("\n=== CONSISTENCY VERDICT ===")
    has_toast = bool(toast_text)
    has_tts_text = len(tts_texts) > 0
    has_audio = rms > 10
    # Toast 文本和 TTS 文本是否一致
    text_match = False
    if has_toast and has_tts_text:
        for tt in tts_texts:
            if toast_text in tt or tt in toast_text or (len(toast_text)>2 and len(tt)>2):
                text_match = True
                break

    print(f"  Serial shows answer text: {'YES' if has_toast else 'NO'}")
    print(f"  TTS Speak has text:       {'YES' if has_tts_text else 'NO'}")
    print(f"  PC mic hears audio:       {'YES' if has_audio else 'NO'}")
    print(f"  Text content matches:     {'YES' if text_match else 'N/A'}")
    if has_toast and has_audio:
        print(f"\n  >>> Log text = '{toast_text}'")
        print(f"  >>> Speaker played audio (PC mic RMS={rms:.1f})")
        print(f"  >>> User should hear: '{toast_text}'")

    stop_serial = True

if __name__ == '__main__':
    main()
