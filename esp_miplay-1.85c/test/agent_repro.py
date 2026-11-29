"""
PC 端 agent-api 对话模拟器 — 直接调 miclaw agent-api，模拟音箱的「智能回答」链。
绕过音箱/固件，纯 PC 验证云端对 agent-api 的真实响应。

用途（静态排查）:
  1. 确认 agent-api 是否 401（token/额度）→ 若是，说明音箱智能回答失效=账号级
  2. 若 200，跑一轮真实对话，看能拿到什么回答
  3. 尝试 passToken 刷新 serviceToken → 验证刷新流程可行性（为固件自动刷新铺路）

用法:
  python test/agent_repro.py              # 用 .runtime/miclaw_auth.json 的 serviceToken 测
  python test/agent_repro.py --refresh    # 尝试用 xiaomi_session.json 的 passToken 刷新
"""
import sys, os, json, time, urllib.request, urllib.error, hashlib, hmac, base64
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

RUNTIME = r'E:\逆向工程\小米互通互联服务\02-工具脚本\.runtime'
AGENT_API = "https://api.miclaw.xiaomi.net/miclaw/pc/agent-api"
AGENT_BIZ = "xiaoai_pc"
AGENT_FEATURE = "common"
DEFAULT_AGENT = "febdfad6c119"   # deep-research-assistant（固定测试）

def load_runtime(name):
    p = os.path.join(RUNTIME, name)
    if not os.path.exists(p):
        print(f"[!] 缺 .runtime/{name}"); return None
    with open(p, encoding='utf-8') as f:
        return json.load(f)

def headers_for(st, cu):
    return {
        "Cookie": f"serviceToken={st}; cUserId={cu}",
        "User-Agent": "Hyperconnect/2.0.2.524",
        "Accept": "application/json, text/event-stream",
        "Content-Type": "application/json",
    }

def req(method, path, body=None, headers=None, timeout=15):
    url = AGENT_API + path
    data = json.dumps(body, ensure_ascii=False, separators=(",", ":")).encode() if body else None
    r = urllib.request.Request(url, data=data, method=method, headers=headers or {})
    try:
        resp = urllib.request.urlopen(r, timeout=timeout)
        raw = resp.read().decode('utf-8', errors='replace')
        return resp.status, raw
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode('utf-8', errors='replace')
    except urllib.error.URLError as e:
        return 0, f"URLError: {e}"

def test_agent(st, cu, question="你是谁", agent_id=None):
    """创建会话 → 发一条消息 → 轮询 events → 返回 agent 回答"""
    aid = agent_id or DEFAULT_AGENT
    qs = f"?bizId={AGENT_BIZ}&featureId={AGENT_FEATURE}"
    h = headers_for(st, cu)

    print(f"\n== agent-api 直测: agent={aid} ==")
    st1, raw = req("POST", f"/v2/sessions{qs}",
                   {"agent_id": aid, "mode": "default", "metadata": {"biz_id": "pc-repro"}}, h)
    print(f"create session → {st1}")
    if st1 != 200:
        print(f"  ✋ 失败，返回: {raw[:300]}")
        return False
    try:
        sess = json.loads(raw)
    except Exception as e:
        print(f"  解析失败({e}): {raw[:200]}"); return False
    sid = sess.get("id")
    print(f"  session id: {sid}")

    st2, raw2 = req("POST", f"/v2/sessions/{sid}/events{qs}",
                    {"type": "user.message", "content": question,
                     "metadata": {}}, h)
    print(f"send user.message → {st2}")
    if st2 != 200:
        print(f"  ✋ 失败: {raw2[:300]}"); return False

    # 轮询 events 直到 idle / 拿到 agent.message
    print("polling events ...")
    deadline = time.time() + 60
    answer = None
    while time.time() < deadline:
        st3, raw3 = req("GET", f"/v2/sessions/{sid}/events{qs}", headers=h, timeout=20)
        if st3 != 200:
            print(f"  poll fail {st3}: {raw3[:150]}"); break
        try:
            evs = json.loads(raw3)
        except Exception:
            time.sleep(2); continue
        msgs = evs if isinstance(evs, list) else evs.get("events", evs)
        for ev in (msgs or []):
            typ = ev.get("type", "")
            content = ev.get("content")
            if typ == "agent.message":
                if isinstance(content, dict):
                    answer = content.get("text") or content.get("output") or json.dumps(content, ensure_ascii=False)
                else:
                    answer = str(content)
                print(f"  ✓ agent.message: {str(answer)[:400]}")
            elif typ == "session.status":
                state = content.get("state") if isinstance(content, dict) else content
                print(f"  · status: {state}")
                if state == "idle":
                    print("  → 会话结束 (idle)")
                    st4, _ = req("DELETE", f"/v2/sessions/{sid}{qs}", headers=h)
                    print(f"  清理 session → {st4}")
                    return bool(answer)
        time.sleep(2)
    print("  轮询超时")
    return False

# ---------- 刷新流程（passToken → serviceToken） ----------

HMAC_SIG_LEN = 24

def gen_sig(ssecurity, path, body_str):
    """小米 auth 签名: HMAC-SHA1(ssecurity, path+sha1(body)) base64"""
    nonce = hashlib.md5(str(int(time.time()*1000)).encode()).hexdigest()
    n_a = hashlib.md5((nonce + ":" + ssecurity).encode()).digest()
    body_sha1 = hashlib.sha1(body_str.encode()).digest()
    sign_input = path.encode('ascii', 'ignore') + b'&' + body_sha1
    mac = hmac.new(n_a, sign_input, hashlib.sha1).digest()
    sig = mac[:HMAC_SIG_LEN]
    return base64.b64encode(sig).decode(), nonce

def refresh_service_token(pass_token, ssecurity, user_id):
    """调用 /service/login 换新的 serviceToken（小米 auth v2）"""
    body = {
        "user": user_id,
        "passToken": pass_token,
        "region": "",
        "fields": "userId,passToken,serviceToken,cUserId,ssecurity",
        "sid": "miclaw",
    }
    path = "/service/login"
    sig, nonce = gen_sig(ssecurity, path, json.dumps(body, separators=(",", ":")))
    url = "https://api.account.xiaomi.com/pass/v2" + path
    data = json.dumps(body, separators=(",", ":")).encode()
    r = urllib.request.Request(url, data=data, method="POST", headers={
        "Content-Type": "application/json",
        "User-Agent": "MiHome/9.0 (XiaoMi/MiHome; Hongmi)",
        "Cookie": f"userId={user_id}; passToken={pass_token}; nonce={nonce}; ssecurity={ssecurity}; aliyungu=true; locale=zh_CN",
        "Cookie2": "",
    })
    try:
        resp = urllib.request.urlopen(r, timeout=15)
        raw = resp.read().decode('utf-8', errors='replace')
        return resp.status, raw
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode('utf-8', errors='replace')
    except urllib.error.URLError as e:
        return 0, f"URLError: {e}"

def try_refresh():
    """从 xiaomi_session.json 拿用户级凭据，试刷新 miclaw serviceToken"""
    d = load_runtime("xiaomi_session.json")
    if not d: return False
    pt = d.get("pass_token")
    ssec = d.get("ssecurity")
    uid = d.get("user_id")
    print(f"\n== 尝试 passToken 刷新 miclaw serviceToken ==")
    print(f"  user_id={uid} passToken={str(pt)[:18]}... ssecurity={ssec}")
    if not (pt and ssec):
        print("  缺 pass_token/ssecurity，无法刷新"); return False
    st, raw = refresh_service_token(pt, ssec, str(uid))
    print(f"  service/login → {st}")
    if st == 200:
        try:
            j = json.loads(raw)
            data = j.get("data", {})
            d["tokens"] = d.get("tokens", {})
            d["tokens"]["miclaw"] = {
                "service_token": data.get("serviceToken", ""),
                "serviceToken": data.get("serviceToken", ""),
                "ssecurity": data.get("ssecurity", ssec),
                "cUserId": data.get("cUserId", d.get("c_user_id", "")),
                "refreshed_at": int(time.time()*1000),
            }
            with open(os.path.join(RUNTIME, "xiaomi_session.json"), "w", encoding="utf-8") as f:
                json.dump(d, f, ensure_ascii=False, indent=1)
            st_new = data.get("serviceToken", "")[:24]
            print(f"  ✓ 刷新成功! 新 serviceToken: {st_new}...")
            return True
        except Exception as e:
            print(f"  解析刷新响应失败: {e}\n  {raw[:300]}")
    else:
        print(f"  刷新失败: {raw[:300]}")
    return False

def main():
    try_refresh_flag = "--refresh" in sys.argv
    question = "你好，你是谁？"

    # 优先用刷新后的
    d = load_runtime("xiaomi_session.json")
    if d and not try_refresh_flag:
        st = d.get("tokens", {}).get("miclaw", {}).get("serviceToken") or \
             d.get("tokens", {}).get("miclaw", {}).get("service_token") or ""
        cu = d.get("tokens", {}).get("miclaw", {}).get("cUserId") or d.get("c_user_id", "")
        # 若仍旧的（前缀 kUtIE）则提示
        if st.startswith("kUtIE"):
            print("[hint] 当前 serviceToken 仍是 'kUtIE...' 旧值——建议 --refresh")
    else:
        st, cu = "", ""

    if try_refresh_flag:
        ok = try_refresh()
        print(f"refresh result: {'OK' if ok else 'FAIL'}")
        return 0

    if not st:
        # 回退 miclaw_auth.json
        m = load_runtime("miclaw_auth.json")
        if m:
            st = m.get("serviceToken") or ""
            cu = m.get("cUserId") or ""
        else:
            print("[!] 无有效凭据，先 --refresh"); return 1

    print(f"\n用 serviceToken: {st[:24]}... (len={len(st)})")
    test_agent(st, cu, question)

if __name__ == '__main__':
    main()