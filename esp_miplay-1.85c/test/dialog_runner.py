"""
3k 对话测试进度追踪器 — 已测跳过、断点续跑、sim/hw 双模式
用法:
  python test/dialog_runner.py init              # 从语料初始化进度文件
  python test/dialog_runner.py sim [N]           # 离线 NLU 路由测试 N 条（默认 200）
  python test/dialog_runner.py hw  [N]           # 实机 PC↔音箱闭环 N 条（默认 5）
  python test/dialog_runner.py stats             # 进度统计
  python test/dialog_runner.py report            # Markdown 报告
  python test/dialog_runner.py reset --id 12     # 重置单条（可复测）

进度文件: test/dialog_progress.json
  每条记录 sim / hw 两阶段结果；status=done 的阶段自动跳过。
"""
import sys, os, json, time, argparse
sys.stdout.reconfigure(encoding='utf-8', errors='replace')
sys.path.insert(0, os.path.dirname(__file__))

BASE = os.path.dirname(__file__)
CORPUS = os.path.join(BASE, 'dialog_corpus.json')
PROGRESS = os.path.join(BASE, 'dialog_progress.json')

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

# ─────────────────────────── SIM: 离线 NLU 路由 ───────────────────────────

def run_sim(n=200):
    import importlib.util
    spec = importlib.util.spec_from_file_location(
        'nlu_mega_train', os.path.join(BASE, 'nlu_mega_train.py'))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)

    corpus = load_corpus()
    prog = load_progress()
    done = 0
    pass_c = fail_c = skip_c = 0

    for item in corpus:
        cid = str(item["id"])
        rec = prog["results"].setdefault(cid, {"text": item["text"],
                                                "expected_domain": item["expected_domain"],
                                                "expected_route": item["expected_route"]})
        if rec.get("sim", {}).get("status") == "done":
            skip_c += 1
            continue
        if done >= n:
            break

        text = item["text"]
        domain = m.classify(text)
        route = m.route(text)
        ok = (route == item["expected_route"]) or (domain == item["expected_domain"])
        rec["sim"] = {
            "status": "done",
            "verdict": "PASS" if ok else "FAIL",
            "domain": domain,
            "route": route,
            "at": time.strftime('%Y-%m-%dT%H:%M:%S'),
        }
        done += 1
        if ok:
            pass_c += 1
            tag = "PASS"
        else:
            fail_c += 1
            tag = "FAIL"
        print(f"  [{item['id']:4d}] {tag} 「{text}」 domain={domain} route={route}")

    save_progress(prog)
    print(f"\nSIM: new={done} pass={pass_c} fail={fail_c} skip(already done)={skip_c}")
    return pass_c, fail_c

# ─────────────────────────── HW: 实机闭环 ───────────────────────────

def _gen_tts_wav(text, path):
    """SAPI Huihui 中文 TTS → WAV"""
    import subprocess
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

def run_hw(n=5):
    """PC↔音箱实机闭环：TTS 播指令 → 串口抓 ASR/TTS → 麦克风录回答 → Whisper 对拍"""
    try:
        import serial, winsound, threading
    except ImportError as e:
        print(f"[ERR] 缺依赖: {e}")
        return 0, 0

    TEMP = os.environ.get('TEMP', '.')
    COM = os.environ.get('XIAOAI_COM', 'COM37')

    corpus = load_corpus()
    prog = load_progress()

    # 串口监听
    ser_lines = []
    stop = threading.Event()
    def mon():
        try:
            ser = serial.Serial(COM, 115200, timeout=0.3)
            ser.reset_input_buffer()
        except Exception as e:
            print(f"[ERR] 串口 {COM}: {e}")
            return
        while not stop.is_set():
            try:
                raw = ser.readline()
                if raw:
                    ser_lines.append(raw.decode('utf-8', errors='replace').strip())
            except Exception:
                pass
        ser.close()
    th = threading.Thread(target=mon, daemon=True)
    th.start()
    time.sleep(0.4)

    done = 0
    pass_c = fail_c = skip_c = 0

    for item in corpus:
        cid = str(item["id"])
        rec = prog["results"].setdefault(cid, {"text": item["text"],
                                                "expected_domain": item["expected_domain"],
                                                "expected_route": item["expected_route"]})
        if rec.get("hw", {}).get("status") == "done":
            skip_c += 1
            continue
        if done >= n:
            break

        text = item["text"]
        print(f"\n── [{item['id']}] 「{text}」")

        # 1) 生成指令 WAV
        wav = os.path.join(TEMP, f"hw_cmd_{item['id']}.wav")
        if not _gen_tts_wav(text, wav):
            print("  [ERR] TTS 生成失败")
            continue

        # 2) 唤醒（复用已验证的 wake_word.wav）：★先确认 WAKEWORD 再播指令
        wake = os.path.join(TEMP, 'wake_word.wav')
        woke = False
        if os.path.exists(wake):
            for at in range(1, 3):
                mark0 = len(ser_lines)
                winsound.PlaySound(wake, winsound.SND_FILENAME)
                t0 = time.time()
                while time.time() - t0 < 6:
                    if any('WAKEWORD' in l for l in ser_lines[mark0:]):
                        woke = True
                        break
                    time.sleep(0.2)
                if woke:
                    break
                time.sleep(1.2)
        if not woke:
            print(f"  [WAKE] miss ×2 → FAIL(唤醒未命中)")
            rec["hw"] = {
                "status": "done", "verdict": "WAKE_FAIL", "asr_final": None,
                "route": None, "tts_text": None, "mic_asr": None,
                "at": time.strftime('%Y-%m-%dT%H:%M:%S'),
            }
            done += 1
            fail_c += 1
            save_progress(prog)
            continue

        # 3) 播指令（唤醒已被确认）
        mark0 = len(ser_lines)
        time.sleep(0.5)
        winsound.PlaySound(wav, winsound.SND_FILENAME)

        # 4) 等回答（串口 dialog ret / TTS audio done）
        deadline = time.time() + 20
        saw = False
        while time.time() < deadline:
            time.sleep(0.3)
            win = ser_lines[mark0:]
            if any('dialog ret=' in l or 'TTS audio done' in l for l in win):
                saw = True
                time.sleep(1.0)   # 让 TTS 尾音播完
                break

        # 5) 提取串口证据
        win = ser_lines[mark0:]
        asr_final = next((l.split("ASR FINAL:")[-1].strip().strip("'\"")
                          for l in win if 'ASR FINAL:' in l), None)
        tts_text = next((l.split("TTS_TEXT:")[-1].strip()
                         for l in win if 'TTS_TEXT:' in l), None)
        route = next((l.split("route=")[-1].split()[0]
                      for l in win if 'route=' in l), None)

        # 6) 麦克风录回答 + Whisper 对拍（可选）
        mic_asr = None
        try:
            import sounddevice as sd, numpy as np, wave
            audio = sd.rec(int(6 * 16000), samplerate=16000, channels=1, dtype='int16')
            sd.wait()
            energy = float(np.abs(audio).mean())
            mp = os.path.join(TEMP, 'hw_answer.wav')
            with wave.open(mp, 'w') as wf:
                wf.setnchannels(1); wf.setsampwidth(2); wf.setframerate(16000)
                wf.writeframes(audio.tobytes())
            if energy > 5:
                try:
                    import whisper
                    model = whisper.load_model('small')
                    r = model.transcribe(mp, language='zh')
                    mic_asr = r['text'].strip()
                except Exception as e:
                    mic_asr = f"(whisper err: {e})"
        except Exception as e:
            print(f"  [mic] skip: {e}")

        # 7) 判定：ASR 识别到指令 + 串口有回答 + 麦克风真正抓到语音（有效转写）
        mic_ok = bool(mic_asr) and 'whisper err' not in mic_asr and len(mic_asr.replace(' ', '')) >= 2
        ok = bool(asr_final) and (saw or tts_text) and mic_ok
        rec["hw"] = {
            "status": "done",
            "verdict": "PASS" if ok else "FAIL",
            "asr_final": asr_final,
            "route": route,
            "tts_text": tts_text,
            "mic_asr": mic_asr,
            "mic_ok": mic_ok,
            "at": time.strftime('%Y-%m-%dT%H:%M:%S'),
        }
        done += 1
        if ok: pass_c += 1
        else: fail_c += 1
        print(f"  ASR={asr_final} route={route}")
        print(f"  TTS={tts_text}")
        print(f"  MIC={mic_asr}")
        print(f"  → {'PASS' if ok else 'FAIL'}")
        save_progress(prog)   # 每条落盘，中断不丢

    stop.set()
    save_progress(prog)
    print(f"\nHW: new={done} pass={pass_c} fail={fail_c} skip(already done)={skip_c}")
    return pass_c, fail_c

# ─────────────────────────── 统计 / 报告 ───────────────────────────

def cmd_stats():
    corpus = load_corpus()
    prog = load_progress()
    res = prog["results"]
    total = len(corpus)
    sim_done = sum(1 for r in res.values() if r.get("sim", {}).get("status") == "done")
    hw_done  = sum(1 for r in res.values() if r.get("hw", {}).get("status") == "done")
    sim_pass = sum(1 for r in res.values() if r.get("sim", {}).get("verdict") == "PASS")
    sim_fail = sum(1 for r in res.values() if r.get("sim", {}).get("verdict") == "FAIL")
    hw_pass  = sum(1 for r in res.values() if r.get("hw", {}).get("verdict") == "PASS")
    hw_fail  = sum(1 for r in res.values() if r.get("hw", {}).get("verdict") == "FAIL")

    print("=" * 50)
    print(f"  3k 对话测试进度")
    print("=" * 50)
    print(f"  语料总数: {total}")
    print(f"  SIM 离线NLU: {sim_done}/{total}  PASS={sim_pass} FAIL={sim_fail}")
    print(f"  HW  实机闭环: {hw_done}/{total}  PASS={hw_pass} FAIL={hw_fail}")
    print(f"  最近更新: {prog.get('updated_at')}")
    print("=" * 50)

def cmd_report():
    corpus = load_corpus()
    prog = load_progress()
    res = prog["results"]
    out = os.path.join(BASE, 'dialog_report.md')
    lines = ["# 3k 对话测试报告\n",
             f"- 更新时间: {prog.get('updated_at')}",
             f"- 语料: {len(corpus)} 条\n",
             "| ID | 对话 | 期望路由 | SIM | HW | ASR | TTS | 判定 |",
             "|---|---|---|---|---|---|---|---|"]
    for item in corpus:
        cid = str(item["id"])
        r = res.get(cid, {})
        sim = r.get("sim", {}).get("verdict", "-")
        hw  = r.get("hw", {}).get("verdict", "-")
        asr = (r.get("hw", {}).get("asr_final") or "")[:20]
        tts = (r.get("hw", {}).get("tts_text") or "")[:20]
        verdict = hw if hw != "-" else sim
        lines.append(f"| {item['id']} | {item['text']} | {item['expected_route']} | {sim} | {hw} | {asr} | {tts} | {verdict} |")
    with open(out, 'w', encoding='utf-8') as f:
        f.write("\n".join(lines) + "\n")
    print(f"report → {out}")

def cmd_init():
    corpus = load_corpus()
    prog = load_progress()
    if prog.get("corpus_size") == len(corpus) and prog["results"]:
        print(f"进度已存在（{len(prog['results'])} 条），init 跳过。用 reset --id N 重置单条。")
        return
    prog["corpus_size"] = len(corpus)
    for item in corpus:
        cid = str(item["id"])
        if cid not in prog["results"]:
            prog["results"][cid] = {
                "text": item["text"],
                "expected_domain": item["expected_domain"],
                "expected_route": item["expected_route"],
            }
    save_progress(prog)
    print(f"init → {PROGRESS}  n={len(corpus)}")

def cmd_reset(ids):
    prog = load_progress()
    for i in ids:
        cid = str(i)
        r = prog["results"].get(cid)
        if not r:
            print(f"  id {i} 不存在")
            continue
        r.pop("sim", None)
        r.pop("hw", None)
        print(f"  id {i} 「{r['text']}」 已重置")
    save_progress(prog)

# ─────────────────────────── main ───────────────────────────

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('cmd', choices=['init', 'sim', 'hw', 'stats', 'report', 'reset'])
    ap.add_argument('n', nargs='?', type=int, default=None)
    ap.add_argument('--id', type=int, action='append', default=[])
    a = ap.parse_args()

    if a.cmd == 'init':
        cmd_init()
    elif a.cmd == 'sim':
        run_sim(a.n or 200)
    elif a.cmd == 'hw':
        run_hw(a.n or 5)
    elif a.cmd == 'stats':
        cmd_stats()
    elif a.cmd == 'report':
        cmd_report()
    elif a.cmd == 'reset':
        cmd_reset(a.id)

if __name__ == '__main__':
    main()
