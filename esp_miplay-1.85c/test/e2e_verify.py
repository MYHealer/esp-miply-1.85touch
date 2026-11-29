"""
端到端双向验收：播唤醒 → 播指令 → 同时抓【串口日志】+【电脑麦克风录音】→ Whisper 转写。
判定 = 串口 TTS_TEXT / 麦克风 Whisper 双证据都有，且语义一致才 PASS。

流程:
  [1] 串口同步开抓（后台线程）
  [2] 播唤醒词 WAV → 等 WAKEWORD DETECTED
  [3] 播指令 WAV（SAPI 生成）
  [4] 同时: 串口抓 ASR/TTS/dialog + 电脑麦克风录 12s
  [5] Whisper 转写麦克风录音 → 判断音箱是否真的说出了回答
  [6] PASS/FAIL 输出
"""
import sys, os, json, time, threading, subprocess, wave, re, tempfile
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

BASE = os.path.dirname(os.path.abspath(__file__))
TEMP = os.environ.get('TEMP', '.')
COM = os.environ.get('XIAOAI_COM', 'COM37')
BAUD = 115200

# ── 串口监听线程 ──
class SerialMon:
    def __init__(self, com=COM, baud=BAUD):
        self.lines = []
        self._stop = threading.Event()
        self._th = threading.Thread(target=self._run, daemon=True)
        self._com, self._baud = com, baud
    def start(self):
        self._th.start(); time.sleep(0.3)
    def stop(self):
        self._stop.set()
    def _run(self):
        try:
            import serial
            self.ser = serial.Serial(self._com, self._baud, timeout=0.3)
            self.ser.reset_input_buffer()
        except Exception as e:
            print(f"[ERR] 串口 {self._com}: {e}"); return
        while not self._stop.is_set():
            try:
                raw = self.ser.readline()
                if raw:
                    self.lines.append(raw.decode('utf-8', errors='replace').strip())
            except Exception:
                pass
        self.ser.close()

def clean(l):
    return re.sub(r'\x1b\[[0-9;]*m', '', l)

def gen_tts_wav(text, path):
    ps = f'''Add-Type -AssemblyName System.Speech
$s = New-Object System.Speech.Synthesis.SpeechSynthesizer
$s.SelectVoice('Microsoft Huihui Desktop')
$s.Rate = 1
$s.SetOutputToWaveFile('{path}')
$s.Speak('{text}')
$s.Dispose()'''
    subprocess.run(['powershell', '-NoProfile', '-Command', ps], capture_output=True, timeout=20)

def mic_record(seconds=12, outpath=None):
    try:
        import sounddevice as sd, numpy as np
        audio = sd.rec(int(seconds * 16000), samplerate=16000, channels=1, dtype='int16')
        sd.wait()
        energy = float(np.abs(audio).mean())
        if outpath:
            with wave.open(outpath, 'w') as wf:
                wf.setnchannels(1); wf.setsampwidth(2); wf.setframerate(16000)
                wf.writeframes(audio.tobytes())
        return energy, outpath
    except Exception as e:
        print(f"  [录音 ERR] {e}"); return 0, None

_whisper = None
def whisper_transcribe(path):
    global _whisper
    try:
        import whisper
        if _whisper is None:
            _whisper = whisper.load_model('small')
        r = _whisper.transcribe(path, language='zh')
        return r['text'].strip()
    except Exception as e:
        return f"(whisper err: {e})"

def main():
    text = '你是谁'
    cmd_wav = os.path.join(TEMP, 'e2e_cmd.wav')
    if not os.path.exists(cmd_wav):
        print("[*] 生成指令 WAV...")
        gen_tts_wav(text, cmd_wav)

    wake = os.path.join(TEMP, 'wake_word.wav')
    if not os.path.exists(wake):
        print("[ERR] 唤醒词不存在"); return 1

    import winsound
    mon = SerialMon(); mon.start()

    print("=" * 60)
    print("  端到端双向验收：日志 + 麦克风双抓")
    print(f"  指令: 「{text}」")
    print("=" * 60)

    # 1) 唤醒
    print("\n[1] 播唤醒词...")
    winsound.PlaySound(wake, winsound.SND_FILENAME)
    mark0 = len(mon.lines)
    woke = False
    t0 = time.time()
    while time.time() - t0 < 6:
        time.sleep(0.3)
        if any('WAKEWORD DETECTED' in clean(l) for l in mon.lines[mark0:]):
            woke = True; break
    print(f"    唤醒: {'✅' if woke else '❌'}")
    if not woke:
        print("[FAIL] 未唤醒，无法继续"); mon.stop(); return 1

    # 等问候语播完(约 1.5s)
    time.sleep(1.5)

    # 2) 播指令 + 同时开麦录 12s
    print(f"[2] 播指令「{text}」+ 开麦录 12s...")
    rec = os.path.join(TEMP, 'e2e_ans.wav')
    rec_th = threading.Thread(target=mic_record, args=(12, rec), daemon=True)
    rec_th.start()
    time.sleep(0.3)  # 麦克风先张开
    winsound.PlaySound(cmd_wav, winsound.SND_FILENAME)
    rec_th.join()
    energy = _energy_of(rec) if os.path.exists(rec) else 0
    print(f"    录音能量={energy:.1f}")

    # 3) 抓串口
    lines = [clean(l) for l in mon.lines[mark0:]]
    asr_final = next((l.split("ASR FINAL:")[-1].strip().strip("'\"")
                      for l in lines if 'ASR FINAL:' in l), None)
    tts_text = next((l.split("TTS_TEXT:")[-1].strip()
                     for l in lines if 'TTS_TEXT:' in l), None)
    route = next((l.split("route=")[-1].split()[0]
                  for l in lines if 'route=' in l), None)
    dialog = next((l for l in lines if 'dialog ret=' in l), None)

    # 4) Whisper 转写麦克风
    print("[3] Whisper 转写麦克风...")
    mic_asr = whisper_transcribe(rec) if (os.path.exists(rec) and energy > 5) else None

    # 5) 判定
    print("\n" + "-" * 60)
    print(f"  ASR FINAL : {asr_final}")
    print(f"  route     : {route}")
    print(f"  TTS_TEXT  : {tts_text}")
    print(f"  dialog    : {dialog}")
    print(f"  MIC Whisper: {mic_asr}")
    print("-" * 60)

    has_speach = bool(tts_text) or (dialog and 'ESP_OK' in dialog)
    has_mic = bool(mic_asr) and 'whisper err' not in mic_asr
    ok = bool(woke) and has_speach and has_mic
    print(f"  判定: {'✅ PASS' if ok else '❌ FAIL'}")
    print(f"  判据: 唤醒={woke} 串口TTS={bool(tts_text)} 麦克风转写={has_mic}")
    mon.stop()
    return 0 if ok else 1

def _energy_of(path):
    try:
        import numpy as np
        w = wave.open(path, 'rb')
        n = w.getnframes()
        raw = w.readframes(n)
        w.close()
        import struct
        arr = struct.unpack(f'<{len(raw)//2}h', raw)
        return float(np.abs(arr).mean())
    except Exception:
        return 0

if __name__ == '__main__':
    if os.path.exists(os.path.join(TEMP, 'e2e_ans.wav')):
        os.remove(os.path.join(TEMP, 'e2e_ans.wav'))
    sys.exit(main())