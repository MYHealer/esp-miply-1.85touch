#!/usr/bin/env python3
"""
多轮闭环测试：一次串口会话跑完所有命令场景
流程（每轮）：
  播 wake.wav → 等 WAKE → 播 cmd.wav → 等结果 20s
轮间间隔 5s 让设备回到待唤醒状态
"""
import serial, time, winsound, os, threading, sys, re
import numpy as np
import sounddevice as sd
import wave

PORT = "COM37"
BAUD = 115200
TEMP = os.environ.get("TEMP", ".")

ROUNDS = [
    ("wake.wav",  "cmd.wav",  "现在几点了"),
    ("wake.wav",  "cmd3.wav", "打开台灯"),
    ("wake.wav",  "cmd2.wav", "关灯"),
    ("wake.wav",  "cmd4.wav", "今天天气怎么样"),
    ("wake.wav",  "cmd5.wav", "讲个笑话"),
]

PATTERNS = [
    r"WAKEWORD", r"cloud\[", r"WAKE", r"beep", r"speech detected",
    r"silence.*done", r"no speech", r"ASR", r"asr", r"NLU", r"nlu",
    r"domain", r"action", r"speak", r"tts", r"TTS", r"refusal",
    r"agent", r"error", r"ERROR", r"recording", r"vad", r"VAD",
    r"cloud dialog", r"cloud_task", r"xiaoai", r"REC_RST", r"dialog ret",
    r"custom fallback", r"local answer", r"time_answer", r"mp3 play",
    r"playing", r"agent_api", r"agent-http", r"快答", r"本地",
    r"noise_floor", r"speech_th", r"silence_th", r"cloud already",
    r"REC_DONE", r"TICK", r"cloud.*rec=", r"cloud.*dialog",
    r"local quick answer", r"smart home normalize", r"re-query",
    r"Speak.*text", r"Toast.*text", r"speak_text", r"aivs_speak",
]

# 回答内容提取正则（按优先级）
ANSWER_PATTERNS = [
    (r"cloud already answered: '([^']+)'", "CLOUD"),
    (r"local quick answer: (.+)", "LOCAL"),
    (r"smart home normalize: '([^']+)' → '([^']+)', re-query", "NORMALIZE"),
    (r"Speak.*?text[=:]\s*[\"']?([^\"'\n]+)", "TTS"),
    (r"Toast.*?text[=:]\s*[\"']?([^\"'\n]+)", "TOAST"),
    (r"aivs_speak.*?[\"']([^\"']+)[\"']", "SPEAK"),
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

    def get_matches(self, since=None, until=None):
        results = []
        with self.lock:
            for ts, line in self.lines:
                if since and ts < since:
                    continue
                if until and ts > until:
                    continue
                for pat in PATTERNS:
                    if re.search(pat, line, re.IGNORECASE):
                        results.append((ts, line))
                        break
        return results

    def wait_for(self, pattern, timeout=10):
        start = time.time()
        while time.time() - start < timeout:
            with self.lock:
                for ts, line in self.lines:
                    if re.search(pattern, line, re.IGNORECASE):
                        return True, line
            time.sleep(0.2)
        return False, None

    def clear(self):
        with self.lock:
            self.lines.clear()

    def close(self):
        self.running = False
        self.ser.close()


def play_wav(path, label):
    p = os.path.join(TEMP, path)
    if not os.path.exists(p):
        print(f"  !! {label} not found: {p}")
        return False
    sz = os.path.getsize(p)
    print(f"  >> {label} ({sz}B)")
    winsound.PlaySound(p, winsound.SND_FILENAME | winsound.SND_SYNC)
    return True


def record_mic_start(seconds, out_path):
    """启动麦克风录音（非阻塞），返回 (stream, buffer)"""
    sr = 16000
    buf = []
    def callback(indata, frames, time_info, status):
        buf.append(indata.copy())
    stream = sd.InputStream(samplerate=sr, channels=1, dtype='int16', callback=callback)
    stream.start()
    print(f"  [REC] Mic recording started {seconds}s -> {out_path}")
    return stream, buf, out_path, sr

def record_mic_stop(stream, buf, out_path, sr):
    """停止录音并保存 WAV"""
    stream.stop()
    stream.close()
    if not buf:
        print(f"  [REC] No audio captured!")
        return 0.0
    audio = np.concatenate(buf, axis=0)
    with wave.open(out_path, 'wb') as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(sr)
        wf.writeframes(audio.tobytes())
    sz = os.path.getsize(out_path)
    rms = float(np.sqrt(np.mean(audio.astype(np.float64)**2)))
    peak = int(np.max(np.abs(audio)))
    print(f"  [REC] Saved {sz}B, RMS={rms:.1f}, peak={peak}, {audio.shape[0]/sr:.1f}s")
    return rms


def main():
    print(f"=== Multi-round closed-loop test: {len(ROUNDS)} rounds ===")
    mon = SerialMonitor(PORT, BAUD)

    # 等设备就绪
    print("[BOOT] Waiting for device ready...")
    found, line = mon.wait_for(r"cloud dialog ready|xiaoai cmd ready", timeout=25)
    if found:
        print(f"  Ready: {line}")
    else:
        print("  !! Not ready in 25s, trying anyway...")

    time.sleep(5)  # 等 WakeNet 完全武装

    all_logs = []

    for i, (wake_f, cmd_f, cmd_text) in enumerate(ROUNDS):
        print(f"\n{'='*50}")
        print(f"[ROUND {i+1}/{len(ROUNDS)}] {cmd_text}")
        print(f"{'='*50}")

        t_start = time.time()
        mon.clear()

        # 唤醒
        play_wav(wake_f, f"wake({i+1})")
        t_wake = time.time()

        # 等唤醒确认
        found, line = mon.wait_for(r"WAKE|cloud\[.*WAKE|speech detected", timeout=6)
        if found:
            print(f"  WAKE: {line}")
        else:
            print(f"  !! No WAKE in 6s")

        time.sleep(0.5)

        # 播命令
        play_wav(cmd_f, f"cmd({cmd_text})")
        t_cmd = time.time()

        # 启动 PC 麦克风录音捕获设备扬声器回答
        rec_path = os.path.join(TEMP, f"round{i+1}_answer.wav")
        rec_stream, rec_buf, rec_path, rec_sr = record_mic_start(18, rec_path)

        # 等结果
        print(f"  Waiting 20s for ASR/NLU/TTS...")
        time.sleep(20)

        # 停止录音并保存
        rec_rms = record_mic_stop(rec_stream, rec_buf, rec_path, rec_sr)
        rec_result = {'rms': rec_rms}

        # 收集本轮日志
        matches = mon.get_matches(since=t_start - 1)
        print(f"\n  --- Round {i+1} log ({len(matches)} lines) ---")
        for ts, line in matches:
            elapsed = ts - t_start
            print(f"  [{elapsed:5.1f}s] {line}")

        all_logs.append((i+1, cmd_text, matches, rec_path, rec_result))

        # 轮间等待设备回到待唤醒（WakeNet 重新武装需要时间）
        if i < len(ROUNDS) - 1:
            print(f"\n  ... cooling down 8s (WakeNet re-arm) ...")
            time.sleep(8)

    # 汇总
    print(f"\n\n{'='*60}")
    print("=== SUMMARY ===")
    print(f"{'='*60}")
    for idx, cmd_text, matches, rec_path, rec_result in all_logs:
        # 提取关键结果
        wake_ok = any("WAKE" in l or "speech detected" in l for _, l in matches)
        asr_ok = any("ASR" in l.upper() or "asr" in l for _, l in matches)
        tts_ok = any("tts" in l.lower() or "speak" in l.lower() or "playing" in l for _, l in matches)
        local_ok = any("local answer" in l or "快答" in l or "time_answer" in l or "local quick answer" in l for _, l in matches)
        cloud_ok = any("cloud already" in l or "dialog ret=ESP_OK" in l for _, l in matches)
        noise = any("noise_floor" in l for _, l in matches)

        # ── 提取实际回答内容 ──
        answer_text = ""
        answer_src = ""
        for _, line in matches:
            for pat, src in ANSWER_PATTERNS:
                m = re.search(pat, line)
                if m:
                    if src == "NORMALIZE":
                        answer_text = f"{m.group(1)} → {m.group(2)}"
                        answer_src = src
                    else:
                        answer_text = m.group(1).strip()
                        answer_src = src
                    break
            if answer_text:
                break

        status = []
        status.append("WAKE" if wake_ok else "no-wake")
        status.append("ASR" if asr_ok else "no-asr")
        status.append("TTS" if tts_ok else "no-tts")
        if local_ok: status.append("LOCAL")
        if cloud_ok: status.append("CLOUD_OK")
        if noise: status.append("VAD")

        print(f"  [{idx}] {cmd_text:12s} → {' | '.join(status)}")
        if answer_text:
            print(f"       >> [{answer_src}] {answer_text}")
        else:
            print(f"       >> (no answer / silent)")
        rms = rec_result.get('rms', 0)
        rec_sz = os.path.getsize(rec_path) if os.path.exists(rec_path) else 0
        print(f"       MIC {os.path.basename(rec_path)} ({rec_sz}B, RMS={rms:.1f})")

    print(f"\nTotal rounds: {len(all_logs)}")
    print(f"Audio recordings saved to: {TEMP}/round*_answer.wav")
    mon.close()

if __name__ == "__main__":
    main()
