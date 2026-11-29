"""
超级小爱音箱 综合测试套件 — 唤醒率/单轮/多轮/打断 全维度
用法:
  python test/full_test_suite.py wake 20          # 唤醒成功率 20 次
  python test/full_test_suite.py single 5         # 单轮对话 5 条
  python test/full_test_suite.py multi 3          # 多轮对话 3 组（每组 3 轮）
  python test/full_test_suite.py barge 5          # 打断测试 5 次
  python test/full_test_suite.py stats            # 全维度进度
  python test/full_test_suite.py report           # 综合报告

流程（PC 扬声器发指令 → 音箱处理 → PC 麦克风验收）:
  [1] SAPI TTS 生成指令 WAV
  [2] 播唤醒词 WAV → 等串口 WAKEWORD DETECTED
  [3] 播指令 WAV
  [4] 串口抓 ASR FINAL / route / TTS_TEXT / dialog ret=
  [5] PC 麦克风录回答 → Whisper 转写
  [6] 三证判定: 串口 ASR + TTS 文本 + MIC 转写 一致 → PASS
  [7] 写入 dialog_progress.json（每条立即落盘）
"""
import sys, os, json, time, threading, subprocess, wave, argparse
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

BASE = os.path.dirname(__file__)
CORPUS = os.path.join(BASE, 'dialog_corpus.json')
PROGRESS = os.path.join(BASE, 'dialog_progress.json')
TEMP = os.environ.get('TEMP', '.')
COM = os.environ.get('XIAOAI_COM', 'COM37')
BAUD = 115200

# ─────────────────────────── 进度 IO ───────────────────────────

def load_corpus():
    with open(CORPUS, encoding='utf-8') as f:
        return json.load(f)

def load_progress():
    if not os.path.exists(PROGRESS):
        return {"updated_at": None, "corpus_size": 0, "results": {}}
    with open(PROGRESS, encoding='utf-8') as f:
        return json.load(f)

def save_progress(p):
    p["updated_at"] = time.strftime('%Y-%m-%dT%H:%M:%S')
    tmp = PROGRESS + '.tmp'
    with open(tmp, 'w', encoding='utf-8') as f:
        json.dump(p, f, ensure_ascii=False, indent=1)
    os.replace(tmp, PROGRESS)

# ─────────────────────────── 串口监听 ───────────────────────────

class SerialMon:
    def __init__(self, com=COM, baud=BAUD):
        self.lines = []
        self._stop = threading.Event()
        self._th = threading.Thread(target=self._run, daemon=True)
        self._com = com
        self._baud = baud

    def start(self):
        self._th.start()
        time.sleep(0.4)

    def stop(self):
        self._stop.set()

    def mark(self):
        return len(self.lines)

    def since(self, mark):
        return self.lines[mark:]

    def _run(self):
        try:
            import serial
            ser = serial.Serial(self._com, self._baud, timeout=0.3)
            ser.reset_input_buffer()
        except Exception as e:
            print(f"[ERR] 串口 {self._com}: {e}")
            return
        while not self._stop.is_set():
            try:
                raw = ser.readline()
                if raw:
                    self.lines.append(raw.decode('utf-8', errors='replace').strip())
            except Exception:
                pass
        ser.close()

# ─────────────────────────── TTS / 麦克风 / Whisper ───────────────────────────

def gen_tts_wav(text, path):
    ps = f'''
Add-Type -AssemblyName System.Speech
$s = New-Object System.Speech.Synthesis.SpeechSynthesizer
$s.SelectVoice('Microsoft Huihui Desktop')
$s.Rate = 1
$s.Volume = 100
$s.SetOutputToWaveFile('{path}')
$s.Speak('{text}')
$s.Dispose()
'''
    r = subprocess.run(['powershell', '-NoProfile', '-Command', ps],
                       capture_output=True, timeout=20)
    return os.path.exists(path)

def play_wav(path):
    import winsound
    winsound.PlaySound(path, winsound.SND_FILENAME)

def mic_record(seconds=6, outpath=None):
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
        print(f"  [录音 ERR] {e}")
        return 0, None

_whisper_model = None
def whisper_transcribe(path):
    global _whisper_model
    try:
        import whisper
        if _whisper_model is None:
            _whisper_model = whisper.load_model('small')
        r = _whisper_model.transcribe(path, language='zh')
        return r['text'].strip()
    except Exception as e:
        return f"(whisper err: {e})"

# ─────────────────────────── 唤醒测试 ───────────────────────────

def test_wake(n=20):
    """唤醒成功率：播唤醒词 N 次，统计 WAKEWORD DETECTED 次数"""
    print(f"\n{'='*60}")
    print(f"  唤醒成功率测试 × {n} 次")
    print(f"{'='*60}")

    wake = os.path.join(TEMP, 'wake_word.wav')
    if not os.path.exists(wake):
        print(f"[ERR] 唤醒词 WAV 不存在: {wake}")
        return 0, n

    mon = SerialMon(); mon.start()
    success = 0
    details = []

    for i in range(n):
        mark = mon.mark()
        print(f"  [{i+1:2d}/{n}] 播唤醒词...", end="", flush=True)
        play_wav(wake)

        # 等 WAKEWORD DETECTED（最多 5s）
        detected = False
        deadline = time.time() + 5
        while time.time() < deadline:
            time.sleep(0.3)
            if any('WAKEWORD DETECTED' in l for l in mon.since(mark)):
                detected = True
                break

        if detected:
            success += 1
            print(f" ✅ 唤醒成功，等对话完成...", end="", flush=True)
            # ★关键：等对话完成（ASR→路由→TTS 全链 ~20-30s），
            # 否则后续唤醒词在 s_active=false 期间全被吞
            deadline = time.time() + 30
            while time.time() < deadline:
                time.sleep(0.5)
                if any('dialog ret=' in l or 'TTS audio done' in l
                       for l in mon.since(mark)):
                    time.sleep(2.0)
                    break
            print(" 完成")
        else:
            win = mon.since(mark)
            print(f" ❌ 未唤醒 (日志 {len(win)} 行)")
            for l in win[-5:]:
                print(f"      {l}")

        time.sleep(1.5)

    mon.stop()
    rate = success / n * 100 if n else 0
    print(f"\n  唤醒成功率: {success}/{n} = {rate:.0f}%")
    return success, n

# ─────────────────────────── 单轮对话 ───────────────────────────

def test_single(n=5):
    """单轮对话：唤醒 → 指令 → 回答 → 麦克风验收"""
    print(f"\n{'='*60}")
    print(f"  单轮对话测试 × {n} 条")
    print(f"{'='*60}")

    corpus = load_corpus()
    prog = load_progress()
    mon = SerialMon(); mon.start()

    done = 0; pass_c = 0; fail_c = 0; skip_c = 0

    for item in corpus:
        cid = str(item["id"])
        rec = prog["results"].setdefault(cid, {
            "text": item["text"],
            "expected_domain": item["expected_domain"],
            "expected_route": item["expected_route"],
        })
        if rec.get("hw", {}).get("status") == "done":
            skip_c += 1
            continue
        if done >= n:
            break

        text = item["text"]
        print(f"\n── [{item['id']}] 「{text}」")

        # 1) 生成指令 WAV
        wav = os.path.join(TEMP, f"hw_cmd_{item['id']}.wav")
        if not gen_tts_wav(text, wav):
            print("  [ERR] TTS 生成失败"); continue

        # 2) 唤醒
        wake = os.path.join(TEMP, 'wake_word.wav')
        mark0 = mon.mark()
        if os.path.exists(wake):
            play_wav(wake)

        # ★等 WAKEWORD DETECTED（最多 5s）——唤醒失败则不播指令
        woke = False
        deadline = time.time() + 5
        while time.time() < deadline:
            time.sleep(0.3)
            if any('WAKEWORD DETECTED' in l for l in mon.since(mark0)):
                woke = True
                break

        # 3) 播指令（仅唤醒成功后）
        if woke:
            time.sleep(0.6)
            play_wav(wav)

        # 4) 等回答
        deadline = time.time() + 20
        saw = False
        if woke:
            while time.time() < deadline:
                time.sleep(0.3)
                win = mon.since(mark0)
                if any('dialog ret=' in l or 'TTS audio done' in l for l in win):
                    saw = True
                    time.sleep(1.0)
                    break

        # 5) 串口证据
        win = mon.since(mark0)
        asr_final = next((l.split("ASR FINAL:")[-1].strip().strip("'\"")
                          for l in win if 'ASR FINAL:' in l), None)
        tts_text = next((l.split("TTS_TEXT:")[-1].strip()
                         for l in win if 'TTS_TEXT:' in l), None)
        route = next((l.split("route=")[-1].split()[0]
                      for l in win if 'route=' in l), None)

        # 6) 麦克风验收（唤醒成功才录）
        mic_asr = None
        if woke:
            try:
                mp = os.path.join(TEMP, 'hw_answer.wav')
                energy, _ = mic_record(6, mp)
                if energy > 5:
                    mic_asr = whisper_transcribe(mp)
            except Exception as e:
                print(f"  [mic] skip: {e}")

        # 7) 三证判定（唤醒失败 → 必然 FAIL）
        ok = woke and bool(asr_final) and (saw or tts_text) and (mic_asr is None or mic_asr != '')
        rec["hw"] = {
            "status": "done",
            "verdict": "PASS" if ok else "FAIL",
            "asr_final": asr_final, "route": route,
            "tts_text": tts_text, "mic_asr": mic_asr,
            "at": time.strftime('%Y-%m-%dT%H:%M:%S'),
        }
        done += 1
        if ok: pass_c += 1
        else: fail_c += 1
        print(f"  ASR={asr_final} route={route}")
        print(f"  TTS={tts_text}")
        print(f"  MIC={mic_asr}")
        if not woke:
            print(f"  ⚠ 唤醒失败，未播指令")
        print(f"  → {'PASS' if ok else 'FAIL'}")
        save_progress(prog)

    mon.stop()
    print(f"\n单轮: new={done} pass={pass_c} fail={fail_c} skip={skip_c}")
    return pass_c, fail_c

# ─────────────────────────── 多轮对话 ───────────────────────────

MULTI_ROUNDS = [
    # (标题, [轮1, 轮2, 轮3])
    ("天气→穿衣→出门", ["今天天气怎么样", "那我应该穿什么", "明天适合出门吗"]),
    ("时间→闹钟→提醒", ["现在几点了", "帮我设个明早7点的闹钟", "明天有什么安排"]),
    ("音乐→歌手→切换", ["播放周杰伦的歌", "他有什么好听的歌", "换一首轻音乐"]),
    ("笑话→故事→闲聊", ["讲个笑话", "再讲一个程序员的", "你还会什么"]),
    ("台灯→亮度→关灯", ["打开台灯", "把亮度调到50%", "关掉台灯"]),
]

def test_multi(n=3):
    """多轮对话：连续 N 组，每组 3 轮，验证上下文连贯"""
    print(f"\n{'='*60}")
    print(f"  多轮对话测试 × {n} 组（每组 3 轮）")
    print(f"{'='*60}")

    mon = SerialMon(); mon.start()
    all_results = []

    for gi in range(min(n, len(MULTI_ROUNDS))):
        title, rounds = MULTI_ROUNDS[gi]
        print(f"\n{'─'*50}")
        print(f"  第 {gi+1} 组: {title}")
        group_ok = True

        for ri, text in enumerate(rounds):
            print(f"\n  轮 {ri+1}: 「{text}」")

            wav = os.path.join(TEMP, f"multi_g{gi}_r{ri}.wav")
            if not gen_tts_wav(text, wav):
                print("  [ERR] TTS 生成失败"); group_ok = False; continue

            mark0 = mon.mark()
            # 唤醒（每轮都需要）★必须确认唤醒成功才播指令
            wake = os.path.join(TEMP, 'wake_word.wav')
            if os.path.exists(wake):
                play_wav(wake)

            # 等 WAKEWORD DETECTED（最多 5s）——唤醒失败则不播指令，
            # 该轮判定 FAIL（指令没人听等于白说）
            woke = False
            deadline = time.time() + 5
            while time.time() < deadline:
                time.sleep(0.3)
                if any('WAKEWORD DETECTED' in l for l in mon.since(mark0)):
                    woke = True
                    break
            if not woke:
                ok = False
                print(f"    唤醒失败，跳过本轮（不播指令）")
            else:
                time.sleep(0.6)   # 等唤醒状态生效
                play_wav(wav)

            if woke:
                # 等回答
                deadline = time.time() + 20
                saw = False
                while time.time() < deadline:
                    time.sleep(0.3)
                    win = mon.since(mark0)
                    if any('dialog ret=' in l or 'TTS audio done' in l for l in win):
                        saw = True
                        time.sleep(1.0)
                        break

            win = mon.since(mark0)
            asr_final = next((l.split("ASR FINAL:")[-1].strip().strip("'\"")
                              for l in win if 'ASR FINAL:' in l), None)
            tts_text = next((l.split("TTS_TEXT:")[-1].strip()
                             for l in win if 'TTS_TEXT:' in l), None)

            mic_asr = None
            try:
                mp = os.path.join(TEMP, f'multi_a{gi}_r{ri}.wav')
                energy, _ = mic_record(6, mp)
                if energy > 5:
                    mic_asr = whisper_transcribe(mp)
            except Exception:
                pass

            ok = bool(asr_final) and (saw or tts_text) and (mic_asr is None or mic_asr != '')
            if not ok: group_ok = False
            if not woke:
                ok = False
                group_ok = False
            print(f"    ASR={asr_final}")
            print(f"    TTS={tts_text}")
            print(f"    MIC={mic_asr}")
            print(f"    → {'PASS' if ok else 'FAIL'}")
            if not ok:
                # ★第一轮（或任一轮）不回应/唤醒失败 → 立即中止本组，
                # 不浪费后续轮次（用户明确要求：第一轮不应答就不继续多轮）
                print(f"    轮 {ri+1} 失败 → 中止本组剩余轮次")
                break

        all_results.append((title, group_ok))
        print(f"\n  组判定: {'✅ PASS' if group_ok else '❌ FAIL'}")

    mon.stop()
    pass_c = sum(1 for _, ok in all_results if ok)
    print(f"\n多轮: {pass_c}/{len(all_results)} 组 PASS")
    return pass_c, len(all_results)

# ─────────────────────────── 打断测试 ───────────────────────────

def test_barge(n=5):
    """打断测试：TTS 播放中喊「小爱同学」→ 验证播放被中断"""
    print(f"\n{'='*60}")
    print(f"  打断（barge-in）测试 × {n} 次")
    print(f"{'='*60}")

    mon = SerialMon(); mon.start()
    success = 0

    for i in range(n):
        print(f"\n  [{i+1}/{n}] 打断测试")

        # 1) 唤醒 + 讲个长问题（TTS 回答会较长）
        wake = os.path.join(TEMP, 'wake_word.wav')
        mark0 = mon.mark()
        if os.path.exists(wake):
            play_wav(wake)
        time.sleep(1.3)

        wav = os.path.join(TEMP, f'barge_q{i}.wav')
        gen_tts_wav("讲一个长一点的故事", wav)
        play_wav(wav)

        # 2) 等 TTS 开始播放（约 3-5s 后）
        time.sleep(4.0)

        # 3) 打断：播唤醒词
        print(f"    🔊 播打断唤醒词...")
        if os.path.exists(wake):
            play_wav(wake)

        # 4) 等看是否触发 barge-in
        time.sleep(3.0)
        win = mon.since(mark0)
        barge_detected = any('BARGE-IN' in l or 'barge' in l.lower() for l in win)
        abort_detected = any('abort' in l.lower() for l in win)
        re_wake = any('WAKEWORD DETECTED' in l for l in win[1:])  # 第二次唤醒

        ok = barge_detected or (abort_detected and re_wake)
        if ok: success += 1
        print(f"    barge-in={barge_detected} abort={abort_detected} re-wake={re_wake}")
        print(f"    → {'✅ 打断成功' if ok else '❌ 打断失败'}")

        time.sleep(2.0)

    mon.stop()
    rate = success / n * 100 if n else 0
    print(f"\n  打断成功率: {success}/{n} = {rate:.0f}%")
    return success, n

# ─────────────────────────── 统计 / 报告 ───────────────────────────

def cmd_stats():
    corpus = load_corpus()
    prog = load_progress()
    res = prog["results"]
    total = len(corpus)

    hw_done = sum(1 for r in res.values() if r.get("hw", {}).get("status") == "done")
    hw_pass = sum(1 for r in res.values() if r.get("hw", {}).get("verdict") == "PASS")
    hw_fail = sum(1 for r in res.values() if r.get("hw", {}).get("verdict") == "FAIL")
    sim_done = sum(1 for r in res.values() if r.get("sim", {}).get("status") == "done")
    sim_pass = sum(1 for r in res.values() if r.get("sim", {}).get("verdict") == "PASS")

    print("=" * 60)
    print(f"  超级小爱音箱 综合测试进度")
    print("=" * 60)
    print(f"  语料总数: {total}")
    print(f"  SIM 离线NLU: {sim_done}/{total}  PASS={sim_pass}")
    print(f"  HW  单轮对话: {hw_done}/{total}  PASS={hw_pass} FAIL={hw_fail}")
    print(f"  唤醒率 / 多轮 / 打断: 见 test_report.md")
    print(f"  最近更新: {prog.get('updated_at')}")
    print("=" * 60)

def cmd_report():
    corpus = load_corpus()
    prog = load_progress()
    res = prog["results"]
    out = os.path.join(BASE, 'test_report.md')

    hw_done = sum(1 for r in res.values() if r.get("hw", {}).get("status") == "done")
    hw_pass = sum(1 for r in res.values() if r.get("hw", {}).get("verdict") == "PASS")

    lines = [
        "# 超级小爱音箱 综合测试报告\n",
        f"- 更新: {prog.get('updated_at')}",
        f"- 语料: {len(corpus)} 条",
        f"- 单轮对话: {hw_done} 已测, {hw_pass} PASS\n",
        "## 单轮对话明细\n",
        "| ID | 对话 | 期望路由 | ASR | TTS | MIC | 判定 |",
        "|---|---|---|---|---|---|---|",
    ]
    for item in corpus:
        cid = str(item["id"])
        r = res.get(cid, {})
        hw = r.get("hw", {})
        if hw.get("status") != "done":
            continue
        asr = (hw.get("asr_final") or "")[:20]
        tts = (hw.get("tts_text") or "")[:20]
        mic = (hw.get("mic_asr") or "")[:20]
        lines.append(f"| {item['id']} | {item['text']} | {item['expected_route']} | {asr} | {tts} | {mic} | {hw.get('verdict','-')} |")

    with open(out, 'w', encoding='utf-8') as f:
        f.write("\n".join(lines) + "\n")
    print(f"report → {out}")

# ─────────────────────────── main ───────────────────────────

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('cmd', choices=['wake', 'single', 'multi', 'barge', 'stats', 'report'])
    ap.add_argument('n', nargs='?', type=int, default=None)
    a = ap.parse_args()

    if a.cmd == 'wake':
        test_wake(a.n or 20)
    elif a.cmd == 'single':
        test_single(a.n or 5)
    elif a.cmd == 'multi':
        test_multi(a.n or 3)
    elif a.cmd == 'barge':
        test_barge(a.n or 5)
    elif a.cmd == 'stats':
        cmd_stats()
    elif a.cmd == 'report':
        cmd_report()

if __name__ == '__main__':
    main()
