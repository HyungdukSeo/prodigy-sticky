#include <Arduino.h>
#include <WiFi.h>
#include <NimBLEDevice.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <GfxRenderer.h>
#include <board_pins.h>
#include <driver/gpio.h>
#include <esp_ota_ops.h>
#include <esp_heap_caps.h>

#include "app_config.h"
#include "storage_mgr.h"
#include "korean_font.h"
#include "imu_gyro.h"
#include "rtc_clock.h"
#include "osk.h"
#include "ui_core.h"
#include "wifi_mgr.h"
#include "ble_kbd.h"
#include "terminal_app.h"
#include "tailscale_mgr.h"
#include "browser_app.h"
#include "pepe_chat.h"
#include "sd_launcher.h"

// Global state
ProdigyConfig gConfig;
AppScreen gScreen = AppScreen::HOME;
bool gScreenDirty = true;
bool gForceFullRefresh = false;

HalDisplay gDisplay;
HalGPIO gGpio;
GfxRenderer gRenderer(gDisplay);

static AppScreen lastDrawnScreen = AppScreen::HOME;
static unsigned long lastGyroPollMs = 0;
static Orientation gyroCandidate = Orientation::PORTRAIT;
static int gyroHits = 0;
static unsigned long lastClockTickMs = 0;
static unsigned long pwrDownMs = 0;
static bool pwrWasHeldSleep = false;
static String serialCmdBuf;

void applyOrientation(Orientation o) {
  gConfig.orientation = o;
  switch (o) {
    case Orientation::PORTRAIT:      gRenderer.setOrientation(GfxRenderer::Portrait); break;
    case Orientation::LANDSCAPE_CW:  gRenderer.setOrientation(GfxRenderer::LandscapeClockwise); break;
    case Orientation::PORTRAIT_INV:  gRenderer.setOrientation(GfxRenderer::PortraitInverted); break;
    case Orientation::LANDSCAPE_CCW: gRenderer.setOrientation(GfxRenderer::LandscapeCounterClockwise); break;
  }
  gGpio.setUiOrientation((uint8_t)o);
  gForceFullRefresh = true;
  gScreenDirty = true;
}

static void dispatchKey(const KeyEvent& ev) {
  if (gTextInput.isOpen()) {
    gTextInput.handleKey(ev);
    return;
  }
  switch (gScreen) {
    case AppScreen::HOME:             handleHomeKey(ev); break;
    case AppScreen::TERMINAL_LIST:    handleTerminalListKey(ev); break;
    case AppScreen::TERMINAL_EDIT:    handleTerminalEditKey(ev); break;
    case AppScreen::TERMINAL_SESSION: handleTerminalSessionKey(ev); break;
    case AppScreen::BROWSER:          handleBrowserKey(ev); break;
    case AppScreen::TAILSCALE:        handleTailscaleKey(ev); break;
    case AppScreen::WIFI:             handleWifiKey(ev); break;
    case AppScreen::BLUETOOTH:        handleBluetoothKey(ev); break;
    case AppScreen::SD_APPS:          handleSdAppsKey(ev); break;
    case AppScreen::SETTINGS:         handleSettingsKey(ev); break;
    case AppScreen::PEPE_CHAT:        handlePepeChatKey(ev); break;
    case AppScreen::PEPE_ROOMS:       handlePepeRoomsKey(ev); break;
  }
}

static void dispatchTap(int x, int y) {
  if (gTextInput.isOpen()) {
    gTextInput.handleTap(gRenderer, x, y);
    return;
  }
  switch (gScreen) {
    case AppScreen::HOME:             handleHomeTap(gRenderer, x, y); break;
    case AppScreen::TERMINAL_LIST:    handleTerminalListTap(gRenderer, x, y); break;
    case AppScreen::TERMINAL_EDIT:    handleTerminalEditTap(gRenderer, x, y); break;
    case AppScreen::TERMINAL_SESSION: handleTerminalSessionTap(gRenderer, x, y); break;
    case AppScreen::BROWSER:          handleBrowserTap(gRenderer, x, y); break;
    case AppScreen::TAILSCALE:        handleTailscaleTap(gRenderer, x, y); break;
    case AppScreen::WIFI:             handleWifiTap(gRenderer, x, y); break;
    case AppScreen::BLUETOOTH:        handleBluetoothTap(gRenderer, x, y); break;
    case AppScreen::SD_APPS:          handleSdAppsTap(gRenderer, x, y); break;
    case AppScreen::SETTINGS:         handleSettingsTap(gRenderer, x, y); break;
    case AppScreen::PEPE_CHAT:        handlePepeChatTap(gRenderer, x, y); break;
    case AppScreen::PEPE_ROOMS:       handlePepeRoomsTap(gRenderer, x, y); break;
  }
}

static void renderCurrentScreen() {
  if (gScreen != lastDrawnScreen) {
    if (gScreen == AppScreen::WIFI) wifiMgrStartScan();
    if (gScreen == AppScreen::BLUETOOTH) bleKbdStartScan();
    if (gScreen == AppScreen::SD_APPS) sdLauncherRefreshList();
    if (gScreen == AppScreen::PEPE_CHAT || gScreen == AppScreen::PEPE_ROOMS) pepeChatEnsureConnected();
    lastDrawnScreen = gScreen;
  }

  switch (gScreen) {
    case AppScreen::HOME:             drawHomeScreen(gRenderer, gGpio); break;
    case AppScreen::TERMINAL_LIST:    drawTerminalListScreen(gRenderer, gGpio); break;
    case AppScreen::TERMINAL_EDIT:    drawTerminalEditScreen(gRenderer, gGpio); break;
    case AppScreen::TERMINAL_SESSION: drawTerminalSessionScreen(gRenderer, gGpio); break;
    case AppScreen::BROWSER:          drawBrowserScreen(gRenderer, gGpio); break;
    case AppScreen::TAILSCALE:        drawTailscaleScreen(gRenderer, gGpio); break;
    case AppScreen::WIFI:             drawWifiScreen(gRenderer, gGpio); break;
    case AppScreen::BLUETOOTH:        drawBluetoothScreen(gRenderer, gGpio); break;
    case AppScreen::SD_APPS:          drawSdAppsScreen(gRenderer, gGpio); break;
    case AppScreen::SETTINGS:         drawSettingsScreen(gRenderer, gGpio); break;
    case AppScreen::PEPE_CHAT:        drawPepeChatScreen(gRenderer, gGpio); break;
    case AppScreen::PEPE_ROOMS:       drawPepeRoomsScreen(gRenderer, gGpio); break;
  }

  if (gTextInput.isOpen()) {
    gTextInput.draw(gRenderer);
  }

  if (gForceFullRefresh) {
    gForceFullRefresh = false;
    gRenderer.beginRefresh(HalDisplay::FULL_REFRESH);
  } else {
    gRenderer.beginRefresh(HalDisplay::FAST_REFRESH);
  }
}

static void enterDeepSleepClean() {
  Serial.println("[SYS] Shutting down subsystems for deep sleep...");
  terminalDisconnect();
  pepeChatDisconnect();
  tailscaleStop();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  NimBLEDevice::deinit(true);

  while (gRenderer.isRefreshing()) {
    gRenderer.pollRefresh();
    delay(2);
  }
  gRenderer.clearScreen();
  uiText(gRenderer, FONT_BODY, 30, gRenderer.getScreenHeight() / 2 - 20, "Prodigy Sticky - Sleeping", 0, true, EpdFontFamily::BOLD);
  uiText(gRenderer, FONT_SMALL, 30, gRenderer.getScreenHeight() / 2 + 10, "Press Power button to wake", 0, true);
  gRenderer.displayBuffer(HalDisplay::FULL_REFRESH);
  gDisplay.deepSleep();
  gGpio.startDeepSleep();
}

static void pollPhysicalButtons() {
  gGpio.update();

  int tx = 0, ty = 0;
  if (gGpio.consumeTap(tx, ty)) {
    dispatchTap(tx, ty);
  }

  if (gGpio.wasPressed(HalGPIO::BTN_UP)) {
    KeyEvent ev;
    ev.hidCode = HID_KEY_UP;
    dispatchKey(ev);
  }
  if (gGpio.wasPressed(HalGPIO::BTN_DOWN)) {
    KeyEvent ev;
    ev.hidCode = HID_KEY_DOWN;
    dispatchKey(ev);
  }

  // Physical POWER / AI / OK button (GPIO4):
  // Hold >= 3s -> Clean Deep Sleep; Short press -> Confirm (Phase 2: AI shortcut)
  if (gGpio.isPressed(HalGPIO::BTN_POWER)) {
    if (pwrDownMs == 0) {
      pwrDownMs = millis();
      pwrWasHeldSleep = false;
    } else if (!pwrWasHeldSleep && (millis() - pwrDownMs >= 3000)) {
      pwrWasHeldSleep = true;
      enterDeepSleepClean();
    }
  } else if (pwrDownMs != 0) {
    unsigned long held = millis() - pwrDownMs;
    pwrDownMs = 0;
    if (!pwrWasHeldSleep && held < 1500) {
      KeyEvent ev;
      ev.hidCode = HID_KEY_ENTER;
      ev.ascii = '\n';
      dispatchKey(ev);
    }
  }
}

static void pollGyroAutoRotate() {
  if (!gConfig.gyroAuto || gTextInput.isOpen()) return;
  if (millis() - lastGyroPollMs < 600) return;
  lastGyroPollMs = millis();

  Orientation detected;
  if (imuReadOrientation(detected) && detected != gConfig.orientation) {
    if (detected == gyroCandidate) {
      gyroHits++;
      if (gyroHits >= 2) {
        gyroHits = 0;
        applyOrientation(detected);
      }
    } else {
      gyroCandidate = detected;
      gyroHits = 1;
    }
  } else {
    gyroHits = 0;
  }
}

// USB Serial maintenance console (115200): SD_STATUS, FORMAT_SD, REMOUNT_SD, SYS_INFO
static void pollSerialCommands() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      serialCmdBuf.trim();
      if (serialCmdBuf == "SD_STATUS") {
        Serial.printf("[CMD] SD_READY=%d LITTLEFS_READY=%d SD_DET_PIN=%d\n",
                      storageIsSdReady() ? 1 : 0,
                      storageIsLittleFsReady() ? 1 : 0,
                      digitalRead(SD_DET));
      } else if (serialCmdBuf == "FORMAT_SD") {
        while (gRenderer.isRefreshing()) { gRenderer.pollRefresh(); delay(2); }
        bool ok = storageFormatSdFat32();
        Serial.printf("[CMD] FORMAT_SD=%s\n", ok ? "OK" : "FAILED");
        gScreenDirty = true;
      } else if (serialCmdBuf == "REMOUNT_SD") {
        bool ok = storageRemountSd();
        Serial.printf("[CMD] REMOUNT_SD=%s\n", ok ? "OK" : "FAILED");
        gScreenDirty = true;
      } else if (serialCmdBuf == "SYS_INFO") {
        Serial.printf("[CMD] VER=%s FREE_HEAP=%u MAX_BLK=%u FREE_PSRAM=%u BAT=%d%% WIFI=%d TS=%d TS_IP=%s EXIT=%s BLE=%d SD=%d\n",
                      PRODIGY_VERSION,
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                      gGpio.getBatteryPercentage(),
                      WiFi.status() == WL_CONNECTED ? 1 : 0,
                      tailscaleIsConnected() ? 1 : 0,
                      tailscaleStatusShort(),
                      tailscaleGetExitNodeIp().c_str(),
                      bleIsConnected() ? 1 : 0,
                      storageIsSdReady() ? 1 : 0);
      } else if (serialCmdBuf == "TS_START") {
        Serial.println("[CMD] Starting Tailscale...");
        tailscaleStart();
      } else if (serialCmdBuf == "TS_STOP") {
        Serial.println("[CMD] Stopping Tailscale...");
        tailscaleStop();
      } else if (serialCmdBuf == "TERM_INFO") {
        terminalDumpDebug();
      } else if (serialCmdBuf.startsWith("TERM_TEST")) {
        int slot = 1;
        if (serialCmdBuf.length() > 9) slot = serialCmdBuf.substring(9).toInt();
        if (slot < 1) slot = 1;
        terminalTestConnectSlot(slot);
      } else if (serialCmdBuf.startsWith("PEPE_URL ")) {
        String u = serialCmdBuf.substring(9);
        u.trim();
        if (u.length() > 0) {
          pepeChatOpenWithUrl(u.c_str());
          Serial.println("[CMD] PEPE_URL saved & opened");
        }
      } else if (serialCmdBuf == "PEPE_OPEN") {
        Serial.println("[CMD] Opening PePe AI Chat...");
        pepeChatEnsureConnected();
        gScreen = AppScreen::PEPE_CHAT;
        gScreenDirty = true;
      } else if (serialCmdBuf == "PEPE_INFO") {
        pepeChatDumpDebug();
      } else if (serialCmdBuf.startsWith("PEPE_ROOM")) {
        int idx = 0;
        if (serialCmdBuf.length() > 9) idx = serialCmdBuf.substring(9).toInt();
        pepeChatSelectRoomIndex(idx);
      }
      serialCmdBuf = "";
    } else if (serialCmdBuf.length() < 300) {
      serialCmdBuf += c;
    }
  }
}

void setup() {
  Serial.begin(115200);
  Serial.println("\n=== Prodigy Sticky OS v" PRODIGY_VERSION " ===");

  sdLauncherCheckRecoveryBoot();

  gGpio.begin();
  pinMode(SD_DET, INPUT_PULLUP);
  gDisplay.begin();
  uiSetupFonts(gRenderer);

  storageBegin();
  storageLoadConfig(gConfig);
  storageLoadTerminals(gConfig);
  storageLoadBookmarks(gConfig);

  koreanFontBegin();
  rtcBegin();
  imuBegin();

  applyOrientation(gConfig.orientation);

  wifiMgrBegin();
  bleKbdBegin();
  terminalBegin();
  tailscaleBegin();
  browserBegin();
  pepeChatBegin();

  // Confirm OTA image healthy (cancels bootloader rollback when running from ota_0/ota_1)
  esp_ota_mark_app_valid_cancel_rollback();

  gForceFullRefresh = true;
  gScreenDirty = true;
  Serial.printf("[SYS] Boot complete! Heap=%u PSRAM=%u SD=%d Bat=%d%%\n",
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                storageIsSdReady() ? 1 : 0,
                gGpio.getBatteryPercentage());
}

void loop() {
  pollSerialCommands();
  pollPhysicalButtons();

  KeyEvent kev;
  while (bleKbdPopEvent(kev)) {
    dispatchKey(kev);
  }

  pollGyroAutoRotate();
  wifiMgrLoop();
  bleKbdLoop();
  tailscaleLoop();
  terminalLoop();
  browserLoop();
  pepeChatLoop();

  if (gScreen == AppScreen::HOME && (millis() - lastClockTickMs >= 60000)) {
    lastClockTickMs = millis();
    gScreenDirty = true;
  }

  if (gRenderer.isRefreshing()) {
    gRenderer.pollRefresh();
  } else if (gScreenDirty) {
    gScreenDirty = false;
    renderCurrentScreen();
  }

  delay(10);
}

static void prodigyMainTask(void*) {
  initArduino();
  setup();
  for (;;) {
    loop();
  }
}

extern "C" void app_main(void) {
  // CRITICAL: Latch hardware power hold/lock rails IMMEDIATELY at boot (<1ms)
  // so battery boot never drops out before Arduino setup() runs!
  gpio_set_direction((gpio_num_t)PWR_HOLD, GPIO_MODE_OUTPUT);
  gpio_set_level((gpio_num_t)PWR_HOLD, 1);
  gpio_set_direction((gpio_num_t)PWR_LOCK, GPIO_MODE_OUTPUT);
  gpio_set_level((gpio_num_t)PWR_LOCK, 1);

  xTaskCreatePinnedToCore(prodigyMainTask, "prodigy_main", 16384, nullptr, 1, nullptr, 1);
}
