# -*- coding: utf-8 -*-
"""sandbox_k50_volume.py — PC 沙盒测试：A2A sendMsg → K50 音量控制（不出声）

直接用 MiTalk WSS 发指令到 K50，poll pullOld 验证手机 agent 执行回包。
不走 ESP32，不走 TTS，不碰音箱。

用法:
  python sandbox_k50_volume.py "把K50的音量调到50%"
  python sandbox_k50_volume.py "把K50的音量调到30%"
"""
from __future__ import annotations
import json, os, sys, time, uuid
from datetime import datetime, timezone, timedelta

sys.stdout.reconfigure(encoding="utf-8", errors="replace")
HERE = os.path.dirname(os.path.abspath(__file__))
LIB = r"E:\逆向工程\08-porting\lib"
sys.path.insert(0, LIB)

from midrop_protocol import load_auth
from mitalk_ws import MiTalkClient

K50_A2A = "v1:0:ud:7IkER5cIVwbFrpKV"
PC_A2A = "v1:4:pc_5b441f841b04d031e54fcba518aff353"
PC_NAME = "DESKTOP-7J7JJOG"


def _ae(ms: int) -> str:
    t = datetime.fromtimestamp(ms / 1000).astimezone()
    off = t.utcoffset() or timedelta(0)
    sign = "+" if off.total_seconds() >= 0 else "-"
    a = abs(int(off.total_seconds()))
    return t.strftime("%Y-%m-%dT%H:%M:%S.") + f"{t.microsecond // 1000:03d}" + \
        f"{sign}{a // 3600:02d}:{(a % 3600) // 60:02d}"


def _login():
    auth = load_auth()
    cli = MiTalkClient(auth)
    cli.ws.connect()
    # missologin first (like C code: a2a_missologin)
    r2 = cli.rpc("mitalksdk.account.missologin", {
        "mid": cli.uuid, "miServiceToken": cli.service_token, "sid": "miclaw"})
    b2 = r2.get("body") or {}
    cli.uuid = int(b2.get("uuid") or cli.uuid)
    cli.service_token = b2.get("serviceToken") or cli.service_token
    print(f"[login] missologin code={r2.get('code')} uuid={cli.uuid}")
    # fastlogin
    r1 = cli.rpc("milink.fastlogin.websocket", {
        "serviceToken": cli.service_token, "suid": "",
        "onoff": True, "extra": "", "passportLogin": True})
    body1 = r1.get("body") or {}
    cli.uuid = int(body1.get("uuid") or cli.uuid)
    print(f"[login] fastlogin code={r1.get('code')} uuid={cli.uuid}")
    return cli, cli.uuid


def _build(description: str, instruction: str | None = None):
    now = int(time.time() * 1000)
    cid = f"gt-{uuid.uuid4().hex[:12]}"
    sid = "st0"
    meta = {
        "sendAt": _ae(now),
        "agentInstruction": instruction or description,
        "contextHint": "",
        "leaderTaskDir": "",
        "deadline": _ae(now + 120_000),
        "nestingDepth": 0,
        "leaderDeviceName": PC_NAME,
    }
    message = {
        "kind": "message", "role": "user",
        "parts": [{"kind": "text", "text": description}],
        "messageId": f"{now:x}-{uuid.uuid4().hex[:5]}",
        "taskId": f"{cid}/{sid}", "contextId": cid,
    }
    env = {
        "jsonrpc": "2.0", "id": now % 2_000_000_000,
        "method": "message/stream",
        "params": {"message": message, "metadata": meta},
    }
    return env, cid, sid


def _send_env(cli, uid, env, to_device, body_text):
    de = {"linkType": "a2a-task", "envelope": env,
          "mid": "cid-%d" % ((int(time.time() * 1000)) % 10_000_000 + 1700000),
          "fromDevice": PC_A2A, "toDevices": [to_device]}
    seq = int(time.time() * 1000) % 100000 + 17000
    req = {"appid": 21029, "service": "mitalksdk.chat.sendMsg", "miuin": uid,
           "seq": seq,
           "upstream": {"qua": "v0.0.11-web-im.js",
                        "device_info": f"uniquedeviceid={cli.device_id}&supportpushack=true",
                        "extra": "", "flag": 0},
           "body": {"from": uid, "to": uid, "cid": int(time.time() * 1000),
                    "msg_type": 1, "msg_body": body_text,
                    "msg_ext": {"message_config": {
                        "from_device_id": PC_A2A,
                        "to_device_id_list": [to_device],
                        "device_extra": json.dumps(de, separators=(",", ":"))}},
                    "msg_status": 0, "recaller": 0, "refMsg": None,
                    "from_suid": PC_A2A, "to_suid": ""}}
    cli.ws.send_text(json.dumps(req, ensure_ascii=False, separators=(",", ":")))
    end = time.time() + 8
    while time.time() < end:
        try:
            raw = cli.ws.recv_text(timeout=3)
        except Exception:
            continue
        try:
            msg = json.loads(raw)
        except Exception:
            continue
        if msg.get("seq") == seq:
            return {"code": msg.get("code"), "busi": msg.get("busi_code"),
                    "seq": seq}
    return {"code": None, "seq": seq}


def _pull_envs(cli, uid, limit: int = 25) -> list[dict]:
    r = cli.rpc("mitalksdk.chat.pullOld",
                {"uid": uid, "peer": uid, "start_seq": 0, "limit": limit})
    out = []
    for m in (r.get("body") or {}).get("chat_message") or []:
        mc = (m.get("msg_ext") or {}).get("message_config") or {}
        de = mc.get("device_extra")
        if not de:
            continue
        try:
            deo = json.loads(de) if isinstance(de, str) else de
        except Exception:
            continue
        out.append({"seq": m.get("seq"), "from_suid": m.get("from_suid"),
                    "device_extra": deo})
    return out


def _summarize(env: dict) -> str:
    params = env.get("params") or {}
    if isinstance(params, dict):
        meta = params.get("metadata") or {}
        rp = params.get("rpccallParams") or {}
        parts = params.get("parts") or []
        hr = meta.get("humanReadableResult")
        if hr:
            return f"humanReadableResult: {hr}"
        if isinstance(rp, dict) and rp.get("result"):
            return f"result: {json.dumps(rp['result'], ensure_ascii=False)[:300]}"
        txt = ""
        for p in parts:
            if isinstance(p, dict) and p.get("kind") == "text":
                txt = p.get("text") or ""
                if txt:
                    break
        if txt:
            return f"parts.text: {txt[:300]}"
        keys = sorted((params or {}).keys())
        return f"method={env.get('method')} params_keys={keys}"
    return f"method={env.get('method')}"


def main():
    cmd = sys.argv[1] if len(sys.argv) > 1 else "把K50的音量调到50%"
    poll_sec = int(sys.argv[2]) if len(sys.argv) > 2 else 40

    print(f"=" * 60)
    print(f"K50 沙盒音量测试 (不出声)")
    print(f"目标: {K50_A2A}")
    print(f"指令: {cmd}")
    print(f"轮询: {poll_sec}s")
    print(f"=" * 60)

    cli, uid = _login()
    env, cid, sid = _build(cmd)
    task_id = f"{cid}/{sid}"
    print(f"\nLOGIN uid={uid}")
    print(f"TASK {task_id}")

    sent = _send_env(cli, uid, env, K50_A2A, "A2A message/stream")
    print(f"\nSENT code={sent.get('code')} seq={sent.get('seq')}")
    if sent.get("code") != 0:
        print(f"[WARN] sendMsg 非 code=0，可能未送达")

    seen = set()
    matched = []
    end = time.time() + poll_sec
    while time.time() < end:
        try:
            raw = cli.ws.recv_text(timeout=1.5)
        except Exception:
            raw = None
        if raw:
            try:
                blob_msg = json.loads(raw)
                blob = json.dumps(blob_msg, ensure_ascii=False)
                if "humanReadableResult" in blob or task_id in blob or "status-update" in blob:
                    print(f"WS_PUSH: {blob[:500]}", flush=True)
            except Exception:
                pass
        try:
            envs = _pull_envs(cli, uid, limit=25)
        except Exception as e:
            print(f"pull err: {e}")
            continue
        for item in envs:
            key = item.get("seq")
            if key in seen:
                continue
            seen.add(key)
            de = item["device_extra"]
            envelope = de.get("envelope") or {}
            blk = json.dumps(envelope, ensure_ascii=False)
            if task_id in blk or cid in blk:
                matched.append(item)
                print(f"\n★ HIT seq={key}", flush=True)
                print(f"  from_suid = {item.get('from_suid')}", flush=True)
                print(f"  summary   = {_summarize(envelope)}", flush=True)
                print(f"  ENVELOPE  = {blk[:800]}", flush=True)
        time.sleep(1.5)

    print(f"\n{'=' * 60}")
    print(f"RESULT: matched={len(matched)} task_id={task_id}")
    if not matched:
        print("NOTE: 没拉到手机回包。可能：①K50 待机/不执行；②回包在别的 device_extra 形状。")
    try:
        cli.ws.close()
    except Exception:
        pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
