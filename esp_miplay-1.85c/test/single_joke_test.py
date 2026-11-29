#!/usr/bin/env python3
"""单轮测试：只测「讲个笑话」，验证 agent-api 修复"""
import serial, time, winsound, os, sys, re
PORT = "COM37"; BAUD = 115200
TEMP = os.environ.get("TEMP", ".")

ser = serial.Serial(PORT, BAUD, timeout=1)
ser.reset_input_buffer()

def play(path, label):
    p = os.path.join(TEMP, path)
    sz = os.path.getsize(p) if os.path.exists(p) else 0
    print(f">> {label} ({sz}B)")
    winsound.PlaySound(p, winsound.SND_FILENAME | winsound.SND_SYNC)

print("=== Single round: 讲个笑话 ===")
# 等设备就绪
t0 = time.time()
ready = False
while time.time() - t0 < 25:
    raw = ser.readline()
    if raw:
        line = raw.decode("utf-8", errors="replace").strip()
        if "cloud dialog ready" in line or "xiaoai cmd ready" in line:
            print(f"  Ready: {line}")
            ready = True
            break
time.sleep(5)

# 唤醒
play("wake.wav", "wake")
time.sleep(1)

# 命令
play("cmd5.wav", "cmd(讲个笑话)")

# 收集日志 30s
t_start = time.time()
lines = []
while time.time() - t_start < 30:
    raw = ser.readline()
    if raw:
        line = raw.decode("utf-8", errors="replace").strip()
        if not line: continue
        ts = time.time() - t_start
        # 只打印关键行
        if any(kw in line for kw in ("agent", "answer", "Speak", "Toast", "TTS", "ASR",
                                      "asr_hex", "cloud", "dialog ret", "WAKE", "speech",
                                      "error", "ERROR", "fail", "401", "201", "200")):
            if "LVGL" not in line and "RAW:" not in line:
                safe = line.encode("ascii", errors="replace").decode("ascii")
                print(f"  [{ts:5.1f}s] {safe}")
                lines.append(line)

print(f"\n=== Done ({len(lines)} key lines) ===")
ser.close()
