# 超级小爱音箱 综合测试指导（用法 + 进度打勾）

> 项目: `E:\ESP\esp-miply-1.85touch\esp_miplay-1.85c`
> 串口: COM37 @ 115200 · 音箱 ESP32-S3-Touch-LCD-1.85C
> 更新: 2026-11-02

---

## 一、核心文件

| 文件 | 作用 |
|---|---|
| `test/full_test_suite.py` | ★综合测试套件（唤醒率/单轮/多轮/打断） |
| `test/dialog_corpus.json` | 3002 条对话语料（id/text/期望域/期望路由） |
| `test/dialog_progress.json` | ★进度文件——已测自动跳过，每条落盘 |
| `test/dialog_runner.py` | 单轮测试器（init/sim/hw/stats/report/reset） |
| `test/test_report.md` | 综合报告 |
| 本文件 | 用法 + 进度打勾 |

---

## 二、命令用法

```bash
cd /e/ESP/esp-miply-1.85touch/esp_miplay-1.85c

# ── 综合测试（推荐）──
python test/full_test_suite.py wake 20        # 唤醒成功率 × 20 次
python test/full_test_suite.py single 5       # 单轮对话 × 5 条
python test/full_test_suite.py multi 3        # 多轮对话 × 3 组（每组 3 轮）
python test/full_test_suite.py barge 5        # 打断测试 × 5 次
python test/full_test_suite.py stats          # 全维度进度
python test/full_test_suite.py report         # 综合报告

# ── 单轮细分（旧入口兼容）──
python test/dialog_runner.py stats            # 看进度
python test/dialog_runner.py sim 200          # 离线 NLU（快，不需要音箱）
python test/dialog_runner.py hw 5             # 实机单轮 5 条
python test/dialog_runner.py reset --id 123   # 重置单条复测
```

---

## 三、测试维度说明

### 3.1 唤醒成功率（wake）
```
播唤醒词 WAV × N 次 → 统计 WAKEWORD DETECTED 次数 → 成功率%
```

### 3.2 单轮对话（single）
```
[1] SAPI TTS 生成指令 WAV
[2] 播唤醒词 WAV → 等串口 WAKEWORD DETECTED
[3] 播指令 WAV
[4] 等串口: ASR FINAL / route / TTS_TEXT / dialog ret=
[5] PC 麦克风录 6s → Whisper ASR 转写
[6] 三证判定: ASR FINAL + TTS 文本 + MIC 转写 一致 → PASS
[7] 写入 dialog_progress.json（每条立即落盘）
```

### 3.3 多轮对话（multi）
```
每组 3 轮连续对话 → 验证上下文连贯性
轮1「今天天气怎么样」→ 轮2「那我应该穿什么」→ 轮3「明天适合出门吗」
每轮: 唤醒→指令→ASR→TTS→MIC 验收
```

### 3.4 打断测试（barge）
```
唤醒→播长问题→TTS 播放中→播唤醒词→验证 BARGE-IN 触发
判定: 串口出现 BARGE-IN + abort + 二次 WAKEWORD DETECTED
```

**判定标准**（用户验收要求）：
- 串口 `ASR FINAL:` 识别出指令文本
- 串口 `TTS_TEXT:` 有回答文本
- PC 麦克风 Whisper 转写与 TTS 文本语义一致

---

## 四、进度打勾表

### SIM 离线 NLU（3002/3002）✅ 全部完成
- [x] 3002 条全跑完，PASS=3002 FAIL=0（2026-11-02）

### HW 单轮对话（3/3002）
**第 1 组（已完成）**
- [x] id1 「你是谁」→ PASS
- [x] id2 「现在几点了」→ PASS
- [x] id3 「讲个笑话」→ PASS

**第 2 组（待测）**
- [ ] id4 「___」
- [ ] id5 「___」
- [ ] id6 「___」
- [ ] id7 「___」
- [ ] id8 「___」

### 唤醒成功率（待测）
- [ ] 第 1 轮 × 20 次 → ___%

### 多轮对话（待测）
- [ ] 第 1 组 天气→穿衣→出门
- [ ] 第 2 组 时间→闹钟→提醒
- [ ] 第 3 组 音乐→歌手→切换

### 打断测试（待测）
- [ ] 第 1 轮 × 5 次 → ___%

---

## 五、测试日志

| 时间 | 类型 | 条数 | PASS | FAIL | 备注 |
|---|---|---|---|---|---|
| 2026-11-02 19:47 | 单轮 | 3 | 3 | 0 | 首次双向验收通过 |
| 2026-11-02 20:22 | SIM | 3002 | 3002 | 0 | 离线 NLU 全量 |
| | | | | | |

---

## 六、环境备注

- **唤醒词**: `%TEMP%\wake_word.wav`（SAPI 生成 rate=-3）
- **指令 WAV**: 自动生成 `%TEMP%\hw_cmd_<id>.wav`
- **Whisper**: 本地 whisper Python 包（small 模型 461MB）
- **串口监听**: pyserial 独占 COM37
- **麦克风录音**: sounddevice 16kHz mono，能量 >5 判有声

---

## 七、故障排查

| 现象 | 处理 |
|---|---|
| 串口无 WAKEWORD DETECTED | 确认 wake_word.wav 存在；提高 PC 扬声器音量 |
| ASR FINAL 为空 | 录音裁剪问题；提高指令音量 |
| TTS_TEXT 为空 | agent 未回包，检查 WiFi/token |
| Whisper 转写为空 | PC 麦克风未收到声音，检查音箱音量 |
| 打断不触发 | 检查 barge_in_monitor 任务是否启动 |
