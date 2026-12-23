#include "screensaver.h"
#include "ui_core.h"
#include "rtc_clock.h"
#include "storage_mgr.h"
#include "tailscale_mgr.h"
#include "wifi_mgr.h"
#include "notes_app.h"
#include "mp3_app.h"
#include "ota_update.h"
#include "korean_font.h"

#include <Arduino.h>
#include <WiFi.h>
#include <Wire.h>
#include <SDCardManager.h>
#include <driver/usb_serial_jtag.h>
#include <esp_heap_caps.h>
#include <cstring>
#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

static constexpr uint8_t SHT40_ADDR = 0x44;

static unsigned long lastActivityMs = 0;
static unsigned long lastClockMinuteKey = 0;
static unsigned long lastPhotoSwitchMs = 0;
static int partialRefreshCount = 0;
static AppScreen returnScreen = AppScreen::HOME;

static bool shtValid = false;
static float shtTempC = 0.0f;
static float shtHumPct = 0.0f;
static unsigned long lastShtPollMs = 0;

static std::vector<std::string> photoPaths;
static int photoIndex = 0;
static bool photosScanned = false;

// ===========================================================================
// SHT40 Temperature & Humidity Reader (Wire1, addr 0x44)
// ===========================================================================

static uint8_t sht40Crc8(const uint8_t* data, size_t len) {
  uint8_t crc = 0xFF;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (int b = 0; b < 8; b++) {
      crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
    }
  }
  return crc;
}

static void pollSht40IfDue(bool force = false) {
  unsigned long now = millis();
  if (!force && lastShtPollMs != 0 && (now - lastShtPollMs < 60000)) return;
  lastShtPollMs = now;

  Wire1.beginTransmission(SHT40_ADDR);
  Wire1.write(0xFD);  // High-precision single shot measurement
  if (Wire1.endTransmission() != 0) return;
  delay(10);
  if (Wire1.requestFrom((int)SHT40_ADDR, 6) != 6) return;

  uint8_t buf[6];
  for (int i = 0; i < 6; i++) buf[i] = Wire1.read();
  if (sht40Crc8(buf, 2) != buf[2] || sht40Crc8(buf + 3, 2) != buf[5]) return;

  uint16_t rawT = ((uint16_t)buf[0] << 8) | buf[1];
  uint16_t rawH = ((uint16_t)buf[3] << 8) | buf[4];
  float t = -45.0f + 175.0f * (float)rawT / 65535.0f;
  float h = -6.0f + 125.0f * (float)rawH / 65535.0f;
  if (h < 0.0f) h = 0.0f;
  if (h > 100.0f) h = 100.0f;
  shtTempC = t;
  shtHumPct = h;
  shtValid = true;
}

// ===========================================================================
// USB Power Detection (BQ25616 CHARGE_STATE + ESP32-S3 USB Serial/JTAG)
// ===========================================================================

bool screensaverIsUsbPowered(const HalGPIO& gpio) {
  return gpio.isUsbConnected() || usb_serial_jtag_is_connected();
}

// ===========================================================================
// Settings Helpers
// ===========================================================================

const char* screensaverTimeoutLabel(uint16_t mins) {
  if (mins == 0) return "OFF";
  static char buf[16];
  snprintf(buf, sizeof(buf), "%u min", (unsigned)mins);
  return buf;
}

uint16_t screensaverNextTimeout(uint16_t mins) {
  static const uint16_t STEPS[] = { 0, 1, 3, 5, 10, 15, 30 };
  constexpr int N = (int)(sizeof(STEPS) / sizeof(STEPS[0]));
  for (int i = 0; i < N; i++) {
    if (STEPS[i] == mins) return STEPS[(i + 1) % N];
  }
  return 5;
}

const char* screensaverStyleLabel(uint8_t style) {
  switch (style) {
    case 1: return "SD Photos";
    case 2: return "Minimal Clock";
    default: return "Clock + Info";
  }
}

// ===========================================================================
// Lifecycle & Smart Hybrid Idle Policy
// ===========================================================================

void screensaverBegin() {
  lastActivityMs = millis();
  pollSht40IfDue(true);
}

void screensaverNoteActivity() {
  lastActivityMs = millis();
}

bool screensaverIsActive() {
  return gScreen == AppScreen::SCREENSAVER;
}

static void scanPhotos() {
  photoPaths.clear();
  photosScanned = true;
  if (!storageIsSdReady()) return;
  if (!SdMan.exists("/prodigy")) SdMan.mkdir("/prodigy");
  if (!SdMan.exists("/prodigy/photos")) SdMan.mkdir("/prodigy/photos");

  FsFile dir;
  if (!SdMan.openFileForRead("SS", "/prodigy/photos", dir)) return;
  FsFile entry;
  char nameBuf[96];
  while (entry.openNext(&dir, O_RDONLY)) {
    if (!entry.isDir()) {
      entry.getName(nameBuf, sizeof(nameBuf));
      std::string fname = nameBuf;
      if (fname.size() > 4 && fname[0] != '.') {
        std::string ext = fname.substr(fname.size() - 4);
        if (ext == ".bmp" || ext == ".BMP") {
          photoPaths.push_back("/prodigy/photos/" + fname);
        }
      }
    }
    entry.close();
  }
  dir.close();
  if (photoIndex >= (int)photoPaths.size()) photoIndex = 0;
}

void screensaverEnter() {
  if (gScreen != AppScreen::SCREENSAVER) {
    returnScreen = gScreen;
  }
  gScreen = AppScreen::SCREENSAVER;
  partialRefreshCount = 0;
  lastPhotoSwitchMs = millis();
  time_t now = time(nullptr);
  lastClockMinuteKey = (now > 1700000000) ? (unsigned long)(now / 60) : (millis() / 60000);
  pollSht40IfDue(true);
  if (gConfig.screensaverStyle == (uint8_t)ScreensaverStyle::SD_PHOTOS) {
    scanPhotos();
  }
  gForceFullRefresh = true;
  gScreenDirty = true;
}

void screensaverWake() {
  lastActivityMs = millis();
  if (gScreen == AppScreen::SCREENSAVER) {
    gScreen = (returnScreen == AppScreen::SCREENSAVER) ? AppScreen::HOME : returnScreen;
    gScreenDirty = true;
  }
}

AppScreen screensaverGetReturnScreen() {
  return (returnScreen == AppScreen::SCREENSAVER) ? AppScreen::HOME : returnScreen;
}

bool screensaverLoop(const HalGPIO& gpio, bool blockSleep) {
  unsigned long now = millis();

  // While on live Desk Screensaver: update clock every minute, cycle SD photos,
  // and partially refresh ONLY the Now Playing area whenever the MP3 track changes.
  if (gScreen == AppScreen::SCREENSAVER) {
    // If USB was unplugged while on Desk Screensaver & batteryAutoSleep is enabled -> sleep after timeout
    // (Never sleep while MP3 audio is actively playing!)
    if (!screensaverIsUsbPowered(gpio) && gConfig.batteryAutoSleep && !blockSleep && !mp3IsPlaying() &&
        gConfig.screensaverMin > 0) {
      unsigned long idleMs = now - lastActivityMs;
      if (idleMs >= (unsigned long)gConfig.screensaverMin * 60000UL) {
        return true;  // Trigger clean Deep Sleep with cover
      }
    }

    // While an HTTP SD upload is actively streaming, defer clock/photo redraws
    // so E-Ink/SD never contend on SPI2 mid-transfer.
    if (otaServerIsReceiving()) {
      lastActivityMs = now;
      return false;
    }

    // Track changed while locked -> differential FAST_REFRESH updates ONLY the changed track area!
    if (mp3ConsumeTrackChanged()) {
      gScreenDirty = true;
    }

    time_t tnow = time(nullptr);
    unsigned long minKey = (tnow > 1700000000) ? (unsigned long)(tnow / 60) : (now / 60000);
    bool needRedraw = false;
    if (minKey != lastClockMinuteKey) {
      lastClockMinuteKey = minKey;
      pollSht40IfDue(true);
      needRedraw = true;
    }
    if (gConfig.screensaverStyle == (uint8_t)ScreensaverStyle::SD_PHOTOS &&
        photoPaths.size() > 1 && (now - lastPhotoSwitchMs >= 600000UL)) {
      lastPhotoSwitchMs = now;
      photoIndex = (photoIndex + 1) % (int)photoPaths.size();
      gForceFullRefresh = true;
      needRedraw = true;
    }
    if (needRedraw) {
      partialRefreshCount++;
      if (partialRefreshCount >= 30) {
        partialRefreshCount = 0;
        gForceFullRefresh = true;  // Clean anti-ghosting full clear once every 30 min
      }
      gScreenDirty = true;
    }
    return false;
  }

  // Never auto-lock or auto-sleep while MP3 playback or Wireless SD Upload Server is active!
  if (mp3IsPlaying() || otaServerIsRunning()) {
    lastActivityMs = now;
    return false;
  }

  // Not yet in screensaver -> check idle timeout
  if (gConfig.screensaverMin == 0) return false;
  unsigned long timeoutMs = (unsigned long)gConfig.screensaverMin * 60000UL;
  if (now - lastActivityMs < timeoutMs) return false;

  bool usbOn = screensaverIsUsbPowered(gpio);
  if (usbOn || !gConfig.batteryAutoSleep) {
    // USB Desk Mode (or Battery Stay-Awake mode): switch to live Desk Screensaver
    if (!blockSleep) {
      screensaverEnter();
    }
    return false;
  } else {
    // Battery Hybrid Policy: enter Deep Sleep cleanly with cover (unless blocked e.g. SSH/OTA active)
    if (blockSleep) {
      // Keep session alive, fall back to Desk Screensaver only after 2x timeout
      if (now - lastActivityMs >= timeoutMs * 2UL) {
        screensaverEnter();
      }
      return false;
    }
    return true;
  }
}

// ===========================================================================
// Giant Crisp Geometric Digital Clock Renderer (Zero Extra Font Flash!)
// ===========================================================================

static void drawBigDigit(GfxRenderer& r, int x, int y, int w, int h, int t, char ch, bool black) {
  // 7-segment bitmask: bit0=top, 1=top-right, 2=bot-right, 3=bot, 4=bot-left, 5=top-left, 6=mid
  static const uint8_t SEG_MAP[10] = {
    0b0111111, // 0
    0b0000110, // 1
    0b1011011, // 2
    0b1001111, // 3
    0b1100110, // 4
    0b1101101, // 5
    0b1111101, // 6
    0b0000111, // 7
    0b1111111, // 8
    0b1101111  // 9
  };
  if (ch == '-') {
    uiFillRect(r, x + t, y + (h - t) / 2, w - 2 * t, t, black);
    return;
  }
  if (ch < '0' || ch > '9') return;
  uint8_t m = SEG_MAP[ch - '0'];
  int midY = y + (h - t) / 2;
  int halfH = (h - 3 * t) / 2;
  int pad = 2;

  if (m & (1 << 0)) uiFillRect(r, x + pad, y, w - 2 * pad, t, black);                     // Top
  if (m & (1 << 3)) uiFillRect(r, x + pad, y + h - t, w - 2 * pad, t, black);             // Bottom
  if (m & (1 << 6)) uiFillRect(r, x + pad, midY, w - 2 * pad, t, black);                  // Middle
  if (m & (1 << 5)) uiFillRect(r, x, y + t - pad, t, halfH + 2 * pad, black);             // Top-Left
  if (m & (1 << 1)) uiFillRect(r, x + w - t, y + t - pad, t, halfH + 2 * pad, black);     // Top-Right
  if (m & (1 << 4)) uiFillRect(r, x, midY + t - pad, t, halfH + 2 * pad, black);          // Bot-Left
  if (m & (1 << 2)) uiFillRect(r, x + w - t, midY + t - pad, t, halfH + 2 * pad, black);  // Bot-Right
}

static void drawBigTime(GfxRenderer& r, int centerX, int topY, int digitW, int digitH,
                        int stroke, const char* hhmm, bool black) {
  int gap = stroke;
  int colonW = stroke + 12;
  int totalW = digitW * 4 + gap * 2 + colonW + gap;
  int x = centerX - totalW / 2;

  drawBigDigit(r, x, topY, digitW, digitH, stroke, hhmm[0], black);
  x += digitW + gap;
  drawBigDigit(r, x, topY, digitW, digitH, stroke, hhmm[1], black);
  x += digitW + gap / 2;

  // Colon dots
  int dotSz = stroke;
  int cx = x + (colonW - dotSz) / 2;
  uiFillRect(r, cx, topY + digitH / 3 - dotSz / 2, dotSz, dotSz, black);
  uiFillRect(r, cx, topY + (digitH * 2) / 3 - dotSz / 2, dotSz, dotSz, black);
  x += colonW + gap / 2;

  drawBigDigit(r, x, topY, digitW, digitH, stroke, hhmm[3], black);
  x += digitW + gap;
  drawBigDigit(r, x, topY, digitW, digitH, stroke, hhmm[4], black);
}

// ===========================================================================
// microSD 24-bit/32-bit BMP Photo Renderer (4x4 Ordered Bayer Dithering)
// ===========================================================================

static bool drawBmpPhoto(GfxRenderer& r, const std::string& path) {
  FsFile f;
  if (!SdMan.openFileForRead("SS", path.c_str(), f)) return false;

  uint8_t hdr[54];
  if (f.read(hdr, 54) != 54 || hdr[0] != 'B' || hdr[1] != 'M') {
    f.close();
    return false;
  }

  uint32_t dataOff = hdr[10] | ((uint32_t)hdr[11] << 8) | ((uint32_t)hdr[12] << 16) | ((uint32_t)hdr[13] << 24);
  int32_t imgW = (int32_t)(hdr[18] | ((uint32_t)hdr[19] << 8) | ((uint32_t)hdr[20] << 16) | ((uint32_t)hdr[21] << 24));
  int32_t imgHraw = (int32_t)(hdr[22] | ((uint32_t)hdr[23] << 8) | ((uint32_t)hdr[24] << 16) | ((uint32_t)hdr[25] << 24));
  uint16_t bpp = hdr[28] | ((uint16_t)hdr[29] << 8);
  uint32_t comp = hdr[30] | ((uint32_t)hdr[31] << 8) | ((uint32_t)hdr[32] << 16) | ((uint32_t)hdr[33] << 24);

  bool topDown = (imgHraw < 0);
  int32_t imgH = topDown ? -imgHraw : imgHraw;
  if (imgW <= 0 || imgH <= 0 || imgW > 4096 || imgH > 4096 || comp != 0 || (bpp != 24 && bpp != 32)) {
    f.close();
    return false;
  }

  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const int bytesPerPx = bpp / 8;
  const uint32_t rowStride = ((uint32_t)imgW * bytesPerPx + 3u) & ~3u;

  uint8_t* rowBuf = (uint8_t*)heap_caps_malloc(rowStride, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!rowBuf) {
    f.close();
    return false;
  }

  static const uint8_t BAYER4[4][4] = {
    {  15, 135,  45, 165 },
    { 195,  75, 225, 105 },
    {  60, 180,  30, 150 },
    { 240, 120, 210,  90 }
  };

  // Aspect-fill scaling (center crop)
  float scaleX = (float)imgW / (float)sw;
  float scaleY = (float)imgH / (float)sh;
  float scale = (scaleX < scaleY) ? scaleX : scaleY;
  float cropW = sw * scale;
  float cropH = sh * scale;
  float offX = (imgW - cropW) * 0.5f;
  float offY = (imgH - cropH) * 0.5f;

  int lastSrcY = -1;
  for (int y = 0; y < sh; y++) {
    int srcY = (int)(offY + y * scale);
    if (srcY < 0) srcY = 0;
    if (srcY >= imgH) srcY = imgH - 1;
    if (srcY != lastSrcY) {
      int fileRow = topDown ? srcY : (imgH - 1 - srcY);
      if (!f.seekSet(dataOff + (uint32_t)fileRow * rowStride)) break;
      if (f.read(rowBuf, rowStride) != (int)rowStride) break;
      lastSrcY = srcY;
    }
    const uint8_t* bayerRow = BAYER4[y & 3];
    for (int x = 0; x < sw; x++) {
      int srcX = (int)(offX + x * scale);
      if (srcX < 0) srcX = 0;
      if (srcX >= imgW) srcX = imgW - 1;
      const uint8_t* px = rowBuf + srcX * bytesPerPx;
      uint8_t lum = (uint8_t)((px[2] * 77u + px[1] * 150u + px[0] * 29u) >> 8);
      if (lum < bayerRow[x & 3]) {
        r.drawPixel(x, y, true);
      }
    }
  }

  free(rowBuf);
  f.close();
  return true;
}

// ===========================================================================
// Main Screensaver / Sleep Cover Renderer
// ===========================================================================

void drawScreensaverFromSnapshot(GfxRenderer& r, const ScreensaverSnap& snap, bool sleepCover) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool landscape = (sw > sh);
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);

  // Top minimal status strip
  char topL[64];
  if (sleepCover) {
    snprintf(topL, sizeof(topL), "PRODIGY  |  SLEEP");
  } else {
    snprintf(topL, sizeof(topL), "PRODIGY  |  %s", snap.usbOn ? "USB DESK" : "BATTERY");
  }
  uiText(r, FONT_SMALL, 18, 14, topL, sw - 210, tc, EpdFontFamily::BOLD);

  char topR[64];
  int bat = snap.batPct;
  if (sleepCover) {
    snprintf(topR, sizeof(topR), "BAT %d%%", bat);
  } else {
    snprintf(topR, sizeof(topR), "%s%sBAT %d%%",
             wifiMgrIsConnected() ? "WiFi " : "",
             tailscaleIsConnected() ? "TS " : "",
             bat);
  }
  uiRightText(r, FONT_SMALL, sw - 18, 14, topR, tc, EpdFontFamily::BOLD, 180);
  uiLine(r, 18, 38, sw - 18, 38, tc);

  // Giant Geometric Clock
  int digitW = landscape ? 104 : 78;
  int digitH = landscape ? 164 : 144;
  int stroke = landscape ? 18 : 15;
  bool minimal = (gConfig.screensaverStyle == (uint8_t)ScreensaverStyle::MINIMAL);
  bool showMusic = (!sleepCover && snap.musicActive);
  int clockY = landscape
                   ? ((minimal && !showMusic) ? (sh / 2 - digitH / 2 - 22) : 64)
                   : ((minimal && !showMusic) ? (sh / 2 - digitH / 2 - 40) : 136);
  drawBigTime(r, sw / 2, clockY, digitW, digitH, stroke, snap.timeStr, tc);

  // Date centered below clock
  int dateY = clockY + digitH + (landscape ? 20 : 32);
  int dateW = r.getTextWidth(FONT_LARGE, snap.dateStr, EpdFontFamily::BOLD);
  r.drawText(FONT_LARGE, (sw - dateW) / 2, dateY, snap.dateStr, tc, EpdFontFamily::BOLD);

  // Indoor Temperature & Humidity (SHT40)
  int envY = dateY + 34;
  if (snap.shtValid) {
    char envStr[64];
    snprintf(envStr, sizeof(envStr), "Indoor  %.1f C   |   %.0f%% RH", snap.tempC, snap.humPct);
    int envW = r.getTextWidth(FONT_BODY, envStr);
    r.drawText(FONT_BODY, (sw - envW) / 2, envY, envStr, tc);
    envY += 32;
  }

  // Live MP3 Now Playing Card (on lock screen; only this region updates when track/lyric changes!)
  if (showMusic) {
    bool hasLyric = (snap.musicLyric[0] != '\0');
    int cardX = 24;
    int cardW = sw - 48;
    int npH = landscape ? (hasLyric ? 96 : 88) : (hasLyric ? 104 : 82);
    int npY = landscape ? (sh - npH - 48)
                        : (minimal ? (sh - npH - 54) : (sh - 154 - 52 - npH - 12));
    if (npY < envY + 6) npY = envY + 6;
    r.drawRect(cardX, npY, cardW, npH, tc);
    r.drawRect(cardX + 1, npY + 1, cardW - 2, npH - 2, tc);
    uiFillRect(r, cardX + 2, npY + 2, cardW - 4, 24, tc);
    uiText(r, FONT_SMALL, cardX + 10, npY + 6,
           snap.musicPlaying ? "NOW PLAYING  (MP3)" : "PAUSED  (MP3)",
           cardW / 2, !tc, EpdFontFamily::BOLD);
    if (hasLyric) {
      uiRightText(r, FONT_SMALL, cardX + cardW - 10, npY + 6,
                  snap.musicSub, !tc, EpdFontFamily::REGULAR, cardW / 2 - 12);
      uiText(r, FONT_SMALL, cardX + 12, npY + 32,
             snap.musicTitle[0] ? snap.musicTitle : "Unknown Track",
             cardW - 24, tc, EpdFontFamily::BOLD);
      uiLine(r, cardX + 10, npY + 54, cardX + cardW - 10, npY + 54, tc);
      // Synced LRC Lyric line (centered crisp 16px Korean/ASCII)
      int lyY = npY + (npH - 54 - 16) / 2 + 54;
      int tw = 0;
      const char* lp = snap.musicLyric;
      while (*lp) {
        uint32_t cp = nextUtf8Codepoint(lp);
        tw += (cp < 0x80) ? 8 : 16;
      }
      int lx = cardX + 12;
      if (tw < cardW - 24) lx = cardX + (cardW - tw) / 2;
      drawUtf8Mono(r, lx, lyY, snap.musicLyric, cardW - 24, tc);
    } else {
      uiText(r, FONT_UI, cardX + 12, npY + 32,
             snap.musicTitle[0] ? snap.musicTitle : "Unknown Track",
             cardW - 24, tc, EpdFontFamily::BOLD);
      uiText(r, FONT_SMALL, cardX + 12, npY + 58,
             snap.musicSub, cardW - 24, tc);
    }
  }

  // Info Dashboard Card (Clock + Info style — local live sensors & battery)
  // In Landscape with active music, the Now Playing card occupies the bottom slot cleanly.
  if (!minimal && !(landscape && showMusic)) {
    int cardX = 24;
    int cardW = sw - 48;
    int cardH = landscape ? 94 : 154;
    int cardY = sh - cardH - 52;
    if (cardY < envY + 12) cardY = envY + 12;
    if (cardY + cardH < sh - 36) {
      r.drawRect(cardX, cardY, cardW, cardH, tc);
      r.drawRect(cardX + 1, cardY + 1, cardW - 2, cardH - 2, tc);

      // Row 1: Live Battery % + visual horizontal gauge bar
      int iy = cardY + 14;
      char batLine[48];
      snprintf(batLine, sizeof(batLine), "Battery  %d%%  (%s)",
               bat, snap.usbOn ? "USB" : (sleepCover ? "Sleep" : "BAT"));
      uiText(r, FONT_UI, cardX + 14, iy, batLine, cardW / 2, tc, EpdFontFamily::BOLD);

      int barW = landscape ? 180 : 140;
      int barH = 16;
      int barX = cardX + cardW - barW - 20;
      int barY = iy + 2;
      r.drawRect(barX, barY, barW, barH, tc);
      r.drawRect(barX + 1, barY + 1, barW - 2, barH - 2, tc);
      uiFillRect(r, barX + barW, barY + 4, 4, barH - 8, tc);  // Battery tip
      int fillW = ((barW - 6) * (bat < 0 ? 0 : (bat > 100 ? 100 : bat))) / 100;
      if (fillW > 0) uiFillRect(r, barX + 3, barY + 3, fillW, barH - 6, tc);
      iy += 32;

      // Row 2: Radio / Network status
      char netLine[96];
      if (sleepCover) {
        snprintf(netLine, sizeof(netLine), "Radio: OFF (Deep Sleep)  |  Clock: 1m Partial Wake");
      } else {
        snprintf(netLine, sizeof(netLine), "Tailscale: %s  |  Notes: %d",
                 tailscaleIsConnected() ? tailscaleStatusShort() : "Standby",
                 notesCount());
      }
      uiText(r, FONT_SMALL, cardX + 14, iy, netLine, cardW - 28, tc);
      iy += 24;

      // Row 3 (Portrait): Power policy summary
      if (!landscape && iy + 22 < cardY + cardH) {
        char polLine[96];
        snprintf(polLine, sizeof(polLine), "Mode: %s (%s)",
                 snap.batAutoSleep ? "Hybrid (USB=Desk, Bat=1m Sleep)" : "Always Desk Clock",
                 screensaverTimeoutLabel(snap.ssMin));
        uiText(r, FONT_SMALL, cardX + 14, iy, polLine, cardW - 28, tc);
      }
    }
  }

  // Bottom wake prompt
  const char* footer = sleepCover
                           ? (bat < 10 ? "Low Battery Sleep - Press any button to wake"
                                       : "1m Clock Sleep - Press any button to wake")
                           : "Tap screen or press any button to wake";
  int fw = r.getTextWidth(FONT_SMALL, footer);
  int fx = (sw - fw) / 2;
  if (fx < 8) fx = 8;
  uiText(r, FONT_SMALL, fx, sh - 30, footer, sw - 16, tc);
}

void drawScreensaverScreen(GfxRenderer& r, HalGPIO& gpio, bool sleepCover,
                           ScreensaverSnap* outSnap) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();

  pollSht40IfDue(false);

  ScreensaverSnap snap;
  snap.valid = true;
  rtcFormatHHMM(snap.timeStr, sizeof(snap.timeStr));
  rtcFormatDate(snap.dateStr, sizeof(snap.dateStr));
  snap.shtValid = shtValid;
  snap.tempC = shtTempC;
  snap.humPct = shtHumPct;
  snap.batPct = gpio.getBatteryPercentage();
  snap.usbOn = screensaverIsUsbPowered(gpio);
  snap.ssMin = gConfig.screensaverMin;
  snap.batAutoSleep = gConfig.batteryAutoSleep;
  snap.musicActive = (!sleepCover && mp3HasActiveTrack());
  if (snap.musicActive) {
    mp3GetNowPlaying(snap.musicTitle, sizeof(snap.musicTitle),
                     snap.musicSub, sizeof(snap.musicSub),
                     snap.musicPlaying,
                     snap.musicLyric, sizeof(snap.musicLyric));
  }

  // Style 1: microSD Photo Frame (/prodigy/photos/*.bmp)
  if (gConfig.screensaverStyle == (uint8_t)ScreensaverStyle::SD_PHOTOS) {
    if (!photosScanned) scanPhotos();
    if (!photoPaths.empty()) {
      r.clearScreen();  // Photo always draws on crisp white paper
      if (drawBmpPhoto(r, photoPaths[photoIndex % (int)photoPaths.size()])) {
        if (snap.musicActive) {
          char mpill[96];
          snprintf(mpill, sizeof(mpill), "%s %s",
                   snap.musicPlaying ? "[>]" : "[||]", snap.musicTitle);
          int mw = sw - 36;
          int mx = 18;
          int my = sh - 74;
          uiFillRect(r, mx, my, mw, 30, false);
          r.drawRect(mx, my, mw, 30, true);
          r.drawRect(mx + 1, my + 1, mw - 2, 28, true);
          uiText(r, FONT_SMALL, mx + 10, my + 7, mpill, mw - 20, true, EpdFontFamily::BOLD);
        }
        char pill[64];
        if (sleepCover) {
          snprintf(pill, sizeof(pill), "%s | Sleeping", snap.dateStr);
        } else {
          snprintf(pill, sizeof(pill), "%s | %s | %d%%", snap.timeStr, snap.dateStr, snap.batPct);
        }
        int pw = r.getTextWidth(FONT_SMALL, pill, EpdFontFamily::BOLD) + 20;
        if (pw > sw - 24) pw = sw - 24;
        int px = (sw - pw) / 2;
        int py = sh - 38;
        uiFillRect(r, px, py, pw, 28, false);
        r.drawRect(px, py, pw, 28, true);
        r.drawRect(px + 1, py + 1, pw - 2, 26, true);
        uiText(r, FONT_SMALL, px + 10, py + 6, pill, pw - 20, true, EpdFontFamily::BOLD);
        if (outSnap) { *outSnap = snap; outSnap->valid = false; }
        return;
      }
    }
    // Fall through to Clock + Info if no BMP photos exist yet
  }

  if (outSnap) *outSnap = snap;
  drawScreensaverFromSnapshot(r, snap, sleepCover);
}

void screensaverDumpDebug(const HalGPIO& gpio) {
  pollSht40IfDue(true);
  Serial.printf("[SS_DBG] active=%d usb=%d chargePin=%d jtag=%d timeout=%um style=%s batSleep=%d sht=%d(%.1fC/%.0f%%) photos=%u\n",
                screensaverIsActive() ? 1 : 0,
                screensaverIsUsbPowered(gpio) ? 1 : 0,
                gpio.isUsbConnected() ? 1 : 0,
                usb_serial_jtag_is_connected() ? 1 : 0,
                (unsigned)gConfig.screensaverMin,
                screensaverStyleLabel(gConfig.screensaverStyle),
                gConfig.batteryAutoSleep ? 1 : 0,
                shtValid ? 1 : 0, shtTempC, shtHumPct,
                (unsigned)photoPaths.size());
}
