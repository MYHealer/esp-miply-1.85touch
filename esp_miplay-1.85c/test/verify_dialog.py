"""
单进程完整验证：确认就绪 → 播唤醒(≤3次重试) → 播指令 → 抓完整对话链。
串行执行，杜绝多进程抢串口。
"""
import sys, os, time, re, winsound, subprocess
sys.stdout.reconfigure(encoding='utf-8', errors='replace')
import serial

COM = 'COM37'
TEMP = os.environ.get('TEMP', '.')

def clean(l):
    return re.sub(r'\x1b\[[0-9;]*m', '', l)

def main():
    wake = os.path.join(TEMP, 'wake_word.wav')
    cmd = os.path.join(TEMP, 'hw_cmd_1.wav')
    if not os.path.exists(cmd):
        ps = f'''Add-Type -AssemblyName System.Speech
$s = New-Object System.Speech.Synthesis.SpeechSynthesizer
$s.SetOutputToWaveFile('{cmd}')
$s.Speak('你是谁')
$s.Dispose()'''
        subprocess.run(['powershell', '-NoProfile', '-Command', ps], capture_output=True, timeout=25)
    print(f"wake={os.path.exists(wake)} cmd={os.path.exists(cmd)}")

    ser = serial.Serial(COM, 115200, timeout=0.3)
    ser.reset_input_buffer()

    # 1) 就绪检测（最多 20s）
    print("checking device ready...")
    ready = False
    t0 = time.time()
    while time.time() - t0 < 20:
        raw = ser.readline()
        if raw:
            l = clean(raw.decode('utf-8', errors='replace').strip())
            if 'cloud dialog ready' in l or 'waiting for' in l:
                ready = True
                print("READY:", l); break
    if not ready:
        print("WARN: not seen ready in 20s, continue anyway")

    # 2) 播唤醒（≤3 次）
    woke = False
    for attempt in range(1, 4):
        print(f"\n=== wake attempt {attempt} ===", flush=True)
        ser.reset_input_buffer()
        t0 = time.time()
        winsound.PlaySound(wake, winsound.SND_FILENAME)
        while time.time() - t0 < 6:
            raw = ser.readline()
            if raw:
                l = clean(raw.decode('utf-8', errors='replace').strip())
                if 'WAKEWORD' in l or 'greeting' in l:
                    print("HIT:", l)
                if 'WAKEWORD' in l:
                    woke = True
        if woke:
            print("WAKE OK"); break
        print("wake miss")

    if not woke:
        print(">>> FAIL: no wake after 3 attempts, abort")
        ser.close(); return 1

    # 3) 等问候语播完（~1.5s）
    time.sleep(1.5)

    # 4) 播指令 + 抓 22s 对话链
    print("\n=== play cmd 你是谁 ===", flush=True)
    winsound.PlaySound(cmd, winsound.SND_FILENAME)
    t0 = time.time()
    while time.time() - t0 < 22:
        raw = ser.readline()
        if raw:
            l = clean(raw.decode('utf-8', errors='replace').strip())
            if any(k in l for k in ['speech','trim','rec=','ASR_FINAL','aivs','dialog','TTS','ret=','sending','send pcm','WSS','Recognize','audio','stream','toast','url','agent','route']):
                print(f"[{time.time()-t0:5.1f}] {l}")

    ser.close()
    print("\nDONE")
    return 0

if __name__ == '__main__':
    sys.exit(main())