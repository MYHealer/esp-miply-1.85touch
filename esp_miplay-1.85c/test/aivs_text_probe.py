# -*- coding: utf-8 -*-
"""
aivs_text_probe.py — 用 AIVS WSS 文本直问云端意图（绕过 ASR），
观察云端对「手机音量/设备指令」的原始禅回是否可执行手机。

复用 aivs_repro.py 的帧协议。跑：python test/aivs_text_probe.py "把手机音量调到30%"
"""
import asyncio, json, gzip, struct, sys, os, time, base64
sys.stdout.reconfigure(encoding='utf-8', errors='replace')
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from aivs_repro import (AIVS_WSS, AIVS_DEV_APP_ID, AIVS_ACCESS_TOKEN,
                        pb_packet, parse_pb, event_json, PT_TEXT, PT_AUDIO)

import websocket

def authed_headers():
    return {
        "Authorization": f"AO-TOKEN-V1 dev_app_id:{AIVS_DEV_APP_ID},access_token:{AIVS_ACCESS_TOKEN}",
        "User-Agent": "AIVS/1.0 (Linux; Android 14) XiaoAi",
        "Heartbeat-Client": "90",
        "supportCompress": "true",
    }

def tts_settings():
    return {"tts":{"codec":"MP3","lang":"zh-CN","speaker":"female","vendor":"xiaoai",
                   "audio_type":"url","streaming_audio_type":"url","tuning_params":{"rate":16000}}}


def main(question):
    ws = websocket.create_connection(AIVS_WSS, header=authed_headers(), timeout=10,
                                      enable_multithread=True)
    print("WSS connected")
    def send(d): ws.send_binary(d)

    send(event_json("Settings","GlobalConfig",
        {**tts_settings(),
         "asr":{"format":{"codec":"PCM","bits":16,"rate":16000,"channel":1},
                "vad":True,"lang":"zh-CN","partial_result":False},
         "sdk":{"lang":"JAVA","version":"2.0.0"},
         "client_info":{"device_id":"PC-probe","env":"prod"}}))
    print("--> GlobalConfig")
    time.sleep(0.3)

    # 文本意图入口尝试：Synthesize + TextIn
    payload = {
        "tts": tts_settings()["tts"],
        "text": question,
        "session_id": f"probe-{int(time.time()*1000)}",
    }
    # Try TextIn first
    send(event_json("SpeechRecognizer", "TextIn", payload))
    print(f"--> TextIn '{question}'")
    time.sleep(0.3)
    send(event_json("SpeechRecognizer", "RecognizeStreamFinished", {}))
    print("--> RecognizeStreamFinished")

    t0 = time.time()
    saw_final = False
    while time.time() - t0 < 12:
        try:
            op, data = ws.recv_data()
            if op == 2:
                ttype, pay = parse_pb(data)
                if ttype == PT_TEXT and pay:
                    try:
                        j = json.loads(gzip.decompress(pay))
                    except Exception:
                        print("  RX gzip fail:", pay[:60]); continue
                    name = j.get('header',{}).get('name','?')
                    ns = j.get('header',{}).get('namespace','?')
                    p = j.get('payload',{})
                    line = f"RX <{ns}.{name}>"
                    if name in ('RecognizeResult', 'Synthesize', 'Speak', 'FinishSpeakStream'):
                        if 'results' in p:
                            res = p['results']
                            for r in (res or []):
                                if r.get('is_final') or not saw_final:
                                    print(f"  {line}: ASR text='{r.get('text','')}' final={r.get('is_final')}")
                                    if r.get('is_final'):
                                        saw_final = True
                        else:
                            # Speak url / Synthesize 的 url
                            url = p.get('url') or p.get('audio_url') or p.get('tts_url') or ''
                            txt = p.get('text','') or p.get('content','') or ''
                            print(f"  {line}: url={url[:80]} text='{txt}'")
                    else:
                        # 其余事件打印 payload 摘要
                        s = json.dumps(p, ensure_ascii=False)
                        print(f"  {line}: {s[:200]}")
                    if name in ('CloseDialog', 'Dialog.Finish'):
                        print("  >> DIALOG_CLOSE")
                        ws.close(); return 0
                elif ttype == PT_AUDIO:
                    print(f"  RX AUDIO +{len(pay)}")
            elif op in (8,9):
                print(f"  RX control op={op}"); break
        except Exception as e:
            print("  recv err:", repr(e)); break

    print("  TIMEOUT")
    try: ws.close()
    except Exception: pass
    return 0 if saw_final else 2

if __name__ == '__main__':
    q = sys.argv[1] if len(sys.argv) > 1 else "把手机音量调到30%"
    rc = main(q)
    print("EXIT", rc)