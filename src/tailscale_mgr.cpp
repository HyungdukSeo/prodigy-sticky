#include "tailscale_mgr.h"
#include "ui_core.h"
#include "osk.h"
#include "storage_mgr.h"
#include "terminal_app.h"
#include "wifi_mgr.h"

#include <Arduino.h>
#include <microlink.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <cstring>
#include <string>
#include <vector>

static microlink_t* mlHandle = nullptr;
static SemaphoreHandle_t tsMutex = nullptr;
static microlink_state_t lastState = ML_STATE_IDLE;
static char authUrlBuf[MICROLINK_AUTH_URL_MAX] = "";
static char vpnIpStr[24] = "";
static int peerSel = 0;
static bool autoStartTried = false;
static bool resetConfirmPending = false;
static unsigned long lastPollMs = 0;

struct PeerRow {
  std::string hostname;
  std::string ip;
  bool online = false;
  bool direct = false;
};
static std::vector<PeerRow> peerRows;

static bool isCgnatIp(uint32_t ipHostOrder) {
  return (ipHostOrder & 0xFFC00000UL) == 0x64400000UL;  // 100.64.0.0/10
}

static void onMlState(microlink_t* ml, microlink_state_t st, void*) {
  if (tsMutex) xSemaphoreTake(tsMutex, portMAX_DELAY);
  lastState = st;
  if (st == ML_STATE_NEEDS_LOGIN) {
    authUrlBuf[0] = '\0';
    microlink_get_auth_url(ml, authUrlBuf, sizeof(authUrlBuf));
    Serial.printf("[TS] Interactive login URL: %s\n", authUrlBuf);
  } else if (st == ML_STATE_CONNECTED) {
    authUrlBuf[0] = '\0';
    uint32_t ip = microlink_get_vpn_ip(ml);
    if (ip) microlink_ip_to_str(ip, vpnIpStr);
    Serial.printf("[TS] Connected! VPN IP: %s\n", vpnIpStr);
  }
  if (tsMutex) xSemaphoreGive(tsMutex);
  gScreenDirty = true;
}

static void refreshPeersLocked() {
  peerRows.clear();
  if (!mlHandle) return;
  int cnt = microlink_get_peer_count(mlHandle);
  for (int i = 0; i < cnt; i++) {
    microlink_peer_info_t info;
    if (microlink_get_peer_info(mlHandle, i, &info) == ESP_OK) {
      PeerRow pr;
      char ipb[24];
      microlink_ip_to_str(info.vpn_ip, ipb);
      pr.ip = ipb;
      pr.hostname = info.hostname[0] ? info.hostname : ipb;
      pr.online = info.online;
      pr.direct = info.direct_path;
      peerRows.push_back(pr);
    }
  }
}

void tailscaleBegin() {
  if (!tsMutex) tsMutex = xSemaphoreCreateMutex();
  lastState = ML_STATE_IDLE;
}

void tailscaleStart() {
  if (!wifiMgrIsConnected()) {
    Serial.println("[TS] Wi-Fi not connected");
    gScreenDirty = true;
    return;
  }
  resetConfirmPending = false;
  if (mlHandle) {
    microlink_stop(mlHandle);
    microlink_destroy(mlHandle);
    mlHandle = nullptr;
  }

  microlink_config_t cfg = {};
  cfg.auth_key = gConfig.tailscaleAuthKey[0] ? gConfig.tailscaleAuthKey : nullptr;
  cfg.device_name = gConfig.tailscaleHostname[0] ? gConfig.tailscaleHostname : "prodigy-sticky";
  cfg.enable_derp = true;
  cfg.enable_stun = true;
  cfg.enable_disco = true;
  cfg.max_peers = 16;

  mlHandle = microlink_init(&cfg);
  if (!mlHandle) {
    if (tsMutex) xSemaphoreTake(tsMutex, portMAX_DELAY);
    lastState = ML_STATE_ERROR;
    if (tsMutex) xSemaphoreGive(tsMutex);
    gScreenDirty = true;
    return;
  }
  microlink_set_state_callback(mlHandle, onMlState, nullptr);
  if (tsMutex) xSemaphoreTake(tsMutex, portMAX_DELAY);
  authUrlBuf[0] = '\0';
  vpnIpStr[0] = '\0';
  if (tsMutex) xSemaphoreGive(tsMutex);

  if (microlink_start(mlHandle) != ESP_OK) {
    if (tsMutex) xSemaphoreTake(tsMutex, portMAX_DELAY);
    lastState = ML_STATE_ERROR;
    if (tsMutex) xSemaphoreGive(tsMutex);
  }
  gScreenDirty = true;
}

void tailscaleStop() {
  resetConfirmPending = false;
  if (mlHandle) {
    microlink_stop(mlHandle);
    microlink_destroy(mlHandle);
    mlHandle = nullptr;
  }
  if (tsMutex) xSemaphoreTake(tsMutex, portMAX_DELAY);
  lastState = ML_STATE_IDLE;
  authUrlBuf[0] = '\0';
  vpnIpStr[0] = '\0';
  peerRows.clear();
  if (tsMutex) xSemaphoreGive(tsMutex);
  gScreenDirty = true;
}

bool tailscaleEnsurePeer(const char* hostOrIp, std::string& outResolvedIp,
                         uint32_t& outLocalVpnIp, uint32_t timeoutMs) {
  outResolvedIp = hostOrIp ? hostOrIp : "";
  outLocalVpnIp = 0;
  if (!hostOrIp || !hostOrIp[0] || !mlHandle || !microlink_is_connected(mlHandle)) {
    return false;
  }

  uint32_t destIp = microlink_parse_ip(hostOrIp);
  if (destIp == 0) {
    // Try Tailscale MagicDNS peer resolution (e.g., "myserver" or "myserver.tail123.ts.net")
    destIp = microlink_resolve(mlHandle, hostOrIp);
  }
  if (destIp == 0 || !isCgnatIp(destIp)) {
    return false;  // Regular LAN / public internet target
  }

  char ipStr[24];
  microlink_ip_to_str(destIp, ipStr);
  outResolvedIp = ipStr;
  outLocalVpnIp = microlink_get_vpn_ip(mlHandle);

  Serial.printf("[TS] Waking WireGuard tunnel for peer %s (%s)...\n", hostOrIp, ipStr);
  esp_err_t err = microlink_ensure_peer_up(mlHandle, destIp, timeoutMs);
  Serial.printf("[TS] Peer %s tunnel status: %s\n", ipStr, err == ESP_OK ? "UP" : "TIMEOUT");
  return true;
}

void tailscaleLoop() {
  if (gConfig.tailscaleAutoConnect && !autoStartTried && wifiMgrIsConnected()) {
    autoStartTried = true;
    tailscaleStart();
  }
  if (!mlHandle) return;
  if (millis() - lastPollMs >= 2000) {
    lastPollMs = millis();
    microlink_state_t st = microlink_get_state(mlHandle);
    bool dirty = false;
    if (tsMutex) xSemaphoreTake(tsMutex, portMAX_DELAY);
    if (st != lastState) {
      lastState = st;
      dirty = true;
    }
    if (st == ML_STATE_NEEDS_LOGIN && !authUrlBuf[0]) {
      if (microlink_get_auth_url(mlHandle, authUrlBuf, sizeof(authUrlBuf)) == ESP_OK) dirty = true;
    }
    if (st == ML_STATE_CONNECTED) {
      uint32_t ip = microlink_get_vpn_ip(mlHandle);
      if (ip != 0 && !vpnIpStr[0]) microlink_ip_to_str(ip, vpnIpStr);
      size_t prev = peerRows.size();
      refreshPeersLocked();
      if (peerRows.size() != prev && gScreen == AppScreen::TAILSCALE) dirty = true;
    }
    if (tsMutex) xSemaphoreGive(tsMutex);
    if (dirty) gScreenDirty = true;
  }
}

bool tailscaleIsConnected() {
  return mlHandle && microlink_is_connected(mlHandle);
}

const char* tailscaleStatusShort() {
  switch (lastState) {
    case ML_STATE_CONNECTED:    return vpnIpStr[0] ? vpnIpStr : "Connected";
    case ML_STATE_NEEDS_LOGIN:  return "Login Needed (QR)";
    case ML_STATE_CONNECTING:
    case ML_STATE_REGISTERING:  return "Connecting...";
    case ML_STATE_RECONNECTING: return "Reconnecting...";
    case ML_STATE_AUTH_FAILED:  return "Auth Failed";
    case ML_STATE_ERROR:        return "Error";
    default:                    return "Stopped";
  }
}

void drawTailscaleScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  microlink_state_t stSnap;
  std::string authSnap, ipSnap;
  std::vector<PeerRow> peersSnap;
  if (tsMutex) xSemaphoreTake(tsMutex, portMAX_DELAY);
  stSnap = lastState;
  authSnap = authUrlBuf;
  ipSnap = vpnIpStr;
  peersSnap = peerRows;
  if (tsMutex) xSemaphoreGive(tsMutex);

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);
  uiDrawStatusBar(r, gpio, "Tailscale VPN");

  int y = STATUS_BAR_H + 8;
  char line1[96];
  snprintf(line1, sizeof(line1), "State: %s   Host: %s",
           tailscaleStatusShort(), gConfig.tailscaleHostname);
  uiText(r, FONT_SMALL, 10, y, line1, sw - 20, tc, EpdFontFamily::BOLD);
  y += 22;

  char keyInfo[64];
  snprintf(keyInfo, sizeof(keyInfo), "AuthKey: %s",
           gConfig.tailscaleAuthKey[0] ? "Configured (tskey-...)" : "None (Interactive QR Login)");
  uiText(r, FONT_SMALL, 10, y, keyInfo, sw - 20, tc);
  y += 22;
  uiLine(r, 6, y, sw - 6, y, tc);
  y += 8;

  if (stSnap == ML_STATE_NEEDS_LOGIN && !authSnap.empty()) {
    uiText(r, FONT_UI, 10, y, "Scan QR on phone to approve this device:", sw - 20, tc, EpdFontFamily::BOLD);
    y += 24;
    int qrMax = sh - y - BOTTOM_BAR_H - 42;
    if (qrMax > 260) qrMax = 260;
    if (qrMax >= 100) {
      uiDrawQrCode(r, authSnap.c_str(), sw / 2, y, qrMax);
      y += qrMax + 8;
    }
    uiText(r, FONT_SMALL, 10, y, authSnap.c_str(), sw - 20, tc);
  } else if (tailscaleIsConnected()) {
    char pHdr[48];
    snprintf(pHdr, sizeof(pHdr), "Tailnet Peers (%d) - tap to SSH:", (int)peersSnap.size());
    uiText(r, FONT_SMALL, 10, y, pHdr, sw - 20, tc, EpdFontFamily::BOLD);
    y += 22;

    const int lineH = 34;
    int maxVis = (sh - y - BOTTOM_BAR_H - 4) / lineH;
    if (maxVis < 1) maxVis = 1;
    int startIdx = (peerSel >= maxVis) ? (peerSel - maxVis + 1) : 0;

    for (int i = 0; i < maxVis && (startIdx + i) < (int)peersSnap.size(); i++) {
      int idx = startIdx + i;
      int ry = y + i * lineH;
      bool sel = (idx == peerSel);
      const auto& p = peersSnap[idx];
      if (sel) uiFillRect(r, 6, ry, sw - 12, lineH - 2, tc);
      char l[64];
      snprintf(l, sizeof(l), "%s %s", p.online ? "*" : "-", p.hostname.c_str());
      uiText(r, FONT_UI, 14, uiCenterY(r, FONT_UI, ry, lineH - 2), l, sw - 150, sel ? !tc : tc);
      uiRightText(r, FONT_SMALL, sw - 14, uiCenterY(r, FONT_SMALL, ry, lineH - 2), p.ip.c_str(), sel ? !tc : tc);
    }
  } else {
    uiText(r, FONT_UI, 14, y + 12,
           wifiMgrIsConnected()
               ? "Tap 'Start' to join Tailscale.\nNo AuthKey? QR login URL will appear automatically!"
               : "Connect to Wi-Fi first, then tap 'Start'.",
           sw - 28, tc);
  }

  const char* b0 = mlHandle ? "Stop" : "Start";
  const char* b3 = tailscaleIsConnected()
                       ? "SSH Peer"
                       : (resetConfirmPending ? "Confirm!" : "Reset");
  uiDrawBottomBar(r, b0, "AuthKey", "Home", b3);
}

void handleTailscaleTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) {
      if (mlHandle) tailscaleStop();
      else tailscaleStart();
    } else if (bar == 1) {
      resetConfirmPending = false;
      gTextInput.open("Tailscale Auth Key (blank=QR)", gConfig.tailscaleAuthKey, false, [](const std::string& v) {
        strncpy(gConfig.tailscaleAuthKey, v.c_str(), sizeof(gConfig.tailscaleAuthKey) - 1);
        storageSaveConfig(gConfig);
      });
    } else if (bar == 2) {
      resetConfirmPending = false;
      gScreen = AppScreen::HOME;
      gScreenDirty = true;
    } else if (bar == 3) {
      if (tailscaleIsConnected()) {
        std::string ip, host;
        if (tsMutex) xSemaphoreTake(tsMutex, portMAX_DELAY);
        if (peerSel >= 0 && peerSel < (int)peerRows.size()) {
          ip = peerRows[peerSel].ip;
          host = peerRows[peerSel].hostname;
        }
        if (tsMutex) xSemaphoreGive(tsMutex);
        if (!ip.empty()) terminalQuickConnect(ip.c_str(), host.c_str());
      } else {
        if (!resetConfirmPending) {
          resetConfirmPending = true;
          gScreenDirty = true;
        } else {
          resetConfirmPending = false;
          tailscaleStop();
          microlink_factory_reset();
          gScreenDirty = true;
        }
      }
    }
    return;
  }

  if (tailscaleIsConnected()) {
    int listTop = STATUS_BAR_H + 8 + 22 + 22 + 8 + 22;
    const int lineH = 34;
    int maxVis = (r.getScreenHeight() - listTop - BOTTOM_BAR_H - 4) / lineH;
    if (maxVis < 1) maxVis = 1;
    int startIdx = (peerSel >= maxVis) ? (peerSel - maxVis + 1) : 0;
    if (y >= listTop && y < r.getScreenHeight() - BOTTOM_BAR_H) {
      int idx = startIdx + (y - listTop) / lineH;
      std::string ip, host;
      if (tsMutex) xSemaphoreTake(tsMutex, portMAX_DELAY);
      if (idx >= 0 && idx < (int)peerRows.size()) {
        peerSel = idx;
        ip = peerRows[idx].ip;
        host = peerRows[idx].hostname;
      }
      if (tsMutex) xSemaphoreGive(tsMutex);
      if (!ip.empty()) terminalQuickConnect(ip.c_str(), host.c_str());
    }
  }
}

void handleTailscaleKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  if (ev.hidCode == HID_KEY_ESCAPE) { resetConfirmPending = false; gScreen = AppScreen::HOME; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_UP) {
    if (tsMutex) xSemaphoreTake(tsMutex, portMAX_DELAY);
    if (!peerRows.empty()) peerSel = (peerSel + (int)peerRows.size() - 1) % (int)peerRows.size();
    if (tsMutex) xSemaphoreGive(tsMutex);
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_DOWN) {
    if (tsMutex) xSemaphoreTake(tsMutex, portMAX_DELAY);
    if (!peerRows.empty()) peerSel = (peerSel + 1) % (int)peerRows.size();
    if (tsMutex) xSemaphoreGive(tsMutex);
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
    if (tailscaleIsConnected()) {
      std::string ip, host;
      if (tsMutex) xSemaphoreTake(tsMutex, portMAX_DELAY);
      if (peerSel >= 0 && peerSel < (int)peerRows.size()) {
        ip = peerRows[peerSel].ip;
        host = peerRows[peerSel].hostname;
      }
      if (tsMutex) xSemaphoreGive(tsMutex);
      if (!ip.empty()) terminalQuickConnect(ip.c_str(), host.c_str());
    } else if (!mlHandle) {
      tailscaleStart();
    }
  }
}
