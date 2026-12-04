#include "wifi_mgr.h"
#include "ui_core.h"
#include "osk.h"
#include "storage_mgr.h"
#include "rtc_clock.h"
#include "tailscale_mgr.h"
#include "screensaver.h"
#include "voice_note.h"

#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include <algorithm>
#include <cstring>
#include <vector>

struct ScannedAp {
  std::string ssid;
  int rssi = -100;
  bool encrypted = false;
  bool saved = false;
};

static std::vector<ScannedAp> apList;
static int apSel = 0;
static bool scanning = false;
static unsigned long scanStartMs = 0;
static unsigned long lastScanDoneMs = 0;
static bool scanPausedAutoReconnect = false;
static uint8_t scanRetriesLeft = 0;
static unsigned long scanRetryAtMs = 0;
static bool connecting = false;
static bool connectingIsAuto = false;
static unsigned long connectStartMs = 0;
static std::string pendingSsid;
static std::string pendingPass;
static std::string statusLine = "Ready";
static bool ntpSyncedOnce = false;

// Smart fallback: when the active/saved AP disappears, scan in the background,
// automatically roam to another saved AP if one is in range, and only open the
// Wi-Fi Manager screen when NO saved AP is available (without interrupting work).
static bool wasConnectedEver = false;
static unsigned long disconnectedSinceMs = 0;
static bool fallbackScanActive = false;
static bool fallbackPromptDone = false;
static bool pendingOpenWifiScreen = false;
static std::vector<std::string> fallbackTriedSsids;

static bool isTriedSsid(const std::string& ssid) {
  for (const auto& s : fallbackTriedSsids) {
    if (s == ssid) return true;
  }
  return false;
}

static bool canAutoOpenWifiScreen() {
  if (screensaverIsActive()) return false;
  if (gTextInput.isOpen()) return false;
  if (quickSettingsIsOpen()) return false;
  if (voiceNoteIsBusy() || voiceNoteOverlayActive()) return false;
  if (gScreen == AppScreen::NOTES_EDIT ||
      gScreen == AppScreen::TERMINAL_SESSION ||
      gScreen == AppScreen::SUDOKU ||
      gScreen == AppScreen::VOICE_NOTE ||
      gScreen == AppScreen::OTA_UPDATE ||
      gScreen == AppScreen::SCREENSAVER) {
    return false;
  }
  return true;
}

static void openWifiScreenNowOrLater() {
  if (gScreen == AppScreen::WIFI) {
    gScreenDirty = true;
    return;
  }
  if (canAutoOpenWifiScreen()) {
    pendingOpenWifiScreen = false;
    gScreen = AppScreen::WIFI;
    gScreenDirty = true;
    Serial.println("[WIFI] No saved AP in range -> opening Wi-Fi scan screen");
  } else {
    pendingOpenWifiScreen = true;
    Serial.println("[WIFI] No saved AP in range -> deferred Wi-Fi screen until user is idle");
  }
}

static const WifiProfile* findSavedWifi(const char* ssid) {
  for (const auto& wp : gConfig.wifiList) {
    if (strcmp(wp.ssid, ssid) == 0) return &wp;
  }
  return nullptr;
}

static void saveWifiCred(const char* ssid, const char* pass) {
  for (auto& wp : gConfig.wifiList) {
    if (strcmp(wp.ssid, ssid) == 0) {
      strncpy(wp.pass, pass, sizeof(wp.pass) - 1);
      wp.pass[sizeof(wp.pass) - 1] = '\0';
      strncpy(gConfig.lastWifiSsid, ssid, sizeof(gConfig.lastWifiSsid) - 1);
      storageSaveConfig(gConfig);
      return;
    }
  }
  if ((int)gConfig.wifiList.size() >= MAX_WIFI_PROFILES) {
    gConfig.wifiList.erase(gConfig.wifiList.begin());
  }
  WifiProfile wp;
  strncpy(wp.ssid, ssid, sizeof(wp.ssid) - 1);
  strncpy(wp.pass, pass, sizeof(wp.pass) - 1);
  gConfig.wifiList.push_back(wp);
  strncpy(gConfig.lastWifiSsid, ssid, sizeof(gConfig.lastWifiSsid) - 1);
  storageSaveConfig(gConfig);
}

static void beginConnect(const std::string& ssid, const std::string& pass, bool isAuto = false) {
  if (!gConfig.wifiEnabled) {
    gConfig.wifiEnabled = true;
    storageSaveConfig(gConfig);
    WiFi.mode(WIFI_STA);
  }
  // Stop any active scan before connecting so esp_wifi does not reject STA connect
  if (scanning || scanRetryAtMs != 0) {
    esp_wifi_scan_stop();
    WiFi.scanDelete();
    scanning = false;
    scanRetryAtMs = 0;
    scanRetriesLeft = 0;
  }
  fallbackScanActive = false;
  pendingOpenWifiScreen = false;
  if (!isAuto) {
    fallbackPromptDone = false;
    fallbackTriedSsids.clear();
  }
  scanPausedAutoReconnect = false;
  WiFi.setAutoReconnect(true);
  pendingSsid = ssid;
  pendingPass = pass;
  connecting = true;
  connectingIsAuto = isAuto;
  connectStartMs = millis();
  statusLine = "Connecting to " + ssid + "...";
  WiFi.disconnect(false);
  WiFi.begin(ssid.c_str(), pass.empty() ? nullptr : pass.c_str());
  gScreenDirty = true;
}

static void autoConnectSavedWifi() {
  if (gConfig.lastWifiSsid[0]) {
    if (const WifiProfile* wp = findSavedWifi(gConfig.lastWifiSsid)) {
      Serial.printf("[WIFI] Auto-connecting to %s\n", wp->ssid);
      beginConnect(wp->ssid, wp->pass, true);
      return;
    }
  }
  if (!gConfig.wifiList.empty()) {
    beginConnect(gConfig.wifiList[0].ssid, gConfig.wifiList[0].pass, true);
  }
}

void wifiMgrBegin() {
  if (!gConfig.wifiEnabled) {
    WiFi.mode(WIFI_OFF);
    statusLine = "Wi-Fi OFF";
    Serial.println("[WIFI] Booted with Wi-Fi OFF");
    return;
  }
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  autoConnectSavedWifi();
}

bool wifiMgrIsEnabled() {
  return gConfig.wifiEnabled;
}

void wifiMgrSetEnabled(bool en) {
  if (gConfig.wifiEnabled == en) {
    if (!en) statusLine = "Wi-Fi OFF";
    gScreenDirty = true;
    return;
  }
  gConfig.wifiEnabled = en;
  storageSaveConfig(gConfig);

  if (!en) {
    Serial.println("[WIFI] Turning Wi-Fi OFF...");
    tailscaleNotifyWifiOff();
    esp_wifi_scan_stop();
    scanning = false;
    scanRetryAtMs = 0;
    scanRetriesLeft = 0;
    scanPausedAutoReconnect = false;
    fallbackScanActive = false;
    fallbackPromptDone = false;
    pendingOpenWifiScreen = false;
    fallbackTriedSsids.clear();
    wasConnectedEver = false;
    disconnectedSinceMs = 0;
    connecting = false;
    connectingIsAuto = false;
    apList.clear();
    WiFi.scanDelete();
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(true, false);
    WiFi.mode(WIFI_OFF);
    statusLine = "Wi-Fi OFF";
  } else {
    Serial.println("[WIFI] Turning Wi-Fi ON...");
    fallbackScanActive = false;
    fallbackPromptDone = false;
    pendingOpenWifiScreen = false;
    fallbackTriedSsids.clear();
    disconnectedSinceMs = 0;
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    statusLine = "Wi-Fi ON";
    autoConnectSavedWifi();
  }
  gScreenDirty = true;
}

bool wifiMgrIsConnected() {
  return gConfig.wifiEnabled && (WiFi.status() == WL_CONNECTED);
}

static int startScanAttempt() {
  if ((WiFi.getMode() & WIFI_MODE_STA) == 0) {
    WiFi.mode(WIFI_STA);
  }

  // Stop any lingering IDF scan and clear stale Arduino scan bits
  esp_wifi_scan_stop();
  WiFi.scanDelete();

  // ESP32-S3 rejects esp_wifi_scan_start() with ESP_ERR_WIFI_STATE while STA is
  // executing a background connect/auto-reconnect search scan (can last 3-4s when
  // the saved AP is out of range). When NOT connected, a fast stop+start resets
  // only the Wi-Fi MAC state machine to clean idle STA_STARTED in ~60ms so the
  // scan starts immediately on attempt #1 without disturbing any active link!
  const bool wasConnected = (WiFi.status() == WL_CONNECTED);
  if (!wasConnected && !scanPausedAutoReconnect) {
    WiFi.setAutoReconnect(false);
    connecting = false;
    esp_wifi_disconnect();
    esp_wifi_stop();
    delay(20);
    esp_wifi_start();
    delay(40);
    scanPausedAutoReconnect = true;
  }

  // 120ms max per channel (~1.6s total) for fast, reliable 2.4GHz AP discovery
  int16_t rc = WiFi.scanNetworks(true, false, false, 120);
  Serial.printf("[WIFI] scan start rc=%d connected=%d retriesLeft=%u\n",
                (int)rc, wasConnected ? 1 : 0, (unsigned)scanRetriesLeft);
  return rc;
}

static void startScanInternal(bool isFallback) {
  if (!gConfig.wifiEnabled) {
    statusLine = "Wi-Fi OFF - tap 'Wi-Fi ON' first";
    gScreenDirty = true;
    return;
  }
  if ((scanning && (millis() - scanStartMs) < 10000) || scanRetryAtMs != 0) {
    if (isFallback) fallbackScanActive = true;
    return;
  }

  fallbackScanActive = isFallback;
  scanRetryAtMs = 0;
  scanRetriesLeft = 8;
  statusLine = isFallback ? "Searching saved Wi-Fi..." : "Scanning 2.4GHz APs...";

  int rc = startScanAttempt();
  if (rc == WIFI_SCAN_RUNNING || rc >= 0) {
    scanning = true;
    scanStartMs = millis();
  } else {
    scanning = false;
    scanRetryAtMs = millis() + 350;
  }
  if (!isFallback || gScreen == AppScreen::WIFI) gScreenDirty = true;
}

void wifiMgrStartScan() {
  pendingOpenWifiScreen = false;
  startScanInternal(false);
}

void wifiMgrOnEnterScreen() {
  if (!gConfig.wifiEnabled) return;
  pendingOpenWifiScreen = false;
  // If a fallback/background scan just populated apList within the last 8s, show it immediately!
  if (!apList.empty() && lastScanDoneMs != 0 && (millis() - lastScanDoneMs) < 8000) {
    gScreenDirty = true;
    return;
  }
  startScanInternal(false);
}

void wifiMgrLoop() {
  if (!gConfig.wifiEnabled) return;

  // Execute deferred non-blocking scan retry if scheduled
  if (scanRetryAtMs != 0 && (long)(millis() - scanRetryAtMs) >= 0) {
    scanRetryAtMs = 0;
    int rc = startScanAttempt();
    if (rc == WIFI_SCAN_RUNNING || rc >= 0) {
      scanning = true;
      scanStartMs = millis();
      statusLine = "Scanning 2.4GHz APs...";
    } else if (scanRetriesLeft > 0) {
      scanRetriesLeft--;
      scanRetryAtMs = millis() + 350;
    } else {
      bool wasFb = fallbackScanActive;
      fallbackScanActive = false;
      scanning = false;
      statusLine = "Scan failed - tap Scan to retry";
      Serial.println("[WIFI] Scan failed after all retries");
      if (wasFb) {
        fallbackPromptDone = true;
        openWifiScreenNowOrLater();
      } else if (gScreen == AppScreen::WIFI) {
        gScreenDirty = true;
      }
    }
  }

  if (scanning) {
    int n = WiFi.scanComplete();
    if (n == WIFI_SCAN_RUNNING && (millis() - scanStartMs) > 10000) {
      esp_wifi_scan_stop();
      WiFi.scanDelete();
      n = WIFI_SCAN_FAILED;
    }
    if (n >= 0) {
      apList.clear();
      for (int i = 0; i < n; i++) {
        String s = WiFi.SSID(i);
        if (s.isEmpty()) continue;
        std::string ss = s.c_str();
        int rssi = WiFi.RSSI(i);
        bool enc = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
        bool dup = false;
        for (auto& existing : apList) {
          if (existing.ssid == ss) {
            if (rssi > existing.rssi) existing.rssi = rssi;
            dup = true;
            break;
          }
        }
        if (!dup) {
          ScannedAp ap;
          ap.ssid = ss;
          ap.rssi = rssi;
          ap.encrypted = enc;
          ap.saved = (findSavedWifi(ss.c_str()) != nullptr);
          apList.push_back(ap);
        }
      }
      std::sort(apList.begin(), apList.end(), [](const ScannedAp& a, const ScannedAp& b) {
        if (a.saved != b.saved) return a.saved > b.saved;
        return a.rssi > b.rssi;
      });
      WiFi.scanDelete();
      scanning = false;
      lastScanDoneMs = millis();
      apSel = 0;
      char buf[48];
      snprintf(buf, sizeof(buf), "Found %d networks", (int)apList.size());
      statusLine = buf;
      Serial.printf("[WIFI] Scan done: %d unique APs (raw=%d, fallback=%d)\n",
                    (int)apList.size(), n, fallbackScanActive ? 1 : 0);

      if (fallbackScanActive) {
        fallbackScanActive = false;
        // 1) Try to auto-roam to the strongest SAVED AP in range (skipping ones that just failed)
        const WifiProfile* bestSaved = nullptr;
        int bestRssi = -999;
        for (const auto& ap : apList) {
          if (!ap.saved) continue;
          if (isTriedSsid(ap.ssid)) continue;
          if (const WifiProfile* wp = findSavedWifi(ap.ssid.c_str())) {
            if (ap.rssi > bestRssi) {
              bestRssi = ap.rssi;
              bestSaved = wp;
            }
          }
        }
        if (bestSaved) {
          Serial.printf("[WIFI] Fallback roam -> saved AP '%s' (%ddBm)\n",
                        bestSaved->ssid, bestRssi);
          beginConnect(bestSaved->ssid, bestSaved->pass, true);
        } else {
          // 2) No reachable saved AP found -> stop background reconnect & open Wi-Fi scan UI!
          fallbackPromptDone = true;
          scanPausedAutoReconnect = false;
          WiFi.setAutoReconnect(false);
          statusLine = "No saved AP - pick a Wi-Fi";
          openWifiScreenNowOrLater();
        }
      } else if (gScreen == AppScreen::WIFI) {
        gScreenDirty = true;
      }
    } else if (n == WIFI_SCAN_FAILED) {
      WiFi.scanDelete();
      scanning = false;
      if (scanRetriesLeft > 0) {
        scanRetriesLeft--;
        scanRetryAtMs = millis() + 350;
        Serial.println("[WIFI] Scan failed once -> auto-retrying...");
      } else {
        bool wasFb = fallbackScanActive;
        fallbackScanActive = false;
        statusLine = "Scan failed - tap Scan to retry";
        Serial.println("[WIFI] Scan failed after retry");
        if (wasFb) {
          fallbackPromptDone = true;
          openWifiScreenNowOrLater();
        } else if (gScreen == AppScreen::WIFI) {
          gScreenDirty = true;
        }
      }
    }
  }

  // If user left a busy screen (Notes/Voice/Screensaver) while a Wi-Fi prompt was pending
  if (pendingOpenWifiScreen && !connecting && WiFi.status() != WL_CONNECTED &&
      (gScreen == AppScreen::HOME || gScreen == AppScreen::SETTINGS) &&
      canAutoOpenWifiScreen()) {
    openWifiScreenNowOrLater();
  }

  // When user leaves Wi-Fi Manager without picking an AP, resume saved auto-reconnect
  // ONLY if we haven't already determined that no saved AP is in range!
  if (scanPausedAutoReconnect && !scanning && scanRetryAtMs == 0 &&
      !connecting && gScreen != AppScreen::WIFI && WiFi.status() != WL_CONNECTED) {
    scanPausedAutoReconnect = false;
    if (!fallbackPromptDone && !gConfig.wifiList.empty()) {
      WiFi.setAutoReconnect(true);
      autoConnectSavedWifi();
    }
  }

  const wl_status_t st = WiFi.status();
  if (st == WL_CONNECTED) {
    wasConnectedEver = true;
    disconnectedSinceMs = 0;
    fallbackPromptDone = false;
    pendingOpenWifiScreen = false;
    fallbackTriedSsids.clear();
  }

  if (connecting) {
    const unsigned long timeoutMs = connectingIsAuto ? 8000 : 15000;
    if (st == WL_CONNECTED) {
      connecting = false;
      connectingIsAuto = false;
      saveWifiCred(pendingSsid.c_str(), pendingPass.c_str());
      statusLine = "Connected: " + std::string(WiFi.localIP().toString().c_str());
      rtcSyncFromNtp();
      ntpSyncedOnce = true;
      gScreenDirty = true;
    } else if (millis() - connectStartMs > timeoutMs) {
      connecting = false;
      const bool wasAuto = connectingIsAuto;
      connectingIsAuto = false;
      if (wasAuto && !fallbackPromptDone) {
        if (!pendingSsid.empty() && !isTriedSsid(pendingSsid)) {
          fallbackTriedSsids.push_back(pendingSsid);
        }
        Serial.printf("[WIFI] Auto-connect timeout (%s) -> scanning for other saved APs\n",
                      pendingSsid.c_str());
        startScanInternal(true);
      } else {
        statusLine = "Connection timeout: " + pendingSsid;
        if (gScreen == AppScreen::WIFI) gScreenDirty = true;
      }
    }
  } else if (st == WL_CONNECTED) {
    if (!ntpSyncedOnce) {
      rtcSyncFromNtp();
      ntpSyncedOnce = true;
    }
  } else if (!scanning && scanRetryAtMs == 0 && !fallbackPromptDone) {
    // Disconnected while Wi-Fi is ON:
    // - If a previously connected AP vanished, wait 6s for brief hiccup recovery, then fallback-scan!
    // - If no saved APs exist at all, wait 2.5s after boot then scan & open Wi-Fi Manager.
    const unsigned long now = millis();
    if (disconnectedSinceMs == 0) disconnectedSinceMs = now;
    const unsigned long waitMs = gConfig.wifiList.empty() ? 2500 : 6000;
    if ((wasConnectedEver || gConfig.wifiList.empty()) && (now - disconnectedSinceMs) >= waitMs) {
      disconnectedSinceMs = 0;
      if (gConfig.lastWifiSsid[0] && !isTriedSsid(gConfig.lastWifiSsid)) {
        fallbackTriedSsids.push_back(gConfig.lastWifiSsid);
      }
      Serial.println("[WIFI] Connection lost -> running fallback scan for saved APs");
      startScanInternal(true);
    }
  }
}

static void selectAp(int idx) {
  if (idx < 0 || idx >= (int)apList.size()) return;
  const ScannedAp& ap = apList[idx];
  if (const WifiProfile* wp = findSavedWifi(ap.ssid.c_str())) {
    beginConnect(wp->ssid, wp->pass);
    return;
  }
  if (!ap.encrypted) {
    beginConnect(ap.ssid, "");
    return;
  }
  std::string targetSsid = ap.ssid;
  char title[64];
  snprintf(title, sizeof(title), "Wi-Fi Password: %s", targetSsid.c_str());
  gTextInput.open(title, "", true, [targetSsid](const std::string& pw) {
    beginConnect(targetSsid, pw);
  });
}

void drawWifiScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);
  uiDrawStatusBar(r, gpio, "Wi-Fi Manager");

  // Status banner + [+Manual] pill when Wi-Fi ON
  char topInfo[96];
  if (!gConfig.wifiEnabled) {
    snprintf(topInfo, sizeof(topInfo), "Wi-Fi is OFF (Radio disabled)");
  } else if (scanning || scanRetryAtMs != 0) {
    snprintf(topInfo, sizeof(topInfo), "Scanning 2.4GHz APs...");
  } else if (WiFi.status() == WL_CONNECTED) {
    snprintf(topInfo, sizeof(topInfo), "Connected: %s (%s)",
             WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
  } else {
    snprintf(topInfo, sizeof(topInfo), "%s", statusLine.c_str());
  }
  uiText(r, FONT_SMALL, 10, STATUS_BAR_H + 8, topInfo, gConfig.wifiEnabled ? (sw - 108) : (sw - 20), tc);
  if (gConfig.wifiEnabled) {
    uiButton(r, sw - 92, STATUS_BAR_H + 4, 84, 24, "+Manual", false);
  }
  uiLine(r, 6, STATUS_BAR_H + 32, sw - 6, STATUS_BAR_H + 32, tc);

  const int listTop = STATUS_BAR_H + 36;
  const int lineH = 34;
  int maxVis = (sh - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;

  if (!gConfig.wifiEnabled) {
    uiText(r, FONT_UI, 16, listTop + 20, "Wi-Fi is turned OFF.", sw - 32, tc, EpdFontFamily::BOLD);
    uiText(r, FONT_SMALL, 16, listTop + 48, "Tap 'Wi-Fi ON' below to enable Wi-Fi & Tailscale.", sw - 32, tc);
  } else if (apList.empty()) {
    uiText(r, FONT_UI, 16, listTop + 20,
           (scanning || scanRetryAtMs != 0) ? "Scanning nearby Wi-Fi networks..." : "Tap 'Scan' to find Wi-Fi networks.",
           sw - 32, tc);
  } else {
    int startIdx = (apSel >= maxVis) ? (apSel - maxVis + 1) : 0;
    for (int i = 0; i < maxVis && (startIdx + i) < (int)apList.size(); i++) {
      int idx = startIdx + i;
      int y = listTop + i * lineH;
      bool sel = (idx == apSel);
      const auto& ap = apList[idx];

      if (sel) uiFillRect(r, 6, y, sw - 12, lineH - 2, tc);
      char label[64];
      snprintf(label, sizeof(label), "%s%s%s",
               ap.saved ? "[S] " : "",
               ap.encrypted ? "* " : "  ",
               ap.ssid.c_str());
      uiText(r, FONT_UI, 14, uiCenterY(r, FONT_UI, y, lineH - 2), label, sw - 96, sel ? !tc : tc);

      char rssiBuf[16];
      snprintf(rssiBuf, sizeof(rssiBuf), "%ddBm", ap.rssi);
      uiRightText(r, FONT_SMALL, sw - 14, uiCenterY(r, FONT_SMALL, y, lineH - 2), rssiBuf, sel ? !tc : tc, EpdFontFamily::REGULAR, 76);
    }
  }

  if (gConfig.wifiEnabled) {
    uiDrawBottomBar(r, "Wi-Fi OFF", "Scan", "Back", "Connect");
  } else {
    uiDrawBottomBar(r, "Wi-Fi ON", "", "Back", "");
  }
}

void handleWifiTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) {
      wifiMgrSetEnabled(!gConfig.wifiEnabled);
      if (gConfig.wifiEnabled && !connecting && apList.empty()) wifiMgrStartScan();
    } else if (bar == 1 && gConfig.wifiEnabled) {
      wifiMgrStartScan();
    } else if (bar == 2) {
      gScreen = AppScreen::SETTINGS;
      gScreenDirty = true;
    } else if (bar == 3 && gConfig.wifiEnabled) {
      if (apList.empty()) wifiMgrStartScan();
      else selectAp(apSel);
    }
    return;
  }

  // Top-right [+Manual] pill when Wi-Fi ON
  if (gConfig.wifiEnabled && y >= STATUS_BAR_H && y < STATUS_BAR_H + 34 && x >= r.getScreenWidth() - 100) {
    gTextInput.open("Enter Wi-Fi SSID", "", false, [](const std::string& ssid) {
      if (ssid.empty()) return;
      gTextInput.open(("Password for " + ssid).c_str(), "", true, [ssid](const std::string& pw) {
        beginConnect(ssid, pw);
      });
    });
    return;
  }

  if (!gConfig.wifiEnabled) return;

  const int listTop = STATUS_BAR_H + 36;
  const int lineH = 34;
  int maxVis = (r.getScreenHeight() - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;
  int startIdx = (apSel >= maxVis) ? (apSel - maxVis + 1) : 0;
  if (y >= listTop && y < r.getScreenHeight() - BOTTOM_BAR_H) {
    int row = (y - listTop) / lineH;
    if (row >= 0 && row < maxVis) {
      int idx = startIdx + row;
      if (idx >= 0 && idx < (int)apList.size()) {
        apSel = idx;
        selectAp(idx);
      }
    }
  }
}

void handleWifiKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  if (ev.hidCode == HID_KEY_ESCAPE) { gScreen = AppScreen::SETTINGS; gScreenDirty = true; }
  else if (!gConfig.wifiEnabled) {
    if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
      wifiMgrSetEnabled(true);
      if (!connecting) wifiMgrStartScan();
    }
  } else if (ev.hidCode == HID_KEY_UP && !apList.empty()) {
    apSel = (apSel + (int)apList.size() - 1) % (int)apList.size();
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_DOWN && !apList.empty()) {
    apSel = (apSel + 1) % (int)apList.size();
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
    if (apList.empty()) wifiMgrStartScan();
    else selectAp(apSel);
  }
}
