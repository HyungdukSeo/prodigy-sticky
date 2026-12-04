#include "ble_kbd.h"
#include "ui_core.h"
#include "ota_update.h"
#include "voice_note.h"

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <Preferences.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

static NimBLEUUID hidServiceUUID("1812");
static NimBLEUUID reportUUID("2a4d");
static NimBLEUUID protocolModeUUID("2a4e");
static NimBLEUUID bootKeyboardInUUID("2a22");

struct BleDev {
  std::string addr;
  std::string name;
  int rssi = -100;
  uint8_t addrType = 0;
  bool isHid = false;
  bool hasName = false;
};

static SemaphoreHandle_t bleMutex = nullptr;
static std::vector<BleDev> scannedDevs;
static int bleSel = 0;
static bool isScanning = false;
static bool showAllBeacons = false;
static volatile bool bleConnected = false;
static volatile bool bleConnecting = false;
static volatile bool authSuccess = false;
static volatile uint32_t passkeyShown = 0;
static std::string targetAddr;
static std::string targetName;
static uint8_t targetAddrType = 0;
static bool pendingConnect = false;
static uint8_t lastReport[8] = {0};
static uint8_t inputReportId = 0;
static NimBLEClient* pClient = nullptr;
static TaskHandle_t connectTaskHandle = nullptr;
static QueueHandle_t keyQueue = nullptr;
static Preferences blePrefs;
static unsigned long lastReconnectMs = 0;
static unsigned long reconnectDelayMs = 4000;
static int reconnectIdx = 0;
static constexpr int MAX_PAIRED_KB = 4;

static char hidToAscii(uint8_t code, uint8_t mod) {
  bool shift = isShift(mod);
  bool ctrl = isCtrl(mod);
  if (code >= 0x04 && code <= 0x1D) {
    char c = (char)('a' + (code - 0x04));
    if (ctrl) return (char)(c - 'a' + 1);
    return shift ? (char)(c - 32) : c;
  }
  if (code >= 0x1E && code <= 0x27) {
    static const char NUM_LO[] = "1234567890";
    static const char NUM_HI[] = "!@#$%^&*()";
    return shift ? NUM_HI[code - 0x1E] : NUM_LO[code - 0x1E];
  }
  switch (code) {
    case 0x28: return '\n';
    case 0x29: return 0x1B;
    case 0x2A: return '\b';
    case 0x2B: return '\t';
    case 0x2C: return ' ';
    case 0x2D: return shift ? '_' : '-';
    case 0x2E: return shift ? '+' : '=';
    case 0x2F: return shift ? '{' : '[';
    case 0x30: return shift ? '}' : ']';
    case 0x31: return shift ? '|' : '\\';
    case 0x33: return shift ? ':' : ';';
    case 0x34: return shift ? '"' : '\'';
    case 0x35: return shift ? '~' : '`';
    case 0x36: return shift ? '<' : ',';
    case 0x37: return shift ? '>' : '.';
    case 0x38: return shift ? '?' : '/';
    default: return 0;
  }
}

static void pushKeyEvent(uint8_t code, uint8_t mod, bool pressed) {
  if (!keyQueue) return;
  KeyEvent ev;
  ev.hidCode = code;
  ev.modifiers = mod;
  ev.ascii = hidToAscii(code, mod);
  ev.pressed = pressed;
  xQueueSend(keyQueue, &ev, 0);
}

static void onKeyboardNotify(NimBLERemoteCharacteristic*, uint8_t* pData, size_t length, bool) {
  if (inputReportId != 0 && length > 0 && pData[0] == inputReportId) {
    pData++;
    length--;
  } else if (length == 9 && inputReportId == 0) {
    // Auto-strip leading Report ID byte for 9-byte keyboard HID reports
    pData++;
    length--;
  }
  if (length < 7 || length > 8) return;

  uint8_t modifiers = pData[0];
  uint8_t newRep[8] = {0};
  if (length == 8) {
    memcpy(newRep, pData, 8);
  } else {
    newRep[0] = pData[0];
    memcpy(&newRep[2], &pData[1], 6);
  }

  for (int i = 2; i < 8; i++) {
    if (newRep[i] == 0) continue;
    bool wasDown = false;
    for (int j = 2; j < 8; j++) {
      if (lastReport[j] == newRep[i]) { wasDown = true; break; }
    }
    if (!wasDown) pushKeyEvent(newRep[i], modifiers, true);
  }
  memcpy(lastReport, newRep, 8);
}

// Caller must hold bleMutex!
static int nvsKbCountLocked() {
  int c = blePrefs.getUChar("cnt", 0);
  return (c > MAX_PAIRED_KB) ? MAX_PAIRED_KB : c;
}

static void nvsSaveKbLocked(const std::string& addr, const std::string& name, uint8_t type) {
  int cnt = nvsKbCountLocked();
  for (int i = 0; i < cnt; i++) {
    char ka[8], kn[8], kt[8];
    snprintf(ka, sizeof(ka), "a%d", i);
    snprintf(kn, sizeof(kn), "n%d", i);
    snprintf(kt, sizeof(kt), "t%d", i);
    if (std::string(blePrefs.getString(ka, "").c_str()) == addr) {
      blePrefs.putString(kn, name.c_str());
      blePrefs.putUChar(kt, type);
      blePrefs.putUChar("last", (uint8_t)i);
      return;
    }
  }
  int slot = cnt;
  if (cnt >= MAX_PAIRED_KB) slot = MAX_PAIRED_KB - 1;
  else blePrefs.putUChar("cnt", (uint8_t)(cnt + 1));

  char ka[8], kn[8], kt[8];
  snprintf(ka, sizeof(ka), "a%d", slot);
  snprintf(kn, sizeof(kn), "n%d", slot);
  snprintf(kt, sizeof(kt), "t%d", slot);
  blePrefs.putString(ka, addr.c_str());
  blePrefs.putString(kn, name.c_str());
  blePrefs.putUChar(kt, type);
  blePrefs.putUChar("last", (uint8_t)slot);
}

static bool nvsLoadKbLocked(int idx, std::string& addr, std::string& name, uint8_t& type) {
  if (idx < 0 || idx >= nvsKbCountLocked()) return false;
  char ka[8], kn[8], kt[8];
  snprintf(ka, sizeof(ka), "a%d", idx);
  snprintf(kn, sizeof(kn), "n%d", idx);
  snprintf(kt, sizeof(kt), "t%d", idx);
  addr = blePrefs.getString(ka, "").c_str();
  name = blePrefs.getString(kn, addr.c_str()).c_str();
  type = blePrefs.getUChar(kt, 0);
  return !addr.empty();
}

static void sortScannedDevsLocked() {
  std::sort(scannedDevs.begin(), scannedDevs.end(), [](const BleDev& a, const BleDev& b) {
    if (a.isHid != b.isHid) return a.isHid > b.isHid;
    if (a.hasName != b.hasName) return a.hasName > b.hasName;
    return a.rssi > b.rssi;
  });
}

static class ProdigyScanCallbacks : public NimBLEScanCallbacks {
  void onResult(const NimBLEAdvertisedDevice* dev) override {
    if (!dev->isConnectable() && !showAllBeacons) return;
    bool isHid = dev->isAdvertisingService(hidServiceUUID);
    bool hasName = dev->haveName() && !dev->getName().empty();
    if (!showAllBeacons && !isHid && !hasName) return;

    BleDev d;
    d.addr = dev->getAddress().toString();
    d.name = hasName ? dev->getName() : d.addr;
    d.rssi = dev->getRSSI();
    d.addrType = dev->getAddress().getType();
    d.isHid = isHid;
    d.hasName = hasName;

    if (bleMutex && xSemaphoreTake(bleMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      bool found = false;
      for (auto& ex : scannedDevs) {
        if (ex.addr == d.addr) {
          if (d.hasName) { ex.name = d.name; ex.hasName = true; }
          if (d.isHid) ex.isHid = true;
          ex.rssi = d.rssi;
          found = true;
          break;
        }
      }
      if (!found && scannedDevs.size() < 64) scannedDevs.push_back(d);
      sortScannedDevsLocked();
      xSemaphoreGive(bleMutex);
    }
    if (gScreen == AppScreen::BLUETOOTH) gScreenDirty = true;
  }
} scanCb;

static class ProdigyClientCallbacks : public NimBLEClientCallbacks {
  void onConnect(NimBLEClient*) override {
    Serial.println("[BLE] Connected");
  }
  void onDisconnect(NimBLEClient*, int) override {
    bleConnected = false;
    authSuccess = false;
    memset(lastReport, 0, sizeof(lastReport));
    lastReconnectMs = millis();
    Serial.println("[BLE] Disconnected");
    gScreenDirty = true;
  }
  bool onConnParamsUpdateRequest(NimBLEClient*, const ble_gap_upd_params*) override {
    return false;
  }
  void onPassKeyEntry(NimBLEConnInfo& connInfo) override {
    NimBLEDevice::injectPassKey(connInfo, 123456);
  }
  void onConfirmPasskey(NimBLEConnInfo& connInfo, uint32_t pin) override {
    passkeyShown = pin;
    gScreenDirty = true;
    NimBLEDevice::injectConfirmPasskey(connInfo, true);
  }
  void onAuthenticationComplete(NimBLEConnInfo& connInfo) override {
    authSuccess = connInfo.isEncrypted();
    passkeyShown = 0;
    gScreenDirty = true;
  }
} clientCb;

static bool setupHid() {
  if (!pClient || !pClient->isConnected()) return false;
  if (pClient->getServices(true).empty()) return false;
  NimBLERemoteService* svc = pClient->getService(hidServiceUUID);
  if (!svc) return false;

  if (auto* proto = svc->getCharacteristic(protocolModeUUID)) {
    uint8_t mode = 1;
    proto->writeValue(&mode, 1, true);
  }

  NimBLERemoteCharacteristic* inChar = nullptr;
  inputReportId = 0;
  const auto& chars = svc->getCharacteristics(true);
  for (auto& chr : chars) {
    if (chr->getUUID() != reportUUID) continue;
    for (auto& desc : chr->getDescriptors()) {
      if (desc->getUUID() == NimBLEUUID("2908")) {
        NimBLEAttValue ref = desc->readValue();
        if (ref.size() >= 2 && (uint8_t)ref[1] == 1) {
          inChar = chr;
          inputReportId = (uint8_t)ref[0];
          break;
        }
      }
    }
    if (inChar) break;
  }

  if (inChar && inChar->canNotify()) {
    if (inChar->subscribe(true, onKeyboardNotify)) return true;
  }

  int subCount = 0;
  for (auto& chr : chars) {
    if (chr->getUUID() == reportUUID && chr->canNotify()) {
      if (chr->subscribe(true, onKeyboardNotify)) subCount++;
    }
  }
  if (subCount > 0) return true;

  if (auto* bootChr = svc->getCharacteristic(bootKeyboardInUUID)) {
    if (bootChr->canNotify() && bootChr->subscribe(true, onKeyboardNotify)) return true;
  }
  return false;
}

static void bleConnectTask(void*) {
  bleConnecting = true;
  authSuccess = false;

  std::string localAddr, localName;
  uint8_t localType = 0;
  xSemaphoreTake(bleMutex, portMAX_DELAY);
  localAddr = targetAddr;
  localName = targetName;
  localType = targetAddrType;
  xSemaphoreGive(bleMutex);

  if (pClient && pClient->isConnected()) {
    pClient->disconnect();
    vTaskDelay(pdMS_TO_TICKS(200));
  }

  if (!pClient) {
    pClient = NimBLEDevice::createClient();
    pClient->setClientCallbacks(&clientCb, false);
    pClient->setConnectionParams(24, 40, 0, 200);
    pClient->setConnectTimeout(10000);
  }

  NimBLEAddress addr(localAddr, localType);
  bool ok = pClient->connect(addr, true);
  if (ok) {
    pClient->secureConnection();
    unsigned long t0 = millis();
    while (!authSuccess && pClient->isConnected() && (millis() - t0 < 8000)) {
      vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (pClient->isConnected() && setupHid()) {
      bleConnected = true;
      reconnectDelayMs = 4000;
      xSemaphoreTake(bleMutex, portMAX_DELAY);
      nvsSaveKbLocked(localAddr, localName.empty() ? localAddr : localName, localType);
      xSemaphoreGive(bleMutex);
      Serial.printf("[BLE] HID Ready: %s\n", localName.c_str());
    } else {
      if (pClient->isConnected()) pClient->disconnect();
      bleConnected = false;
    }
  }

  bleConnecting = false;
  lastReconnectMs = millis();
  gScreenDirty = true;
  connectTaskHandle = nullptr;
  vTaskDelete(nullptr);
}

void bleKbdBegin() {
  bleMutex = xSemaphoreCreateMutex();
  keyQueue = xQueueCreate(64, sizeof(KeyEvent));
  NimBLEDevice::init("Prodigy Sticky");
  NimBLEDevice::setSecurityAuth(true, false, false);
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
  NimBLEDevice::setSecurityInitKey(BLE_SM_PAIR_KEY_DIST_ENC);
  NimBLEDevice::setSecurityRespKey(BLE_SM_PAIR_KEY_DIST_ENC);
  NimBLEDevice::setPower(3);

  blePrefs.begin("prodigy_ble", false);

  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->setScanCallbacks(&scanCb, true);
  scan->setInterval(160);
  scan->setWindow(80);
  scan->setActiveScan(true);

  xSemaphoreTake(bleMutex, portMAX_DELAY);
  int cnt = nvsKbCountLocked();
  if (cnt > 0) {
    reconnectIdx = blePrefs.getUChar("last", 0) % cnt;
    lastReconnectMs = millis();
  }
  xSemaphoreGive(bleMutex);
}

void bleKbdStartScan() {
  if (isScanning || bleConnecting) return;
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->stop();
  scan->clearResults();

  xSemaphoreTake(bleMutex, portMAX_DELAY);
  scannedDevs.clear();
  bleSel = 0;
  xSemaphoreGive(bleMutex);

  scan->setScanCallbacks(&scanCb, true);
  scan->setActiveScan(true);
  scan->start(5000, false);
  isScanning = true;
  gScreenDirty = true;
}

void bleKbdLoop() {
  if (isScanning && !NimBLEDevice::getScan()->isScanning()) {
    isScanning = false;
    xSemaphoreTake(bleMutex, portMAX_DELAY);
    sortScannedDevsLocked();
    xSemaphoreGive(bleMutex);
    if (gScreen == AppScreen::BLUETOOTH) gScreenDirty = true;
  }

  if (pendingConnect && !bleConnecting && !connectTaskHandle) {
    pendingConnect = false;
    xTaskCreatePinnedToCore(bleConnectTask, "ble_conn", 6144, nullptr, 2, &connectTaskHandle, 0);
    return;
  }

  if (!bleConnected && !bleConnecting && !isScanning && !connectTaskHandle &&
      !otaServerIsRunning() && !voiceNoteIsBusy()) {
    if (millis() - lastReconnectMs >= reconnectDelayMs) {
      xSemaphoreTake(bleMutex, portMAX_DELAY);
      int cnt = nvsKbCountLocked();
      if (cnt > 0) {
        std::string a, n;
        uint8_t t = 0;
        if (nvsLoadKbLocked(reconnectIdx % cnt, a, n, t)) {
          targetAddr = a;
          targetName = n;
          targetAddrType = t;
          pendingConnect = true;
          reconnectIdx = (reconnectIdx + 1) % cnt;
          reconnectDelayMs = (reconnectDelayMs < 120000) ? (reconnectDelayMs * 2) : 120000;
        }
      }
      xSemaphoreGive(bleMutex);
      lastReconnectMs = millis();
    }
  }
}

bool bleIsConnected() { return bleConnected; }

bool bleKbdPopEvent(KeyEvent& out) {
  if (!keyQueue) return false;
  return xQueueReceive(keyQueue, &out, 0) == pdTRUE;
}

static void connectSelected(int idx) {
  if (bleConnecting) return;
  NimBLEDevice::getScan()->stop();
  isScanning = false;

  xSemaphoreTake(bleMutex, portMAX_DELAY);
  if (idx >= 0 && idx < (int)scannedDevs.size()) {
    targetAddr = scannedDevs[idx].addr;
    targetName = scannedDevs[idx].name;
    targetAddrType = scannedDevs[idx].addrType;
    pendingConnect = true;
  }
  xSemaphoreGive(bleMutex);
  gScreenDirty = true;
}

void drawBluetoothScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  std::vector<BleDev> snap;
  std::string curAddrSnap, curNameSnap;
  xSemaphoreTake(bleMutex, portMAX_DELAY);
  snap = scannedDevs;
  curAddrSnap = targetAddr;
  curNameSnap = targetName;
  if (bleSel >= (int)snap.size() && !snap.empty()) bleSel = (int)snap.size() - 1;
  xSemaphoreGive(bleMutex);

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);
  uiDrawStatusBar(r, gpio, "Bluetooth Keyboard");

  char statusBuf[96];
  if (passkeyShown > 0) {
    snprintf(statusBuf, sizeof(statusBuf), "PAIRING CODE: %06u (type on KB)", (unsigned)passkeyShown);
  } else if (bleConnected) {
    snprintf(statusBuf, sizeof(statusBuf), "Connected: %s", curNameSnap.c_str());
  } else if (bleConnecting) {
    snprintf(statusBuf, sizeof(statusBuf), "Connecting to %s...", curNameSnap.c_str());
  } else if (isScanning) {
    snprintf(statusBuf, sizeof(statusBuf), "Scanning... (%d %s)", (int)snap.size(),
             showAllBeacons ? "all" : "filtered");
  } else {
    snprintf(statusBuf, sizeof(statusBuf), "Found %d devices (%s)", (int)snap.size(),
             showAllBeacons ? "all BLE" : "HID/Named only");
  }
  uiText(r, FONT_SMALL, 10, STATUS_BAR_H + 8, statusBuf, sw - 96, tc);

  const int listTop = STATUS_BAR_H + 34;
  const int lineH = 34;
  int maxVis = (sh - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;

  if (!snap.empty() && (int)snap.size() > maxVis) {
    char pg[24];
    int pageNum = (bleSel / maxVis) + 1;
    int totalPages = ((int)snap.size() + maxVis - 1) / maxVis;
    snprintf(pg, sizeof(pg), "Pg %d/%d", pageNum, totalPages);
    uiRightText(r, FONT_SMALL, sw - 10, STATUS_BAR_H + 8, pg, tc, EpdFontFamily::REGULAR, 78);
  }
  uiLine(r, 6, listTop - 4, sw - 6, listTop - 4, tc);

  if (snap.empty()) {
    uiText(r, FONT_UI, 16, listTop + 20,
           isScanning ? "Put BLE keyboard in pairing mode..." : "Tap 'Scan' to find BLE keyboards.",
           sw - 32, tc);
  } else {
    int startIdx = (bleSel >= maxVis) ? (bleSel - maxVis + 1) : 0;
    for (int i = 0; i < maxVis && (startIdx + i) < (int)snap.size(); i++) {
      int idx = startIdx + i;
      int y = listTop + i * lineH;
      const auto& d = snap[idx];
      bool sel = (idx == bleSel);
      bool cur = (bleConnected && curAddrSnap == d.addr);

      if (sel || cur) uiFillRect(r, 6, y, sw - 12, lineH - 2, tc);
      char label[80];
      snprintf(label, sizeof(label), "%s%s", d.isHid ? "[HID] " : "", d.name.c_str());
      uiText(r, FONT_UI, 14, uiCenterY(r, FONT_UI, y, lineH - 2), label, sw - 96, (sel || cur) ? !tc : tc);

      char rssiBuf[16];
      snprintf(rssiBuf, sizeof(rssiBuf), "%ddBm", d.rssi);
      uiRightText(r, FONT_SMALL, sw - 14, uiCenterY(r, FONT_SMALL, y, lineH - 2), rssiBuf, (sel || cur) ? !tc : tc, EpdFontFamily::REGULAR, 76);
    }
  }

  uiDrawBottomBar(r, "Scan", showAllBeacons ? "Filter:All" : "Filter:HID", "Back", "Pair");
}

void handleBluetoothTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) { bleKbdStartScan(); }
    else if (bar == 1) { showAllBeacons = !showAllBeacons; bleKbdStartScan(); }
    else if (bar == 2) { gScreen = AppScreen::SETTINGS; gScreenDirty = true; }
    else if (bar == 3) { connectSelected(bleSel); }
    return;
  }

  const int listTop = STATUS_BAR_H + 34;
  const int lineH = 34;
  int maxVis = (r.getScreenHeight() - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;
  int startIdx = (bleSel >= maxVis) ? (bleSel - maxVis + 1) : 0;
  if (y >= listTop && y < r.getScreenHeight() - BOTTOM_BAR_H) {
    int idx = startIdx + (y - listTop) / lineH;
    xSemaphoreTake(bleMutex, portMAX_DELAY);
    int sz = (int)scannedDevs.size();
    xSemaphoreGive(bleMutex);
    if (idx >= 0 && idx < sz) {
      bleSel = idx;
      connectSelected(idx);
    }
  }
}

void handleBluetoothKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  xSemaphoreTake(bleMutex, portMAX_DELAY);
  int sz = (int)scannedDevs.size();
  xSemaphoreGive(bleMutex);

  if (ev.hidCode == HID_KEY_ESCAPE) { gScreen = AppScreen::SETTINGS; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_UP && sz > 0) {
    bleSel = (bleSel + sz - 1) % sz;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_DOWN && sz > 0) {
    bleSel = (bleSel + 1) % sz;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
    if (sz == 0) bleKbdStartScan();
    else connectSelected(bleSel);
  }
}
