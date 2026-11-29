# -*- coding: utf-8 -*-
"""设备指令 双抓验收（串口 + 麦克风转写）· 用法: python lamp_double_verify.py "关闭台灯" cmd_close_lamp.wav"""
import sys, os, time, re, threading, wave, winsound
sys.stdout.reconfigure(encoding="utf-8", errors="replace")
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import importlib.util
spec = importlib.util.spec_from_file_location("dv", "dual_verify.py")
dv = importlib.util.module_from_spec(spec); spec.loader.exec_module(dv)

TEXT = sys.argv[1] if len(sys.argv) > 1 else "打开台灯"
WAV  = sys.argv[2] if len(sys.argv) > 2 else "cmd_open_lamp.wav"
CMD = os.path.join(dv.TEMP, WAV)
os.environ["XIAOAI_COM"] = "COM37"
mon = dv.SerialMon(); mon.start()
time.sleep(0.4)
print("=" * 60); print(f"双抓验收 指令:「{TEXT}」"); print("=" * 60)

woke = False
for at in range(1, 4):
    m0 = len(mon.lines)
    winsound.PlaySound(os.path.join(dv.TEMP, "wake_word.wav"), winsound.SND_FILENAME)
    t0 = time.time()
    while time.time() - t0 < 6:
        if any("WAKEWORD" in l for l in mon.lines[m0:]):
            woke = True; break
        time.sleep(0.2)
    if woke:
        print(f"唤醒 OK ({at})"); break
    print(f"唤醒 miss ({at})"); time.sleep(1.0)
if not woke:
    print(">>> 唤醒失败"); mon.stop(); sys.exit(1)

time.sleep(2.0)
rec_path = os.path.join(dv.TEMP, "verify_ans.wav")
if os.path.exists(rec_path): os.remove(rec_path)
rec_res = {}
dv.rec_thread(18, rec_path, rec_res)
time.sleep(0.5)
m1 = len(mon.lines)
print(f"[*] 播「{TEXT}」+ 录音 18s")
winsound.PlaySound(CMD, winsound.SND_FILENAME)
rec_res.get("th").join()

win = mon.lines[m1:]
asr_final = next((l.split("ASR FINAL:")[-1].strip().strip("'\"") for l in win if "ASR FINAL:" in l), None)
tts_text = next((l.split("TTS_TEXT:")[-1].strip() for l in win if "TTS_TEXT:" in l), None)
dialog = next((l for l in win if "dialog ret=" in l), None)
key_lines = [l for l in win if ("miot" in l or "route:" in l or "HOME" in l or "did" in l or "台灯" in l or "Toast" in l or "cloud" in l)]

print("\n" + "-" * 60)
print(f"  串口 ASR  : {asr_final}")
print(f"  串口 TTS  : {tts_text}")
if dialog: print(f"  dialog    : {dialog}")
print("  —— 关键路由 ——")
for l in key_lines[-15:]:
    print("   |", l[:190])
print("-" * 60)

mic = None; energy = rec_res.get("energy", 0)
print(f"  麦克风能量={energy:.1f}")
if os.path.exists(rec_path) and energy > 3:
    try:
        import whisper
        m = whisper.load_model("small")
        r = m.transcribe(rec_path, language="zh")
        mic = r["text"].strip()
    except Exception as e:
        mic = f"(whisper err {e})"
print(f"  麦克风转写: {mic}")
print("-" * 60)
has_speak = bool(tts_text) or (dialog and "ESP_OK" in dialog)
has_mic = bool(mic) and "whisper err" not in mic and mic != ""
print(f"  判定: {'✅ PASS' if (has_speak and has_mic) else '❌ FAIL'}")
mon.stop()