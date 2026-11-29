"""
端到端双抓验收：一个进程内【串口日志线程】+【PC 麦克风录音线程】并行，
播唤醒 → 播指令 → 串口抓 ASR/TTS/dialog + 麦克风录回答 → Whisper 转写。
判定 = 串口 TTS 存在 + 麦克风转写非空（音箱真的出声了）。
"""
import sys, os, time, re, threading, subprocess, wave, winsound
sys.stdout.reconfigure(encoding='utf-8', errors='replace')
import serial

COM = os.environ.get('XIAOAI_COM', 'COM37')
TEMP = os.environ.get('TEMP', '.')

def clean(l):
    return re.sub(r'\x1b\[[0-9;]*m', '', l)

class SerialMon(threading.Thread):
    def __init__(self):
        super().__init__(daemon=True)
        self.lines = []
        self._stop = threading.Event()
        self._com = COM
    def run(self):
        try:
            ser = serial.Serial(self._com, 115200, timeout=0.2)
            ser.reset_input_buffer()
        except Exception as e:
            print("[ERR] 串口", self._com, e)
            return
        while not self._stop.is_set():
            try:
                r = ser.readline()
                if r:
                    self.lines.append(clean(r.decode('utf-8', errors='replace').strip()))
            except Exception:
                pass
        ser.close()
    def stop(self):
        self._stop.set()

def gen_wav(text, path):
    ps = f'''Add-Type -AssemblyName System.Speech
$s = New-Object System.Speech.Synthesis.SpeechSynthesizer
$s.SelectVoice('Microsoft Huihui Desktop')
$s.Rate = 1
$s.SetOutputToWaveFile('{path}')
$s.Speak('{text}')
$s.Dispose()'''
    subprocess.run(['powershell', '-NoProfile', '-Command', ps], capture_output=True, timeout=25)

def rec_thread(seconds, outpath, result):
    def _r():
        try:
            import sounddevice as sd, numpy as np
            audio = sd.rec(int(seconds*16000), samplerate=16000, channels=1, dtype='int16')
            sd.wait()
            eng = float(np.abs(audio).mean())
            with wave.open(outpath, 'w') as wf:
                wf.setnchannels(1); wf.setsampwidth(2); wf.setframerate(16000)
                wf.writeframes(audio.tobytes())
            result['energy'] = eng
            result['file'] = outpath
        except Exception as e:
            result['err'] = str(e)
    t = threading.Thread(target=_r, daemon=True)
    t.start()
    result['th'] = t
    return t

def main():
    text = '你是谁'
    wake = os.path.join(TEMP, 'wake_word.wav')
    cmd = os.path.join(TEMP, 'hw_cmd_1.wav')
    if not os.path.exists(cmd):
        print("[*] generating cmd wav"); gen_wav(text, cmd)
    print(f"wake={os.path.exists(wake)} cmd={os.path.exists(cmd)}")

    mon = SerialMon(); mon.start()
    time.sleep(0.4)

    print("=" * 62)
    print("  双抓验收：串口日志 + PC 麦克风")
    print(f"  指令: 「{text}」")
    print("=" * 62)

    # 1) 播唤醒（≤3 次）
    woke = False
    for at in range(1, 4):
        m0 = len(mon.lines)
        winsound.PlaySound(wake, winsound.SND_FILENAME)
        t0 = time.time()
        while time.time() - t0 < 6:
            if any('WAKEWORD' in l for l in mon.lines[m0:]):
                woke = True; break
            time.sleep(0.2)
        if woke:
            print(f"唤醒 OK (attempt {at})"); break
        print(f"唤醒 miss (attempt {at})")
        time.sleep(1.0)
    if not woke:
        print(">>> 唤醒失败")
        mon.stop(); return 1

    # 2) 等问候语播完，然后开麦录 15s + 播指令
    time.sleep(1.0)
    rec_path = os.path.join(TEMP, 'verify_ans.wav')
    if os.path.exists(rec_path): os.remove(rec_path)
    rec_res = {}
    rec_thread(15, rec_path, rec_res)

    time.sleep(0.5)
    m1 = len(mon.lines)
    print(f"[*] 播指令「{text}」+ 录制 15s")
    winsound.PlaySound(cmd, winsound.SND_FILENAME)

    # 3) 等录音线程完成
    rec_res.get('th').join()

    # 4) 抓串口
    win = mon.lines[m1:]
    asr_final = next((l.split("ASR FINAL:")[-1].strip().strip("'\"") for l in win if 'ASR FINAL:' in l), None)
    tts_text = next((l.split("TTS_TEXT:")[-1].strip() for l in win if 'TTS_TEXT:' in l), None)
    dialog = next((l for l in win if 'dialog ret=' in l), None)
    toast = next((l for l in win if 'cloud Toast' in l or 'ASR text' in l), None)

    print("\n" + "-" * 62)
    print(f"  串口 ASR  : {asr_final}")
    print(f"  串口 TTS  : {tts_text}")
    print(f"  dialog    : {dialog}")
    if toast: print(f"  云端回答  : {toast}")
    print("-" * 62)

    # 5) Whisper 转写麦克风
    mic = None
    energy = rec_res.get('energy', 0)
    print(f"  麦克风能量={energy:.1f}")
    if os.path.exists(rec_path) and energy > 3:
        try:
            import whisper
            model = whisper.load_model('small')
            r = model.transcribe(rec_path, language='zh')
            mic = r['text'].strip()
        except Exception as e:
            mic = f"(whisper err {e})"
    print(f"  麦克风转写: {mic}")
    print("-" * 62)

    has_speak = bool(tts_text) or (dialog and 'ESP_OK' in dialog)
    has_mic = bool(mic) and 'whisper err' not in mic and mic != ''
    ok = has_speak and has_mic
    print(f"  判定: {'✅ PASS' if ok else '❌ FAIL'}")
    print(f"  判据: 串口TTS={bool(tts_text)} dialogOK={bool(dialog and 'ESP_OK' in dialog)} 麦克风={has_mic}")
    mon.stop()
    return 0 if ok else 1

if __name__ == '__main__':
    sys.exit(main())