# 给现有音箱接入超级小爱 2.0 语音能力 —— 移植规格书

> **范围（用户确认）**：本项目不做独立的语音助手，而是**给 ESP32-S3-Touch-LCD-1.85C 小米音箱
> （esp_miplay-1.85c）加入超级小爱 2.0 的语音能力**——离线唤醒 + 云 ASR/TTS + 云端对话，
> 作为现有播放音箱能力的一个语音附件。
>
> 本文档把逆向资料库 `E:\逆向工程\小米互通互联服务` 里已逆向的 **AIVS 云语音协议**框定为
> **现成资产**，聚焦「怎么接进现有音箱」。原始逆向证据一律指向资料库原文，不重复搬运全文。
>
> **硬件结论先行**：<!-- - 已由用户提供的官方 demo 固件证实：板载 **PDM 数字麦克风**（GPIO2/15/39）。 -->
> **板载 PDM 数字麦克风** 已被官方 demo 固件证实（GPIO2=MIC_WS / GPIO15=MIC_SCK / GPIO39=MIC_SD），
> ASR 上行可真实采集，无需外接硬件。详见 §4。

---

## 目录

1. [目标与边界](#1-目标与边界)
2. [逆向资产盘点（现成，不重做）](#2-逆向资产盘点现成不重做)
3. [总体架构：接进现有音箱](#3-总体架构接进现有音箱)
4. [硬件：板载 PDM 麦克风（已证实）](#4-硬件板载-pdm-麦克风已证实)
5. [云语音协议（AIVS）接线图](#5-云语音协议aivs接线图)
6. [鉴权](#6-鉴权)
7. [ESP32 侧实现要点](#7-esp32-侧实现要点)
8. [分阶段路线图](#8-分阶段路线图)
9. [风险与待确认项](#9-风险与待确认项)
10. [证据索引](#10-证据索引)

---

## 1. 目标与边界

**目标**：在现有 `esp_miplay-1.85c` 音箱固件上，加入「超级小爱 2.0」语音对话能力：

```
你说话 ─► PDM 麦 ─► [ESP-SR 唤醒/降噪] ─► 云 ASR (AIVS) ─► 文本
                                                      │
                      音箱喇叭 ◄─ I2S ─ [云TTS URL/PCM] ◄─ 云端对话/技能
```

用户可用的典型场景：
- 喊唤醒词 → 问天气/算数/放歌（放歌仍走已打通的 MiPlay/DLNA，或由对话返回播放指令）
- 音箱主动播报：云 TTS 合成 → 现有 I2S 功放出声

**明确不做（一期）**：
- 不做独立语音助手 App / 不做手机端
- 不替换现有 MiPlay / DLNA / airkan 协议与 UI —— 语音只是**并列的第三条输入通道**
- 不做本地离线大模型对话（ESP-SR 只做唤醒/命令词，对话走云）

---

## 2. 逆向资产盘点（现成，不重做）

### 2.1 可转债表

| 资产 | 现状 | 我们能直接拿到的 |
|---|---|---|
| **AIVS 云语音协议** | ✅ 线格式全钉死 | WSS 端点、事件 JSON、上下行帧结构、可复制样例（§5） |
| **ASR API** | ✅ 已还原 | `SpeechRecognizer.Recognize` + 二进制帧 + `RecognizeStreamFinished` |
| **TTS API** | ✅ 已还原 | `SpeechSynthesizer.{Synthesize,Speak,StreamSynthesize}`，音频三形态 |
| **鉴权** | ✅ 已还原 | `TP-TOKEN-V1` / `DS-SIGNATURE-V1`（HMAC-SHA256 固定拼串） |
| **现成脚本** | ⚠️ 半成品 | `aivs_wss_tts.py`（AO-TOKEN 实测 101）、`_tts_fns.py`（音色清单） |
| **官方 demo 引脚** | ✅ 已证实 | PDM 麦 GPIO2/15/39（用户提供的 demo 固件） |

### 2.2 权威资料索引（逆向资料库原文）

| 主题 | 文件 |
|---|---|
| 云语音总表（七样本结论 + ESP32 推荐栈） | `01-协议规格/…01-协议规格/` → `03-实测证据/findings-2026-10-05-asr-tts-api-master.md` |
| AIVS 线格式（事件 JSON 样例 / 鉴权签名 / 传输） | `03-实测证据/findings-2026-10-05-aivs-tts-asr-wire.md` |
| 全量 API（超级小爱 31 dex 全量） | `03-实测证据/findings-2026-10-05-xiaoai-asr-tts-api.md` |
| 设备互联 AIDL + RCSP（可移植 ASR 契约） | `03-实测证据/findings-2026-10-05-interconnect-asr-tts.md` |
| PC 语音面（AivsAdapter.dll） | `03-实测证据/findings-2026-10-05-hyperconnect-pc-speech.md` |
| 现成脚本 | `02-工具脚本/aivs_wss_tts.py`、`_tts_fns.py`、`probe_tts_surface.py` |
| 实测证据 | `03-实测证据/aivs-wss-tts.json`、`aivs_tts_audio.bin`、`aivs_tts_gzip.mp3` |

> 上述证据在 `E:\逆向工程\小米互通互联服务\`，本规格书只引用、不替代。后文给出**已提炼的接线图**。

---

## 3. 总体架构：接进现有音箱

### 3.1 三通道并列（不替换现有）

```
现有（已通）                   新增（本期）
┌─────────────┐   ┌─────────────┐   ┌──────────────────────┐
│ MiPlay 投屏  │   │ DLNA 投屏    │   │ 超级小爱语音（新）      │
│ miplay.c    │   │ custom_dlna │   │ xiaoai_voice 组件      │
│ 反控/airkan  │   │ SOAP/GENA   │   │ 唤醒→ASR→对话→TTS       │
└──────┬──────┘   └──────┬──────┘   └──────────┬───────────┘
       │                 │                     │
       ▼                 ▼                     ▼
   ┌─────────────────────────────────────────────────┐
   │              现有 GMF 音频管线                      │
   │        (io_http → aud_dec → aud_alc → io_i2s)    │
   │         └─ 新增：io_ws_talk / 直接 I2S 写          │
   └─────────────────────────────────────────────────┘
```

### 3.2 语音数据流（详细）

```
【上行 ASR】
PDM 麦 (GPIO2/15/39)
   └► ESP-SR AFE (降噪+回声消除，可选)          [本地]
        └► WakeNet 唤醒词 (ESP-SR)             [本地]
             └► (唤醒后) I2S PDM RX → PCM_16
                  └► WSS 二进制帧上行 (Recognize)  [云/新]
                       └► SpeechRecognizer.RecognizeResult (文本)

【下行对话】
文本 → 云对话 (agent-api 文本通道，可选)         [云/已有]
     └► 文本回包
【下行 TTS】
文本 → SpeechSynthesizer.Synthesize (audio_type=url)  [云/新]
     └► Speak.url → HTTP GET (file.xiaomixiaoai.com)
          └► 现有 I2S 功放播放 (复用 GMF 或直写)         [本地/已通]
```

### 3.3 组件放置

建议新增一个组件 `components/xiaoai_voice/`，**独立与现有代码解耦**：

```
components/xiaoai_voice/
├── include/xiaoai_voice.h        # 上层接口：start/stop、事件回调、TTS 播放
├── xiaoai_aivs.c                 # AIVS WSS 客户端（连/鉴权/事件/收音频）
├── xiaoai_auth.c                # TP-TOKEN / DS-SIGNATURE 鉴权（mbedTLS HMAC-SHA256）
├── xiaoai_mic.c                 # PDM RX 采集（esp_codec_dev 的 PDM RX 路径，或 I2S 直驱）
├── xiaoai_pipeline.c            # ASR 上行 PCM 推送 + TTS 音频投到现有 I2S
├── xiaoai_queue.c               # 事件/指令队列（夸大 现有 lvgl_port 的 UI 线程）
└── CMakeLists.txt
```

对接点（现有代码只加少量钩子，不串扰）：
- main：`dlna.c` 主循环里起 `xiaoai_voice` 任务（类似启动 miplay/dlna）
- 音频输出：TTS 音频（MP3/OPUS/PCM）复用 **现有 I2S 输出**；可先直写 `i2s_channel_write`
  （现有 miplay 就是绕过 codec_dev 直写，见 README §7「GMF 音频管线」），需要 MP3 解码则已有 `aud_dec` 可用
- UI：LVGL 上加「语音」状态角标/待命界面（可选，二期）

> 设计意图：**延用现有「绕过 esp_codec_dev 直写 I2S」的既定做法**（README §7「GMF 音频管线」已证明可行），
> 语音播报走同一输出不引入第二套 D/A。

---

## 4. 硬件：板载 PDM 麦克风（已证实）

### 4.1 官方 demo 固件铁证

用户提供的 `ESP32-S3-Touch-LCD-1.85C-Demo.zip`（官方 demo），
ESP-IDF 工程的 `main/MIC_Driver/MIC_Speech.h` 直接给出 PDM 麦驱动定义：

```c
#define MIC_SDA_PIN    GPIO_NUM_15   // bclk / SCK
#define MIC_WSPIN     GPIO_NUM_2     // ws  / WS
#define MIC_DIN_PIN    GPIO_NUM_39   // din / SD
```

对应 Waveshare wiki 的板载麦克风三线：**MIC_SCK=GPIO15、MIC_WS=GPIO2、MIC_SD=GPIO39**。

官方 demo 行为（`main/main.c` + `MIC_Speech.c`）：
- `MIC_Speech_init()` 用 **ESP-SR**（AFE + WakeNet）做唤醒词 + 命令词识别
- `afe_config` 里 `mic_num=1`（单麦配置）

> 这既证实**硬件存在**，也证实**官方就是用 PDM + ESP-SR 在这块板上做语音**——我们的移植不必另想输入方案。

### 4.2 当前固件对这三个 GPIO 的占用

已核对：**GPIO2 / GPIO15 / GPIO39 在当前固件里全部空闲**（无任何引用/占用），可直接使用。

### 4.3 ESP32-S3 PDM RX 支持

- ESP32-S3 原生支持 I2S PDM RX（`i2s_channel_init_pdm_rx_mode`）
- 附带现成路径：`esp_codec_dev` 的 `audio_codec_data_i2s.c` 里已有
  `i2s_channel_reconfig_pdm_rx_*` 完整调用（组件内已存在，可直接复用）
- 取数后即得 **PCM_16 / 16kHz / mono** —— 正是 AIVS ASR 上行默认格式（`format` 用 `PCM_16` 免 OPUS 编码）

---

## 5. 云语音协议（AIVS）接线图

> 以下已从资料库线格式文档提炼为可直接照做的接线。原始 JSON 可复制样例在
> `…/03-实测证据/findings-2026-10-05-aivs-tts-asr-wire.md` §5。

### 5.1 唯一 WSS 端点

**ASR 与 TTS 共用同一条** longaccess WS，不需要第二连接：

| 环境 | URL |
|---|---|
| **生产** | `wss://speech.xiaomixiaoai.com/speech/v1.0/longaccess` |

欧盟/台湾/新加坡等区域另有 `{eu,ru,in,sgp}-speech.ai.xiaomi.com`；本期只做生产中国大陆。

### 5.2 握手头

```
Authorization: TP-TOKEN-V1 app_id:{app_id},access_token:{token}
supportCompress: <onetrack>
User-Agent: <connection.user_agent>
Heartbeat-Client: <ping_interval 默认 90>
Client-Connection-Id: <randomRequestId>
```

> **注意**：`aivs_wss_tts.py` 旧头是 `AO-TOKEN-V1 dev_app_id:...`（当时实测 101）；
> 规格 §1.3 标注的现行值域 `TP-TOKEN-V1` / `DS-SIGNATURE-V1` 是重签后的形态，
> 落地以**再抓一次包校准**为准（见 §6.3 风险）。

### 5.3 ASR 上行（识别）

```
① 发 Event: SpeechRecognizer.Recognize
   payload.asr = { vad:true, lang:"zh-CN", partial_result:true,
                   format:{codec:"PCM_16"|"OPUS",bits:16,rate:16000,channel:1} }
② 上行 WS 二进制帧 = 音频
   - PCM_16：原样 16-bit LE（最简，免编码）
   - OPUS：需客户端编码（二期待）
③ 发 Event: SpeechRecognizer.RecognizeStreamFinished  (EOF 门闩)
④ 收 Instruction: SpeechRecognizer.RecognizeResult
   { is_final, results:[{text, confidence, ...}] }
```

### 5.4 TTS 下行（合成）

**推荐 url 模式（ESP32 最省事）**：

```
① 发 Event: SpeechSynthesizer.Synthesize
   payload = { text:"…", tts:{ lang:"zh-CN", speaker:"Female",
                               codec:"MP3", audio_type:"url" } }
② 收 Instruction: SpeechSynthesizer.Speak
   { text, url:"https://file.xiaomixiaoai.com/…" }
③ HTTP GET url → MP3 → 现有 I2S 播放
```

> 备选 stream 模式：`Speak` 无 `url` 时音频同 WS 二进制帧下行（默认 OPUS 16k）。
> 两者数据路径 ESP32 都可行：stream 需在 WS 上收音频，url 只需 HTTP GET。**一期推 url**。

### 5.5 关键 JSON 模板（照抄即可）

**TTS（SpeechSynthesizer.Synthesize）**：
```json
{
  "header": {"namespace":"SpeechSynthesizer","name":"Synthesize","id":"req-0002"},
  "payload": {
    "text": "你好小爱",
    "tts": {"lang":"zh-CN","speaker":"Female","codec":"MP3","audio_type":"url"}
  }
}
```

**ASR 开始 + 结束**：
```json
{"header":{"namespace":"SpeechRecognizer","name":"Recognize","id":"req-0010"},
 "payload":{"asr":{"vad":true,"lang":"zh-CN","partial_result":true,
   "format":{"codec":"OPUS","bits":16,"rate":16000,"channel":1}}}}
```
> （示例用 OPUS；若免编码用 `"PCM_16"` 需要与 XML 里的 `bits` 字段配合，详见 §7.2）

```json
{"header":{"namespace":"SpeechRecognizer","name":"RecognizeStreamFinished","id":"req-0011"},
 "payload":{}}
```

---

## 6. 鉴权

### 6.1 两套方案（MCU 友好优先）

| 方案 | 机制 | MCU 友好度 | 前置 |
|---|---|---|---|
| **A. `DS-SIGNATURE-V1`**（推荐） | `signature = base64(HMAC-SHA256(secret, StringToSign))` | ★★★★★ 只需 HMAC-SHA256 | 需 `client_id + key_id + sign_secret` |
| **B. `TP-TOKEN-V1`** | `Authorization: TP-TOKEN-V1 app_id:…,access_token:…` | ★★★☆ 需先换 device token | 需 app_id + 一次 `thirdparty/auth/token` POST |

`StringToSign`（A 方案）：
```
GET\n{path}\n{query}\n{X-Xiaomi-Date}\n{host}\n\n\n
```
附带 `X-Xiaomi-Date: {RFC1123 GMT}`。

### 6.2 推荐策略（一期）

按逆向规格 §7 的建议排序：
1. **先抠现成脚本里已有 token 链路**：`aivs_wss_tts.py` 已用 `AO-TOKEN-V1`（dev_app_id=2882303761517233197）实测 101。
   → **ERA 一期先复用这条**，把 WSS 头改成现行形态，最小改动跑通。
2. 跑通后视服务器是否接受，再全面评估 A/B 方案、甚至 `anonymous` 匿名 token。

### 6.3 关键风险：头格式漂移

逆向记录里同时存在 `AO-TOKEN-V1 dev_app_id:`（脚本实测）与 `TP-TOKEN-V1`（规格标注）——说明**服务器侧的头格式可能随时间变化**。
一期落地点必须先**现场抓包校准**当前真实可用的 `Authorization` 形态，不能盲抄任一版本。

---

## 7. ESP32 侧实现要点

### 7.1 网络与 TLS

- 现有固件已带 **mbedTLS / esp_tls**，且 `sdkconfig.defaults` 已有 `CONFIG_ESP_TLS_INSECURE=y`（开发期可跳过证书校验）。
  → WSS 不需要新引大块依赖。
- 需要 **WebSocket 客户端**：IDF 自带 `esp_websocket_client`（idf 组件，managed 组件里暂无，需加依赖）；TTS 的 URL 模式只需普通 HTTP GET（现有 HTTP 栈可复用）。
- 二期若 ASR 需 OPUS 编码：IDF 有 `esp_opus`/`libopus` 组件，或先以 `PCM_16` 免编码（推荐）。

### 7.2 PCM_16 免编码细节

AIVS `AudioFormat` 键：`codec, bits, rate, channel, opus_frame_size` 等。
推荐一期用 `codec:"PCM_16"` 上行原始 16-bit LE，**不做 OPUS 编码** → 省掉一块编码负担，直连 PDM RX 输出。
（若服务器实际只认 OPUS，才退而引 opus 组件。）

### 7.3 I2S 输出复用

- TTS 音频走 **现有 I2S（GPIO38/48/47，PCM5101 DAC）** 播放。
- 参考已验证做法：miplay 当前绕过 codec_dev 直接 `i2s_channel_write`（README §7「GMF 音频管线」）。
  → 语音播报可**沿用直写**；若需 MP3 解码，现有 GMF `aud_dec` 可直接用于语音（或先只放 MP3 由现成 decoder 解）。
- 配置注意：现在 `CONFIG_GMF_IO_INIT_CODEC_DEV_RX=n` 且 `INIT_ENCODER=n`，意味着 **I2S RX（麦克风侧）目前未被 GMF 占用** → PDM RX 通道可独立启用，不冲突。

### 7.4 大块外设占用复核

| 资源 | 现状 | 语音需占用 | 冲突？ |
|---|---|---|---|
| I2S0 TX | miplay 播放用 | TTS 播报用 | 串行调度，不并发 |
| I2S0 RX / PDM RX | 空闲 | ASR 采集用 | **无冲突，可新开 RX 通道** |
| GPIO2/15/39 | 空闲 | PDM 麦 | 无冲突 |
| WiFi | MiPlay/DLNA 用 | 云端 ASR/TTS 用 | 共享，需注意并发流控 |

### 7.5 时序与调度

- 建议 PDM 采集 + WSS 收/发各占一个任务；I2S 输出与现有系统并发由现有 `lvgl_port` UI 线程消化。
- 注意 latency：唤醒→ASR→（云端返回）→TTS 首字节，目标 < 1.5s（阿里/百度水平），
  关键在 Android 式「半边 PS RAM 缓冲 + 边收边播」（TTS url 模式天然可分块播放）。
- 参照现有双核分工：音频管线在 Core1、网络+UI 在 Core0（README §6.3），语音任务加入其中一侧。

---

## 8. 分阶段路线图

> 一期目标 = **最小可用闭环**：TTS 播报能出声；二期 = ASR 上行使「对话」成闭环。

### 阶段概览

| 阶段 | 内容 | 出口（Done 判据） | 依赖 |
|---|---|---|---|
| **P0 准备** | 抓包校准鉴权头；把 `aivs_wss_tts.py` 复位为现行 TP/DS 形态跑通一次 | 脚本在 PC 上拿到 TTS `url` | 逆向资料库脚本 |
| **P1 TTS 出声** | ESP32 建 `xiaoai_voice` 组件：连 WSS → Synthesize → Speak.url → HTTP GET → I2S 播放 | 音箱能播一段「你好小爱」TTS | P0 + I2S 复用 |
| **P2 ASR 上行** | PDM RX 采集 PCM_16 → WS 上行 → 拿回文本（先在串口打 text） | 对着麦说「你好」，日志出现识别文本 | P1 + 麦驱动/PDM RX |
| **P3 对话闭环** | ASR 文本 → 云对话（agent-api 文本通道，已有）→ 回文本 → TTS 出声 | 「唤醒词→问天气→播报」全通 | P2 + 文本对话接入 |
| **P4 打磨** | 唤醒词、LED/UI 状态、低功耗、错误重试、并发流控 | 稳定可日常用 | P3 |

### 推荐切入点（一期最小）

**P1 起点最划算**：不碰麦克风和编码，只需「WSS + HTTP + 现有 I2S」，复杂度最低、可当场听到声音，
也为 P2/P3 铺好 AIVS 链路。

---

## 9. 风险与待确认项

| # | 风险/悬案 | 影响 | 缓解 |
|---|---|---|---|
| 1 | **Authorization 头格式漂移**（AO vs TP/DS） | WSS 连不上 | **先抓包校准**（§6.3） |
| 2 | **云端 ASR 是否限 PCM_16** | 一期得引 opus | 先试 PCM_16；不行才上 opus 组件 |
| 3 | **TTS 版权/声纹**：音色名如「雷军/鞠婧祎」 | 合规 | 只用官方允许的常规音色（Female/Male） |
| 4 | **账号鉴权信息从哪来** | 鉴权前置 | 复用已逆 mi 认证 + `aivs_wss_tts.py` token 链路 |
| 5 | **令牌/账号米云合规**（本项目现以个人学习为主） | 账号责任 | 遵守免责声明，仅限本人设备与账号 |
| 6 | **唤醒词误触发/音效** | 体验 | ESP-SR WakeNet 现成，demo 已验证 |
| 7 | **PDM RX 与现有 Wi-Fi/播放并发掉链** | 掉线 | 阶段启用，压测并发 |
| 8 | **手机控制中心投屏 vs 语音抢资源** | UI 混乱 | 与 MiPlay/DLNA 状态机互斥路由（播放态不抢唤醒） |

---

## 10. 证据索引

| 素材 | 位置 |
|---|---|
| 官方 demo 固件（铁证 PDM 麦） | 用户提供 `E:\Downloads\ESP32-S3-Touch-LCD-1.85C-Demo.zip` （解包见 `ESP-IDF/ESP32-S3-Touch-LCD-1.85C-Test/main/MIC_Driver/MIC_Speech.h`） |
| PDM 驱动定义 | 其 `main/MIC_Driver/MIC_Speech.h` (GPIO15/2/39) |
| demo 主循环用 ESP-SR 唤醒 | 其 `main/main.c`、`main/MIC_Driver/MIC_Speech.c` |
| 云语音总表 | `E:\逆向工程\小米互通互联服务\03-实测证据\findings-2026-10-05-asr-tts-api-master.md` |
| AIVS 线格式/JSON/鉴权 | `…\03-实测证据\findings-2026-10-05-aivs-tts-asr-wire.md` |
| 现成 AIVS 脚本 | `…\02-工具脚本\aivs_wss_tts.py`、`_tts_fns.py` |
| 实测证据 | `…\03-实测证据\aivs-wss-tts.json`、`aivs_tts_gzip.mp3` |
| 当前固件 I2S/直写做法 | `README.md` §7「GMF 音频管线」（`i2s_channel_write` 绕过 codec_dev） |
| PDM RX 现成路径 | `esp_codec_dev/platform/audio_codec_data_i2s.c`（本仓库已含） |

---

## 附：本规格书依据的双核/内存/并发约束（来自现有 README）

- 内存布局：内部 SRAM 已紧张（历史上 ~94KB 难题，修复后 257KB）；**新增语音任务栈放 PSRAM**
  （`SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=y` 已开，符合既定做法）。
- 分区：`dlna.bin` 已占 93%，语音若加模型文件需重排分区（ESP-SR 模型在 `esp_srmodel`，建议二期评估）。
- 网络线程：语音网络与现有 MiPlay/DLNA 共享 Wi-Fi；注意并发连接数与企业级吞吐（详见 README）。

> 一句话：**先 P1 打通 TTS，让音箱开口；再 P2 用板上已证实存在的 PDM 麦把 ASR 兑现；最后 P3 把对话文字接回云对话形成完整闭环。**