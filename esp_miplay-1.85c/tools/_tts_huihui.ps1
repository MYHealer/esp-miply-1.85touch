
Add-Type -AssemblyName System.Speech
$synth = New-Object System.Speech.Synthesis.SpeechSynthesizer
$synth.SelectVoice('Microsoft Huihui Desktop')
$synth.Rate = -2
$synth.Volume = 100
Start-Sleep -Seconds 2
$synth.Speak('小爱同学')
Start-Sleep -Seconds 2
$synth.Speak('把K八零U音量调到百分之五十')
