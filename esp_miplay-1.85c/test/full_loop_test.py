"""
双向闭环测试：
  1. PC 扬声器播唤醒词 → 音箱 PDM 麦接收 → 唤醒
  2. PC 扬声器播指令(讲个笑话) → 音箱识别 → 云端回答
  3. PC 麦克风同时录音 → 捕捉音箱喇叭的 TTS 回复
"""
import sys, time, threading, struct, wave, os, re
sys.stdout.reconfigure(encoding='ascii', errors='replace')

import serial
import winsound
import sounddevice as sd
import numpy as np

WAKE_WAV = os.path.join(os.environ.get('TEMP', '/tmp'), 'wake.wav')
CMD_WAV = os.path.join(os.environ.get('TEMP', '/tmp'), 'cmd5.wav')
COM_PORT = 'COM37'
BAUD = 115200
SAMPLE_RATE = 44100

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
                line = raw.decode('ascii', errors='replace').strip()
                with serial_lock:
                    serial_lines.append((time.time(), line))
        except Exception:
            pass
    ser.close()

def record_pc_mic(duration_sec, output_path):
    """用 PC 麦克风录音，验证音箱喇叭是否出声"""
    print(f"  [PC-MIC] recording {duration_sec}s -> {output_path}")
    audio = sd.rec(int(duration_sec * SAMPLE_RATE), samplerate=SAMPLE_RATE,
                   channels=1, dtype='int16')
    sd.wait()
    # 保存 wav
    with wave.open(output_path, 'wb') as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(SAMPLE_RATE)
        wf.writeframes(audio.tobytes())
    # 分析 RMS
    samples = audio.flatten().astype(np.float64)
    rms = np.sqrt(np.mean(samples ** 2))
    peak = np.max(np.abs(samples))
    print(f"  [PC-MIC] RMS={rms:.1f} PEAK={peak}")
    return rms, peak

def main():
    global stop_serial
    print("=== Full Loop Test: PC Speaker -> ESP32 -> PC Mic ===")

    # 启动串口监控
    t = threading.Thread(target=serial_monitor, daemon=True)
    t.start()
    time.sleep(3)

    # Phase 1: 唤醒
    print("\n--- Phase 1: Wake ---")
    with serial_lock:
        serial_lines.clear()
    winsound.PlaySound(WAKE_WAV, winsound.SND_FILENAME)
    print("  wake.wav played, waiting 5s...")
    time.sleep(5)

    with serial_lock:
        lines1 = [l for _, l in serial_lines]
    woke = any('WAKEWORD DETECTED' in l for l in lines1)
    greet = any('greeting' in l.lower() for l in lines1)
    print(f"  Woke={woke}, Greeting={greet}")

    if not woke:
        print("  [FAIL] no wake, retrying once...")
        winsound.PlaySound(WAKE_WAV, winsound.SND_FILENAME)
        time.sleep(5)
        with serial_lock:
            lines1 = [l for _, l in serial_lines]
        woke = any('WAKEWORD DETECTED' in l for l in lines1)
        print(f"  retry: Woke={woke}")

    # Phase 2: PC 麦开始录 + PC 扬声器播指令
    print("\n--- Phase 2: Command + PC Mic Capture ---")
    mic_thread_results = {}

    def mic_worker():
        rms, peak = record_pc_mic(15, os.path.join(os.environ.get('TEMP','/tmp'), 'pc_mic_capture.wav'))
        mic_thread_results['rms'] = rms
        mic_thread_results['peak'] = peak

    mic_t = threading.Thread(target=mic_worker, daemon=True)
    mic_t.start()
    time.sleep(1)  # 先让麦克风开始录

    if os.path.exists(CMD_WAV):
        print(f"  playing cmd: {CMD_WAV}")
        winsound.PlaySound(CMD_WAV, winsound.SND_FILENAME)
    else:
        print(f"  [WARN] {CMD_WAV} not found, using wake.wav as command")
        winsound.PlaySound(WAKE_WAV, winsound.SND_FILENAME)

    # 等待云端处理 + TTS 回复
    print("  waiting 12s for cloud response + TTS...")
    time.sleep(12)

    mic_t.join(timeout=5)

    # 收集串口结果
    with serial_lock:
        lines2 = [l for _, l in serial_lines]

    # Phase 3: 分析
    print("\n--- Phase 3: Results ---")

    # 串口分析
    speech = [l for l in lines2 if 'speech detected' in l]
    rec = [l for l in lines2 if 'rec=' in l and 'RMS' in l]
    asr_final = [l for l in lines2 if 'is_final":true' in l]
    toast = [l for l in lines2 if 'cloud Toast' in l]
    tts = [l for l in lines2 if 'Speak' in l and 'SpeechSynthesizer' in l]
    tts_done = [l for l in lines2 if 'TTS audio done' in l]

    print(f"Speech detected: {len(speech)}")
    for l in speech[:3]: print(f"  {l}")
    print(f"Recording: {len(rec)}")
    for l in rec[:3]: print(f"  {l}")
    print(f"ASR final: {len(asr_final)}")
    for l in asr_final[:2]: print(f"  {l}")
    print(f"Toast/Answer: {len(toast)}")
    for l in toast[:2]: print(f"  {l}")
    print(f"TTS Speak: {len(tts)}")
    for l in tts[:2]: print(f"  {l}")
    print(f"TTS done: {len(tts_done)}")
    for l in tts_done[:2]: print(f"  {l}")

    # PC 麦分析
    if mic_thread_results:
        rms = mic_thread_results.get('rms', 0)
        peak = mic_thread_results.get('peak', 0)
        print(f"\nPC Mic capture: RMS={rms:.1f} PEAK={peak}")
        if rms > 50:
            print("  >>> PC mic picked up SPEAKER OUTPUT (good!) <<<")
        elif rms > 10:
            print("  >>> PC mic picked up some sound (weak) <<<")
        else:
            print("  >>> PC mic near-silent => speaker output not reaching PC mic <<<")
    else:
        print("\nPC Mic: no data")

    # 综合判断
    print("\n=== VERDICT ===")
    ok_wake = woke
    ok_asr = len(asr_final) > 0
    ok_tts = len(tts_done) > 0
    ok_mic = mic_thread_results.get('rms', 0) > 10
    print(f"  Wake:  {'PASS' if ok_wake else 'FAIL'}")
    print(f"  ASR:   {'PASS' if ok_asr else 'FAIL'}")
    print(f"  TTS:   {'PASS' if ok_tts else 'FAIL'}")
    print(f"  PC-Mic capture of speaker: {'PASS' if ok_mic else 'N/A'}")
    all_ok = ok_wake and ok_asr and ok_tts
    print(f"\n  Overall: {'ALL PASS' if all_ok else 'PARTIAL'}")

    stop_serial = True

if __name__ == '__main__':
    main()
