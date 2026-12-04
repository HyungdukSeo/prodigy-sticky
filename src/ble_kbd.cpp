#include "ble_kbd.h"
#include "ui_core.h"
#include "storage_mgr.h"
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

enum class BleRetryMode : uint8_t {
  NONE = 0,
  DISCONNECT_RETRY,  // Unexpected disconnect: retry every 10s for 1 min (6x) -> auto-OFF
  ENABLE_RETRY       // BT turned ON / boot: retry last KB up to 3x -> stop & allow Scan/Pair
};

static constexpr int MAX_PAIRED_KB = 4;
static constexpr unsigned long BLE_DISCONN_RETRY_INTERVAL_MS = 10000UL;
static constexpr unsigned long BLE_DISCONN_AUTO_OFF_MS       = 60000UL;
static constexpr int BLE_DISCONN_MAX_ATTEMPTS                = 6;
static constexpr unsigned long BLE_ENABLE_RETRY_INTERVAL_MS  = 2500UL;
static constexpr int BLE_ENABLE_MAX_ATTEMPTS                 = 3;

static SemaphoreHandle_t bleMutex = nullptr;
static std::vector<BleDev> scannedDevs;
static int bleSel = 0;
static bool isScanning = false;
static bool showAllBeacons = false;
static volatile bool bleConnected = false;
static volatile bool bleConnecting = false;
static volatile bool authSuccess = false;
static volatile uint32_t passkeyShown = 0;
static volatile bool userDisconnectReq = false;

static std::string targetAddr;
static std::string targetName;
static uint8_t targetAddrType = 0;
static bool targetManualPair = false;
static bool pendingConnect = false;
static std::string bleStatusLine = "Ready";

static BleRetryMode retryMode = BleRetryMode::NONE;
static int retryAttempt = 0;
static unsigned long disconnectStartMs = 0;
static unsigned long nextRetryMs = 0;

static uint8_t lastReport[8] = {0};
static uint8_t inputReportId = 0;
static NimBLEClient* pClient = nullptr;
static TaskHandle_t connectTaskHandle = nullptr;
static QueueHandle_t keyQueue = nullptr;
static Preferences blePrefs;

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
  if (!gConfig.bleEnabled) return;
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

static bool nvsLoadLastKbLocked(std::string& addr, std::string& name, uint8_t& type) {
  int cnt = nvsKbCountLocked();
  if (cnt <= 0) return false;
  int idx = blePrefs.getUChar("last", 0) % cnt;
  return nvsLoadKbLocked(idx, addr, name, type);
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
    if (!gConfig.bleEnabled) return;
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
  void onDisconnect(NimBLEClient*, int reason) override {
    bool wasReady = bleConnected;
    bleConnected = false;
    authSuccess = false;
    passkeyShown = 0;
    memset(lastReport, 0, sizeof(lastReport));
    Serial.printf("[BLE] Disconnected (reason=%d wasReady=%d userReq=%d bleEn=%d)\n",
                  reason, wasReady ? 1 : 0, userDisconnectReq ? 1 : 0, gConfig.bleEnabled ? 1 : 0);

    // Unexpected drop from an active connection while BT is ON ->
    // retry every 10 seconds for 1 minute, then auto-turn BT OFF!
    if (wasReady && gConfig.bleEnabled && !userDisconnectReq) {
      if (bleMutex && xSemaphoreTake(bleMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        retryMode = BleRetryMode::DISCONNECT_RETRY;
        retryAttempt = 0;
        disconnectStartMs = millis();
        // Run 6 retries spaced 10s apart (~2s, 12s, 22s, 32s, 42s, 52s) across the 1-min window
        nextRetryMs = disconnectStartMs + 2000UL;
        bleStatusLine = "Disconnected - Reconnecting (10s x 1m)...";
        xSemaphoreGive(bleMutex);
      }
    }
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

static void waitClientDisconnected(unsigned long maxMs) {
  if (!pClient) return;
  if (pClient->isConnected()) {
    userDisconnectReq = true;
    pClient->disconnect();
  }
  unsigned long t0 = millis();
  while (pClient->isConnected() && (millis() - t0 < maxMs)) {
    vTaskDelay(pdMS_TO_TICKS(30));
  }
}

static bool connectAndSubscribeOnce(const NimBLEAddress& addr, uint32_t timeoutMs, bool& outSecFailed) {
  outSecFailed = false;
  if (!gConfig.bleEnabled) return false;
  pClient->setConnectTimeout(timeoutMs);
  authSuccess = false;
  userDisconnectReq = false;

  if (!pClient->connect(addr, true)) {
    return false;
  }
  if (!gConfig.bleEnabled) {
    waitClientDisconnected(800);
    return false;
  }

  // Synchronous security / bonding handshake
  bool secOk = pClient->secureConnection();
  if (!secOk || !pClient->isConnected()) {
    outSecFailed = true;
    waitClientDisconnected(1000);
    return false;
  }
  authSuccess = true;

  if (setupHid()) {
    return true;
  }
  waitClientDisconnected(1000);
  return false;
}

static void bleConnectTask(void*) {
  bleConnecting = true;
  authSuccess = false;
  gScreenDirty = true;

  std::string localAddr, localName;
  uint8_t localType = 0;
  bool localManual = false;
  BleRetryMode curMode = BleRetryMode::NONE;
  int curAttempt = 0;

  xSemaphoreTake(bleMutex, portMAX_DELAY);
  localAddr = targetAddr;
  localName = targetName;
  localType = targetAddrType;
  localManual = targetManualPair;
  curMode = retryMode;
  curAttempt = retryAttempt;
  xSemaphoreGive(bleMutex);

  if (!gConfig.bleEnabled || localAddr.empty()) {
    bleConnecting = false;
    connectTaskHandle = nullptr;
    gScreenDirty = true;
    vTaskDelete(nullptr);
    return;
  }

  // Ensure any previous connection is completely torn down before reconnecting
  if (pClient && pClient->isConnected()) {
    waitClientDisconnected(1500);
    vTaskDelay(pdMS_TO_TICKS(150));
  }

  if (!pClient) {
    pClient = NimBLEDevice::createClient();
    pClient->setClientCallbacks(&clientCb, false);
    pClient->setConnectionParams(24, 40, 0, 200);
  }

  NimBLEAddress addr(localAddr, localType);
  uint32_t connTimeout = localManual ? 8000 : 6000;
  bool secFailed = false;
  bool ready = connectAndSubscribeOnce(addr, connTimeout, secFailed);

  // Stale-bond recovery on explicit user Pair: clear old bond and retry once cleanly!
  if (!ready && localManual && gConfig.bleEnabled && !pendingConnect) {
    Serial.printf("[BLE] Pair retry after clearing stale bond for %s\n", localAddr.c_str());
    NimBLEDevice::deleteBond(addr);
    vTaskDelay(pdMS_TO_TICKS(250));
    ready = connectAndSubscribeOnce(addr, 8000, secFailed);
  }

  if (ready && gConfig.bleEnabled) {
    bleConnected = true;
    userDisconnectReq = false;
    xSemaphoreTake(bleMutex, portMAX_DELAY);
    retryMode = BleRetryMode::NONE;
    retryAttempt = 0;
    nvsSaveKbLocked(localAddr, localName.empty() ? localAddr : localName, localType);
    bleStatusLine = "Connected: " + (localName.empty() ? localAddr : localName);
    xSemaphoreGive(bleMutex);
    Serial.printf("[BLE] HID Ready: %s (%s)\n", localName.c_str(), localAddr.c_str());
  } else {
    bleConnected = false;
    if (gConfig.bleEnabled && !pendingConnect) {
      xSemaphoreTake(bleMutex, portMAX_DELAY);
      if (localManual) {
        bleStatusLine = "Pair failed: " + (localName.empty() ? localAddr : localName);
      } else if (curMode == BleRetryMode::DISCONNECT_RETRY) {
        char buf[64];
        snprintf(buf, sizeof(buf), "Retry %d/%d failed (next in 10s)", curAttempt, BLE_DISCONN_MAX_ATTEMPTS);
        bleStatusLine = buf;
      } else if (curMode == BleRetryMode::ENABLE_RETRY) {
        char buf[64];
        snprintf(buf, sizeof(buf), "Last KB retry %d/%d failed", curAttempt, BLE_ENABLE_MAX_ATTEMPTS);
        bleStatusLine = buf;
        nextRetryMs = millis() + BLE_ENABLE_RETRY_INTERVAL_MS;
      }
      xSemaphoreGive(bleMutex);
    }
  }

  bleConnecting = false;
  gScreenDirty = true;
  connectTaskHandle = nullptr;
  vTaskDelete(nullptr);
}

static void bleSetEnabledInternal(bool en, bool autoOff) {
  gConfig.bleEnabled = en;
  storageSaveConfig(gConfig);

  if (!en) {
    Serial.printf("[BLE] Turning Bluetooth OFF (autoOff=%d)\n", autoOff ? 1 : 0);
    userDisconnectReq = true;
    NimBLEDevice::getScan()->stop();
    isScanning = false;

    xSemaphoreTake(bleMutex, portMAX_DELAY);
    retryMode = BleRetryMode::NONE;
    retryAttempt = 0;
    pendingConnect = false;
    scannedDevs.clear();
    bleSel = 0;
    bleStatusLine = autoOff ? "BT Auto-OFF (1m timeout)" : "Bluetooth OFF";
    xSemaphoreGive(bleMutex);

    if (pClient) {
      if (bleConnecting) pClient->cancelConnect();
      if (pClient->isConnected()) pClient->disconnect();
    }
    bleConnected = false;
    authSuccess = false;
    passkeyShown = 0;
    gScreenDirty = true;
    return;
  }

  // Turning Bluetooth ON:
  // Automatically try connecting to the last-connected keyboard up to 3 times;
  // after 3 failed attempts, stop auto-retry and scan so the user can pair a new device.
  Serial.println("[BLE] Turning Bluetooth ON...");
  userDisconnectReq = false;
  bool hasSaved = false;
  std::string lastA, lastN;
  uint8_t lastT = 0;

  xSemaphoreTake(bleMutex, portMAX_DELAY);
  hasSaved = nvsLoadLastKbLocked(lastA, lastN, lastT);
  if (hasSaved) {
    retryMode = BleRetryMode::ENABLE_RETRY;
    retryAttempt = 0;
    nextRetryMs = millis();
    bleStatusLine = "Auto-connecting " + lastN + " (1/3)...";
  } else {
    retryMode = BleRetryMode::NONE;
    retryAttempt = 0;
    bleStatusLine = "Bluetooth ON - Scan to pair";
  }
  xSemaphoreGive(bleMutex);

  if (!hasSaved && gScreen == AppScreen::BLUETOOTH) {
    bleKbdStartScan(true);
  }
  gScreenDirty = true;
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

  if (!gConfig.bleEnabled) {
    bleStatusLine = "Bluetooth OFF";
    Serial.println("[BLE] Booted with Bluetooth OFF");
    return;
  }

  xSemaphoreTake(bleMutex, portMAX_DELAY);
  std::string lastA, lastN;
  uint8_t lastT = 0;
  if (nvsLoadLastKbLocked(lastA, lastN, lastT)) {
    retryMode = BleRetryMode::ENABLE_RETRY;
    retryAttempt = 0;
    nextRetryMs = millis() + 800;
    bleStatusLine = "Auto-connecting " + lastN + " (1/3)...";
  } else {
    bleStatusLine = "Ready - Tap Scan to pair";
  }
  xSemaphoreGive(bleMutex);
}

bool bleIsEnabled() {
  return gConfig.bleEnabled;
}

void bleSetEnabled(bool en) {
  if (gConfig.bleEnabled == en) {
    gScreenDirty = true;
    return;
  }
  bleSetEnabledInternal(en, false);
}

bool bleIsConnected() {
  return gConfig.bleEnabled && bleConnected;
}

bool bleIsAutoRetrying() {
  return gConfig.bleEnabled && (retryMode != BleRetryMode::NONE);
}

void bleKbdDisconnect() {
  userDisconnectReq = true;
  xSemaphoreTake(bleMutex, portMAX_DELAY);
  retryMode = BleRetryMode::NONE;
  retryAttempt = 0;
  pendingConnect = false;
  bleStatusLine = "Disconnected (manual)";
  xSemaphoreGive(bleMutex);

  if (pClient) {
    if (bleConnecting) pClient->cancelConnect();
    if (pClient->isConnected()) pClient->disconnect();
  }
  bleConnected = false;
  gScreenDirty = true;
}

void bleKbdStartScan(bool forceRestart) {
  if (!gConfig.bleEnabled) {
    bleStatusLine = "Bluetooth OFF - tap 'BT ON' first";
    gScreenDirty = true;
    return;
  }
  if (isScanning && !forceRestart) return;
  if (!forceRestart && (bleConnecting || pendingConnect)) return;

  // User-initiated Scan cancels any background auto-reconnect so scanning works immediately!
  xSemaphoreTake(bleMutex, portMAX_DELAY);
  if (forceRestart) {
    retryMode = BleRetryMode::NONE;
    retryAttempt = 0;
    pendingConnect = false;
  }
  xSemaphoreGive(bleMutex);

  if (bleConnecting) {
    if (pClient) pClient->cancelConnect();
    // Wait briefly for cancelled task to release BLE controller
    unsigned long w0 = millis();
    while (bleConnecting && (millis() - w0 < 400)) delay(20);
    if (bleConnecting) {
      xSemaphoreTake(bleMutex, portMAX_DELAY);
      bleStatusLine = "Stopping connect... tap Scan again";
      xSemaphoreGive(bleMutex);
      gScreenDirty = true;
      return;
    }
  }

  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->stop();
  scan->clearResults();

  xSemaphoreTake(bleMutex, portMAX_DELAY);
  scannedDevs.clear();
  bleSel = 0;
  bleStatusLine = "Scanning BLE keyboards...";
  xSemaphoreGive(bleMutex);

  scan->setScanCallbacks(&scanCb, true);
  scan->setActiveScan(true);
  scan->start(5000, false);
  isScanning = true;
  gScreenDirty = true;
}

void bleKbdLoop() {
  if (!gConfig.bleEnabled) return;

  if (isScanning && !NimBLEDevice::getScan()->isScanning()) {
    isScanning = false;
    xSemaphoreTake(bleMutex, portMAX_DELAY);
    sortScannedDevsLocked();
    char buf[64];
    snprintf(buf, sizeof(buf), "Found %d devices (%s)",
             (int)scannedDevs.size(), showAllBeacons ? "all" : "HID/Named");
    bleStatusLine = buf;
    xSemaphoreGive(bleMutex);
    if (gScreen == AppScreen::BLUETOOTH) gScreenDirty = true;
  }

  // Spawn pending connection task as soon as previous task has exited
  if (pendingConnect && !bleConnecting && !connectTaskHandle) {
    pendingConnect = false;
    xTaskCreatePinnedToCore(bleConnectTask, "ble_conn", 6144, nullptr, 2, &connectTaskHandle, 0);
    return;
  }

  // Auto-reconnect state machine (only runs when idle & not interfering with OTA/Voice/Scan)
  if (!bleConnected && !bleConnecting && !pendingConnect && !connectTaskHandle &&
      !isScanning && !otaServerIsRunning() && !voiceNoteIsBusy()) {
    unsigned long now = millis();
    bool triggerAutoOff = false;
    bool triggerScanAfterEnableStop = false;

    xSemaphoreTake(bleMutex, portMAX_DELAY);
    if (retryMode == BleRetryMode::DISCONNECT_RETRY) {
      // 1-minute window expired OR all 6 attempts (every 10s) exhausted -> Auto-OFF BT!
      if ((now - disconnectStartMs >= BLE_DISCONN_AUTO_OFF_MS) ||
          (retryAttempt >= BLE_DISCONN_MAX_ATTEMPTS && (long)(now - nextRetryMs) >= 0)) {
        retryMode = BleRetryMode::NONE;
        triggerAutoOff = true;
      } else if ((long)(now - nextRetryMs) >= 0) {
        std::string a, n;
        uint8_t t = 0;
        if (nvsLoadLastKbLocked(a, n, t)) {
          retryAttempt++;
          nextRetryMs = now + BLE_DISCONN_RETRY_INTERVAL_MS;
          targetAddr = a;
          targetName = n;
          targetAddrType = t;
          targetManualPair = false;
          pendingConnect = true;
          char buf[64];
          snprintf(buf, sizeof(buf), "Reconnecting %s (%d/%d)...",
                   n.c_str(), retryAttempt, BLE_DISCONN_MAX_ATTEMPTS);
          bleStatusLine = buf;
          Serial.printf("[BLE] Disconnect retry %d/%d -> %s\n",
                        retryAttempt, BLE_DISCONN_MAX_ATTEMPTS, n.c_str());
        } else {
          retryMode = BleRetryMode::NONE;
          triggerAutoOff = true;
        }
      }
    } else if (retryMode == BleRetryMode::ENABLE_RETRY) {
      // BT turned ON: try last connected device up to 3 times, then stop & let user Scan/Pair!
      if (retryAttempt >= BLE_ENABLE_MAX_ATTEMPTS) {
        retryMode = BleRetryMode::NONE;
        bleStatusLine = "Auto-connect stopped (3/3). Scan/Pair ready.";
        triggerScanAfterEnableStop = (gScreen == AppScreen::BLUETOOTH);
        Serial.println("[BLE] Enable auto-connect stopped after 3 tries -> ready for new pairing");
        gScreenDirty = true;
      } else if ((long)(now - nextRetryMs) >= 0) {
        std::string a, n;
        uint8_t t = 0;
        if (nvsLoadLastKbLocked(a, n, t)) {
          retryAttempt++;
          nextRetryMs = now + BLE_ENABLE_RETRY_INTERVAL_MS;
          targetAddr = a;
          targetName = n;
          targetAddrType = t;
          targetManualPair = false;
          pendingConnect = true;
          char buf[64];
          snprintf(buf, sizeof(buf), "Auto-connecting %s (%d/%d)...",
                   n.c_str(), retryAttempt, BLE_ENABLE_MAX_ATTEMPTS);
          bleStatusLine = buf;
          Serial.printf("[BLE] Enable retry %d/%d -> %s\n",
                        retryAttempt, BLE_ENABLE_MAX_ATTEMPTS, n.c_str());
        } else {
          retryMode = BleRetryMode::NONE;
          bleStatusLine = "Bluetooth ON - Scan to pair";
          triggerScanAfterEnableStop = (gScreen == AppScreen::BLUETOOTH);
        }
      }
    }
    xSemaphoreGive(bleMutex);

    if (triggerAutoOff) {
      bleSetEnabledInternal(false, true);
    } else if (triggerScanAfterEnableStop) {
      bleKbdStartScan(true);
    }
  }
}

bool bleKbdPopEvent(KeyEvent& out) {
  if (!keyQueue) return false;
  return xQueueReceive(keyQueue, &out, 0) == pdTRUE;
}

static void connectSelected(int idx) {
  if (!gConfig.bleEnabled) return;

  // Explicit user Pair ALWAYS stops scanning & cancels any auto-retry loop!
  NimBLEDevice::getScan()->stop();
  isScanning = false;

  std::string a, n;
  uint8_t t = 0;
  bool foundTarget = false;

  xSemaphoreTake(bleMutex, portMAX_DELAY);
  retryMode = BleRetryMode::NONE;
  retryAttempt = 0;

  if (idx >= 0 && idx < (int)scannedDevs.size()) {
    a = scannedDevs[idx].addr;
    n = scannedDevs[idx].name;
    t = scannedDevs[idx].addrType;
    foundTarget = true;
  } else if (scannedDevs.empty() && nvsLoadLastKbLocked(a, n, t)) {
    // No scan list yet -> Pair button directly reconnects the last saved keyboard!
    foundTarget = true;
  }

  if (foundTarget) {
    targetAddr = a;
    targetName = n;
    targetAddrType = t;
    targetManualPair = true;
    pendingConnect = true;
    bleStatusLine = "Pairing " + n + "...";
  }
  xSemaphoreGive(bleMutex);

  if (!foundTarget) {
    bleKbdStartScan(true);
    return;
  }

  // If a previous auto-reconnect attempt was mid-flight, cancel it so our manual Pair starts ASAP!
  if (bleConnecting && pClient) {
    pClient->cancelConnect();
  }
  gScreenDirty = true;
}

void drawBluetoothScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  std::vector<BleDev> snap;
  std::string curAddrSnap, curNameSnap, statusSnap, lastSavedName;
  bool hasSavedKb = false;
  xSemaphoreTake(bleMutex, portMAX_DELAY);
  snap = scannedDevs;
  curAddrSnap = targetAddr;
  curNameSnap = targetName;
  statusSnap = bleStatusLine;
  std::string tmpA; uint8_t tmpT = 0;
  hasSavedKb = nvsLoadLastKbLocked(tmpA, lastSavedName, tmpT);
  if (bleSel >= (int)snap.size() && !snap.empty()) bleSel = (int)snap.size() - 1;
  xSemaphoreGive(bleMutex);

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);
  uiDrawStatusBar(r, gpio, "Bluetooth Keyboard");

  char statusBuf[96];
  if (!gConfig.bleEnabled) {
    snprintf(statusBuf, sizeof(statusBuf), "%s", statusSnap.c_str());
  } else if (passkeyShown > 0) {
    snprintf(statusBuf, sizeof(statusBuf), "PAIRING CODE: %06u (type on KB)", (unsigned)passkeyShown);
  } else if (bleConnected) {
    snprintf(statusBuf, sizeof(statusBuf), "Connected: %s", curNameSnap.c_str());
  } else if (bleConnecting || pendingConnect) {
    snprintf(statusBuf, sizeof(statusBuf), "%s", statusSnap.c_str());
  } else if (isScanning) {
    snprintf(statusBuf, sizeof(statusBuf), "Scanning... (%d %s)", (int)snap.size(),
             showAllBeacons ? "all" : "HID/Named");
  } else {
    snprintf(statusBuf, sizeof(statusBuf), "%s", statusSnap.c_str());
  }
  uiText(r, FONT_SMALL, 10, STATUS_BAR_H + 8, statusBuf, gConfig.bleEnabled ? (sw - 104) : (sw - 20), tc);

  if (gConfig.bleEnabled) {
    uiButton(r, sw - 90, STATUS_BAR_H + 4, 82, 24, showAllBeacons ? "Show:All" : "Show:HID", false);
  }

  const int listTop = STATUS_BAR_H + 34;
  const int lineH = 34;
  int maxVis = (sh - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;
  uiLine(r, 6, listTop - 3, sw - 6, listTop - 3, tc);

  if (!gConfig.bleEnabled) {
    uiText(r, FONT_UI, 16, listTop + 20, "Bluetooth is turned OFF.", sw - 32, tc, EpdFontFamily::BOLD);
    uiText(r, FONT_SMALL, 16, listTop + 48, "Tap 'BT ON' below to reconnect last keyboard (3 tries)", sw - 32, tc);
    uiText(r, FONT_SMALL, 16, listTop + 70, "or scan and pair a new BLE keyboard.", sw - 32, tc);
    if (hasSavedKb) {
      char lastBuf[80];
      snprintf(lastBuf, sizeof(lastBuf), "Last paired: %s", lastSavedName.c_str());
      uiText(r, FONT_SMALL, 16, listTop + 102, lastBuf, sw - 32, tc, EpdFontFamily::BOLD);
    }
  } else if (snap.empty()) {
    if (isScanning) {
      uiText(r, FONT_UI, 16, listTop + 20, "Put BLE keyboard in pairing mode...", sw - 32, tc);
    } else if (hasSavedKb) {
      char lastBuf[96];
      snprintf(lastBuf, sizeof(lastBuf), "Last KB: %s", lastSavedName.c_str());
      uiText(r, FONT_UI, 16, listTop + 20, lastBuf, sw - 32, tc, EpdFontFamily::BOLD);
      uiText(r, FONT_SMALL, 16, listTop + 50,
             bleConnected ? "Keyboard connected. Tap 'Disconn' to disconnect."
                          : "Tap 'Pair' to reconnect last KB, or 'Scan' for new.",
             sw - 32, tc);
    } else {
      uiText(r, FONT_UI, 16, listTop + 20, "Tap 'Scan' to find BLE keyboards.", sw - 32, tc);
    }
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
      uiRightText(r, FONT_SMALL, sw - 14, uiCenterY(r, FONT_SMALL, y, lineH - 2), rssiBuf,
                  (sel || cur) ? !tc : tc, EpdFontFamily::REGULAR, 76);
    }
  }

  if (gConfig.bleEnabled) {
    uiDrawBottomBar(r, "BT OFF", "Scan", "Back", bleConnected ? "Disconn" : "Pair");
  } else {
    uiDrawBottomBar(r, "BT ON", "", "Back", "");
  }
}

void handleBluetoothTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) {
      bleSetEnabled(!gConfig.bleEnabled);
    } else if (bar == 1 && gConfig.bleEnabled) {
      bleKbdStartScan(true);
    } else if (bar == 2) {
      gScreen = AppScreen::SETTINGS;
      gScreenDirty = true;
    } else if (bar == 3 && gConfig.bleEnabled) {
      if (bleConnected) bleKbdDisconnect();
      else connectSelected(bleSel);
    }
    return;
  }

  // Top-right [Show:HID / Show:All] pill button when BT ON
  if (gConfig.bleEnabled && y >= STATUS_BAR_H && y < STATUS_BAR_H + 34 && x >= r.getScreenWidth() - 96) {
    showAllBeacons = !showAllBeacons;
    bleKbdStartScan(true);
    return;
  }

  if (!gConfig.bleEnabled) return;

  const int listTop = STATUS_BAR_H + 34;
  const int lineH = 34;
  int maxVis = (r.getScreenHeight() - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;
  int startIdx = (bleSel >= maxVis) ? (bleSel - maxVis + 1) : 0;
  if (y >= listTop && y < r.getScreenHeight() - BOTTOM_BAR_H) {
    int row = (y - listTop) / lineH;
    if (row >= 0 && row < maxVis) {
      int idx = startIdx + row;
      xSemaphoreTake(bleMutex, portMAX_DELAY);
      int sz = (int)scannedDevs.size();
      xSemaphoreGive(bleMutex);
      if (idx >= 0 && idx < sz) {
        bleSel = idx;
        connectSelected(idx);
      }
    }
  }
}

void handleBluetoothKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  if (ev.hidCode == HID_KEY_ESCAPE) {
    gScreen = AppScreen::SETTINGS;
    gScreenDirty = true;
    return;
  }
  if (!gConfig.bleEnabled) {
    if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
      bleSetEnabled(true);
    }
    return;
  }

  xSemaphoreTake(bleMutex, portMAX_DELAY);
  int sz = (int)scannedDevs.size();
  xSemaphoreGive(bleMutex);

  if (ev.hidCode == HID_KEY_UP && sz > 0) {
    bleSel = (bleSel + sz - 1) % sz;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_DOWN && sz > 0) {
    bleSel = (bleSel + 1) % sz;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
    if (bleConnected) bleKbdDisconnect();
    else connectSelected(bleSel);
  }
}
