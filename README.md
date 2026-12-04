<div align="center">

# Prodigy Sticky OS

**All-in-One E-Ink Network · AI Chat · Voice STT · SSH Terminal · Desk Clock Firmware**  
for **Seeed Studio reTerminal Sticky** (`ESP32-S3R8` · `32 MB Flash` · `8 MB OPI PSRAM` · `800×480 E-Ink`)

[![Target](https://img.shields.io/badge/Hardware-reTerminal%20Sticky%20(ESP32--S3R8)-18191C?style=flat-square&logo=espressif&logoColor=white)](https://github.com/Seeed-Projects/OSHW-reTerminal-Sticky)
[![Framework](https://img.shields.io/badge/ESP--IDF-5.4.2%20%2B%20Arduino-00979D?style=flat-square)](https://docs.espressif.com/projects/esp-idf/)
[![Display](https://img.shields.io/badge/E--Ink-800%C3%97480%20SSD1677-4A4A4A?style=flat-square)](#screenshots)
[![VPN](https://img.shields.io/badge/VPN-Tailscale%20(MicroLink)-2E5BFF?style=flat-square)](#core-features)
[![Version](https://img.shields.io/badge/Firmware-v1.0.0-2EA44F?style=flat-square)](#build--flash)

<br/>

<table>
  <tr>
    <td align="center" width="50%">
      <img src="docs/screenshots/home_landscape.png" alt="Prodigy Sticky Home Screen (Landscape 800x480)" width="100%"/>
      <br/><sub><b>Responsive 3×2 Landscape Home</b> — 4-Way IMU Auto-Rotate</sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/screenshots/screensaver.png" alt="Smart Desk Clock & SHT40 Screensaver" width="100%"/>
      <br/><sub><b>Smart Hybrid Desk Clock</b> — Live SHT40 Temp/RH &amp; Battery Gauge</sub>
    </td>
  </tr>
</table>

*All screenshots above and below are pixel-exact captures dumped directly from the live reTerminal Sticky 800×480 E-Ink framebuffer.*

</div>

---

## Screenshots

### Portrait UI & Core Apps (`480×800`)

<table>
  <tr>
    <td align="center" width="25%">
      <img src="docs/screenshots/home.png" alt="Portrait Home Screen" width="100%"/>
      <br/><sub><b>Home (Portrait 2×3)</b><br/>6 spacious touch tiles &amp; live status bar</sub>
    </td>
    <td align="center" width="25%">
      <img src="docs/screenshots/quick_settings.png" alt="Quick Settings Overlay" width="100%"/>
      <br/><sub><b>Quick Settings</b><br/>Swipe-down 8-tile control center (Wi-Fi / TS / BT / Dark / Sleep)</sub>
    </td>
    <td align="center" width="25%">
      <img src="docs/screenshots/voice_note.png" alt="AI Voice Note (KR/EN)" width="100%"/>
      <br/><sub><b>AI Voice Note (KR/EN)</b><br/>Push-to-Talk PDM Mic → Groq / OpenAI / Gemini STT</sub>
    </td>
    <td align="center" width="25%">
      <img src="docs/screenshots/sudoku.png" alt="Built-in 9x9 Sudoku" width="100%"/>
      <br/><sub><b>Built-in 9×9 Sudoku</b><br/>Unique-solution generator, Pencil notes &amp; auto-save</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="25%">
      <img src="docs/screenshots/bus_stops.png" alt="Bus Stops 10-Slot Big Button Grid" width="100%"/>
      <br/><sub><b>Bus Stops (10-Slot Grid)</b><br/>Big touch buttons for up to 10 registered ARS-IDs</sub>
    </td>
    <td align="center" width="25%">
      <img src="docs/screenshots/ota_update.png" alt="Wireless SD OTA Firmware Updater" width="100%"/>
      <br/><sub><b>Dual-Slot A/B OTA Updater</b><br/>Tailscale/Wi-Fi `:8080` Web Upload → `app0 ↔ app1`</sub>
    </td>
    <td align="center" width="25%">
      <img src="docs/screenshots/sd_apps.png" alt="SD Apps & Sideload Launcher" width="100%"/>
      <br/><sub><b>SD Apps &amp; Sideload</b><br/>Play built-in Sudoku or flash `/apps/*.bin` to `ota_1`</sub>
    </td>
    <td align="center" width="25%">
      <img src="docs/screenshots/screensaver.png" alt="Smart Hybrid Desk Clock" width="100%"/>
      <br/><sub><b>Flicker-Free 1m Clock</b><br/>SSD1677 differential partial refresh (USB &amp; Deep Sleep)</sub>
    </td>
  </tr>
</table>

---

## Core Features

| Category | Highlights |
|---|---|
| **Tailscale VPN (`MicroLink`)** | On-device WireGuard + `ts2021` + STUN/DISCO + DERP (Tokyo Region 7 default). Supports both Auth Key (`tskey-auth-...`) and **keyless QR interactive login**, peer list with 1-tap SSH, **Client Exit Node** routing, and automatic connect strictly gated on Wi-Fi ON. |
| **PePe AI Chat + Voice Dictation** | Native SSE (`/events`) + `/api/cmd` AI chat client with real-time streaming, tool/plan approval cards, room switching, and **inline AI-button voice dictation** (floating `[REC]` overlay → automatic paste into expandable 1–3 line Korean/English draft box). |
| **AI Push-to-Talk Voice-to-Note** | Hold the physical **AI button (`GPIO4`)** on any screen to capture 16 kHz / 16-bit PDM audio in PSRAM (`1.44 MB`, up to 45s) and transcribe mixed **Korean + English** via **Groq Whisper Large v3 Turbo**, **OpenAI**, **Google Gemini 2.5 Flash**, or a **Custom Tailscale Whisper** server — saved straight to `/prodigy/notes/voice_*.txt`. |
| **SSH2 & Telnet Terminal** | `libssh2` (mbedTLS + 100% PSRAM allocator) SSH2 + RFC854 Telnet client with VT100/ANSI emulator, 240-line scrollback, up to **10 saved profiles** (`/prodigy/terminals.json`), BLE keyboard full special-key support (`Ctrl+A~Z`, `Esc`, `Tab`, Arrows, `PgUp/PgDn`), and touch OSK. |
| **Notes & Real-Time Bus** | microSD Markdown/TXT notepad with touch-toggleable `[ ]`/`[x]` checklists and 2-beolsik Korean IME (`Ctrl+Space`). Built-in **Seoul Bus Arrival** app with a **big-button 10-slot registered stops grid** (`2×5` Portrait / `5×2` Landscape), ARS-ID registration with auto-fetched Korean stop names, rename/delete, and 45s auto-refresh. |
| **Smart Hybrid Screensaver & 1m Deep-Sleep Clock** | **USB Power**: Live desk clock updating every minute with **SHT40 temp/humidity**, live **Battery gauge bar**, or `/prodigy/photos/*.bmp` Bayer-dithered photo frame (Wi-Fi/Tailscale stay online).<br/>**Battery Power**: Enters ESP32 Deep Sleep with hardware rail hold (`PWR_HOLD`/`PWR_LOCK`), waking headlessly at `:00` each minute (~1.8s, radios/SD/touch OFF) to refresh clock + SHT40 + battery (auto-halts below 10%). |
| **Wi-Fi & Bluetooth Smart Power** | Dedicated **Wi-Fi ON/OFF** and **BT ON/OFF** switches in menus and Quick Settings. BLE Keyboard host supports 4 bonded keyboards, stale-bond auto-recovery, **1-minute (6×10s) disconnect retry → auto BT OFF**, and **3× auto-reconnect on BT ON → stop & scan for new pairing**. |
| **Wireless Tailscale/Wi-Fi OTA & SD Sideload** | Built-in non-blocking `:8080` Web UI to upload `.bin` firmware (app-only or merged factory images) and configure STT keys from any browser. Safe dual-slot **`ota_0 ↔ ota_1`** updater with automatic bootloader rollback + **`UP + DOWN`** boot recovery. |
| **Korean 16×16 Bitmap Font + 4-Way IMU** | Full KS X 1001 Hangul rendering via `/prodigy/fonts/hangul_16.bin` cached in PSRAM, 2-beolsik IME for both OSK and BLE keyboards, LSM6DS3TR-C 6-axis auto-rotation, and Dark/Light theme toggle. |

---

## Physical Buttons & Touch Gestures

| Input | Action |
|---|---|
| **AI / Power Button (`GPIO4`) — Hold `≥ 350ms`** | **Push-to-Talk Voice STT** (Inline chat popup in *PePe Chat*; Voice-to-Note on all other screens) |
| **AI / Power Button (`GPIO4`) — Short Press** | Confirm / `ENTER` (or wake from Screensaver / Deep Sleep) |
| **Volume `UP` + `DOWN` — Short Chord** | Go Home (saves open Note/Sudoku, closes active session cleanly) |
| **Volume `UP` + `DOWN` — Hold `≥ 1.8s`** | Enter Clean Deep Sleep (1-minute RTC Clock cover) |
| **Swipe Down from Top Status Bar** | Open **Quick Settings** (8-tile control overlay) |
| **Tap Top Status Bar / Swipe Up from Bottom Edge** | Return to **Home** |
| **Swipe Left / Right** | Switch top-level apps or navigate back from sub-screens |
| **Hold `UP + DOWN` During Power-On** | Dual-slot recovery boot (switch back to `ota_0` / alternate healthy slot) |

---

## Hardware & Memory Architecture

| Resource | Specification / Usage |
|---|---|
| **MCU** | ESP32-S3R8 Dual-Core 240 MHz |
| **Flash (32 MB, DIO 40 MHz)** | `ota_0` (8 MB) · `ota_1` (8 MB) · `spiffs` LittleFS fallback (15.8 MB) · `coredump` (64 KB) |
| **PSRAM (8 MB Octal 80 MHz)** | Persistent worker stacks (`voice_worker`, `pepe_sse`, `pepe_cmd`, `term_io`, `bus_net`), `1.44 MB` WAV capture buffer, `libssh2` & `mbedTLS` TLS sessions, `hangul_16.bin` font cache, OTA staging buffer |
| **Internal SRAM (320 KB)** | `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=1024`, `64 KB` reserved DMA pool → ~`100 KB` free heap (`55 KB+` largest block) at runtime |
| **Peripherals** | SSD1677 800×480 E-Ink (SPI2) · GT911 Capacitive Touch · LSM6DS3TR-C IMU · SHT40 Temp/RH · BQ27220 Fuel Gauge · PCF8563 RTC · PDM Mic (`GPIO19/20/38`) · Piezo Buzzer (`GPIO48`) · microSD (shared SPI2) |

---

## microSD Directory Layout

```text
/prodigy/
  config.json          # Wi-Fi, Tailscale, STT provider/key, UI & Screensaver prefs
  terminals.json       # SSH2 / Telnet profiles (up to 10)
  sudoku.json          # Auto-saved Sudoku game state
  notes/
    voice_*.txt        # Push-to-Talk transcribed Korean/English voice notes
    *.txt              # User notes & checklists
  fonts/
    hangul_16.bin      # 16×16 Korean bitmap font (optional, generated by tools/gen_korean_font.py)
  photos/
    *.bmp              # 24-bit BMP photos for E-Ink Bayer-dithered Screensaver frame
  updates/
    *.bin              # Wireless OTA firmware images uploaded via :8080
/apps/
  *.bin                # Sideloadable ESP32-S3 apps for ota_1
```

### Generate Optional Korean 16×16 SD Font
```bash
python3 tools/gen_korean_font.py "" hangul_16.bin
# Copy hangul_16.bin to /prodigy/fonts/hangul_16.bin on your microSD card
```

---

## Build & Flash

> [!CAUTION]
> **Always flash reTerminal Sticky with `DIO` / `40 MHz` / `32MB`.** Flashing with `QIO / 80 MHz` causes a boot loop on this board.

### USB Flashing (PlatformIO + ESP-IDF 5.4)
```bash
# Build only
./scripts/flash.sh "" build

# Full factory install (creates merged prodigy-sticky-1.0.0.bin & flashes at 0x0)
./scripts/flash.sh /dev/cu.usbmodemXXXX full

# Fast app-only update (0x10000)
./scripts/flash.sh /dev/cu.usbmodemXXXX app

# Serial monitor (115200 baud)
pio device monitor -e prodigy_sticky --port /dev/cu.usbmodemXXXX -b 115200
```

### Wireless OTA Update (Over Tailscale or Wi-Fi)
1. On Sticky: **Settings → `SD Upload Server`** → tap to turn **ON** (opens `http://<Tailscale-or-WiFi-IP>:8080`).
2. Upload from browser or CLI:
   ```bash
   ./scripts/flash.sh 100.x.y.z ota
   ```
3. On Sticky: **Settings → `Firmware Update (SD)`** → select the uploaded `.bin` → tap **Update → Confirm!** (flashes inactive OTA slot and reboots with automatic rollback protection).

---

## Companion Bridge (Optional)

For full JavaScript Web AI Chat rendering in Browser mode, see [`companion/README.md`](companion/README.md):

```bash
cd companion
python3 -m venv .venv && source .venv/bin/activate
pip install -r requirements.txt
playwright install chromium
PRODIGY_START_URL="http://100.x.y.z:3000" python server.py
```

---

## Credits & References
- [Seeed-Projects/OSHW-reTerminal-Sticky](https://github.com/Seeed-Projects/OSHW-reTerminal-Sticky)
- [Sticky-OS/sticky-os](https://github.com/Sticky-OS/sticky-os)
- [LowFlowIO/sticky-micronotes](https://github.com/LowFlowIO/sticky-micronotes)
- [CamM2325/microlink](https://github.com/CamM2325/microlink)
- [playmiel/libssh2_esp32](https://github.com/playmiel/libssh2_esp32)
