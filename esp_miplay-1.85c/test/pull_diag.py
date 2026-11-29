# -*- coding: utf-8 -*-
"""pull_diag.py — 只读诊断：pullOld 查 C 帧消息是否被手机消费/回包"""
import sys, os, json, time
HERE = r'E:\逆向工程\08-porting\lib'
sys.path.insert(0, HERE)
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

from pull_phone_command import _login, _pull_envs, _summarize

# C 在 11:28 发的 taskId
C_TASK = "gt-1a1a9bfe158"
C_TASK2 = "gt-1a1a9b26050"  # 11:14 那次

cli, uid = _login()
print(f"LOGIN uid={uid}")

envs = _pull_envs(cli, uid, limit=40)
print(f"pullOld got {len(envs)} messages\n")

for it in envs:
    de = it.get("device_extra") or ""
    if isinstance(de, str):
        try:
            de_obj = json.loads(de)
        except Exception:
            de_obj = {}
            raw = de
    else:
        de_obj = de
        raw = json.dumps(de, ensure_ascii=False)
    blob = json.dumps(de_obj, ensure_ascii=False) if de_obj else (de if isinstance(de, str) else "")
    hit = (C_TASK in blob) or (C_TASK2 in blob) or ("K50" in blob) or ("音量" in blob)
    ts = it.get("time") or it.get("send_time") or it.get("timestamp") or ""
    tag = "★C帧" if (C_TASK in blob or C_TASK2 in blob) else ("◆音量" if ("K50" in blob or "音量" in blob) else "·")
    if hit or True:
        # 打印每条摘要
        summary = ""
        try:
            envp = (de_obj.get("envelope") or {}).get("params") or {}
            summary = _summarize(de_obj.get("envelope") or {})
        except Exception:
            summary = raw[:200] if isinstance(raw, str) else ""
        mid = de_obj.get("mid") if isinstance(de_obj, dict) else ""
        fd = de_obj.get("fromDevice") if isinstance(de_obj, dict) else ""
        print(f"{tag} seq={it.get('seq')} ts={ts} from={fd} mid={mid}")
        print(f"    sum={summary[:300]}")
        # 显示 taskId
        if isinstance(de_obj, dict):
            env = de_obj.get("envelope") or {}
            tid = ((env.get('params') or {}).get('message') or {}).get('taskId')
            if tid:
                print(f"    taskId={tid}")

# 专门找 C 任务
print("\n=== C 帧任务检索 ===")
found = False
for it in envs:
    de = it.get("device_extra") or ""
    s = de if isinstance(de, str) else json.dumps(de, ensure_ascii=False)
    if C_TASK in s or C_TASK2 in s:
        found = True
        print(f"FOUND seq={it.get('seq')}: {s[:400]}")
if not found:
    print("!! C 帧 taskId 未出现在 pullOld（消息可能未落库/未路由）")

try:
    cli.ws.close()
except Exception:
    pass
