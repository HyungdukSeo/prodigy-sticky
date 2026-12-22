#include "ui_core.h"
#include "osk.h"
#include "rtc_clock.h"
#include "storage_mgr.h"
#include "korean_font.h"
#include "pepe_chat.h"
#include "notes_app.h"
#include "bus_app.h"
#include "tailscale_mgr.h"
#include "wifi_mgr.h"
#include "ble_kbd.h"
#include "ota_update.h"
#include "usb_msc_mode.h"
#include "screensaver.h"
#include "voice_note.h"

#include <Arduino.h>
#include <WiFi.h>
#include <qrcode.h>
#include <EpdFont.h>
#include <EpdFontFamily.h>

// Built-in EpdFont bitmaps
#include <builtinFonts/notosans_16_regular.h>
#include <builtinFonts/notosans_16_bold.h>
#include <builtinFonts/notosans_14_regular.h>
#include <builtinFonts/notosans_14_bold.h>
#include <builtinFonts/notosans_12_regular.h>
#include <builtinFonts/notosans_12_bold.h>
#include <builtinFonts/ubuntu_10_regular.h>
#include <builtinFonts/ubuntu_10_bold.h>

static EpdFont ns16Regular(&notosans_16_regular);
static EpdFont ns16Bold(&notosans_16_bold);
static EpdFontFamily ns16Family(&ns16Regular, &ns16Bold);

static EpdFont ns14Regular(&notosans_14_regular);
static EpdFont ns14Bold(&notosans_14_bold);
static EpdFontFamily ns14Family(&ns14Regular, &ns14Bold);

static EpdFont ns12Regular(&notosans_12_regular);
static EpdFont ns12Bold(&notosans_12_bold);
static EpdFontFamily ns12Family(&ns12Regular, &ns12Bold);

static EpdFont u10Regular(&ubuntu_10_regular);
static EpdFont u10Bold(&ubuntu_10_bold);
static EpdFontFamily u10Family(&u10Regular, &u10Bold);

// Forward status queries implemented by other modules
extern bool bleIsConnected();
extern bool tailscaleIsConnected();
extern const char* tailscaleStatusShort();
extern void applyOrientation(Orientation o);

static int homeSel = 0;
static int settingsSel = 0;
static bool sdFormatConfirm = false;

void uiSetupFonts(GfxRenderer& r) {
  r.insertFont(FONT_LARGE, ns16Family);
  r.insertFont(FONT_BODY, ns14Family);
  r.insertFont(FONT_UI, ns12Family);
  r.insertFont(FONT_SMALL, u10Family);
}

static bool hasNonAscii(const char* s) {
  if (!s) return false;
  for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
    if (*p >= 0x80) return true;
  }
  return false;
}

void uiText(GfxRenderer& r, int font, int x, int y, const char* text,
            int maxW, bool black, EpdFontFamily::Style style) {
  if (!text || !text[0]) return;
  int sw = r.getScreenWidth();
  int sh = r.getScreenHeight();
  if (x < 0 || x >= sw || y < 0 || y >= sh) return;
  if (maxW <= 0) maxW = sw - x - 5;
  if (maxW <= 0) return;
  if (hasNonAscii(text)) {
    drawUtf8Mono(r, x, y, text, maxW, black);
    return;
  }
  auto clipped = r.truncatedText(font, text, maxW, style);
  if (!clipped.empty()) r.drawText(font, x, y, clipped.c_str(), black, style);
}

void uiRightText(GfxRenderer& r, int font, int rightEdge, int y, const char* text,
                 bool black, EpdFontFamily::Style style, int maxW) {
  if (!text || !text[0]) return;
  int avail = (maxW > 0) ? maxW : (rightEdge - 4);
  if (avail <= 0) return;
  std::string clipped = r.truncatedText(font, text, avail, style);
  if (clipped.empty()) return;
  int tw = r.getTextWidth(font, clipped.c_str(), style);
  if (tw <= 0) tw = 16;
  int x = rightEdge - tw;
  if (x < rightEdge - avail) x = rightEdge - avail;
  if (x < 4) x = 4;
  r.drawText(font, x, y, clipped.c_str(), black, style);
}

void uiLine(GfxRenderer& r, int x1, int y1, int x2, int y2, bool state) {
  int sw = r.getScreenWidth();
  int sh = r.getScreenHeight();
  auto clamp = [](int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); };
  r.drawLine(clamp(x1, 0, sw - 1), clamp(y1, 0, sh - 1),
             clamp(x2, 0, sw - 1), clamp(y2, 0, sh - 1), state);
}

void uiFillRect(GfxRenderer& r, int x, int y, int w, int h, bool state) {
  int sw = r.getScreenWidth();
  int sh = r.getScreenHeight();
  if (x < 0) { w += x; x = 0; }
  if (y < 0) { h += y; y = 0; }
  if (x + w > sw) w = sw - x;
  if (y + h > sh) h = sh - y;
  if (w > 0 && h > 0) r.fillRect(x, y, w, h, state);
}

int uiCenterY(GfxRenderer& r, int font, int rowTop, int rowH) {
  int h = r.getTextHeight(font);
  if (h < 10) h = 14;
  int y = rowTop + (rowH - h) / 2;
  return y < rowTop ? rowTop : y;
}

void uiButton(GfxRenderer& r, int x, int y, int w, int h, const char* label, bool inverted) {
  const bool tc = !gConfig.darkMode;
  if (inverted) {
    uiFillRect(r, x, y, w, h, tc);
  } else {
    uiFillRect(r, x, y, w, h, !tc);
    r.drawRect(x, y, w, h, tc);
  }
  int tw = r.getTextWidth(FONT_SMALL, label);
  int tx = x + (w - tw) / 2;
  if (tx < x + 3) tx = x + 3;
  uiText(r, FONT_SMALL, tx, uiCenterY(r, FONT_SMALL, y, h), label, w - 6, inverted ? !tc : tc);
}

void uiDrawStatusBar(GfxRenderer& r, HalGPIO& gpio, const char* pageTitle) {
  const int sw = r.getScreenWidth();
  const bool tc = !gConfig.darkMode;

  // Right-side status badges: [WiFi] [TS] [KB] [HH:MM] [BAT%]
  char status[64];
  char hhmm[8];
  rtcFormatHHMM(hhmm, sizeof(hhmm));
  int bat = gpio.getBatteryPercentage();
  bool wifiOk = wifiMgrIsConnected();
  const char* wfTag = !wifiMgrIsEnabled() ? "-- " : (wifiOk ? "WF " : "wf ");
  const char* btTag = bleIsConnected() ? "KB " : (bleIsEnabled() ? "bt " : "");

  snprintf(status, sizeof(status), "%s%s%s%s %d%%",
           wfTag,
           tailscaleIsConnected() ? "TS " : "",
           btTag,
           hhmm, bat);

  int rw = r.getTextWidth(FONT_SMALL, status);
  if (rw > sw / 2) rw = sw / 2;
  int leftMaxW = sw - rw - 24;
  if (leftMaxW < 80) leftMaxW = 80;

  char titleBuf[64];
  if (gScreen != AppScreen::HOME) {
    snprintf(titleBuf, sizeof(titleBuf), "< %s", pageTitle ? pageTitle : "Prodigy");
  } else {
    snprintf(titleBuf, sizeof(titleBuf), "%s", pageTitle ? pageTitle : "Prodigy Sticky");
  }

  uiText(r, FONT_SMALL, 10, uiCenterY(r, FONT_SMALL, 0, STATUS_BAR_H),
         titleBuf, leftMaxW, tc, EpdFontFamily::BOLD);
  uiRightText(r, FONT_SMALL, sw - 8, uiCenterY(r, FONT_SMALL, 0, STATUS_BAR_H),
              status, tc, EpdFontFamily::REGULAR, sw / 2);
  uiLine(r, 0, STATUS_BAR_H - 1, sw - 1, STATUS_BAR_H - 1, tc);
}

void uiDrawBottomBar(GfxRenderer& r, const char* b0, const char* b1, const char* b2, const char* b3) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;
  const int y = sh - BOTTOM_BAR_H;

  uiFillRect(r, 0, y, sw, BOTTOM_BAR_H, !tc);
  uiLine(r, 0, y, sw - 1, y, tc);
  const char* labels[4] = { b0, b1, b2, b3 };
  const int slotW = sw / 4;
  for (int i = 0; i < 4; i++) {
    int x0 = i * slotW;
    if (i > 0) uiLine(r, x0, y + 6, x0, sh - 6, tc);
    if (labels[i] && labels[i][0]) {
      int tw = r.getTextWidth(FONT_SMALL, labels[i]);
      int tx = x0 + (slotW - tw) / 2;
      if (tx < x0 + 4) tx = x0 + 4;
      uiText(r, FONT_SMALL, tx, uiCenterY(r, FONT_SMALL, y, BOTTOM_BAR_H), labels[i], slotW - 8, tc);
    }
  }
}

int uiHitBottomBar(GfxRenderer& r, int x, int y) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  if (y < sh - BOTTOM_BAR_H) return -1;
  int idx = x * 4 / sw;
  if (idx < 0) idx = 0;
  if (idx > 3) idx = 3;
  return idx;
}

static GfxRenderer* qrTargetRenderer = nullptr;
static int qrTargetCx = 0;
static int qrTargetYTop = 0;
static int qrTargetMaxSize = 200;

static void qrDisplayCallback(esp_qrcode_handle_t qrcode) {
  if (!qrTargetRenderer || !qrcode) return;
  int size = esp_qrcode_get_size(qrcode);
  int quiet = 2;
  int modules = size + quiet * 2;
  int scale = qrTargetMaxSize / modules;
  if (scale < 2) scale = 2;
  int totalPx = modules * scale;
  int x0 = qrTargetCx - totalPx / 2;
  int y0 = qrTargetYTop;

  // Always draw dark modules on white background for reliable phone scanning
  uiFillRect(*qrTargetRenderer, x0, y0, totalPx, totalPx, false);
  for (int my = 0; my < size; my++) {
    for (int mx = 0; mx < size; mx++) {
      if (esp_qrcode_get_module(qrcode, mx, my)) {
        uiFillRect(*qrTargetRenderer, x0 + (mx + quiet) * scale, y0 + (my + quiet) * scale, scale, scale, true);
      }
    }
  }
}

void uiDrawQrCode(GfxRenderer& r, const char* data, int cx, int yTop, int maxSize) {
  if (!data || !data[0]) return;
  qrTargetRenderer = &r;
  qrTargetCx = cx;
  qrTargetYTop = yTop;
  qrTargetMaxSize = maxSize;
  esp_qrcode_config_t cfg = ESP_QRCODE_CONFIG_DEFAULT();
  cfg.display_func = qrDisplayCallback;
  cfg.max_qrcode_version = 10;
  cfg.qrcode_ecc_level = ESP_QRCODE_ECC_LOW;
  esp_qrcode_generate(&cfg, data);
  qrTargetRenderer = nullptr;
}

// ===========================================================================
// HOME SCREEN (6-App Responsive 2x3 / 3x2 Touch Grid)
// ===========================================================================

struct HomeAppDef {
  const char* title;
  const char* subtitle;
  AppScreen target;
};

static constexpr int HOME_APP_COUNT = 6;
static const HomeAppDef HOME_APPS[HOME_APP_COUNT] = {
  { "Terminal",  "SSH / Telnet",      AppScreen::TERMINAL_LIST },
  { "PePe Chat", "AI Chat",           AppScreen::PEPE_CHAT },
  { "Notes",     "Memo & Voice",      AppScreen::NOTES_LIST },
  { "대중교통",  "Bus / Subway",      AppScreen::BUS_STOPS },
  { "SD Apps",   "Sudoku & Sideload", AppScreen::SD_APPS },
  { "Settings",  "Wi-Fi / TS / BT",   AppScreen::SETTINGS },
};

static void homeGridMetrics(GfxRenderer& r, int& cols, int& rows, int& gx, int& gy, int& cw, int& ch) {
  int sw = r.getScreenWidth();
  int sh = r.getScreenHeight();
  if (sw > sh) {
    cols = 3;
    rows = 2;
  } else {
    cols = 2;
    rows = 3;
  }
  int pad = 14;
  gx = pad;
  gy = STATUS_BAR_H + 14;
  int availW = sw - pad * 2;
  int availH = sh - gy - BOTTOM_BAR_H - 14;
  cw = availW / cols;
  ch = availH / rows;
}

void drawHomeScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);

  uiDrawStatusBar(r, gpio, "Prodigy Sticky");

  int cols, rows, gx, gy, cw, ch;
  homeGridMetrics(r, cols, rows, gx, gy, cw, ch);

  for (int i = 0; i < HOME_APP_COUNT; i++) {
    int c = i % cols;
    int row = i / cols;
    int x = gx + c * cw + 5;
    int y = gy + row * ch + 5;
    int w = cw - 10;
    int h = ch - 10;
    bool sel = (i == homeSel);

    if (sel) {
      uiFillRect(r, x, y, w, h, tc);
    } else {
      r.drawRect(x, y, w, h, tc);
      r.drawRect(x + 1, y + 1, w - 2, h - 2, tc);
    }

    // Dynamic subtitle for status-rich tiles
    char sub[40];
    if (i == 1) {
      snprintf(sub, sizeof(sub), "%s", pepeChatStatusShort());
    } else if (i == 2) {
      snprintf(sub, sizeof(sub), "%d notes", notesCount());
    } else if (i == 3) {
      snprintf(sub, sizeof(sub), "%s", busStatusShort());
    } else if (i == 4) {
      snprintf(sub, sizeof(sub), "%s", storageIsSdReady() ? "Sudoku / SD" : "Sudoku");
    } else {
      snprintf(sub, sizeof(sub), "%s", HOME_APPS[i].subtitle);
    }

    const char* rawTitle = HOME_APPS[i].title;
    bool useKorTitle = hasNonAscii(rawTitle) && koreanFontLoaded();
    if (hasNonAscii(rawTitle) && !koreanFontLoaded()) rawTitle = "Transit";

    int th1 = useKorTitle ? 32 : r.getTextHeight(FONT_BODY);
    int th2 = r.getTextHeight(FONT_SMALL);
    int gap = 8;
    int blockH = th1 + gap + th2;
    int titleY = y + (h - blockH) / 2;
    int subY = titleY + th1 + gap;

    if (useKorTitle) {
      int kPx = 0;
      const char* kp = rawTitle;
      while (*kp) {
        uint32_t cp = nextUtf8Codepoint(kp);
        kPx += (cp >= 0x3131 && cp <= 0xD7A3) ? 32 : 16;
      }
      int scale = (kPx <= w - 12) ? 2 : 1;
      if (scale == 1) {
        kPx /= 2;
        th1 = 16;
        blockH = th1 + gap + th2;
        titleY = y + (h - blockH) / 2;
        subY = titleY + th1 + gap;
      }
      int tx = x + (w - kPx) / 2;
      if (tx < x + 6) tx = x + 6;
      drawUtf8MonoScaled(r, tx, titleY, rawTitle, w - 12, sel ? !tc : tc, scale);
    } else {
      std::string tClip = r.truncatedText(FONT_BODY, rawTitle, w - 12, EpdFontFamily::BOLD);
      int tw = r.getTextWidth(FONT_BODY, tClip.c_str(), EpdFontFamily::BOLD);
      int tx = x + (w - tw) / 2;
      if (tx < x + 6) tx = x + 6;
      r.drawText(FONT_BODY, tx, titleY, tClip.c_str(), sel ? !tc : tc, EpdFontFamily::BOLD);
    }

    std::string sClip = r.truncatedText(FONT_SMALL, sub, w - 10);
    int stw = r.getTextWidth(FONT_SMALL, sClip.c_str());
    int stx = x + (w - stw) / 2;
    if (stx < x + 5) stx = x + 5;
    r.drawText(FONT_SMALL, stx, subY, sClip.c_str(), sel ? !tc : tc);
  }

  uiDrawBottomBar(r, "Rotate", "Next", "Refresh", "Open");
}

static void activateHomeItem(int idx) {
  if (idx < 0 || idx >= HOME_APP_COUNT) return;
  gScreen = HOME_APPS[idx].target;
  gScreenDirty = true;
}

void handleHomeTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) {
      gConfig.gyroAuto = false;
      Orientation next = (Orientation)(((int)gConfig.orientation + 1) % 4);
      applyOrientation(next);
      storageSaveConfig(gConfig);
    }
    else if (bar == 1) { homeSel = (homeSel + 1) % HOME_APP_COUNT; gScreenDirty = true; }
    else if (bar == 2) { gForceFullRefresh = true; gScreenDirty = true; }
    else if (bar == 3) { activateHomeItem(homeSel); }
    return;
  }

  int cols, rows, gx, gy, cw, ch;
  homeGridMetrics(r, cols, rows, gx, gy, cw, ch);
  if (x >= gx && y >= gy) {
    int c = (x - gx) / cw;
    int row = (y - gy) / ch;
    if (c >= 0 && c < cols && row >= 0 && row < rows) {
      int idx = row * cols + c;
      if (idx >= 0 && idx < HOME_APP_COUNT) {
        homeSel = idx;
        activateHomeItem(idx);
      }
    }
  }
}

void handleHomeKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  if (ev.hidCode == HID_KEY_UP || ev.hidCode == HID_KEY_LEFT) {
    homeSel = (homeSel + HOME_APP_COUNT - 1) % HOME_APP_COUNT;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_DOWN || ev.hidCode == HID_KEY_RIGHT || ev.hidCode == HID_KEY_TAB) {
    homeSel = (homeSel + 1) % HOME_APP_COUNT;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
    activateHomeItem(homeSel);
  }
}

// ===========================================================================
// SETTINGS SCREEN
// ===========================================================================

static const char* SETTINGS_LABELS[] = {
  "Wi-Fi",
  "Tailscale VPN",
  "Bluetooth KB",
  "Gyro Auto-Rotate",
  "Orientation",
  "Dark Mode",
  "PePe AI Chat URL",
  "Transit (Bus/Subway)",
  "Transit API Key",
  "Tailscale Auto-Connect",
  "SD Upload Server",
  "USB Drive (SD)",
  "Firmware Update (SD)",
  "Screensaver Timeout",
  "Screensaver Style",
  "Battery Auto-Sleep",
  "Start Screensaver",
  "Voice STT Engine",
  "STT API Key",
  "STT Custom URL",
  "Korean SD Font",
  "Format microSD (FAT32)",
  "Full Screen Refresh",
};
static constexpr int SETTINGS_COUNT = (int)(sizeof(SETTINGS_LABELS) / sizeof(SETTINGS_LABELS[0]));

void drawSettingsScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);
  uiDrawStatusBar(r, gpio, "Settings");

  const int listTop = STATUS_BAR_H + 8;
  const int lineH = (sh >= 600) ? 42 : 36;
  int maxVis = (sh - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;
  int startIdx = 0;
  if (settingsSel >= maxVis) startIdx = settingsSel - maxVis + 1;

  const int leftMaxW = sw * 48 / 100 - 16;
  const int rightMaxW = sw * 48 / 100 - 12;

  for (int i = 0; i < maxVis && (startIdx + i) < SETTINGS_COUNT; i++) {
    int idx = startIdx + i;
    int y = listTop + i * lineH;
    bool sel = (idx == settingsSel);
    int ty = uiCenterY(r, FONT_UI, y, lineH - 2);

    if (sel) uiFillRect(r, 6, y, sw - 12, lineH - 2, tc);
    uiText(r, FONT_UI, 14, ty, SETTINGS_LABELS[idx], leftMaxW, sel ? !tc : tc);

    char val[64] = "";
    switch (idx) {
      case 0:
        if (!wifiMgrIsEnabled()) strcpy(val, "OFF >");
        else if (WiFi.status() == WL_CONNECTED) snprintf(val, sizeof(val), "%s >", WiFi.SSID().c_str());
        else strcpy(val, "ON (Disc) >");
        break;
      case 1: snprintf(val, sizeof(val), "%s >", tailscaleStatusShort()); break;
      case 2:
        if (!bleIsEnabled()) strcpy(val, "OFF >");
        else strcpy(val, bleIsConnected() ? "Connected >" : "ON (Pair) >");
        break;
      case 3: strcpy(val, gConfig.gyroAuto ? "ON" : "OFF"); break;
      case 4:
        switch (gConfig.orientation) {
          case Orientation::PORTRAIT: strcpy(val, "Portrait"); break;
          case Orientation::LANDSCAPE_CW: strcpy(val, "Landscape CW"); break;
          case Orientation::PORTRAIT_INV: strcpy(val, "Inverted"); break;
          case Orientation::LANDSCAPE_CCW: strcpy(val, "Landscape CCW"); break;
        }
        break;
      case 5: strcpy(val, gConfig.darkMode ? "Dark" : "Light"); break;
      case 6: strncpy(val, gConfig.pepeUrl, sizeof(val) - 1); break;
      case 7: snprintf(val, sizeof(val), "%u / %d >", (unsigned)gConfig.busStops.size(), MAX_BUS_STOPS); break;
      case 8: strcpy(val, gConfig.busApiKey[0] ? "Configured" : "Default"); break;
      case 9: strcpy(val, gConfig.tailscaleAutoConnect ? "ON" : "OFF"); break;
      case 10: strncpy(val, otaServerUrlShort().c_str(), sizeof(val) - 1); break;
      case 11: strcpy(val, storageIsSdReady() ? "Mount PC >" : "No SD"); break;
      case 12: strcpy(val, "Open >"); break;
      case 13: strcpy(val, screensaverTimeoutLabel(gConfig.screensaverMin)); break;
      case 14: strcpy(val, screensaverStyleLabel(gConfig.screensaverStyle)); break;
      case 15: strcpy(val, gConfig.batteryAutoSleep ? "ON (Hybrid)" : "OFF (Clock)"); break;
      case 16: strcpy(val, "Preview >"); break;
      case 17: strcpy(val, voiceSttProviderLabel(gConfig.sttProvider)); break;
      case 18: strcpy(val, gConfig.sttApiKey[0] ? "Configured" : "Not Set"); break;
      case 19: strncpy(val, gConfig.sttUrl[0] ? gConfig.sttUrl : "(Custom only)", sizeof(val) - 1); break;
      case 20: strcpy(val, koreanFontLoaded() ? "Loaded (PSRAM)" : "Not on SD"); break;
      case 21: strcpy(val, sdFormatConfirm ? "TAP AGAIN!" : (storageIsSdReady() ? "SD Mounted" : "No/Raw SD")); break;
      case 22: strcpy(val, "Tap to clear"); break;
    }
    uiRightText(r, FONT_SMALL, sw - 14, uiCenterY(r, FONT_SMALL, y, lineH - 2), val,
                sel ? !tc : tc, EpdFontFamily::REGULAR, rightMaxW);
  }

  uiDrawBottomBar(r, "Up", "Down", "Home", "Toggle");
}

static void toggleSetting(int idx) {
  if (idx != 21) sdFormatConfirm = false;
  switch (idx) {
    case 0:
      sdFormatConfirm = false;
      gScreen = AppScreen::WIFI;
      break;
    case 1:
      sdFormatConfirm = false;
      gScreen = AppScreen::TAILSCALE;
      break;
    case 2:
      sdFormatConfirm = false;
      gScreen = AppScreen::BLUETOOTH;
      break;
    case 3:
      gConfig.gyroAuto = !gConfig.gyroAuto;
      storageSaveConfig(gConfig);
      break;
    case 4:
      gConfig.gyroAuto = false;
      applyOrientation((Orientation)(((int)gConfig.orientation + 1) % 4));
      storageSaveConfig(gConfig);
      break;
    case 5:
      gConfig.darkMode = !gConfig.darkMode;
      gForceFullRefresh = true;
      storageSaveConfig(gConfig);
      break;
    case 6:
      gTextInput.open("PePe AI Chat URL (?k=...)", gConfig.pepeUrl, false, [](const std::string& v) {
        if (!v.empty()) {
          strncpy(gConfig.pepeUrl, v.c_str(), sizeof(gConfig.pepeUrl) - 1);
          gConfig.pepeUrl[sizeof(gConfig.pepeUrl) - 1] = '\0';
          storageSaveConfig(gConfig);
        }
      });
      break;
    case 7:
      gScreen = AppScreen::BUS_STOPS;
      break;
    case 8:
      gTextInput.open("Transit API Key (data.go.kr)", gConfig.busApiKey, false, [](const std::string& v) {
        strncpy(gConfig.busApiKey, v.c_str(), sizeof(gConfig.busApiKey) - 1);
        gConfig.busApiKey[sizeof(gConfig.busApiKey) - 1] = '\0';
        storageSaveConfig(gConfig);
      });
      break;
    case 9:
      gConfig.tailscaleAutoConnect = !gConfig.tailscaleAutoConnect;
      storageSaveConfig(gConfig);
      if (gConfig.tailscaleAutoConnect && wifiMgrIsEnabled() && wifiMgrIsConnected() && !tailscaleIsConnected()) {
        tailscaleStart();
      }
      break;
    case 10:
      sdFormatConfirm = false;
      otaServerToggle();
      break;
    case 11:
      sdFormatConfirm = false;
      {
        extern GfxRenderer gRenderer;
        extern HalGPIO gGpio;
        usbMscRunBlocking(gRenderer, gGpio);
      }
      return;
    case 12:
      sdFormatConfirm = false;
      gScreen = AppScreen::OTA_UPDATE;
      break;
    case 13:
      sdFormatConfirm = false;
      gConfig.screensaverMin = screensaverNextTimeout(gConfig.screensaverMin);
      storageSaveConfig(gConfig);
      break;
    case 14:
      sdFormatConfirm = false;
      gConfig.screensaverStyle = (uint8_t)((gConfig.screensaverStyle + 1) % 3);
      storageSaveConfig(gConfig);
      break;
    case 15:
      sdFormatConfirm = false;
      gConfig.batteryAutoSleep = !gConfig.batteryAutoSleep;
      storageSaveConfig(gConfig);
      break;
    case 16:
      sdFormatConfirm = false;
      screensaverEnter();
      return;
    case 17:
      sdFormatConfirm = false;
      voiceSttCycleProvider();
      break;
    case 18:
      sdFormatConfirm = false;
      gTextInput.open("STT API Key (Groq/OpenAI/Gemini)", gConfig.sttApiKey, false, [](const std::string& v) {
        strncpy(gConfig.sttApiKey, v.c_str(), sizeof(gConfig.sttApiKey) - 1);
        gConfig.sttApiKey[sizeof(gConfig.sttApiKey) - 1] = '\0';
        storageSaveConfig(gConfig);
      });
      break;
    case 19:
      sdFormatConfirm = false;
      gTextInput.open("Custom Whisper URL (http://...)", gConfig.sttUrl, false, [](const std::string& v) {
        strncpy(gConfig.sttUrl, v.c_str(), sizeof(gConfig.sttUrl) - 1);
        gConfig.sttUrl[sizeof(gConfig.sttUrl) - 1] = '\0';
        storageSaveConfig(gConfig);
      });
      break;
    case 20:
      sdFormatConfirm = false;
      koreanFontBegin();
      break;
    case 21:
      if (!sdFormatConfirm) {
        sdFormatConfirm = true;
      } else {
        sdFormatConfirm = false;
        storageFormatSdFat32();
      }
      break;
    case 22:
      sdFormatConfirm = false;
      gForceFullRefresh = true;
      break;
  }
  gScreenDirty = true;
}

void handleSettingsTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) { sdFormatConfirm = false; settingsSel = (settingsSel + SETTINGS_COUNT - 1) % SETTINGS_COUNT; gScreenDirty = true; }
    else if (bar == 1) { sdFormatConfirm = false; settingsSel = (settingsSel + 1) % SETTINGS_COUNT; gScreenDirty = true; }
    else if (bar == 2) { sdFormatConfirm = false; gScreen = AppScreen::HOME; gScreenDirty = true; }
    else if (bar == 3) { toggleSetting(settingsSel); }
    return;
  }
  const int listTop = STATUS_BAR_H + 8;
  const int lineH = (r.getScreenHeight() >= 600) ? 42 : 36;
  int maxVis = (r.getScreenHeight() - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;
  int startIdx = (settingsSel >= maxVis) ? (settingsSel - maxVis + 1) : 0;
  if (y >= listTop && y < r.getScreenHeight() - BOTTOM_BAR_H) {
    int row = (y - listTop) / lineH;
    if (row >= 0 && row < maxVis) {
      int idx = startIdx + row;
      if (idx >= 0 && idx < SETTINGS_COUNT) {
        settingsSel = idx;
        toggleSetting(idx);
      }
    }
  }
}

void handleSettingsKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  if (ev.hidCode == HID_KEY_ESCAPE) { sdFormatConfirm = false; gScreen = AppScreen::HOME; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_UP) { sdFormatConfirm = false; settingsSel = (settingsSel + SETTINGS_COUNT - 1) % SETTINGS_COUNT; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_DOWN) { sdFormatConfirm = false; settingsSel = (settingsSel + 1) % SETTINGS_COUNT; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') { toggleSetting(settingsSel); }
}

// ===========================================================================
// QUICK SETTINGS OVERLAY (Swipe Down from Status Bar on ANY Screen!)
// ===========================================================================

static bool qsOpen = false;
static bool qsSleepReq = false;

bool quickSettingsIsOpen() { return qsOpen; }
void quickSettingsOpen() { qsOpen = true; gScreenDirty = true; }
void quickSettingsClose() { if (qsOpen) { qsOpen = false; gScreenDirty = true; } }
bool quickSettingsConsumeSleepRequest() {
  if (!qsSleepReq) return false;
  qsSleepReq = false;
  return true;
}

static void qsMetrics(GfxRenderer& r, int& px, int& py, int& pw, int& ph, int& cols, int& rows,
                      int& gridTop, int& gridH) {
  int sw = r.getScreenWidth();
  int sh = r.getScreenHeight();
  pw = sw - 24;
  if (sw > sh) {
    cols = 4;
    rows = 2;
    ph = 216;
  } else {
    cols = 2;
    rows = 4;
    ph = 328;
  }
  px = 12;
  py = STATUS_BAR_H + 8;
  gridTop = py + 38;
  gridH = ph - 46;
}

void drawQuickSettings(GfxRenderer& r, HalGPIO& gpio) {
  (void)gpio;
  if (!qsOpen) return;
  const bool tc = !gConfig.darkMode;
  int px, py, pw, ph, cols, rows, gridTop, gridH;
  qsMetrics(r, px, py, pw, ph, cols, rows, gridTop, gridH);

  // Panel background & double border
  uiFillRect(r, px, py, pw, ph, !tc);
  r.drawRect(px, py, pw, ph, tc);
  r.drawRect(px + 1, py + 1, pw - 2, ph - 2, tc);

  uiText(r, FONT_SMALL, px + 12, py + 8, "Quick Settings (Swipe Up to Close)", pw - 24, tc, EpdFontFamily::BOLD);
  uiLine(r, px + 8, py + 30, px + pw - 8, py + 30, tc);

  const int tw = (pw - 16) / cols;
  const int th = gridH / rows;

  const char* titles[8] = {
    wifiMgrIsEnabled() ? "Wi-Fi: ON" : "Wi-Fi: OFF",
    !wifiMgrIsEnabled() ? "TS (No WF)" : (tailscaleIsConnected() ? "Tailscale" : "Start TS"),
    bleIsEnabled() ? (bleIsConnected() ? "BT: CONN" : "BT: ON") : "BT: OFF",
    gConfig.gyroAuto ? "Gyro: AUTO" : "Gyro: LOCK",
    "Rotate 90",
    gConfig.darkMode ? "Dark Mode" : "Light Mode",
    "Clean E-Ink",
    "Sleep Now"
  };
  bool activeFlags[8] = {
    wifiMgrIsEnabled(),
    tailscaleIsConnected(),
    bleIsEnabled(),
    gConfig.gyroAuto,
    false,
    gConfig.darkMode,
    false,
    false
  };

  for (int i = 0; i < 8; i++) {
    int c = i % cols;
    int row = i / cols;
    int tx = px + 8 + c * tw + 4;
    int ty = gridTop + row * th + 4;
    uiButton(r, tx, ty, tw - 8, th - 8, titles[i], activeFlags[i]);
  }
}

void handleQuickSettingsTap(GfxRenderer& r, int x, int y) {
  if (!qsOpen) return;
  int px, py, pw, ph, cols, rows, gridTop, gridH;
  qsMetrics(r, px, py, pw, ph, cols, rows, gridTop, gridH);

  // Tap outside panel closes overlay
  if (x < px || x > px + pw || y < py || y > py + ph) {
    quickSettingsClose();
    return;
  }
  if (y < gridTop) {
    quickSettingsClose();
    return;
  }
  int c = (x - (px + 8)) / ((pw - 16) / cols);
  int row = (y - gridTop) / (gridH / rows);
  if (c < 0) c = 0;
  if (c >= cols) c = cols - 1;
  if (row < 0) row = 0;
  if (row >= rows) row = rows - 1;
  int idx = row * cols + c;

  switch (idx) {
    case 0:
      wifiMgrSetEnabled(!wifiMgrIsEnabled());
      break;
    case 1:
      if (tailscaleIsConnected()) tailscaleStop();
      else if (wifiMgrIsEnabled()) tailscaleStart();
      break;
    case 2:
      bleSetEnabled(!bleIsEnabled());
      break;
    case 3:
      gConfig.gyroAuto = !gConfig.gyroAuto;
      storageSaveConfig(gConfig);
      break;
    case 4:
      gConfig.gyroAuto = false;
      applyOrientation((Orientation)(((int)gConfig.orientation + 1) % 4));
      storageSaveConfig(gConfig);
      break;
    case 5:
      gConfig.darkMode = !gConfig.darkMode;
      gForceFullRefresh = true;
      storageSaveConfig(gConfig);
      break;
    case 6:
      quickSettingsClose();
      gForceFullRefresh = true;
      gScreenDirty = true;
      return;
    case 7:
      quickSettingsClose();
      qsSleepReq = true;
      return;
  }
  gScreenDirty = true;
}

void handleQuickSettingsKey(const KeyEvent& ev) {
  if (!qsOpen || !ev.pressed) return;
  if (ev.hidCode == HID_KEY_ESCAPE || ev.hidCode == HID_KEY_ENTER || ev.hidCode == HID_KEY_UP) {
    quickSettingsClose();
  }
}
