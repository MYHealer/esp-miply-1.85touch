"""语音测试: 把K80U音量调到30%"""
import sys, os, time, threading, serial, winsound, wave, subprocess
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

COM_PORT = 'COM37'
BAUD = 115200
WAKE_WAV = r'E:\ESP\esp-miply-1.85touch\esp_miplay-1.85c\tools\wakeword.wav'
CMD_WAV = r'E:\ESP\esp-miply-1.85touch\esp_miplay-1.85c\tools\cmd_vol30.wav'
TEMP = os.environ.get('TEMP', '.')

lines = []
stop_flag = False
wake_event = threading.Event()
tts_event = threading.Event()

def serial_monitor():
    global stop_flag
    try:
        ser = serial.Serial(COM_PORT, BAUD, timeout=0.3)
        ser.reset_input_buffer()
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
                if 'WAKEWORD' in line or 'DETECTED' in line:
                    wake_event.set()
                if 'TTS text' in line or 'tts_text' in line.lower():
                    tts_event.set()
        except Exception:
            pass
    ser.close()

# 生成指令音频: 把K80U音量调到30%
print("[TTS] generating 'K80U音量调到30%' ...")
ps = r'''
Add-Type -AssemblyName System.Speech
$synth = New-Object System.Speech.Synthesis.SpeechSynthesizer
$synth.SelectVoice('Microsoft Huihui Desktop')
$synth.Rate = 0
$synth.Volume = 100
$text = [string]::Concat([char]0x628A,[char]0x5417,[char]0x516B,[char]0x96F6,[char]0x7684,[char]0x97F3,[char]0x91CF,[char]0x8C03,[char]0x5230,[char]0x767E,[char]0x5206,[char]0x4E4B,[char]0x4E09,[char]0x5341)
$stream = New-Object System.IO.MemoryStream
$synth.SetOutputToWaveStream($stream)
$synth.Speak($text)
[System.IO.File]::WriteAllBytes($args[0], $stream.ToArray())
Write-Output "saved"
'''
ps_path = os.path.join(TEMP, 'gen_cmd30.ps1')
with open(ps_path, 'w', encoding='utf-8') as f:
    f.write(ps)
r = subprocess.run(['powershell','-NoProfile','-ExecutionPolicy','Bypass','-File',ps_path,CMD_WAV],
                    capture_output=True, text=True, timeout=15)
print(f"[TTS] {r.stdout.strip()}")

# 串口监听
t = threading.Thread(target=serial_monitor, daemon=True)
t.start()
time.sleep(1)

# 播唤醒词
print("[PLAY] wakeword.wav ...")
winsound.PlaySound(WAKE_WAV, winsound.SND_FILENAME)

# 等唤醒
if wake_event.wait(timeout=6):
    print("[EVENT] WAKEWORD DETECTED!")
    time.sleep(1.5)  # 等滴声+录音开始
    print("[PLAY] cmd_vol30.wav ...")
    winsound.PlaySound(CMD_WAV, winsound.SND_FILENAME)
    print("[PLAY] cmd done")
    # 等 TTS 回复（attempt 2 重连需要额外时间）
    print("[WAIT] waiting 35s for TTS response...")
    time.sleep(35)
else:
    print("[FAIL] no wake, retrying...")
    winsound.PlaySound(WAKE_WAV, winsound.SND_FILENAME)
    if wake_event.wait(timeout=6):
        time.sleep(1.5)
        winsound.PlaySound(CMD_WAV, winsound.SND_FILENAME)
        time.sleep(20)

# 结果
print("\n" + "="*50)
asr = [l for l in lines if 'ASR' in l and 'FINAL' in l]
route = [l for l in lines if 'route:' in l]
tts = [l for l in lines if 'TTS text' in l]
a2a = [l for l in lines if 'sendMsg' in l]
print("ASR FINAL:")
for l in asr: print(f"  {l}")
print("Route:")
for l in route: print(f"  {l}")
print("A2A:")
for l in a2a: print(f"  {l}")
print("TTS Reply:")
for l in tts: print(f"  {l}")

stop_flag = True
print("[DONE]")
