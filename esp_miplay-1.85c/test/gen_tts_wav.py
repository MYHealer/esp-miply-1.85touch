#!/usr/bin/env python3
"""用 Windows SAPI Huihui 中文语音生成测试 WAV 文件"""
import os, sys, subprocess, wave

temp = os.environ.get("TEMP", ".")

# PowerShell 脚本（放文件避免转义地狱）
PS_SCRIPT = r"""
Add-Type -AssemblyName System.Speech
$synth = New-Object System.Speech.Synthesis.SpeechSynthesizer
$synth.SelectVoice('Microsoft Huihui Desktop')
$synth.Rate = 0
$synth.Volume = 100

$items = @(
    @{name='wake.wav'; text=[string]::Concat([char]0x5C0F,[char]0x7231,[char]0x540C,[char]0x5B66)},
    @{name='cmd.wav';  text=[string]::Concat([char]0x73B0,[char]0x5728,[char]0x51E0,[char]0x70B9,[char]0x4E86)},
    @{name='cmd2.wav'; text=[string]::Concat([char]0x5173,[char]0x706F)}
)

foreach ($item in $items) {
    $path = Join-Path $env:TEMP $item.name
    $stream = New-Object System.IO.MemoryStream
    $synth.SetOutputToWaveStream($stream)
    $synth.Speak($item.text)
    $bytes = $stream.ToArray()
    $stream.Close()
    [System.IO.File]::WriteAllBytes($path, $bytes)
    Write-Output ("{0}: {1} bytes" -f $item.name, $bytes.Length)
}
"""

ps_path = os.path.join(temp, "gen_tts.ps1")
with open(ps_path, "w", encoding="utf-8") as f:
    f.write(PS_SCRIPT)

print("Running SAPI TTS generation...")
r = subprocess.run(
    ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", ps_path],
    capture_output=True, text=True, timeout=30
)
print("STDOUT:", r.stdout)
if r.stderr:
    print("STDERR:", r.stderr[:500])

# 验证
for name in ["wake.wav", "cmd.wav", "cmd2.wav"]:
    p = os.path.join(temp, name)
    if os.path.exists(p):
        sz = os.path.getsize(p)
        with wave.open(p) as w:
            dur = w.getnframes() / w.getframerate()
            print(f"  {name}: {sz}B  {w.getframerate()}Hz {w.getnchannels()}ch {w.getsampwidth()*8}bit {dur:.2f}s")
    else:
        print(f"  {name}: NOT FOUND")
