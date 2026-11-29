# -*- coding: utf-8 -*-
"""gen_golden_frame.py — 生成 Python 黄金帧，与 ESP32 C 代码输出逐字节对比。

用法:
  python test/gen_golden_frame.py "把K50的音量调到50%" "v1:0:ud:7IkER5cIVwbFrpKV"

输出:
  test/golden_de.json   — Python _build_group_assign + _send_env 的 device_extra
  test/golden_req.json  — Python _send_env 的完整 sendMsg 请求
  test/golden_compare.txt — 对比报告
"""
import sys, os, json, time, uuid
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

# ── 复刻 xiaoai_mcp.py 的黄金帧构造 ──

PC_A2A = "v1:4:pc_5b441f841b04d031e54fcba518aff353"
PC_NAME = "ESP32"
MIUIN = 2287884510
DEVICE_ID = PC_A2A

def _ae(ms):
    from datetime import datetime, timezone, timedelta
    t = datetime.fromtimestamp(ms / 1000, tz=timezone(timedelta(hours=8)))
    return t.strftime("%Y-%m-%dT%H:%M:%S.") + f"{ms % 1000:03d}+08:00"

def _msg_id():
    return f"{int(time.time() * 1000):x}-{uuid.uuid4().hex[:5]}"

def _wire_mid():
    return "cid-%d" % (int(time.time() * 1000) % 10_000_000 + 1700000)

def build_golden(instruction, to_device):
    now = int(time.time() * 1000)
    cid = f"gt-{uuid.uuid4().hex[:12]}"
    sid = "st0"

    msg_meta = {
        "subtaskId": sid,
        "contextId": cid,
        "agentInstruction": instruction,
        "contextHint": "",
        "leaderDeviceId": PC_A2A,
        "deadline": _ae(now + 60_000),
        "nestingDepth": 0,
        "traceparent": f"00-{uuid.uuid4().hex}-{uuid.uuid4().hex[:8]}-01",
        "targetDevices": [to_device],
        "leaderTaskDir": "",
        "leaderDeviceName": PC_NAME,
    }
    message = {
        "kind": "message",
        "role": "user",
        "parts": [{"kind": "text", "text": instruction}],
        "messageId": _msg_id(),
        "taskId": f"{cid}/{sid}",
        "contextId": cid,
        "metadata": msg_meta,
    }
    env = {
        "jsonrpc": "2.0",
        "id": now % 2_000_000_000,
        "method": "message/stream",
        "params": {"message": message, "metadata": msg_meta},
    }
    de = {
        "linkType": "a2a-task",
        "envelope": env,
        "mid": _wire_mid(),
        "fromDevice": PC_A2A,
        "toDevices": [to_device],
    }

    seq = now % 100000 + 17000
    req = {
        "appid": 21029,
        "service": "mitalksdk.chat.sendMsg",
        "miuin": MIUIN,
        "seq": seq,
        "upstream": {
            "qua": "v0.0.11-web-im.js",
            "device_info": f"uniquedeviceid={DEVICE_ID}&supportpushack=true",
            "extra": "",
            "flag": 0,
        },
        "body": {
            "from": MIUIN,
            "to": MIUIN,
            "cid": now,
            "msg_type": 1,
            "msg_body": "A2A message/stream",
            "msg_ext": {
                "message_config": {
                    "from_device_id": PC_A2A,
                    "to_device_id_list": [to_device],
                    "device_extra": json.dumps(de, separators=(",", ":")),
                }
            },
            "msg_status": 0,
            "recaller": 0,
            "refMsg": None,
            "from_suid": PC_A2A,
            "to_suid": "",
        },
    }
    return de, req


def main():
    text = sys.argv[1] if len(sys.argv) > 1 else "把K50的音量调到50%"
    to_dev = sys.argv[2] if len(sys.argv) > 2 else "v1:0:ud:7IkER5cIVwbFrpKV"

    de, req = build_golden(text, to_dev)

    out_dir = os.path.dirname(os.path.abspath(__file__))
    de_path = os.path.join(out_dir, "golden_de.json")
    req_path = os.path.join(out_dir, "golden_req.json")
    cmp_path = os.path.join(out_dir, "golden_compare.txt")

    # 保存黄金帧
    with open(de_path, "w", encoding="utf-8") as f:
        json.dump(de, f, ensure_ascii=False, indent=2)
    with open(req_path, "w", encoding="utf-8") as f:
        json.dump(req, f, ensure_ascii=False, indent=2)

    # 也保存 device_extra 的紧凑字符串（C 代码用的格式）
    de_compact = json.dumps(de, separators=(",", ":"))
    de_compact_path = os.path.join(out_dir, "golden_de_compact.txt")
    with open(de_compact_path, "w", encoding="utf-8") as f:
        f.write(de_compact)

    req_compact = json.dumps(req, separators=(",", ":"))
    req_compact_path = os.path.join(out_dir, "golden_req_compact.txt")
    with open(req_compact_path, "w", encoding="utf-8") as f:
        f.write(req_compact)

    print(f"golden_de.json:      {len(json.dumps(de, indent=2))} bytes")
    print(f"golden_de_compact:   {len(de_compact)} bytes")
    print(f"golden_req.json:     {len(json.dumps(req, indent=2))} bytes")
    print(f"golden_req_compact:  {len(req_compact)} bytes")
    print(f"\ndevice_extra compact:\n{de_compact}")
    print(f"\nreq compact:\n{req_compact}")

    # 结构对比清单
    report = []
    report.append("=== Python 黄金帧结构清单 ===")
    report.append(f"de.linkType: {de['linkType']}")
    report.append(f"de.envelope.jsonrpc: {de['envelope']['jsonrpc']}")
    report.append(f"de.envelope.method: {de['envelope']['method']}")
    report.append(f"de.envelope.params.message.kind: {de['envelope']['params']['message']['kind']}")
    report.append(f"de.envelope.params.message.role: {de['envelope']['params']['message']['role']}")
    report.append(f"de.envelope.params.message.parts[0].kind: {de['envelope']['params']['message']['parts'][0]['kind']}")
    report.append(f"de.envelope.params.message.metadata keys: {sorted(de['envelope']['params']['message']['metadata'].keys())}")
    report.append(f"de.envelope.params.metadata keys: {sorted(de['envelope']['params']['metadata'].keys())}")
    report.append(f"de.mid: {de['mid']}")
    report.append(f"de.fromDevice: {de['fromDevice']}")
    report.append(f"de.toDevices: {de['toDevices']}")
    report.append(f"\nreq.body.msg_body: {req['body']['msg_body']}")
    report.append(f"req.body.from: {req['body']['from']} (type={type(req['body']['from']).__name__})")
    report.append(f"req.body.to: {req['body']['to']} (type={type(req['body']['to']).__name__})")
    report.append(f"req.body.cid: {req['body']['cid']} (type={type(req['body']['cid']).__name__})")
    report.append(f"req.miuin: {req['miuin']} (type={type(req['miuin']).__name__})")
    report.append(f"req.seq: {req['seq']}")
    report.append(f"req.body.msg_ext.message_config.from_device_id: {req['body']['msg_ext']['message_config']['from_device_id']}")
    report.append(f"req.body.msg_ext.message_config.to_device_id_list: {req['body']['msg_ext']['message_config']['to_device_id_list']}")
    report.append(f"req.body.from_suid: {req['body']['from_suid']}")
    report.append(f"req.body.to_suid: '{req['body']['to_suid']}'")

    with open(cmp_path, "w", encoding="utf-8") as f:
        f.write("\n".join(report))
    print(f"\n结构清单已写入 {cmp_path}")


if __name__ == "__main__":
    main()
