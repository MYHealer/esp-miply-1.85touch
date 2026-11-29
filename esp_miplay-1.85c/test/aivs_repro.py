"""
PC 端 AIVS WSS 直连复现器 — 验证固件 Recognize 请求格式是否仍被服务端接受。
直接连 wss://speech.xiaomixiaoai.com/speech/v1.0/longaccess，
用固件一样的 GlobalConfig + Recognize + PCM 分块，观察服务端响应。
"""
import asyncio, json, gzip, struct, sys, os, time
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

AIVS_WSS = "wss://speech.xiaomixiaoai.com/speech/v1.0/longaccess"
AIVS_DEV_APP_ID = "2882303761517233197"
import os
# ⚠️ 脱敏：token 从环境变量读取，禁止明文入库。
AIVS_ACCESS_TOKEN = os.environ.get("XIAOAI_AIVS_ACCESS_TOKEN", "<PASTE_YOUR_AIVS_ACCESS_TOKEN_HERE>")

PT_AUDIO = 1
PT_TEXT = 2

def pb_varint(v):
    out = b''
    while v > 0x7F:
        out += bytes([(v & 0x7F) | 0x80]); v >>= 7
    out += bytes([v]); return out

def pb_packet(ptype, payload):
    p = b'\x08' + pb_varint(ptype) + b'\x12' + pb_varint(len(payload)) + payload
    return p

def gzip_json(obj):
    raw = json.dumps(obj, ensure_ascii=False).encode('utf-8')
    return gzip.compress(raw, 5)

def event_json(namespace, name, payload_obj):
    e = {
        "header": {"namespace": namespace, "name": name, "id": "req-%d" % int(time.time()*1000)},
        "context": [],
        "payload": payload_obj,
    }
    return pb_packet(PT_TEXT, gzip_json(e))

def parse_pb(buf):
    """简易解析：返回 (type, payload)"""
    i = 0; ttype = None; payload = None
    while i < len(buf):
        key = 0; shift = 0
        while i < len(buf) and shift < 32:
            b = buf[i]; i += 1
            key |= (b & 0x7F) << shift; shift += 7
            if not (b & 0x80): break
        field = key >> 3; wire = key & 7
        if wire == 0:
            val = 0; shift = 0
            while i < len(buf) and shift < 32:
                b = buf[i]; i += 1
                val |= (b & 0x7F) << shift; shift += 7
                if not (b & 0x80): break
            if field == 1: ttype = val
        elif wire == 2:
            ln = 0; shift = 0
            while i < len(buf) and shift < 32:
                b = buf[i]; i += 1
                ln |= (b & 0x7F) << shift; shift += 7
                if not (b & 0x80): break
            payload = buf[i:i+ln]; i += ln
    return ttype, payload

def read_wav(path, target_rate=16000):
    import wave
    w = wave.open(path, 'rb')
    sr = w.getframerate(); ch = w.getnchannels(); sw = w.getsampwidth()
    raw = w.readframes(w.getnframes())
    w.close()
    if sw not in (1,2):
        raise ValueError(f"unsupported sampwidth {sw}")
    if sw == 1:
        vals = [x-128 for x in raw]
    else:
        import struct
        vals = list(struct.unpack(f'<{len(raw)//2}h', raw))
    # 求简 mono
    if ch == 2:
        mono = [(vals[i*2]+vals[i*2+1])//2 for i in range(len(vals)//2)]
    else:
        mono = vals
    # 重采样到 16k (线性插值)
    ratio = sr / target_rate
    out_len = int(len(mono)/ratio)
    res = []
    for i in range(out_len):
        j = int(i*ratio)
        f = i*ratio - j
        if j+1 < len(mono):
            res.append(int(mono[j]*(1-f)+mono[j+1]*f))
        else:
            res.append(mono[j])
    # 16bit mono
    pcm = b''.join(struct.pack('<h', max(-32768,min(32767,v))) for v in res)
    return pcm

def main(vad_mode, trim_mode):
    wav_path = os.path.join(os.environ['TEMP'], 'hw_cmd_1.wav')  # 你是谁
    if not os.path.exists(wav_path):
        print("[ERR] missing", wav_path)
        return 1
    pcm = read_wav(wav_path)
    print(f"PCM {len(pcm)} bytes ({len(pcm)/32000:.2f}s) vad={vad_mode} trim={trim_mode}")

    import websocket, time as _t
    websocket.enableTrace(False)
    headers = {
        "Authorization": f"AO-TOKEN-V1 dev_app_id:{AIVS_DEV_APP_ID},access_token:{AIVS_ACCESS_TOKEN}",
        "User-Agent": "AIVS/1.0 (Linux; Android 14) XiaoAi",
        "Heartbeat-Client": "90",
        "supportCompress": "true",
    }
    try:
        ws = websocket.create_connection(
            AIVS_WSS,
            header=headers,
            timeout=10,
            enable_multithread=True,
        )
    except Exception as e:
        print("connect FAIL:", repr(e))
        return 1
    print("WSS connected")

    # GlobalConfig
    def send(data):
        ws.send_binary(data)

    send(event_json("Settings", "GlobalConfig", {
        "tts": {"codec":"MP3","lang":"zh-CN","speaker":"female","vendor":"xiaoai",
                "audio_type":"url","streaming_audio_type":"url","tuning_params":{"rate":16000}},
        "asr": {"format":{"codec":"PCM","bits":16,"rate":16000,"channel":1},
                "vad":vad_mode,"lang":"zh-CN","partial_result":True},
        "sdk": {"lang":"JAVA","version":"2.0.0"},
        "client_info":{"device_id":"PC-probe","env":"prod"},
    }))
    print("--> GlobalConfig")
    time.sleep(0.3)

    send(event_json("SpeechRecognizer", "Recognize", {
        "asr": {"vad":vad_mode,"lang":"zh-CN","partial_result":True,
                "format":{"codec":"PCM_16","bits":16,"rate":16000,"channel":1}},
        "tts": {"lang":"zh-CN","speaker":"xiaoai","vendor":"xiaoai","codec":"MP3",
                "audio_type":"url"},
    }))
    print("--> Recognize")
    time.sleep(0.2)

    # PCM 分块（如固件：3200B/块）
    chunk_bytes = 3200
    sent = 0
    for off in range(0, len(pcm), chunk_bytes):
        blk = pcm[off:off+chunk_bytes]
        ws.send_binary(pb_packet(PT_AUDIO, blk))
        sent += len(blk)
    print(f"--> PCM sent {sent} bytes, fast mode")

    send(event_json("SpeechRecognizer", "RecognizeStreamFinished", {}))
    print("--> RecognizeStreamFinished")

    # 收响应 10s
    t0 = time.time()
    while time.time() - t0 < 10:
        try:
            op, data = ws.recv_data()   # websocket-client: (opcode, data)
            if op == 2:  # binary
                ttype, pay = parse_pb(data)
                if ttype == PT_TEXT and pay:
                    try:
                        j = json.loads(gzip.decompress(pay))
                    except Exception:
                        print("  RX TEXT (gzip fail):", pay[:60]); continue
                    name = j.get('header',{}).get('name','?')
                    ns = j.get('header',{}).get('namespace','?')
                    print(f"  RX <{ns}.{name}>: {json.dumps(j.get('payload',{}), ensure_ascii=False)[:200]}")
                    if name in ('Speak','FinishSpeakStream','CloseDialog','Dialog.Finish'):
                        print("  >> GOT TTS/ANSWER EVENT!")
                        ws.close(); return 0
                    if name == 'RecognizeResult':
                        text = j.get('payload',{}).get('results',[{}])[0].get('text','')
                        if j.get('payload',{}).get('is_final'):
                            print(f"  >>> ASR FINAL: '{text}'")
                            ws.close(); return 0
            elif op == 1:  # text
                print("  RX TEXT:", data[:200])
            elif op in (8, 9):  # close / ping
                print(f"  RX control op={op}")
                break
        except Exception as e:
            print("  recv err:", repr(e)); break
    print("  TIMEOUT waiting response")
    try: ws.close()
    except Exception: pass
    return 2

if __name__ == '__main__':
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument('--vad', default='true')
    ap.add_argument('--trim', default='false', choices=['false','true'])
    a = ap.parse_args()
    vad = a.vad.lower() == 'true'
    rc = main(vad, a.trim)
    print("EXIT", rc)