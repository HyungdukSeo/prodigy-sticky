#include "tailscale_mgr.h"
#include "ui_core.h"
#include "osk.h"
#include "storage_mgr.h"
#include "terminal_app.h"
#include "wifi_mgr.h"

#include <Arduino.h>
#include <WiFi.h>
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
static bool userStoppedTs = false;
static bool lastWifiConnected = false;
static unsigned long wifiUpSinceMs = 0;
static unsigned long lastAutoTryMs = 0;
static bool exitNodeApplied = false;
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

static bool isLocalWifiSubnet(uint32_t ipHostOrder) {
  if (ipHostOrder == 0 || WiFi.status() != WL_CONNECTED) return false;
  IPAddress lip = WiFi.localIP();
  IPAddress mask = WiFi.subnetMask();
  uint32_t localH = ((uint32_t)lip[0] << 24) | ((uint32_t)lip[1] << 16) | ((uint32_t)lip[2] << 8) | lip[3];
  uint32_t maskH  = ((uint32_t)mask[0] << 24) | ((uint32_t)mask[1] << 16) | ((uint32_t)mask[2] << 8) | mask[3];
  return (ipHostOrder & maskH) == (localH & maskH);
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
    exitNodeApplied = false;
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

void tailscaleSetExitNode(const char* peerIpStr) {
  if (!peerIpStr) peerIpStr = "";
  strncpy(gConfig.tailscaleExitNode, peerIpStr, sizeof(gConfig.tailscaleExitNode) - 1);
  gConfig.tailscaleExitNode[sizeof(gConfig.tailscaleExitNode) - 1] = '\0';
  storageSaveConfig(gConfig);

  if (mlHandle) {
    uint32_t ip = gConfig.tailscaleExitNode[0] ? microlink_parse_ip(gConfig.tailscaleExitNode) : 0;
    microlink_set_exit_node(mlHandle, ip);
    exitNodeApplied = true;
    Serial.printf("[TS] Exit node set to: %s\n", gConfig.tailscaleExitNode[0] ? gConfig.tailscaleExitNode : "OFF");
  }
  gScreenDirty = true;
}

bool tailscaleHasExitNode() {
  return mlHandle && microlink_is_connected(mlHandle) && microlink_get_exit_node(mlHandle) != 0;
}

std::string tailscaleGetExitNodeIp() {
  if (!mlHandle) return gConfig.tailscaleExitNode;
  uint32_t ip = microlink_get_exit_node(mlHandle);
  if (ip == 0) return "";
  char b[24];
  microlink_ip_to_str(ip, b);
  return b;
}

void tailscaleStart() {
  if (!wifiMgrIsEnabled() || !wifiMgrIsConnected()) {
    Serial.println("[TS] Wi-Fi OFF or not connected");
    gScreenDirty = true;
    return;
  }
  userStoppedTs = false;
  resetConfirmPending = false;
  exitNodeApplied = false;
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
  if (gConfig.tailscaleExitNode[0]) {
    // Guarantee the saved Exit Node always gets a WG peer slot even on large tailnets!
    cfg.priority_peer_ip = microlink_parse_ip(gConfig.tailscaleExitNode);
  }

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
  userStoppedTs = true;
  resetConfirmPending = false;
  exitNodeApplied = false;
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

void tailscaleNotifyWifiOff() {
  // Tear down Tailscale cleanly without marking userStoppedTs=true so it resumes
  // automatically when Wi-Fi is turned back ON (if tailscaleAutoConnect is enabled).
  resetConfirmPending = false;
  exitNodeApplied = false;
  lastWifiConnected = false;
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
                         uint32_t& outLocalVpnIp, std::string& outWgIfName,
                         uint32_t timeoutMs) {
  outResolvedIp = hostOrIp ? hostOrIp : "";
  outLocalVpnIp = 0;
  outWgIfName.clear();
  if (!hostOrIp || !hostOrIp[0] || !mlHandle || !microlink_is_connected(mlHandle)) {
    return false;
  }

  char ifname[16] = "";
  if (!microlink_get_wg_ifname(mlHandle, ifname, sizeof(ifname))) {
    return false;
  }

  uint32_t destIp = microlink_parse_ip(hostOrIp);
  if (destIp == 0) {
    destIp = microlink_resolve(mlHandle, hostOrIp);
  }

  // Case 1: Direct Tailscale peer (100.64.0.0/10 or MagicDNS peer)
  if (destIp != 0 && isCgnatIp(destIp)) {
    char ipStr[24];
    microlink_ip_to_str(destIp, ipStr);
    outResolvedIp = ipStr;
    outLocalVpnIp = microlink_get_vpn_ip(mlHandle);
    outWgIfName = ifname;
    Serial.printf("[TS] Waking WG tunnel for Tailnet peer %s (%s) via %s...\n", hostOrIp, ipStr, ifname);
    microlink_ensure_peer_up(mlHandle, destIp, timeoutMs);
    return true;
  }

  // Case 2: Exit Node active -> route external / remote-LAN traffic through Exit Node!
  uint32_t exitIp = microlink_get_exit_node(mlHandle);
  if (exitIp == 0 && gConfig.tailscaleExitNode[0]) {
    // Saved Exit Node wasn't applied yet (e.g. right after connect) -> attach it right now!
    uint32_t eip = microlink_parse_ip(gConfig.tailscaleExitNode);
    if (eip != 0) {
      microlink_set_exit_node(mlHandle, eip);
      exitNodeApplied = true;
      exitIp = eip;
      vTaskDelay(pdMS_TO_TICKS(250));
    }
  }
  if (exitIp != 0) {
    // Keep exact local Wi-Fi LAN subnet accessible directly
    if (destIp != 0 && isLocalWifiSubnet(destIp)) {
      return false;
    }
    outLocalVpnIp = microlink_get_vpn_ip(mlHandle);
    outWgIfName = ifname;
    char exitStr[24];
    microlink_ip_to_str(exitIp, exitStr);
    // Re-assert allowed_ip 0.0.0.0/0 on the exit node before waking handshake
    microlink_set_exit_node(mlHandle, exitIp);
    Serial.printf("[TS] Routing %s via Exit Node %s (%s)...\n", hostOrIp, exitStr, ifname);
    esp_err_t er = microlink_ensure_peer_up(mlHandle, exitIp, timeoutMs);
    Serial.printf("[TS] Exit Node %s ensure_peer_up rc=%d\n", exitStr, (int)er);
    return true;
  }

  return false;
}

void tailscaleLoop() {
  bool wifiEn = wifiMgrIsEnabled();
  bool wifiNow = wifiEn && wifiMgrIsConnected();
  unsigned long now = millis();

  if (!wifiEn) {
    if (mlHandle) tailscaleNotifyWifiOff();
    lastWifiConnected = false;
    return;
  }

  if (wifiNow && !lastWifiConnected) {
    // Wi-Fi just came online -> allow Tailscale auto-connect after a brief DHCP/DNS settle
    wifiUpSinceMs = now;
    lastAutoTryMs = 0;
    Serial.println("[TS] Wi-Fi connected -> Tailscale auto-connect armed");
  }
  lastWifiConnected = wifiNow;

  if (gConfig.tailscaleAutoConnect && !userStoppedTs && wifiNow) {
    bool settled = (now - wifiUpSinceMs >= 1500);
    if (!mlHandle) {
      if (settled && (lastAutoTryMs == 0 || now - lastAutoTryMs >= 10000)) {
        lastAutoTryMs = now;
        Serial.println("[TS] Auto-connecting Tailscale on Wi-Fi...");
        tailscaleStart();
      }
    } else if (lastState == ML_STATE_ERROR && (now - lastAutoTryMs >= 15000)) {
      lastAutoTryMs = now;
      Serial.println("[TS] Auto-retrying Tailscale after error...");
      tailscaleStart();
    }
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

      // Auto-apply saved Exit Node once peers arrive
      if (!exitNodeApplied && gConfig.tailscaleExitNode[0] && !peerRows.empty()) {
        uint32_t eip = microlink_parse_ip(gConfig.tailscaleExitNode);
        if (eip != 0) {
          microlink_set_exit_node(mlHandle, eip);
          exitNodeApplied = true;
          dirty = true;
        }
      }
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

static void toggleSelectedExitNode() {
  if (!tailscaleIsConnected()) return;
  std::string chosenIp;
  if (tsMutex) xSemaphoreTake(tsMutex, portMAX_DELAY);
  if (peerSel >= 0 && peerSel < (int)peerRows.size()) {
    chosenIp = peerRows[peerSel].ip;
  }
  if (tsMutex) xSemaphoreGive(tsMutex);
  if (chosenIp.empty()) return;

  std::string curExit = tailscaleGetExitNodeIp();
  if (curExit == chosenIp) {
    tailscaleSetExitNode("");  // Turn exit node OFF
  } else {
    tailscaleSetExitNode(chosenIp.c_str());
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
  if (peerSel >= (int)peersSnap.size() && !peersSnap.empty()) peerSel = (int)peersSnap.size() - 1;
  if (tsMutex) xSemaphoreGive(tsMutex);

  std::string curExit = tailscaleGetExitNodeIp();
  std::string curExitName = curExit;
  for (const auto& p : peersSnap) {
    if (p.ip == curExit) { curExitName = p.hostname; break; }
  }

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);
  uiDrawStatusBar(r, gpio, "Tailscale VPN");

  int y = STATUS_BAR_H + 6;
  char line1[96];
  snprintf(line1, sizeof(line1), "IP: %s  (%s)",
           tailscaleStatusShort(), gConfig.tailscaleHostname);
  uiText(r, FONT_SMALL, 10, y, line1, sw - 20, tc, EpdFontFamily::BOLD);
  y += 20;

  char line2[96];
  if (tailscaleIsConnected()) {
    snprintf(line2, sizeof(line2), "Exit Node: %s",
             curExitName.empty() ? "OFF (Direct)" : curExitName.c_str());
  } else {
    snprintf(line2, sizeof(line2), "AuthKey: %s",
             gConfig.tailscaleAuthKey[0] ? "Configured (tskey-...)" : "None (QR Login)");
  }
  uiText(r, FONT_SMALL, 10, y, line2, sw - 20, tc);
  y += 20;
  uiLine(r, 6, y, sw - 6, y, tc);
  y += 6;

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
    char pHdr[64];
    snprintf(pHdr, sizeof(pHdr), "Peers (%d) - Tap select, 'Set Exit' or 'SSH':", (int)peersSnap.size());
    uiText(r, FONT_SMALL, 10, y, pHdr, sw - 20, tc, EpdFontFamily::BOLD);
    y += 20;

    const int lineH = 34;
    int maxVis = (sh - y - BOTTOM_BAR_H - 4) / lineH;
    if (maxVis < 1) maxVis = 1;
    int startIdx = (peerSel >= maxVis) ? (peerSel - maxVis + 1) : 0;

    for (int i = 0; i < maxVis && (startIdx + i) < (int)peersSnap.size(); i++) {
      int idx = startIdx + i;
      int ry = y + i * lineH;
      bool sel = (idx == peerSel);
      const auto& p = peersSnap[idx];
      bool isExit = (!curExit.empty() && p.ip == curExit);
      if (sel) uiFillRect(r, 6, ry, sw - 12, lineH - 2, tc);
      else if (isExit) r.drawRect(6, ry, sw - 12, lineH - 2, tc);

      char l[80];
      snprintf(l, sizeof(l), "%s%s %s", isExit ? "[EXIT] " : "", p.online ? "*" : "-", p.hostname.c_str());
      uiText(r, FONT_UI, 14, uiCenterY(r, FONT_UI, ry, lineH - 2), l, sw - 154, sel ? !tc : tc);
      uiRightText(r, FONT_SMALL, sw - 14, uiCenterY(r, FONT_SMALL, ry, lineH - 2), p.ip.c_str(), sel ? !tc : tc, EpdFontFamily::REGULAR, 130);
    }
  } else {
    if (!wifiMgrIsEnabled()) {
      uiText(r, FONT_UI, 14, y + 12, "Wi-Fi is OFF. Enable Wi-Fi first.", sw - 28, tc, EpdFontFamily::BOLD);
      uiText(r, FONT_SMALL, 14, y + 38, "Tailscale auto-connects only when Wi-Fi is ON.", sw - 28, tc);
    } else if (wifiMgrIsConnected()) {
      uiText(r, FONT_UI, 14, y + 12, "Tap 'Start' to join Tailscale.", sw - 28, tc, EpdFontFamily::BOLD);
      uiText(r, FONT_SMALL, 14, y + 38, "No AuthKey? QR login URL appears automatically.", sw - 28, tc);
    } else {
      uiText(r, FONT_UI, 14, y + 12, "Connect to Wi-Fi first, then tap 'Start'.", sw - 28, tc);
    }
  }

  bool selIsExit = (!curExit.empty() && peerSel >= 0 && peerSel < (int)peersSnap.size() && peersSnap[peerSel].ip == curExit);
  const char* b0 = mlHandle ? "Stop" : "Start";
  const char* b1 = tailscaleIsConnected() ? (selIsExit ? "Clr Exit" : "Set Exit") : "AuthKey";
  const char* b3 = tailscaleIsConnected()
                       ? "SSH Peer"
                       : (resetConfirmPending ? "Confirm!" : "Reset");
  uiDrawBottomBar(r, b0, b1, "Back", b3);
}

void handleTailscaleTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) {
      if (mlHandle) tailscaleStop();
      else tailscaleStart();
    } else if (bar == 1) {
      resetConfirmPending = false;
      if (tailscaleIsConnected()) {
        toggleSelectedExitNode();
      } else {
        gTextInput.open("Tailscale Auth Key (blank=QR)", gConfig.tailscaleAuthKey, false, [](const std::string& v) {
          strncpy(gConfig.tailscaleAuthKey, v.c_str(), sizeof(gConfig.tailscaleAuthKey) - 1);
          gConfig.tailscaleAuthKey[sizeof(gConfig.tailscaleAuthKey) - 1] = '\0';
          storageSaveConfig(gConfig);
        });
      }
    } else if (bar == 2) {
      resetConfirmPending = false;
      gScreen = AppScreen::SETTINGS;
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
    int listTop = STATUS_BAR_H + 6 + 20 + 20 + 6 + 20;
    const int lineH = 34;
    int maxVis = (r.getScreenHeight() - listTop - BOTTOM_BAR_H - 4) / lineH;
    if (maxVis < 1) maxVis = 1;
    int startIdx = (peerSel >= maxVis) ? (peerSel - maxVis + 1) : 0;
    if (y >= listTop && y < r.getScreenHeight() - BOTTOM_BAR_H) {
      int row = (y - listTop) / lineH;
      if (row >= 0 && row < maxVis) {
        int idx = startIdx + row;
        if (tsMutex) xSemaphoreTake(tsMutex, portMAX_DELAY);
        if (idx >= 0 && idx < (int)peerRows.size()) {
          peerSel = idx;
        }
        if (tsMutex) xSemaphoreGive(tsMutex);
        gScreenDirty = true;
      }
    }
  }
}

void handleTailscaleKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  if (ev.hidCode == HID_KEY_ESCAPE) { resetConfirmPending = false; gScreen = AppScreen::SETTINGS; gScreenDirty = true; }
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
  } else if (ev.ascii == 'x' || ev.ascii == 'X') {
    toggleSelectedExitNode();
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
