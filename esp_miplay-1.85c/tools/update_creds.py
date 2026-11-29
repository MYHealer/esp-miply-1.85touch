# -*- coding: utf-8 -*-
"""
update_creds.py — 自动把最新有效 token 注入固件凭据头。

「自动刷新 token」移植（自 E:\\逆向工程\\小米互通互联服务\\02-工具脚本\\refresh_miclaw_token.py）：
  1. 读取 .runtime/miclaw_auth.json 的最新 serviceToken（由 refresh_miclaw_token.py / mi_auth 持续刷新）
  2. 生成/更新 components/xiaoai_voice/include/xiaoai_creds.h 里的
     XIAOAI_MICLAW_SERVICE_TOKEN / cUserId / userId

用途：每次 build 前跑一次，保证烧进固件的 agent-api token 永远新鲜，不再 401。

用法：
  python tools/update_creds.py            # 默认路径
  python tools/update_creds.py --rt "E:\\...\\.runtime"
"""
from __future__ import annotations
import argparse, json, os, sys, re
sys.stdout.reconfigure(encoding="utf-8", errors="replace")

DEFAULT_RT = r"E:\逆向工程\小米互通互联服务\02-工具脚本\.runtime"
DEFAULT_HEADER = os.path.join(
    r"E:\ESP\esp-miply-1.85touch\esp_miplay-1.85c",
    "components", "xiaoai_voice", "include", "xiaoai_creds.h")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rt", default=DEFAULT_RT)
    ap.add_argument("--header", default=DEFAULT_HEADER)
    a = ap.parse_args()

    auth_path = os.path.join(a.rt, "miclaw_auth.json")
    if not os.path.exists(auth_path):
        print(f"[creds] ✗ 缺 {auth_path}")
        return 1
    auth = json.load(open(auth_path, encoding="utf-8"))
    st = auth.get("serviceToken") or ""
    cu = auth.get("cUserId") or ""
    uid = str(auth.get("userId") or "")
    if not st:
        print("[creds] ✗ miclaw_auth.json 缺 serviceToken")
        return 1

    # 读现有头
    hdr_path = a.header
    if not os.path.exists(hdr_path):
        print(f"[creds] ✗ 缺 {hdr_path}")
        return 1
    src = open(hdr_path, encoding="utf-8").read()

    # 替换四个宏（保留原格式）——用参数传递避免作用域陷阱
    def repl(name, val, text):
        pat = re.compile(r'#define\s+' + name + r'\s+"[^"]*"')
        if not pat.search(text):
            print(f"[creds] ✗ 未找到 {name}")
            return None
        return pat.sub(f'#define {name}    "{val}"', text)

    src = repl("XIAOAI_MICLAW_SERVICE_TOKEN", st, src)
    if src is None: return 1
    src = repl("XIAOAI_MICLAW_C_USER_ID", cu, src)
    if src is None: return 1
    src = repl("XIAOAI_MICLAW_USER_ID", uid, src)
    if src is None: return 1

    open(hdr_path, "w", encoding="utf-8").write(src)
    refresh = auth.get("refreshAt")
    print(f"[creds] ✓ 已注入 agent-api token")
    print(f"  serviceToken: len={len(st)} …{st[-8:]}")
    print(f"  cUserId: {cu}")
    print(f"  userId: {uid}")
    if refresh:
        import time
        print(f"  refreshAt: {refresh} ({time.strftime('%m-%d %H:%M', time.localtime(refresh))})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())