#!/usr/bin/env python3
"""E2E voice test: open COM37, play wake word via PC speakers, capture serial logs."""
import serial, time, sys, subprocess, os

LOG = os.path.join(os.path.dirname(__file__), 'e2e_result.log')
TTS_SCRIPT = r'''
Add-Type -AssemblyName System.Speech
$synth = New-Object System.Speech.Synthesis.SpeechSynthesizer
$synth.Rate = 0
$synth.Volume = 100
Start-Sleep -Seconds 2
$synth.Speak('小爱同学')
Start-Sleep -Seconds 3
$synth.Speak('把K八零U亮度调到百分之五十')
'''

def play_tts():
    """Play wake word + command via PowerShell TTS (non-blocking)."""
    ps_cmd = f'powershell -Command "{TTS_SCRIPT.replace(chr(10), "; ")}"'
    # Actually use a temp ps1 file for reliability
    ps1 = os.path.join(os.path.dirname(__file__), '_tts_play.ps1')
    with open(ps1, 'w', encoding='utf-8') as f:
        f.write(TTS_SCRIPT)
    subprocess.Popen(['powershell', '-ExecutionPolicy', 'Bypass', '-File', ps1],
                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

def main():
    s = serial.Serial('COM37', 115200, timeout=0.5)
    print(f'[E2E] COM37 open, log: {LOG}')
    with open(LOG, 'w', encoding='utf-8') as f:
        f.write(f'=== E2E start {time.strftime("%H:%M:%S")} ===\n')
        f.flush()

        # Phase 1: drain 3s of baseline
        t0 = time.time()
        while time.time() - t0 < 3:
            line = s.readline()
            if line:
                txt = line.decode('utf-8', errors='replace').rstrip()
                if txt:
                    f.write(f'[BASE] {txt}\n'); f.flush()

        # Phase 2: trigger TTS
        print('[E2E] Playing wake word + command via PC speakers...')
        play_tts()

        # Phase 3: capture 60s of output
        t0 = time.time()
        while time.time() - t0 < 60:
            line = s.readline()
            if line:
                txt = line.decode('utf-8', errors='replace').rstrip()
                if txt:
                    ts = time.strftime('%H:%M:%S')
                    out = f'[{ts}] {txt}'
                    print(out)
                    sys.stdout.flush()
                    f.write(out + '\n')
                    f.flush()

    s.close()
    print(f'[E2E] Done. Full log: {LOG}')

if __name__ == '__main__':
    main()
