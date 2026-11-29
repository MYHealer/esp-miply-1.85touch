"""
单进程确定性抓取：唤醒→指令→完整对话链（一次跑完，无并发）。
只回答一个问题：修复后唤醒链是否全通，WSS 是否还断连。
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
    print(f"wake exists={os.path.exists(wake)} cmd exists={os.path.exists(cmd)}")

    ser = serial.Serial(COM, 115200, timeout=0.3)
    ser.reset_input_buffer()

    # 时间轴: t=0 播唤醒, t=4 播指令, 抓 35s
    plan = [(0.0, 'wake', wake), (4.0, 'cmd', cmd)]
    NEXT = list(plan)

    all_lines = []
    start = time.time()
    TIMEOUT = 35
    print(f"capture {TIMEOUT}s on {COM} ...")
    while time.time() - start < TIMEOUT:
        elapsed = time.time() - start
        # 触发到点的事件
        while NEXT and elapsed >= NEXT[0][0]:
            _, tag, path = NEXT.pop(0)
            print(f"[t={elapsed:.1f}] play {tag}", flush=True)
            winsound.PlaySound(path, winsound.SND_FILENAME)
        # 读串口
        raw = ser.readline()
        if raw:
            all_lines.append((elapsed, clean(raw.decode('utf-8', errors='replace').strip())))

    ser.close()
    print(f"\n--- 共 {len(all_lines)} 行 ---")
    KEYS = ['WAKEWORD','greeting','waiting','noise','speech','trim','rec=','ASR','aivs',
            'dialog','TTS','route','agent','ret=','sending','RecognizeResult','WSS','send pcm',
            'Recognize','GlobalConfig','stream','toast','audio','ESP_']
    for t, l in all_lines:
        if any(k in l for k in KEYS):
            print(f"[{t:5.1f}] {l}")

if __name__ == '__main__':
    main()