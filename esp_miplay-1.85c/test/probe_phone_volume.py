# -*- coding: utf-8 -*-
"""probe_phone_volume.py — 批量把「手机音量」不同说法送 AIVS Recognize，
确认云端到底哪个说法真执行/拒答。跑：python test/probe_phone_volume.py"""
import sys, os, time, json, gzip, subprocess
sys.stdout.reconfigure(encoding='utf-8', errors='replace')
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from aivs_repro import (AIVS_WSS, AIVS_DEV_APP_ID, AIVS_ACCESS_TOKEN,
                        pb_packet, parse_pb, event_json, read_wav, PT_TEXT, PT_AUDIO)
import websocket

TMP = os.environ.get('TEMP', '.')

PHRASES = [
    "调大手机音量",
    "手机声音大一点",
    "把手机音量调小一点",
    "帮我把手机音量调到百分之三十",
    "把音量调到百分之三十",
]

def gen_wav(text, path):
    ps = f'''Add-Type -AssemblyName System.Speech
$s = New-Object System.Speech.Synthesis.SpeechSynthesizer
$s.SelectVoice('Microsoft Huihui Desktop')
$s.Rate = 1
$s.SetOutputToWaveFile('{path}')
$s.Speak('{text}')
$s.Dispose()'''
    r = subprocess.run(['powershell', '-NoProfile', '-Command', ps],
                       capture_output=True, timeout=25)
    return os.path.exists(path)

def recognize(pcm):
    headers = {"Authorization": f"AO-TOKEN-V1 dev_app_id:{AIVS_DEV_APP_ID},access_token:{AIVS_ACCESS_TOKEN}",
               "User-Agent": "AIVS/1.0 (Linux; Android 14) XiaoAi",
               "Heartbeat-Client": "90", "supportCompress": "true"}
    ws = websocket.create_connection(AIVS_WSS, header=headers, timeout=10,
                                      enable_multithread=True)
    def send(d): ws.send_binary(d)
    send(event_json("Settings","GlobalConfig",{
        "tts":{"codec":"MP3","lang":"zh-CN","speaker":"female","vendor":"xiaoai","audio_type":"url","streaming_audio_type":"url","tuning_params":{"rate":16000}},
        "asr":{"format":{"codec":"PCM","bits":16,"rate":16000,"channel":1},"vad":True,"lang":"zh-CN","partial_result":False},
        "sdk":{"lang":"JAVA","version":"2.0.0"},
        "client_info":{"device_id":"PC-probe","env":"prod"}}))
    time.sleep(0.2)
    send(event_json("SpeechRecognizer","Recognize",{
        "asr":{"vad":True,"lang":"zh-CN","partial_result":False,"format":{"codec":"PCM_16","bits":16,"rate":16000,"channel":1}},
        "tts":{"lang":"zh-CN","speaker":"xiaoai","vendor":"xiaoai","codec":"MP3","audio_type":"url"}}))
    time.sleep(0.2)
    for off in range(0, len(pcm), 3200):
        ws.send_binary(pb_packet(PT_AUDIO, pcm[off:off+3200]))
    send(event_json("SpeechRecognizer","RecognizeStreamFinished",{}))

    toast=asr=None
    t0=time.time()
    while time.time()-t0 < 12:
        try:
            op,data=ws.recv_data()
            if op==2:
                tt,pay=parse_pb(data)
                if tt==PT_TEXT and pay:
                    try: j=json.loads(gzip.decompress(pay))
                    except Exception: continue
                    name=j.get('header',{}).get('name','?')
                    p=j.get('payload',{})
                    if name=='Toast':
                        toast=p.get('text','')
                        print(f"      Toast: '{toast}' (query='{p.get('query','')}')")
                    elif name=='RecognizeResult':
                        for r in (p.get('results',[]) or []):
                            if r.get('is_final'):
                                asr=r.get('text','')
                                print(f"      ASR final: '{asr}'")
                    elif name=='Dialog.Finish':
                        break
            elif op in (8,9): break
        except Exception: break
    try: ws.close()
    except Exception: pass
    return asr, toast

def main():
    print("播报：手机音量不同说法 → AIVS 云端行为")
    print("="*60)
    for i, ph in enumerate(PHRASES, 1):
        wav = os.path.join(TMP, f'pv_{i}.wav')
        if not gen_wav(ph, wav):
            print(f"[{i}] TTS 生成失败: {ph}"); continue
        pcm = read_wav(wav)
        print(f"\n[{i}] 说法: 「{ph}」 PCM {len(pcm)//2} 样本 ({len(pcm)/32000:.2f}s)")
        asr, toast = recognize(pcm)
        ok = toast and '学习' not in toast and '对不起' not in toast
        tag = "✅ 云端似有真执行" if ok and toast else ("⚠️ 拒答/没结果" if not toast else "❌ 拒答")
        print(f"    → {tag}")
    print("="*60)

if __name__ == '__main__':
    main()