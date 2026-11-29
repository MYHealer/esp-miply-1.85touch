#!/usr/bin/env python3
"""
闭环测试 v2: 等设备就绪 → 唤醒 → 命令 → 监控全链路
流程:
  1. 监控串口等 "cloud dialog ready" (设备就绪)
  2. 播放 wake.wav (「小爱同学」)
  3. 等待 WAKE 日志 (唤醒成功)
  4. 播放 cmd.wav (命令语句)
  5. 监控 30s 抓 ASR/NLU/TTS
"""
import serial, time, winsound, os, threading, sys, re

PORT = "COM37"
BAUD = 115200
TEMP = os.environ.get("TEMP", ".")

WAKE_WAV = os.path.join(TEMP, "wake.wav")
CMD_WAV  = os.path.join(TEMP, "cmd.wav")     # 现在几点了
CMD2_WAV = os.path.join(TEMP, "cmd2.wav")    # 关灯
CMD3_WAV = os.path.join(TEMP, "cmd3.wav")    # 打开台灯
CMD4_WAV = os.path.join(TEMP, "cmd4.wav")    # 今天天气怎么样
CMD5_WAV = os.path.join(TEMP, "cmd5.wav")    # 讲个笑话

PATTERNS = [
    r"WAKEWORD", r"cloud\[", r"WAKE", r"beep", r"speech detected",
    r"silence.*done", r"no speech", r"ASR", r"asr", r"NLU", r"nlu",
    r"domain", r"action", r"speak", r"tts", r"TTS", r"refusal",
    r"agent", r"error", r"ERROR", r"recording", r"vad", r"VAD",
    r"cloud dialog", r"cloud_task", r"xiaoai", r"REC_RST", r"dialog ret",
    r"custom fallback", r"local answer", r"time_answer", r"mp3 play",
    r"playing", r"agent_api", r"agent-http", r"快答", r"本地",
]

class SerialMonitor:
    def __init__(self, port, baud):
        self.ser = serial.Serial(port, baud, timeout=1)
        self.ser.reset_input_buffer()
        self.lines = []
        self.lock = threading.Lock()
        self.running = True
        self.thread = threading.Thread(target=self._read_loop, daemon=True)
        self.thread.start()

    def _read_loop(self):
        while self.running:
            try:
                raw = self.ser.readline()
                if not raw:
                    continue
                line = raw.decode("utf-8", errors="replace").strip()
                if not line:
                    continue
                ts = time.time()
                with self.lock:
                    self.lines.append((ts, line))
            except Exception:
                break

    def get_matches(self, since=None):
        """返回 since 之后匹配关键模式的行"""
        results = []
        with self.lock:
            for ts, line in self.lines:
                if since and ts < since:
                    continue
                for pat in PATTERNS:
                    if re.search(pat, line, re.IGNORECASE):
                        results.append(line)
                        break
                else:
                    if any('一' <= c <= '鿿' for c in line):
                        results.append(f"CN: {line}")
        return results

    def wait_for(self, pattern, timeout=15):
        """等待串口出现匹配行，返回 (found, line)"""
        start = time.time()
        while time.time() - start < timeout:
            with self.lock:
                for ts, line in self.lines:
                    if re.search(pattern, line, re.IGNORECASE):
                        return True, line
            time.sleep(0.2)
        return False, None

    def close(self):
        self.running = False
        self.ser.close()


def play_wav(path, label):
    if not os.path.exists(path):
        print(f"  !! {label} not found: {path}")
        return False
    sz = os.path.getsize(path)
    print(f"  Playing {label} ({sz} bytes)...")
    winsound.PlaySound(path, winsound.SND_FILENAME | winsound.SND_SYNC)
    return True


def main():
    cmd = sys.argv[1] if len(sys.argv) > 1 else "time"
    cmd_map = {
        "time":    (CMD_WAV,  "现在几点了"),
        "light":   (CMD2_WAV, "关灯"),
        "lamp":    (CMD3_WAV, "打开台灯"),
        "weather": (CMD4_WAV, "今天天气怎么样"),
        "joke":    (CMD5_WAV, "讲个笑话"),
    }
    wav, cmd_text = cmd_map.get(cmd, (CMD_WAV, cmd))

    print(f"=== Closed-loop test v2: wake -> '{cmd_text}' ===")

    mon = SerialMonitor(PORT, BAUD)

    # Step 0: 等设备就绪
    print("[0/4] Waiting for device ready (cloud dialog ready)...")
    found, line = mon.wait_for(r"cloud dialog ready|xiaoai cmd ready", timeout=20)
    if found:
        print(f"  Device ready: {line}")
    else:
        print("  !! Device not ready in 20s, trying anyway...")

    time.sleep(1.0)

    # Step 1: 唤醒
    print("[1/4] Playing wake word...")
    t_wake = time.time()
    play_wav(WAKE_WAV, "wake.wav")

    # Step 2: 等唤醒确认
    print("[2/4] Waiting for WAKE detection...")
    found, line = mon.wait_for(r"WAKE|cloud\[.*WAKE|speech detected", timeout=8)
    if found:
        print(f"  WAKE detected: {line}")
    else:
        print("  !! No WAKE log in 8s, playing command anyway...")

    time.sleep(0.5)

    # Step 3: 播命令
    print(f"[3/4] Playing command '{cmd_text}'...")
    t_cmd = time.time()
    play_wav(wav, f"cmd({cmd_text}).wav")

    # Step 4: 监控结果
    print("[4/4] Monitoring 25s for ASR/NLU/TTS...")
    time.sleep(25)

    print("\n=== Serial log (filtered) ===")
    matches = mon.get_matches(since=t_wake - 2)
    for r in matches:
        print(r)
    with mon.lock:
        total = len(mon.lines)
    print(f"\n=== {len(matches)} matched / {total} total raw lines captured ===")

    mon.close()

if __name__ == "__main__":
    main()
