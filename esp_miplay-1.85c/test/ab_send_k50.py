# -*- coding: utf-8 -*-
"""ab_send_k50.py — A/B: Python 黄金路径发「把K50音量调到50%」给 K50，拉回包"""
import sys, os, json, time
HERE = r'E:\逆向工程\08-porting\lib'
sys.path.insert(0, HERE)
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

from pull_phone_command import _login, _build, _send_env, _pull_envs, _summarize

K50 = "v1:0:ud:7IkER5cIVwbFrpKV"
CMD = "把K50的音量调到50%"

cli, uid = _login()
print(f"LOGIN uid={uid}  (C固件用的 miuin=2287884510)")

env, cid, sid = _build(CMD, CMD)
task_id = f"{cid}/{sid}"
print(f"TASK {task_id}")

sent = _send_env(cli, uid, env, K50, "A2A message/stream")
print(f"SENT {json.dumps(sent, ensure_ascii=False)}")

# 轮询 30s 拉回包
seen, hits = set(), 0
end = time.time() + 30
while time.time() < end:
    try:
        raw = cli.ws.recv_text(timeout=1.0)
        if raw:
            m = json.loads(raw)
            blob = json.dumps(m, ensure_ascii=False)
            if "humanReadableResult" in blob or "artifact" in blob:
                print("WS:", blob[:600])
    except Exception:
        pass
    try:
        envs = _pull_envs(cli, uid, limit=30)
    except Exception as e:
        print("pull err", e); time.sleep(1); continue
    for it in envs:
        k = it.get("seq")
        if k in seen: continue
        seen.add(k)
        de = it.get("device_extra") or ""
        s = de if isinstance(de, str) else json.dumps(de, ensure_ascii=False)
        if cid in s or task_id in s:
            hits += 1
            print(f"★ HIT seq={k} sum={_summarize((json.loads(de).get('envelope') if isinstance(de,str) else {}) or {})}")
            print(f"  {s[:500]}")
        # 也打印最新 K50 ssedata
        if "7IkER5cIVwbFrpKV" in s and hits == 0:
            try:
                obj = json.loads(de) if isinstance(de, str) else de
                envp = obj.get("envelope") or {}
                if (envp.get("method")) == "ssedata" or "humanReadableResult" in s:
                    print(f"  K50 ssedata seq={k}: {s[:300]}")
            except Exception:
                pass
    time.sleep(1.5)

print(f"\nDONE hits_for_our_task={hits} task={task_id}")
try: cli.ws.close()
except Exception: pass
