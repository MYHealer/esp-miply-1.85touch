# ESP32-S3-Touch-LCD-1.85C — A Native Xiaomi Speaker Built on the MiPlay Protocol

> 简体中文 [README](README.md) | English

> A native Xiaomi speaker implemented on the **ESP32-S3-Touch-LCD-1.85C** all-in-one board:
> protocol-level integration with **Xiaomi MiPlay (妙播)** so the phone's control center
> discovers and casts to it directly, with reverse control. DLNA casting is supported as well.
> A 1.85" 360×360 circular QSPI display shows spinning album art and lyrics, with capacitive
> touch and phone-remote control in both directions. It also ships the **Super XiaoAI 2.0
> voice pipeline**: say "小爱同学" to wake → "诶" acknowledgment → record → cloud ASR →
> NLU routing → A2A/MIoT execution → TTS reply. Phone models are discovered dynamically
> from your account — no hardcoded devices or credentials.

**Current version: v1.6.1 (public release)**

## Hardware

Designed specifically for the **ESP32-S3-Touch-LCD-1.85C** board, not a hand-wired setup.

| Item | Spec |
|------|------|
| MCU | ESP32-S3 (dual-core Xtensa, rev v0.2) |
| Memory | 16 MB Flash + 8 MB Octal PSRAM |
| Display | **ST77916** 1.85" circular TFT, **360×360**, **QSPI** (not SPI) |
| Touch | **CST816S** capacitive touch (I2C `0x15`) |
| I/O expander | **TCA9554** 8-bit (I2C `0x20`) |
| Audio output | Onboard I2S amplifier |
| Audio input | Onboard **PDM digital microphone** (WS=GPIO2 / SCK=GPIO15 / SD=GPIO39) for wake + recording |
| Battery | Onboard LiPo + charge detection (ADC1_CH7 / GPIO8) |

> ⚠️ Do not copy the common 1.8" ST7735S + PCM5102A wiring guides. This board uses a
> QSPI ST77916 with completely different resolution, interface and pins.

### Pins (from board definitions — do not change from memory)

| Use | GPIO | Defined in |
|-----|------|-----------|
| I2S LRCK | 38 | `components/i2s_pa/include/board_def.h:11` |
| I2S SCLK | 48 | `components/i2s_pa/include/board_def.h:12` |
| I2S DOUT | 47 | `components/i2s_pa/include/board_def.h:13` |
| Touch INT | 4 | `components/lvgl_port/lvgl_port_touch.c:19` |
| I2C SDA | 11 | `components/echopal_board/include/echopal_board.h` |
| I2C SCL | 10 | `components/echopal_board/include/echopal_board.h` |
| Battery ADC | 8 | `components/bat_monitor/bat_monitor.c:14` |

Display and touch reset lines are on the TCA9554 expander: `EXIO1` = touch reset,
`EXIO2` = LCD reset (active low).

## Features

### Casting protocols
- ✅ **MiPlay (Xiaomi 妙播)** — protocol-level: dual mDNS service discovery + TCP 8899 encrypted frames + reverse control
- ✅ **airkan remote** — Xiaomi MiShare remote directional keys for seek, OK for play/pause, power for screensaver
- ✅ **DLNA** — casting from NetEase Cloud / QQ Music / Kugou and other DLNA apps
- ✅ **GENA event sync** — phone-side playback state updates and automatic track changes

### Audio
- ✅ **ESP-GMF pipeline** — `io_http → aud_dec → aud_alc → io_i2s`
- ✅ **Multiple codecs** — MP3 / AAC / WAV / FLAC / OGG
- ✅ **Adaptive sample rate / bit depth** — decoder-event driven, atomic I2S reconfiguration, 16/24-bit
- ✅ **Unified dual-pipeline volume** — DLNA and MiPlay ALC volume kept in sync
- ✅ **Chimes** (`components/chime`) — event sounds such as charge connect

### Display (ST77916 360×360)
- ✅ **Spinning record animation** — circular-cropped album art, uniform rotation, ease-out tonearm drop
- ✅ **Dynamic background** — dominant color extracted from cover art, Bayer 4×4 ordered dithering gradient (removes RGB565 banding)
- ✅ **Lyrics sync** — multi-line lyrics with per-character karaoke highlight and auto-scroll for long lines
- ✅ **Chinese fonts** — SimSun 16px full glyph set + supplementary characters compiled into firmware
- ✅ **Battery / charging icons** — status bar indicator with charging animation
- ✅ **2-minute screen lock** — black clock screensaver after 2 min idle while not playing; touch to unlock

### Interaction
- ✅ **Capacitive touch** — top-bar pull-down, bottom swipe-back, gesture detection (`lvgl_port_ui.c`)
- ✅ **Phone remote** — play/pause, next/prev, volume, seek, bidirectional sync with the device
- ✅ **Provisioning page** — SoftAP portal (`192.168.4.1`), scan or enter a network

### Super XiaoAI 2.0 voice (v1.6.0)
- ✅ **Local wake word** — esp-sr WakeNet9 "小爱同学" Chinese model (offline, no network), plays "诶" on wake
- ✅ **Cloud voice loop** — PDM mic → AIVS WebSocket ASR → NLU intent routing → execution → AIVS TTS reply
- ✅ **Device control** — MiHome MIoT (lights / AC etc.) and A2A/MiTalk phone remote control (volume / brightness / camera / queries)
- ✅ **Dynamic device discovery** — phone models / device IDs pulled from the logged-in account at runtime; no hardcoded K50/K80 models
- ✅ **QR login** — scan with the MiHome app to obtain AIVS / miclaw / mijia / A2A credentials, stored in NVS; serviceToken auto-refresh
- ✅ **No compile-time credentials** — no default token / uid / deviceId / phone model in the public release

Voice pipeline (`components/xiaoai_voice`, `xiaoai_core`, `xiaoai_a2a`, `xiaoai_login`):

```
"小爱同学" (WakeNet local wake)
   → "诶" (chime)
   → PDM mic record (16 kHz / 16-bit / mono, PSRAM buffer)
   → AIVS WSS: SpeechRecognizer (PCM_16 → text)
   → NLU intent routing (local rules + cloud deep-research fallback)
   → execute: MIoT device / A2A phone remote / query-reply speech
   → AIVS TTS: SpeechSynthesizer → MP3 → onboard amplifier
```

## Quick start

### Option 1: Download a prebuilt firmware and flash it

Download the latest bundle from [Releases](https://github.com/MYHealer/esp-miply-1.85touch/releases)
(if no prebuilt package is available yet, build from source with Option 2).

```bash
pip install esptool

# Full flash (first time; change COM port as needed — 1.85touch is usually COM35)
esptool --chip esp32s3 -p COM35 -b 460800 \
  --before default_reset --after hard_reset \
  write_flash --flash_mode dio --flash_size 16MB --flash_freq 80m \
  0x0        bootloader.bin \
  0x8000     partition-table.bin \
  0x10000    dlna.bin \
  0x820000   srmodels.bin
```

**Firmware-only upgrade** (keeps configured WiFi, account credentials and the wake model):

```bash
esptool --chip esp32s3 -p COM35 -b 460800 \
  write_flash 0x10000 dlna.bin
```

> ⚠️ Flashing only `0x10000` is enough for an upgrade. A full flash overwrites the `nvs`
> partition, so you will need to re-provision WiFi and re-scan the QR login.
> `srmodels.bin` (wake-word model) lives in the dedicated `model` partition at `0x820000`
> and is only needed for a full flash.

### Option 2: Build from source

Requires **ESP-IDF v5.5+** (validated on v5.5.4; a compatibility layer exists for IDF 6.x).

```powershell
# Use PowerShell and dot-source the environment script
. E:\ESP\esp_env.ps1

# Build
idf.py build

# Flash
idf.py -p COM35 flash
```

> This repository vendors all third-party component sources (including esp-sr 1.9.4 and
> the "小爱同学" wake model), so it builds right after cloning — no `idf.py add-dependency`
> needed.

## Usage

**① Flash** → **② Power on** → **③ Provision WiFi** → **④ Cast / QR-login for voice**

### WiFi provisioning

1. On first boot with no configuration, the device opens a SoftAP
2. Join that hotspot and browse to `192.168.4.1`
3. Select your WiFi and enter the password (the page can scan nearby networks)
4. Save — the device reconnects automatically

### QR login (required before using voice and remote control)

1. After WiFi is configured, open the provisioning/WiFi page on the device and choose "QR login"
2. A QR code appears on screen — scan it with the **MiHome app** and confirm on your phone
3. The device exchanges and stores AIVS / miclaw / mijia / A2A credentials in NVS, then restarts
4. `serviceToken` expires in ~24 h; the device refreshes it automatically using `passToken`.
   If refresh fails, scan the QR code again

> Cloud voice, remote device control and query replies all depend on your own Xiaomi account.
> This project ships no shared account or credentials. Changing accounts re-discovers the
> device list — no specific phone model is bound.

### Casting

**MiPlay**: phone control center → MiPlay (妙播) → select device `MS01B`
(mDNS instance name; DLNA device name and hostname are `ESP-1.85c`)

**DLNA**: open NetEase Cloud Music → player → cast button → select `ESP-1.85c`

Audio plays through the onboard amplifier; the screen shows spinning album art, lyrics and progress.

### Controls

| Action | Effect |
|--------|--------|
| Pull down top bar | Open status panel (volume / brightness / WiFi / battery) |
| Swipe up from bottom | Go back one screen |
| Phone remote directional keys | Seek forward / backward |
| Phone remote OK | Play / pause |
| Phone remote power | Enter / exit screensaver |
| Idle 2 minutes | Lock-screen clock (while not playing) |
| Touch the lock screen | Unlock immediately |

## Core protocols

The heart of this project is not audio playback (that is ESP-GMF's job), but making the phone
treat the board as a **native Xiaomi speaker**. Two Xiaomi private protocols do that:
**MiPlay** handles discovery and streaming, **airkan** handles remote-control keys.

### MiPlay (小米妙播)

A LAN casting protocol — the phone's "妙播" list is discovered through it.

**① Service discovery (mDNS)** — two services, both required:

| Service | Type | Role |
|---------|------|------|
| `_mi-connect._udp` | TXT broadcast | Tells the phone a castable device is present |
| `_lyra-mdns._udp` | TXT broadcast | Carries Lyra capability bits and AppData, deciding which picker the device appears in |

Two TXT fields must not be "improved":
- `appsdata` is fixed base64 `gQAEBIMiww==` (decoded `81 00 04 04 83 22 C3`, where `0x0483`
  is the Lyra capability entry and `0x22C3` = 8899 is the control port). A self-computed
  descriptor makes HyperOS set `hasLyraBymiplay=true`, which **rejects the receiver from the audio picker**.
- The device-type byte in `AppData` is `0x03` (TV), not the PC value `0x15`. Only when it
  appears as a TV does the phone open its remote panel.

**② Control channel (TCP 8899)** — all control uses encrypted binary frames:

```
[magic 0x24][... header ...][cmd:2B][seq:2B][payload]
      └─ payload wrapped in SafetyData v1: AES-128-CBC + CRC32(MPEG2) integrity
```

- Frame magic `0x24` (`'$'`) is used for sync. Since `'$'` also appears in lyrics / cover /
  ciphertext, the following header must also look like ASCII text to confirm a control frame.
- Encryption: SafetyData v1, `AES_BLOCK_LEN 16`, CRC32 polynomial `0x04C11DB7`. The key comes
  from the phone's safety challenge exchange.
- Command table (excerpt; all 22 implemented):

| Direction | Command | Value | Description |
|-----------|---------|-------|-------------|
| phone→device | `CMD_OPEN_DEVICE` | `0x0000` | Open device session |
| phone→device | `CMD_PAUSE` / `CMD_RESUME` | `0x0004` / `0x0006` | Pause / resume |
| phone→device | `CMD_SET_VOLUME` / `CMD_GET_VOLUME` | `0x000C` / `0x000E` | Volume |
| phone→device | `CMD_GET_MEDIA_INFO` | `0x0014` | Pull media info (cover / title) |
| phone→device | `CMD_SET_PLAY_SOURCE` | `0x0040` | Register play source (required before streaming) |
| phone→device | `CMD_HEARTBEAT` | `0x001A` | Keepalive |
| phone→device | `CMD_SAFETY_*` | `0x0028`/`0x1400` | Key exchange / auth |
| device→phone | `CMD_NOTIFY` | `0x0022` | **Reverse control** |

**③ Reverse control (device buttons → phone)** — key to the "native speaker" experience;
all use `CMD_NOTIFY (0x0022)` with a binary TLV:

```
[key_len:1B][key_bytes][value_type:1B][value_data]
```

| Action | key | value_type | Notes |
|--------|-----|-----------|-------|
| Pause / resume | `key-pause` / `key-resume` | `0x00` (bool) | value always `0x01` |
| Prev / next track | `key-prev` / `key-next` | `0x00` (bool) | |
| Seek | `key-seek` | `0x09` | 8-byte big-endian milliseconds |
| Volume sync | `volume` (**no `key-` prefix**) | `0x07` | 4-byte big-endian percent |

Two pitfalls: `0x0004`/`0x0006` are **phone→device only** — reverse control must use
`0x0022` NOTIFY, or the phone ignores it. The volume key is the bare `volume`, not
`key-volume`. HyperOS does not guarantee a state echo after `key-pause`/`key-resume`, so the
device must project the new state locally after a successful send, or the next toggle and
`GET_STATE` read stale state (symptom: two taps needed).

### airkan remote

airkan (`airkan_sdk`) is Xiaomi's device-interconnect **remote key channel**. Once the phone
identifies the device as a TV, the remote panel's directional / OK / power keys use this
channel, **not** MiPlay's port 8899.

**① Two ports, different roles (do not mix)**

| Port | Protocol | Role |
|------|----------|------|
| **6095** | HTTP | Auth entry (`getInfo` / `requestAuth` / `completeAuth` / `cancelAuth`) |
| **6091** | TCP | Remote key long-lived connection (where key frames actually arrive) |

Port 6091 was locked down after much trial and error. Evidence chain (HyperAll decompilation):

```
AirkanService.java:1010  P(new f(this, h.IP, str), 2)
  → :1272  constructor f(...) { this(hVar, 6091, ...); }
  → :420   this.A.f(fVar.f6142d, fVar.f6141c)   (ip, port)
  → remote/i.java:76   f(String ip, int port) → RCClientThreadV2.connect
  → RCClientThreadV2.java:341  socketChannel.connect(new InetSocketAddress(mIp, mPort))
```

> Early probing covered 6094–6100 but happened to skip 6091 entirely, so keys never
> arrived. Ports 6090/6092 are kept as fallback.

**② Version gate** — the reported auth version must be **`> 0x01000000`**; this device
reports `0x01000008`. The phone's `onVersionResponse` uses it to decide whether the device
supports remote control: reporting `1` makes the phone repeatedly call `getInfo` and never
advance — low versions are treated as unsupported.

**③ Key frame structure**

```
[type:1B][len:2B BE]                        ← RCHeader
[code:1B][id:4B BE][data_len:2B BE]         ← SendKeyHeader
[subcode:1B][value:4B or 8B]...             ← TLV
```

In the TLV, `subcode 2 = action` (`0=down`, `1=up`), `subcode 3 = keyCode`. Recognized keyCodes:

| keyCode | Key | Action |
|---------|-----|--------|
| 19 / 20 | next / prev | Next / previous track |
| 21 / 22 | LEFT / RIGHT | Seek ∓15 s |
| 23 / 66 | DPAD_CENTER / ENTER | Play / pause toggle |
| 24 / 25 | VOL+ / VOL- | Volume ±5 |
| 26 | POWER | Enter / exit screensaver |

**④ Implementation notes** — airkan connection failures are silent (no retry, no error), so
logs are the only way to see progress; symptom is "remote shows connected but keys do
nothing". A single OK press sends multiple `action=0` frames, so a 300 ms dedup window is
used (otherwise one press toggles twice).

## Technical architecture

### ESP-GMF audio pipeline

Uses **ESP-GMF** (Espressif general media framework), not the older ESP-ADF.

```
esp_gmf_pool → esp_gmf_pipeline
  ├── io_http      (HTTP stream fetch, PSRAM buffered)
  ├── aud_dec      (decoder: MP3/AAC/FLAC/WAV/OGG)
  ├── aud_alc      (ALC software volume, 0-100 → -64~0 dB)
  └── io_codec_dev (I2S output, direct i2s_channel_write)
```

Key design points:
- **Job-consuming**: every `_do_play()` must `reset() + loading_jobs() + run()`; stop clears the working list
- **Event-driven**: the decoder parses the stream header and emits `ESP_GMF_INFO_SOUND`; I2S reconfigures atomically (disable → reconfig_clock → reconfig_slot → enable)
- **Bypasses esp_codec_dev software volume**: its default volume=0 (−96 dB, muted), so output uses `i2s_channel_write()` directly

### Playback state model

Four states, the single source of truth for screen lock / refresh / UI:

| Value | State | Meaning |
|-------|-------|---------|
| 0 | `PS_STOPPED` | Stopped |
| 1 | `PS_PLAYING` | Playing → **the only state that prevents screen lock** |
| 2 | `PS_PAUSED` | Paused |
| 3 | `PS_TRANSITIONING` | Track change |

State comes from two sources: the local DLNA pipeline (`get_state()`) and the MiPlay
protocol mirror (`s_miplay_state`). The protocol may report `MIPLAY_PLAYER_STATE_UNKNOWN = -1`,
which **must be range-checked before adoption** — otherwise "non-zero means playing"
treats `-1` as playing and the screen never locks.

### Dual-core layout

| Core | Tasks | Priority |
|------|-------|----------|
| Core0 | WiFi + HTTP + DLNA/MiPlay protocol + LVGL UI | kernel + 5-6 |
| Core1 | ESP-GMF audio pipeline (decode + ALC + I2S) | 8-9 (highest) |

### Memory layout

Internal SRAM was once exhausted by task stacks (`int_free` ~94 KB) while PSRAM sat idle
at 6.1 MB, causing casting crashes. After the fix, the first internal heap segment grew
from 193 KB → 257 KB and all task stacks moved to PSRAM.

| Config | Value | Notes |
|--------|-------|-------|
| `SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY` | `y` | Allow task stacks in PSRAM |
| `LV_USE_CLIB_MALLOC/STRING/SPRINTF` | `y` | LVGL uses standard heap, bounded by `ALWAYSINTERNAL=512` |
| `SPIRAM_TRY_ALLOCATE_WIFI_LWIP` | **`n`** | Setting `y` enlarges the DMA reserved pool (32K→96K), a net loss of 93 KB |

> ⚠️ `SPIRAM_TRY_ALLOCATE_WIFI_LWIP` behaves opposite to its Kconfig description — verify
> against the boot log's `heap_init: At ... (N KiB)` segment sizes after any SPIRAM change.

## Project structure

```
esp_miplay-1.85c/
├── main/
│   ├── dlna.c                 # Main loop: DLNA + MiPlay state machine, UI refresh
│   └── CMakeLists.txt
├── components/
│   ├── custom_dlna/           # DLNA device (SSDP/SOAP/GENA)
│   ├── miplay/                # MiPlay protocol + airkan remote
│   ├── gmf_core/ gmf_io/      # ESP-GMF framework
│   ├── gmf_audio/ gmf_loader/ # ESP-GMF audio elements
│   ├── lvgl_port/             # LVGL port + UI (incl. ui_ref/ assets)
│   ├── tft_display/           # ST77916 QSPI driver
│   ├── echopal_board/         # Board abstraction + TCA9554 expander
│   ├── i2s_pa/                # I2S amplifier output
│   ├── bat_monitor/           # Battery / charge detection
│   ├── chime/                 # Event chimes
│   ├── wifi_provision/        # SoftAP provisioning portal
│   ├── lyrics_fetch/          # Lyrics fetch
│   ├── xiaoai_voice/          # PDM mic / wake / AIVS WSS voice loop / MIoT
│   ├── xiaoai_core/           # NLU intent recognition and routing
│   ├── xiaoai_a2a/            # A2A/MiTalk phone remote and reply polling
│   ├── xiaoai_login/          # MiHome QR login and credential refresh
│   ├── espressif__esp-sr/     # esp-sr 1.9.4 + wake-word model (offline)
│   ├── idf6_compat/           # IDF 6.x compatibility layer
│   └── lvgl/ esp-adf-libs/ nghttp/ libwebp/ ...  # vendored third-party
├── docs/                      # Development docs and fix reports
├── partitions_dlna_example.csv
└── sdkconfig.defaults         # Edit config here, not sdkconfig (ignored)
```

## Security and privacy (public release)

- ✅ **No compile-time credentials** — no token / userId / deviceId / phone model in source.
  AIVS / miclaw / mijia / A2A credentials are injected at runtime after QR login and stored in NVS.
- ✅ **Dynamic device identity** — the device's own `deviceId` is generated at runtime from
  efuse MAC + MD5 (`pc_<32hex>`); nothing is hardcoded.
- ✅ **Dynamic device discovery** — phone models, device IDs and aliases are pulled from the
  logged-in account (A2A `claw.relation.getdevicelist`); the NLU is not bound to K50/K80 models.
- ✅ **No WiFi credentials in the repo** — `sdkconfig.defaults` contains placeholders only
  (`YOUR_WIFI_SSID` / `YOUR_WIFI_PASSWORD`). Real credentials go to NVS via the SoftAP portal.
- ⚠ **Log in with your own account** — cloud voice and remote control depend on your own
  Xiaomi account; this project ships no shared account.
- ⚠ **NVS holds sensitive data** — a full flash or `erase_flash` clears NVS (credentials and
  WiFi config), so you must re-provision and re-scan the QR code.

## Version history

| Version | Date | Highlights |
|---------|------|------------|
| **v1.6.1** | 2026-12-26 | **Audio stutter fix**: MiPlay TS ring buffer 32KB→64KB; I2S DMA descriptors 12→20 (buffer depth ~128ms→213ms) to absorb decode bursts and reduce write-blocking stutter |
| **v1.6.0** | 2026-11-29 | **Public release**: full Super XiaoAI 2.0 voice pipeline (wake→ASR→NLU→A2A/MIoT→TTS); MiHome QR login + credential refresh; removed all compile-time credentials and hardcoded phone models in favor of runtime discovery; removed real WiFi credentials (placeholders) |
| **v1.5.0** | 2026-09-18 | Full PSRAM alignment (casting crashes fixed); provisioning scan fix; 2-minute screen lock + playback-state fix; standalone buildable repo |
| v1.4.0 | 2026-09-17 | MiPlay reconnect stutter fix; enhanced screensaver |
| v1.3.8 | — | airkan left/right seek + OK toggle + unified dual-pipeline volume |
| v3.0–v3.4 | 2026-08 | ESP-ADF → ESP-GMF migration, adaptive sample rate, seek/volume fixes |
| v2.x | 2026-08 | Tonearm animation, dynamic background color, per-character lyrics |

## Known issues

| Item | Status |
|------|--------|
| App partition nearly full | `dlna.bin` is ~`0x7de7f0` (only ~2% free in the 8 MB partition). New features need a larger partition or pruning; `idf.py build` prints a "nearly full" warning but succeeds |
| `LV_DEF_REFR_PERIOD` divergence | Unresolved — `sdkconfig=33` (30 fps) vs `sdkconfig.defaults=10` (100 fps); more FPS costs SPI bandwidth and CPU; needs separate evaluation |
| Crash at `lv_draw_sw_img.c:322` | No longer reproduces. That path uses the transformed slow path; `int_largest` is still a separate 32 K pool ceiling — analyze fragmentation specifically if it returns under load |
| Lock while playing | **By design** — no screen lock during playback so album art stays visible; locks 2 min after pause/stop |
| Cloud features need an online account | Voice ASR/TTS and A2A phone remote need valid QR credentials; the phone must be online and under the same account |

## References and acknowledgments

This project builds on several upstream open-source works.

### Reference projects

| Project | Description |
|---------|-------------|
| [MYHealer/dlna-esp32](https://github.com/MYHealer/dlna-esp32) | Predecessor: pure DLNA casting; starting point for the protocol layer and audio pipeline |
| [MYHealer/airkan-sdk](https://github.com/MYHealer/airkan-sdk) | airkan remote SDK: standalone implementation of the Xiaomi MiShare key channel |
| [rosienosiesie/FusionPlay-Android](https://github.com/rosienosiesie/FusionPlay-Android) | Android MiPlay player; key reference for the MiPlay implementation (e.g. volume reverse-control byte format) |

### Third-party components

| Component | Author / Org | Use |
|-----------|--------------|-----|
| [ESP-IDF](https://github.com/espressif/esp-idf) | Espressif Systems | Chip SDK and build system |
| [ESP-GMF](https://github.com/espressif/esp-gmf) | Espressif Systems | Audio pipeline (`io_http → aud_dec → aud_alc → io_i2s`) |
| [LVGL](https://github.com/lvgl/lvgl) | LVGL community | Circular UI rendering (record animation / lyrics / status bar) |
| [esp-adf-libs](https://github.com/espressif/esp-adf-libs) | Espressif Systems | Audio codecs (MP3/AAC/WAV/FLAC/OGG) |
| [libwebp](https://chromium.googlesource.com/webm/libwebp) | Google | Cover WebP decode |
| [nghttp](https://github.com/nghttp2/nghttp2) | Tatsuhiro Tsujikawa | HTTP/2 client (lyrics fetch) |
| [esp-sr](https://github.com/espressif/esp-sr) | Espressif Systems | Local WakeNet9 "小爱同学" wake-word recognition |

### Protocol acknowledgments

- MiPlay and airkan protocol details come from reverse analysis of official clients and
  firmware. Thanks to community decompilation projects such as HyperAll for the evidence
  chain that located the airkan port.
- Thanks to the ESP-GMF team for maintaining the audio pipeline that this project relies on heavily.

## Disclaimer

This is an independent reverse-engineering project, **for learning and personal research only**.
It has no affiliation with, endorsement from, or sponsorship by Xiaomi.

- ⚠️ **Learning only** — for protocol analysis, embedded development and AV technology study; do not use commercially.
- 🚫 **No resale** — do not use this project (source, firmware or derivatives) for sales, mass production or any commercial gain.
- 📄 **Use at your own risk** — by using this project you accept all responsibility, including compliance with Xiaomi's terms of service. The author provides no warranty and assumes no liability.
- ™ **Trademarks** — "Xiaomi", "MiPlay", "MiShare" and "MiHome" and related marks are trademarks of Xiaomi; they are referenced here only for technical description.

## License

This project is licensed under **[AGPL-3.0](LICENSE)** (GNU Affero General Public License v3.0).

> ⚠️ AGPL-3.0 is a **strong copyleft** license: any modification, distribution, **and
> network-based service** must be released under the same AGPL-3.0 (Section 13, "Remote
> Network Interaction"). Closed-source commercial use and resale are not allowed.

### Third-party licenses

All vendored components use MIT/BSD-style permissive licenses compatible with AGPL-3.0
(each retains its own license):

| Component | License |
|-----------|---------|
| ESP-IDF / ESP-GMF / esp-adf-libs | Apache-2.0 / Espressif modified MIT |
| LVGL | MIT |
| libwebp | BSD-3-Clause |
| nghttp2 | MIT |
| esp-sr | Espressif license (models/libraries per upstream terms) |
