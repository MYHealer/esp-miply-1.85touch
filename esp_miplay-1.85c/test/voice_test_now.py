"""直接语音测试: 播唤醒词 → 唤醒 → 播指令 → 验证K80U音量"""
import sys, os, time, threading, serial, winsound, wave, subprocess
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

COM_PORT = 'COM37'
BAUD = 115200
WAKEDIR = r'E:\ESP\esp-miply-1.85touch\esp_miplay-1.85c\tools'
WAKE_WAV = os.path.join(WAKEDIR, 'wakeword.wav')
CMD_WAV = os.path.join(WAKEDIR, 'cmd_vol50.wav')
TEMP = os.environ.get('TEMP', '.')

lines = []
stop_flag = False
wake_event = threading.Event()
rec_event = threading.Event()

def serial_monitor():
    global stop_flag
    try:
        ser = serial.Serial(COM_PORT, BAUD, timeout=0.3)
        ser.reset_input_buffer()
        print(f"[SERIAL] {COM_PORT} OK")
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
                if 'WAKEWORD' in line or 'DETECTED' in line or 'wake' in line.lower():
                    wake_event.set()
                    print(f"[EVENT] WAKE DETECTED!")
                if 'recording' in line.lower() or 'capture START' in line:
                    rec_event.set()
                    print(f"[EVENT] RECORDING STARTED!")
        except Exception:
            pass
    ser.close()

# 1. 生成指令音频 (Huihui 中文 TTS)
print("[TTS] generating cmd audio: 把K80U音量调到50% ...")
ps_script = r'''
Add-Type -AssemblyName System.Speech
$synth = New-Object System.Speech.Synthesis.SpeechSynthesizer
$synth.SelectVoice('Microsoft Huihui Desktop')
$synth.Rate = 0
$synth.Volume = 100
$text = [string]::Concat([char]0x628A,[char]0x4E48,[char]0x516B,[char]0x96F6,[char]0x5178,[char]0x7684,[char]0x97F3,[char]0x91CF,[char]0x8C03,[char]0x5230,[char]0x767E,[char]0x5206,[char]0x4E4B,[char]0x4E94,[char]0x5341)
$stream = New-Object System.IO.MemoryStream
$synth.SetOutputToWaveStream($stream)
$synth.Speak($text)
$bytes = $stream.ToArray()
[System.IO.File]::WriteAllBytes($args[0], $bytes)
Write-Output "saved: $($bytes.Length) bytes"
'''
ps_path = os.path.join(TEMP, 'gen_cmd.ps1')
with open(ps_path, 'w', encoding='utf-8') as f:
    f.write(ps_script)
r = subprocess.run(['powershell', '-NoProfile', '-ExecutionPolicy', 'Bypass', 
                     '-File', ps_path, CMD_WAV], capture_output=True, text=True, timeout=15)
print(f"[TTS] {r.stdout.strip()}")
if r.stderr:
    print(f"[TTS ERR] {r.stderr[:200]}")

# 验证指令 wav
if os.path.exists(CMD_WAV):
    with wave.open(CMD_WAV) as w:
        dur = w.getnframes() / w.getframerate()
        print(f"[CMD WAV] {dur:.2f}s {w.getframerate()}Hz")
else:
    print("[ERR] cmd wav not generated!")
    sys.exit(1)

# 2. 启动串口监听
print(f"[START] serial monitor on {COM_PORT}...")
t = threading.Thread(target=serial_monitor, daemon=True)
t.start()
time.sleep(1)

# 3. 播放唤醒词 (大声!)
print(f"[PLAY] wakeword.wav ({os.path.getsize(WAKE_WAV)} bytes) LOUD...")
winsound.PlaySound(WAKE_WAV, winsound.SND_FILENAME | winsound.SND_NOSTOP)
print("[PLAY] wakeword done")

# 4. 等待唤醒
print("[WAIT] waiting for WakeNet (max 6s)...")
if wake_event.wait(timeout=6):
    print("[OK] WakeNet TRIGGERED!")
    # 等录音开始
    rec_event.wait(timeout=3)
    time.sleep(0.5)  # 短暂缓冲
    # 5. 播放指令
    print(f"[PLAY] cmd_vol50.wav LOUD...")
    winsound.PlaySound(CMD_WAV, winsound.SND_FILENAME)
    print("[PLAY] cmd done")
    # 6. 等待处理
    print("[WAIT] waiting 15s for ASR+NLU+device control...")
    time.sleep(15)
else:
    print("[FAIL] WakeNet did NOT trigger in 6s")
    # 尝试再播一次
    print("[RETRY] playing wakeword again...")
    winsound.PlaySound(WAKE_WAV, winsound.SND_FILENAME)
    if wake_event.wait(timeout=6):
        print("[OK] WakeNet triggered on retry!")
        rec_event.wait(timeout=3)
        time.sleep(0.5)
        winsound.PlaySound(CMD_WAV, winsound.SND_FILENAME)
        time.sleep(15)
    else:
        print("[FAIL] WakeNet still not triggered")

# 7. 结果分析
print("\n" + "="*60)
print("VOICE TEST RESULTS")
print("="*60)
wake_lines = [l for l in lines if any(k in l for k in ['WAKEWORD', 'DETECTED', 'wake', 'Wake'])]
asr_lines = [l for l in lines if any(k in l for k in ['ASR', 'asr', 'text', 'recognize', 'speech'])]
intent_lines = [l for l in lines if any(k in l for k in ['intent', 'route', 'NLU', 'domain', 'PHONE', 'HOME'])]
result_lines = [l for l in lines if any(k in l for k in ['result', 'success', 'volume', 'K80', '50'])]
tts_lines = [l for l in lines if any(k in l for k in ['TTS', 'tts', 'speak', 'Synthesize'])]

print(f"Wake lines ({len(wake_lines)}):")
for l in wake_lines[-5:]: print(f"  {l}")
print(f"ASR lines ({len(asr_lines)}):")
for l in asr_lines[-5:]: print(f"  {l}")
print(f"Intent lines ({len(intent_lines)}):")
for l in intent_lines[-5:]: print(f"  {l}")
print(f"Result lines ({len(result_lines)}):")
for l in result_lines[-5:]: print(f"  {l}")
print(f"TTS lines ({len(tts_lines)}):")
for l in tts_lines[-5:]: print(f"  {l}")
print(f"\nTotal lines: {len(lines)}")

stop_flag = True
time.sleep(0.5)
print("[DONE]")
