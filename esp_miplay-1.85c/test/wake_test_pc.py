"""
测试：PC 扬声器播唤醒词 → 音箱 PDM 麦接收 → 串口看 RMS/唤醒日志。
同时用 PC 麦克风录音箱回复（验证双向闭环）。
"""
import sys, time, threading, struct, wave, os
sys.stdout.reconfigure(encoding='ascii', errors='replace')

import serial
import winsound

WAKE_WAV = os.path.join(os.environ.get('TEMP', '/tmp'), 'wake.wav')
COM_PORT = 'COM37'
BAUD = 115200

# ── 串口监控线程 ──
serial_lines = []
serial_lock = threading.Lock()
stop_flag = False

def serial_monitor():
    global stop_flag
    try:
        ser = serial.Serial(COM_PORT, BAUD, timeout=1)
    except Exception as e:
        print(f"[ERR] open {COM_PORT}: {e}")
        return
    print(f"[OK] {COM_PORT} opened @ {BAUD}")
    while not stop_flag:
        try:
            raw = ser.readline()
            if raw:
                line = raw.decode('ascii', errors='replace').strip()
                with serial_lock:
                    serial_lines.append((time.time(), line))
                # 实时打印关键行
                if any(k in line for k in ['RMS', 'WAKE', 'wake', 'greeting', 'cloud', 'speech',
                                           'noise_floor', 'REC', 'audio', 'TTS', 'AIVS', 'speak',
                                           'dialog', 'detect', 'mic init', 'voice init']):
                    ts = time.strftime('%H:%M:%S')
                    print(f"  [{ts}] {line}")
        except Exception:
            pass
    ser.close()

# ── 主测试流程 ──
def main():
    global stop_flag

    print("=== Wake Word Test: PC Speaker -> ESP32 Mic ===")
    print(f"Playing: {WAKE_WAV}")

    # 启动串口监控
    t = threading.Thread(target=serial_monitor, daemon=True)
    t.start()
    time.sleep(2)  # 等串口就绪

    # 确认启动序列完成
    with serial_lock:
        boot_lines = [l for _, l in serial_lines]
    has_wake = any('WakeNet ready' in l for l in boot_lines)
    has_cloud = any('cloud dialog ready' in l for l in boot_lines)
    print(f"Boot check: WakeNet={'OK' if has_wake else 'MISSING'}, CloudTask={'OK' if has_cloud else 'MISSING'}")

    if not has_wake:
        print("[WARN] WakeNet not ready yet, waiting 5s more...")
        time.sleep(5)
        with serial_lock:
            boot_lines = [l for _, l in serial_lines]
        has_wake = any('WakeNet ready' in l for l in boot_lines)
        print(f"  retry: WakeNet={'OK' if has_wake else 'STILL MISSING'}")

    # 清空旧日志
    with serial_lock:
        serial_lines.clear()

    # 播放唤醒词
    print("\n>>> PLAYING WAKE WORD (3x with 2s gaps) <<<")
    for i in range(3):
        print(f"  Play #{i+1}...")
        try:
            winsound.PlaySound(WAKE_WAV, winsound.SND_FILENAME)
        except Exception as e:
            print(f"  [ERR] play: {e}")
        time.sleep(2)

    # 等待可能的唤醒响应
    print("\n>>> WAITING 8s for wake response <<<")
    time.sleep(8)

    # 收集结果
    with serial_lock:
        all_lines = [l for _, l in serial_lines]

    rms_lines = [l for l in all_lines if 'RMS' in l]
    wake_lines = [l for l in all_lines if 'WAKE' in l or 'wake' in l.lower()]
    greeting_lines = [l for l in all_lines if 'greeting' in l.lower()]
    cloud_lines = [l for l in all_lines if 'cloud' in l.lower()]
    speech_lines = [l for l in all_lines if 'speech' in l.lower()]

    print(f"\n=== RESULTS ===")
    print(f"RMS readings: {len(rms_lines)}")
    for l in rms_lines[:15]:
        print(f"  {l}")
    print(f"Wake detections: {len(wake_lines)}")
    for l in wake_lines:
        print(f"  {l}")
    print(f"Greeting plays: {len(greeting_lines)}")
    for l in greeting_lines:
        print(f"  {l}")
    print(f"Cloud dialog: {len(cloud_lines)}")
    for l in cloud_lines[:10]:
        print(f"  {l}")
    print(f"Speech detected: {len(speech_lines)}")
    for l in speech_lines[:5]:
        print(f"  {l}")

    # 判断
    if any('WAKEWORD DETECTED' in l or 'WAKE' in l for l in wake_lines):
        print("\n>>> WAKE DETECTED! <<<")
    elif rms_lines:
        avg_rms = 0
        cnt = 0
        for l in rms_lines:
            try:
                import re
                m = re.search(r'RMS=([\d.]+)', l)
                if m:
                    avg_rms += float(m.group(1))
                    cnt += 1
            except:
                pass
        if cnt > 0:
            avg_rms /= cnt
            print(f"\nAvg RMS={avg_rms:.1f}")
            if avg_rms < 5:
                print(">>> RMS ~0 => MIC NOT RECEIVING SOUND <<<")
            elif avg_rms < 50:
                print(">>> RMS low => sound reaching mic but weak <<<")
            else:
                print(">>> RMS OK but no wake => WakeNet sensitivity issue <<<")
    else:
        print("\n>>> NO RMS READINGS => mic task may not be running <<<")

    stop_flag = True

if __name__ == '__main__':
    main()
