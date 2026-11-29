"""播放 wakeword.wav + 串口监听，验证 WakeNet 触发"""
import sys, os, time, threading, serial, winsound, wave
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

COM_PORT = 'COM37'
BAUD = 115200
WAV = r'E:\ESP\esp-miply-1.85touch\esp_miplay-1.85c\tools\wakeword.wav'

lines = []
stop_flag = False

def serial_monitor():
    global stop_flag
    try:
        ser = serial.Serial(COM_PORT, BAUD, timeout=0.5)
        ser.reset_input_buffer()
        print(f"[SERIAL] {COM_PORT} connected")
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
        except Exception:
            pass
    ser.close()

# 启动串口监听
t = threading.Thread(target=serial_monitor, daemon=True)
t.start()
time.sleep(1)

# 检查 wav
with wave.open(WAV) as w:
    dur = w.getnframes() / w.getframerate()
    print(f"[WAV] {WAV}: {dur:.2f}s {w.getframerate()}Hz {w.getnchannels()}ch {w.getsampwidth()*8}bit")

# 播放
print("[PLAY] playing wakeword.wav through PC speakers...")
winsound.PlaySound(WAV, winsound.SND_FILENAME)
print("[PLAY] done")

# 等待 WakeNet 处理
print("[WAIT] waiting 8s for WakeNet...")
time.sleep(8)

# 检查结果
wake_detected = any('WAKEWORD' in l or 'DETECTED' in l or 'wake' in l.lower() for l in lines)
rms_lines = [l for l in lines if 'RMS' in l]
print(f"\n[RESULT] WakeNet triggered: {wake_detected}")
print(f"[RESULT] RMS lines: {len(rms_lines)}")
if rms_lines:
    print(f"[RESULT] Last RMS: {rms_lines[-1]}")
if wake_detected:
    wake_lines = [l for l in lines if 'WAKEWORD' in l or 'DETECTED' in l or 'wake' in l.lower()]
    print(f"[RESULT] Wake lines: {wake_lines}")

stop_flag = True
time.sleep(0.5)
print("[DONE]")
