# -*- coding: utf-8 -*-
"""inject_tokens.py — 一次性注入 AIVS + MiTalk token 到固件 creds 头"""
import json, re, sys
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

aivs = json.load(open('E:/逆向工程/小米互通互联服务/02-工具脚本/.runtime/aivs_token.json', encoding='utf-8'))
miclaw = json.load(open('E:/逆向工程/小米互通互联服务/02-工具脚本/.runtime/miclaw_auth.json', encoding='utf-8'))

aivs_st = aivs.get('access_token', '')
aivs_rt = aivs.get('refresh_token', '')
mt_st = miclaw.get('serviceToken', '')
mt_uid = str(miclaw.get('userId', ''))
mt_did = miclaw.get('deviceId', '')
print(f"AIVS token len={len(aivs_st)}  MiTalk ST len={len(mt_st)}  uid={mt_uid}")

def esc(s):
    return s.replace("\\", "\\\\").replace('"', '\\"')

def repl(name, val, text):
    pat = re.compile(r'#define\s+' + name + r'\s+"[^"]*"')
    if pat.search(text):
        return pat.sub('#define ' + name + '    "' + esc(val) + '"', text, count=1)
    return text

# xiaoai_creds.h
creds = "E:/ESP/esp-miply-1.85touch/esp_miplay-1.85c/components/xiaoai_voice/include/xiaoai_creds.h"
txt = open(creds, encoding='utf-8', newline='').read()
txt = repl('XIAOAI_AIVS_ACCESS_TOKEN', aivs_st, txt)
txt = repl('XIAOAI_AIVS_REFRESH_TOKEN', aivs_rt, txt)
txt = repl('XIAOAI_MICLAW_SERVICE_TOKEN', mt_st, txt)
txt = repl('XIAOAI_MICLAW_C_USER_ID', miclaw.get('cUserId', ''), txt)
txt = repl('XIAOAI_MICLAW_USER_ID', mt_uid, txt)
open(creds, 'w', encoding='utf-8', newline='\n').write(txt)
print("xiaoai_creds.h OK")

# xiaoai_a2a_creds.h
a2a = "E:/ESP/esp-miply-1.85touch/esp_miplay-1.85c/components/xiaoai_a2a/include/xiaoai_a2a_creds.h"
txt2 = open(a2a, encoding='utf-8', newline='').read()
txt2 = repl('XIAOAI_A2A_MIUIN', mt_uid, txt2)
txt2 = repl('XIAOAI_A2A_DEVICE_ID', mt_did, txt2)
txt2 = repl('XIAOAI_A2A_SERVICE_TOKEN', mt_st, txt2)
open(a2a, 'w', encoding='utf-8', newline='\n').write(txt2)
print("xiaoai_a2a_creds.h OK")

# 验证
for f in [creds, a2a]:
    t = open(f, encoding='utf-8').read()
    for m in re.finditer(r'#define\s+(\w+)\s+"([^"]*)"', t):
        name, val = m.group(1), m.group(2)
        if 'TOKEN' in name or 'MIUIN' in name or 'DEVICE' in name:
            print(f"  {name} = len({len(val)})")