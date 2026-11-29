# -*- coding: utf-8 -*-
"""快速回归：唤醒率 10 + 多轮对话 3 轮（串口 + 麦克风双抓）"""
import sys, os, time, re, threading, wave, winsound
sys.stdout.reconfigure(encoding="utf-8", errors="replace")
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import importlib.util
spec = importlib.util.spec_from_file_location("dv", "dual_verify.py")
dv = importlib.util.module_from_spec(spec); spec.loader.exec_module(dv)

os.environ["XIAOAI_COM"] = "COM37"
TMP = r"C:/Users/MR/AppData/Local/Temp"
WAKE = TMP + "/wake_word.wav"   # ★已实证能唤醒（双抓一直用它）not wake.wav(old)

mon = dv.SerialMon(); mon.start()
time.sleep(0.5)

def wait_wake(timeout=6):
    t0 = len(mon.lines)
    end = time.time() + timeout
    while time.time() < end:
        if any("WAKEWORD" in l for l in mon.lines[t0:]):
            return True
        time.sleep(0.2)
    return False

def wait_line(sub, timeout=8):
    t0 = time.time()
    while time.time() - t0 < timeout:
        if any(sub in l for l in mon.lines):
            return True
        time.sleep(0.2)
    return False

# ═══════ A. 唤醒率 10 ═══════
print("=" * 56)
print("阶段 A：唤醒率测试 ×10")
print("=" * 56)
ok = 0
for i in range(10):
    winsound.PlaySound(WAKE, winsound.SND_FILENAME)
    hit = wait_wake(6)
    if hit:
        ok += 1
        print(f"  [{i+1:2d}] 唤醒 OK")
    else:
        print(f"  [{i+1:2d}] miss")
    time.sleep(1.2)  # 冷却
rate = ok / 10.0
print(f"  唤醒率 = {ok}/10 ({rate*100:.0f}%)")

# ═══════ B. 多轮对话 3 ═══════
print("\n" + "=" * 56)
print("阶段 B：多轮对话 ×3")
print("=" * 56)
ROUNDS = [
    (TMP + "/cmd5.wav",    "讲个笑话"),
    (TMP + "/hw_cmd_7.wav", "（指令7）"),
    (TMP + "/hw_cmd_8.wav", "（指令8）"),
    (TMP + "/hw_cmd_9.wav", "（指令9）"),
]
# 用真实 ASR 会显示内容，先列仅 wav
for ri, (wpath, _label) in enumerate(ROUNDS[:3], 1):
    print(f"\n── 第{ri}轮 ──")
    # 播唤醒（允许 miss 重试）
    got = False
    for at in range(1, 3):
        winsound.PlaySound(WAKE, winsound.SND_FILENAME)
        if wait_wake(6):
            got = True
            print(f"  唤醒 OK ({at})")
            break
        print(f"  唤醒 miss ({at})")
    if not got:
        print("  本轮唤醒失败，跳过")
        continue
    time.sleep(2.0)
    # 录音 + 播指令
    rec_path = TMP + "/reg_ans.wav"
    if os.path.exists(rec_path): os.remove(rec_path)
    rec_res = {}
    dv.rec_thread(18, rec_path, rec_res)
    time.sleep(0.5)
    m1 = len(mon.lines)
    winsound.PlaySound(wpath, winsound.SND_FILENAME)
    rec_res.get("th").join()
    win = mon.lines[m1:]
    asr = next((l.split("ASR FINAL:")[-1].strip().strip("'\"") for l in win if "ASR FINAL:" in l), None)
    tts = next((l.split("TTS_TEXT:")[-1].strip() for l in win if "TTS_TEXT:" in l), None)
    dialog = next((l for l in win if "dialog ret=" in l), None)
    # 麦克风转写
    mic = None
    energy = rec_res.get("energy", 0)
    if os.path.exists(rec_path) and energy > 3:
        try:
            import whisper
            m = whisper.load_model("small")
            r = m.transcribe(rec_path, language="zh")
            mic = r["text"].strip()
        except Exception as e:
            mic = f"(whisper err {e})"
    print(f"  ASR    : {asr}")
    if tts: print(f"  TTS    : {tts}")
    if dialog: print(f"  dialog : {dialog}")
    print(f"  mic能量: {energy:.1f}")
    print(f"  mic    : {mic}")

    time.sleep(2)  # 轮间冷却

mon.stop()
print("\n" + "=" * 56)
print(f"回归完成：唤醒率 {ok}/10 · 多轮 {len(ROUNDS[:3])} 轮已跑")
print("=" * 56)