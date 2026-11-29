
Add-Type -AssemblyName System.Speech
$synth = New-Object System.Speech.Synthesis.SpeechSynthesizer
$synth.Rate = -3
$synth.Volume = 100
Start-Sleep -Seconds 2
$synth.Speak('小爱同学')
Start-Sleep -Seconds 3
$synth.Speak('小爱同学')
Start-Sleep -Seconds 3
$synth.Speak('小爱同学')
