#include "wifi_mgr.h"
#include "ui_core.h"
#include "osk.h"
#include "storage_mgr.h"
#include "rtc_clock.h"

#include <Arduino.h>
#include <WiFi.h>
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
static bool connecting = false;
static unsigned long connectStartMs = 0;
static std::string pendingSsid;
static std::string pendingPass;
static std::string statusLine = "Ready";
static bool ntpSyncedOnce = false;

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

static void beginConnect(const std::string& ssid, const std::string& pass) {
  pendingSsid = ssid;
  pendingPass = pass;
  connecting = true;
  connectStartMs = millis();
  statusLine = "Connecting to " + ssid + "...";
  WiFi.disconnect(false);
  WiFi.begin(ssid.c_str(), pass.empty() ? nullptr : pass.c_str());
  gScreenDirty = true;
}

void wifiMgrBegin() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);

  // Auto-connect to last used saved Wi-Fi on boot
  if (gConfig.lastWifiSsid[0]) {
    if (const WifiProfile* wp = findSavedWifi(gConfig.lastWifiSsid)) {
      Serial.printf("[WIFI] Auto-connecting to %s\n", wp->ssid);
      beginConnect(wp->ssid, wp->pass);
      return;
    }
  }
  if (!gConfig.wifiList.empty()) {
    beginConnect(gConfig.wifiList[0].ssid, gConfig.wifiList[0].pass);
  }
}

bool wifiMgrIsConnected() {
  return WiFi.status() == WL_CONNECTED;
}

void wifiMgrStartScan() {
  if (scanning) return;
  scanning = true;
  statusLine = "Scanning 2.4GHz APs...";
  WiFi.scanDelete();
  WiFi.scanNetworks(true, false, false, 250);
  gScreenDirty = true;
}

void wifiMgrLoop() {
  if (scanning) {
    int n = WiFi.scanComplete();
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
      apSel = 0;
      char buf[48];
      snprintf(buf, sizeof(buf), "Found %d networks", (int)apList.size());
      statusLine = buf;
      if (gScreen == AppScreen::WIFI) gScreenDirty = true;
    } else if (n == WIFI_SCAN_FAILED) {
      scanning = false;
      statusLine = "Scan failed";
      if (gScreen == AppScreen::WIFI) gScreenDirty = true;
    }
  }

  if (connecting) {
    wl_status_t st = WiFi.status();
    if (st == WL_CONNECTED) {
      connecting = false;
      saveWifiCred(pendingSsid.c_str(), pendingPass.c_str());
      statusLine = "Connected: " + std::string(WiFi.localIP().toString().c_str());
      rtcSyncFromNtp();
      ntpSyncedOnce = true;
      gScreenDirty = true;
    } else if (millis() - connectStartMs > 15000) {
      connecting = false;
      statusLine = "Connection timeout: " + pendingSsid;
      if (gScreen == AppScreen::WIFI) gScreenDirty = true;
    }
  } else if (WiFi.status() == WL_CONNECTED && !ntpSyncedOnce) {
    rtcSyncFromNtp();
    ntpSyncedOnce = true;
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

  // Status banner
  char topInfo[96];
  if (WiFi.status() == WL_CONNECTED) {
    snprintf(topInfo, sizeof(topInfo), "Connected: %s (%s)",
             WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
  } else {
    snprintf(topInfo, sizeof(topInfo), "%s", statusLine.c_str());
  }
  uiText(r, FONT_SMALL, 10, STATUS_BAR_H + 8, topInfo, sw - 20, tc);
  uiLine(r, 6, STATUS_BAR_H + 30, sw - 6, STATUS_BAR_H + 30, tc);

  const int listTop = STATUS_BAR_H + 36;
  const int lineH = 34;
  int maxVis = (sh - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;

  if (apList.empty()) {
    uiText(r, FONT_UI, 16, listTop + 20,
           scanning ? "Scanning nearby Wi-Fi networks..." : "Tap 'Scan' to find Wi-Fi networks.",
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

  uiDrawBottomBar(r, "Scan", "Manual", "Back", "Connect");
}

void handleWifiTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) { wifiMgrStartScan(); }
    else if (bar == 1) {
      gTextInput.open("Enter Wi-Fi SSID", "", false, [](const std::string& ssid) {
        if (ssid.empty()) return;
        gTextInput.open(("Password for " + ssid).c_str(), "", true, [ssid](const std::string& pw) {
          beginConnect(ssid, pw);
        });
      });
    } else if (bar == 2) { gScreen = AppScreen::SETTINGS; gScreenDirty = true; }
    else if (bar == 3) { selectAp(apSel); }
    return;
  }

  const int listTop = STATUS_BAR_H + 36;
  const int lineH = 34;
  int maxVis = (r.getScreenHeight() - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;
  int startIdx = (apSel >= maxVis) ? (apSel - maxVis + 1) : 0;
  if (y >= listTop && y < r.getScreenHeight() - BOTTOM_BAR_H) {
    int row = (y - listTop) / lineH;
    int idx = startIdx + row;
    if (idx >= 0 && idx < (int)apList.size()) {
      apSel = idx;
      selectAp(idx);
    }
  }
}

void handleWifiKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  if (ev.hidCode == HID_KEY_ESCAPE) { gScreen = AppScreen::SETTINGS; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_UP && !apList.empty()) {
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
