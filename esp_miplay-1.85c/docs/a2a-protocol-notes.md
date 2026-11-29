# A2A / MiTalk 协议移植注记（从 HyperConnect 2.0.3.566 app.asar 逆向 + mitalk_ws 实弹）

> 来源：`C:\Program Files\MI\HyperConnect\2.0.3.566\resources\app.asar`
> 主进程 bundle：`dist-electron/main.js`（6.9MB，webpack，无 sourcemap，模块注释保留源路径 `packages/a2a-gateway/src/**`）
> 提取文件：`%TEMP%/hc_extract/a2a_mods/*.ts`（32 个模块）

## 1. 任务类型映射（serializer.ts）
```
协议版本 zf = "2.0"
"message/stream" → "send"     // 设备间普通消息（调手机音量=这类）
"discuss/stream" → "discuss"  // 群聊
"event/broadcast" → "event"   // 事件广播
```

## 2. A2A 信封（a2aProtocol.ts）
```
外层(PC 称 deviceExtra, 为 JSON string) {
  "linkType": "a2a-task",     // 全部 A2A 消息以此为 tag
  "envelope": { method, id, ... },   // protocol 头
  "mid":  "<cid>-<seqId>",     // 消息 id
  "toDevices": [<targetDeviceId>],
  "fromDevice": <本机 deviceId>   // 缺省从 fromDeviceId 补
}
```
- `encode()`: serializeMessage → JSON.parse → getLocalDeviceId() → assignMidForEnvelope()
- `assignMidForEnvelope()`: method==="ssedata" 时从 result.taskId 派生 `{cid}-sse-{taskId}-{seq}`；否则 `midGen.next()`
- `decode()`: 解析 deviceExtra.envelope → parseMessage() → msg.kind
- 去重: per-peer {cid, seqId, recent[]} + 内容哈希 processedMsgIds + method-dedup key
- 路由: `kind` → kindHandlers；`rpc/call`|`rpc/synccall` → method → rpcCallHandlers

## 3. mid 生成（midGenerator.ts）
```
mid = "<cid>-<seqId>"
cid = 6 位随机 base62（字符表 mFe; 上限 2^64-1）
seqId 单调自增(1 起); persist 到 mid-cid.json; seqId>2^64-1 换 cid
SseSeqGenerator: taskId → sse{seq}（key=e.g. taskId）; 非法 key regex /^[A-Za-z0-9_\-:./]{1,256}$/
```

## 4. deviceId 格式（miTalkSdkLoader.ts）
```
CAt = /^(?:v\d+:\d+:[^\s]+|pc_[a-f0-9]{32})$/i
  → v<ver>:<type>:<id>（如手机 v1:0:ud:C3qZ322btwiFBcFm, D218B830）
    或 pc_<32hex>（如超 pc_5b44...）
保留字段(vAt) = {from, suid, to}
设备类型(d6t, api/mitalk.ts) = ["phone","pad","iot","pc","mac","tv","speaker","car","unknown"]
```

## 5. 发送核心（a2aTransport.ts + miTalkTransport.ts + send_message 组帧）
`a2aTransport.send(message)`:
```
encoder.encode(message) → {linkType:"a2a-task", ...envelope, toDevices:[targetDeviceId]}
sendDeviceExtra({targetDeviceId, deviceExtra, attachments}, channel)
selectLegs(channel): "mitalk"(默认,只要 mitalk); "continuity"(仅 reachable);
   auto: continuity reachable ? [mitalk,continuity] : [mitalk]  → 双腿并行, 10s 超时
```
`miTalkTransport.send(e)`:
```
opi(e) 校验 → OS() 确保 connected+loggedIn
jAt(targetDeviceId, {attachments}, deviceExtra)  // 组帧+发
```
**组帧全貌（jAt / send_message）**（★核心可移植帧）：
```js
u = {
  from: mid,                               // 登录后 miTalk UID（同一账号下从/to 都是 mid）
  to: mid,
  msg_type: eTt.Text,                      // Text 消息
  msg_body: n,                             // payload.text（如"调手机音量到30%"）
  msg_ext: {
    message_config: {
      from_device_id: $f(),                // 本机 deviceId
      to_device_id_list: [targetDeviceId], // 目标 deviceId
      device_extra: JSON.stringify(o),     // = {linkType:"a2a-task", ...envelope, toDevices}
    }
  },
  cid: Date.now(),
  resend: false
}
await fhi(u)   // 真实写进长连
```
- `OS()`: `zt.connected && zt.loggedIn` 否则 `qu.attemptReconnect()`
- `$f()` = 本机 deviceId（SDK 登录后给）
- `fhi(u)` = 把 u 经长连发出（见回执）

### 5b. 回执协议（fhi / send_message_internal）
```
发帧: chatSendMsg(msgObj) → 服务端回应 chatSendMsgRsp（事件名 "chatSendMsgRsp"）
匹配: 期待 netSeq === 回执 msgBody.netSeq（不匹配则忽略）
判定: retCode? / msgBody.ret? / code? / busi_code? === 0|undefined → 成功
错误: 20s 超时 → "消息发送超时，请检查网络连接或稍后重试"
```
- `loginWithXiaomiAccount(ZEe)`: 需 `connected && loggedIn && mid`；登录流程拿 mid

## 6. 入站（miTalkTransport.registerMiTalkListener）
```
入站消息(mitalk leg): 需 e.linkType==="a2a-task"
转发格式:
  { fromDeviceId: e.fromDeviceId||e.deviceId,
    transportChannel: "mitalk",
    deviceExtra: e.messageConfig?.deviceExtra,
    toDeviceIds: e.messageConfig?.toDeviceIdList }
```

## 7. 双通道说明
- **mitalk 腿**：log-inWithXiaomiAccount(mid) + 长连（SDK 原生, .js 面只传帧）。
- **continuity 腿**：PC ContinuityApp 直连手机 assistantA2a（transportChannel=continuity），
  具备 `continuityIdentityProof`（身份校验：dual-channel-fingerprint 等）。
- **PC 行为(logs/main.log)**：MiTalkIM.G组 a2a-task → MiTalkTransport 转发 raw callbacks →
  A2ATransport dispatchInbound → A2AProtocol handleInbound → A2AGateway(artifact-update) 。

## 8. 未决点 / P0 探活结论（2026-11-03 实测终判）
- **端点/握手 = 原生黑盒，无文本面**：
  - Electron main.js 只有帧，无 wss/端点串。
  - hyperConnect.exe(204MB) 扫 `wss|mitalk|chatsdk|imapi|miliao|comet|longlink|longconnection` →
    零 A2A 相关命中（仅噪音：enclave.ua5v.com 为第三方库、comet=血糖仪样本）。
  - ContinuityApp 数据区/relocation-cache/logs 全仓无 wss/mqtt/tcp 端点。
  → **长连端点/services 由原生 SDK 动态下发**（登录响应携带），非硬编码——独立客户端必须
    先过「从登录响应抓动态端点」这道闸。
- **a2a-notification.log 已证 inbound identity**:
  `transportChannel:continuity, fromDeviceId:D218B830, normalized:v1:0:ud:C3qZ322btwiFBcFm`
- **域名候选 P0 命中（2026-11-03）**:
  - relocation-cache.json hostList 含 `https://imapi.hyperos.xiaomi.com` ← 全仓唯一 IM 域候选
     （mitalk/imapi/miliao 域名 grep 仅此一个 IM 专属域；HyperChat/MiTalk 长连最可能在这）。
  - 其余 2377 hostList 均为云服务（micloud/gallery/note/find 等，非 IM）。
  - **实连探测（2026-11-03）**：
    - `imapi.hyperos.xiaomi.com` → IP 220.181.52.214(腾讯网段, TLS1.2)，
      根·/chatsdk·/v1/ws·/ws 全部回 **JSON 404 + CORS 头**（= **IM API 网关**，非静态/文件服务）。
    - 对照 noteapi.micloud → text/html 404 模板（云 API 形态，不同）。
    - 结论：imapi = IM API 网关但**无明文长连路径**（长连是 HTTP-upgrade WS/自定义协议，
      端点在动态路由 `/xxx?token=`，需真实 SDK 登录流抓取）。
  - **终判：动态端点闸** —— 独立客户端要过「从登录流抓动态端点+握手」这道闸，
    静态逆向已到边界，必须抓真实建连。
- **高杠杆下一跳**：抓真实 A2A 建连（PC 已连手机，用包捕获/自省观察登录/topic/握手），
  抠出动态端点 + 握手序列，再决定独立客户端可行性。

## 9. ★实弹验证（2026-11-03 完成）——端点/登录/sendMsg 三关全通

**来源**：`E:\逆向工程\08-porting\lib\mitalk_ws.py`（逆向自官方 `resources/libs/miTalkSdk.min.js`）。

### 端点
```
wss://milink-claw.s.migames.com   ← 真实长连端点（不是 imapi！）
appid:21029  qua:"v0.0.11-web-im.js"
```

### 登录链（用 auth serviceToken，见 .runtime/miclaw_auth.json）
```
milink.fastlogin.websocket  {serviceToken,suid:"",onoff:true,passportLogin:true}
  → code=100（允许继续，busi=0）
mitalksdk.account.missologin  {mid, miServiceToken, sid:"miclaw"}
  → code=0 ✅ 返回 {ret:0, uuid, serviceToken:"_S001_…", securityKey, passToken:"_P001_…",
                   loginStatus:0, hasInnerAvatar:true, hasInnerNickname:true}
→ uuid=109500（会话 uuid），账号 miuin=2287884510
```

### sendMsg 必过帧（对齐 pull_phone_command._send_env，code=0 ✅）
```
req = {appid:21029, service:"mitalksdk.chat.sendMsg", miuin:<账号miuin>, seq,
  upstream:{qua:"v0.0.11-web-im.js",
            device_info:"uniquedeviceid=<本机id>&supportpushack=true", extra:"", flag:0},
  body:{ from:<账号miuin>, to:<账号miuin>, cid:ms,
    msg_type:1, msg_body:<指令文本>,
    msg_ext:{message_config:{
        from_device_id:<本机deviceId>, to_device_id_list:[<目标>],
        device_extra: json.dumps({   ← ★A2A 信封（必需）
            linkType:"a2a-task", envelope, mid:"cid-…",
            fromDevice:<本机>, toDevices:[<目标>]})}},
    msg_status:0, recaller:0, refMsg:null,
    from_suid:<本机>, to_suid:""}}        ← ★from_suid/to_suid 必需(空 to_suid 合法)
```
**关键：至少要加 device_extra(A2A 信封) + from_suid/to_suid + msg_status/recaller/refMsg**，
否则服务端回 `222 invalid user`。完整帧后 `code=0` 成功。

### 逆向🟰实弹闭环
`_send_env` 的 `device_extra.envelope.method = "message/stream"`（=serializer 的 "send"），
与我从 HyperConnect `jAt`/serializer 逆向**完全一致** → JS 面与 Python 面互验。

### 目标 deviceId
- 账号级：K80U `v1:0:ud:C3qZ322btwiFBcFm`（phone_a2a）／`v1:4:pc_5b44…`（PC）。
- 短码 D218B830；可直接发给完整 A2A ID。

**结论（段2 P0-P3 可行性）**：端点+登录+sendMsg 三关全通 → 音箱独立 A2A 客户端**物�上可行**，
可进入移植工程（帧就别再造，直接搬 mitalk_ws/_send_env 语义入固件）。
```