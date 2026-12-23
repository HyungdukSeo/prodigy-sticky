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
#include <SDCardManager.h>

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
#include "pepe_chat.h"
#include "notes_app.h"
#include "bus_app.h"
#include "sd_launcher.h"
#include "sudoku_app.h"
#include "mp3_app.h"
#include "usb_dac.h"
#include "ota_update.h"
#include "screensaver.h"
#include "voice_note.h"
#include <esp_sleep.h>
#include <mbedtls/base64.h>

// Global state
ProdigyConfig gConfig;
AppScreen gScreen = AppScreen::HOME;
bool gScreenDirty = true;
bool gForceFullRefresh = false;

HalDisplay gDisplay;
HalGPIO gGpio;
GfxRenderer gRenderer(gDisplay);

static AppScreen lastDrawnScreen = AppScreen::HOME;
static bool oskOverlayReady = false;
static unsigned long lastGyroPollMs = 0;
static Orientation gyroCandidate = Orientation::PORTRAIT;
static int gyroHits = 0;
static unsigned long lastClockTickMs = 0;
static unsigned long pwrDownMs = 0;
static bool pwrVoiceStarted = false;
static bool pwrIgnoreUntilRelease = false;
static bool wakeIgnoreBtnsUntilAllUp = false;
static unsigned long wakeVoiceGuardUntilMs = 0;
static unsigned long chordDownMs = 0;
static bool chordActive = false;
static bool chordSleepFired = false;
static String serialCmdBuf;

// Preserve last active screen & clock prefs across ESP32 Deep Sleep (RTC slow memory)
static constexpr uint32_t RTC_WAKE_MAGIC = 0x50524F44UL;
RTC_DATA_ATTR static uint32_t rtcWakeMagic = 0;
RTC_DATA_ATTR static uint8_t rtcWakeScreen = 0;
RTC_DATA_ATTR static uint8_t rtcWakeOrient = 0;
RTC_DATA_ATTR static uint8_t rtcWakeStyle = 0;
RTC_DATA_ATTR static bool rtcWakeDark = false;
RTC_DATA_ATTR static uint16_t rtcWakeSsMin = 5;
RTC_DATA_ATTR static bool rtcWakeBatAutoSleep = true;
RTC_DATA_ATTR static uint8_t rtcPartialTicks = 0;
RTC_DATA_ATTR static ScreensaverSnap rtcPrevSnap = {};

static uint64_t secondsUntilNextMinute() {
  time_t now = time(nullptr);
  if (now < 1700000000) return 60;
  struct tm t;
  localtime_r(&now, &t);
  // Aim for :02 past the next minute so ESP32 150kHz RC oscillator drift (±2s)
  // never wakes early at :58 and redraws the same minute!
  int rem = (60 - t.tm_sec) + 2;
  if (rem < 5) rem += 60;
  return (uint64_t)rem;
}

void applyOrientation(Orientation o) {
  gConfig.orientation = o;
  switch (o) {
    case Orientation::PORTRAIT:      gRenderer.setOrientation(GfxRenderer::Portrait); break;
    case Orientation::LANDSCAPE_CW:  gRenderer.setOrientation(GfxRenderer::LandscapeClockwise); break;
    case Orientation::PORTRAIT_INV:  gRenderer.setOrientation(GfxRenderer::PortraitInverted); break;
    case Orientation::LANDSCAPE_CCW: gRenderer.setOrientation(GfxRenderer::LandscapeCounterClockwise); break;
  }
  gGpio.setUiOrientation((uint8_t)o);
  oskOverlayReady = false;
  gForceFullRefresh = true;
  gScreenDirty = true;
}

static void dispatchKey(const KeyEvent& ev) {
  if (ev.pressed) screensaverNoteActivity();
  if (screensaverIsActive()) {
    if (ev.pressed) screensaverWake();
    return;
  }
  if (gTextInput.isOpen()) {
    gTextInput.handleKey(ev);
    return;
  }
  if (quickSettingsIsOpen()) {
    handleQuickSettingsKey(ev);
    return;
  }
  if (voiceNoteOverlayActive()) {
    if (ev.pressed) {
      if (ev.hidCode == HID_KEY_ESCAPE) voiceNoteCancel();
      else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == ' ') voiceNoteStopAndTranscribe();
    }
    return;
  }
  switch (gScreen) {
    case AppScreen::HOME:             handleHomeKey(ev); break;
    case AppScreen::TERMINAL_LIST:    handleTerminalListKey(ev); break;
    case AppScreen::TERMINAL_EDIT:    handleTerminalEditKey(ev); break;
    case AppScreen::TERMINAL_SESSION: handleTerminalSessionKey(ev); break;
    case AppScreen::TAILSCALE:        handleTailscaleKey(ev); break;
    case AppScreen::WIFI:             handleWifiKey(ev); break;
    case AppScreen::BLUETOOTH:        handleBluetoothKey(ev); break;
    case AppScreen::SD_APPS:          handleSdAppsKey(ev); break;
    case AppScreen::SETTINGS:         handleSettingsKey(ev); break;
    case AppScreen::PEPE_CHAT:        handlePepeChatKey(ev); break;
    case AppScreen::PEPE_ROOMS:       handlePepeRoomsKey(ev); break;
    case AppScreen::NOTES_LIST:       handleNotesListKey(ev); break;
    case AppScreen::NOTES_EDIT:       handleNotesEditKey(ev); break;
    case AppScreen::BUS_ARRIVAL:      handleBusArrivalKey(ev); break;
    case AppScreen::BUS_STOPS:        handleBusStopsKey(ev); break;
    case AppScreen::SUDOKU:           handleSudokuKey(ev); break;
    case AppScreen::MP3_PLAYER:       handleMp3Key(ev); break;
    case AppScreen::OTA_UPDATE:       handleOtaUpdateKey(ev); break;
    case AppScreen::SCREENSAVER:      break;
    case AppScreen::VOICE_NOTE:       handleVoiceNoteKey(ev); break;
  }
}

static void goHomeClean() {
  if (gScreen == AppScreen::VOICE_NOTE && voiceNoteIsBusy()) {
    if (voiceNoteIsRecording()) voiceNoteCancel();
    else return;  // Keep screen until active STT finishes
  }
  if (gScreen == AppScreen::TERMINAL_SESSION) {
    terminalDisconnect();
  } else if (gScreen == AppScreen::NOTES_EDIT) {
    notesSaveAndClose();
  } else if (gScreen == AppScreen::SUDOKU) {
    sudokuSave();
  }
  gScreen = AppScreen::HOME;
  gScreenDirty = true;
}

static void cycleTopLevelApp(int delta) {
  static const AppScreen APP_ORDER[] = {
    AppScreen::HOME,
    AppScreen::TERMINAL_LIST,
    AppScreen::PEPE_CHAT,
    AppScreen::NOTES_LIST,
    AppScreen::BUS_STOPS,
    AppScreen::SD_APPS,
    AppScreen::SETTINGS
  };
  constexpr int N = (int)(sizeof(APP_ORDER) / sizeof(APP_ORDER[0]));
  int cur = 0;
  for (int i = 0; i < N; i++) {
    if (APP_ORDER[i] == gScreen) { cur = i; break; }
  }
  int next = (cur + delta + N) % N;
  gScreen = APP_ORDER[next];
  gScreenDirty = true;
}

static void dispatchTap(int x, int y) {
  if (gTextInput.isOpen()) {
    gTextInput.handleTap(gRenderer, x, y);
    return;
  }
  if (quickSettingsIsOpen()) {
    handleQuickSettingsTap(gRenderer, x, y);
    return;
  }
  if (voiceNoteOverlayActive()) {
    handleVoiceNoteOverlayTap(gRenderer, x, y);
    return;
  }
  // Official Sticky gesture: Tap Status Bar on any app -> Go Home!
  if (y < STATUS_BAR_H && gScreen != AppScreen::HOME) {
    goHomeClean();
    return;
  }
  switch (gScreen) {
    case AppScreen::HOME:             handleHomeTap(gRenderer, x, y); break;
    case AppScreen::TERMINAL_LIST:    handleTerminalListTap(gRenderer, x, y); break;
    case AppScreen::TERMINAL_EDIT:    handleTerminalEditTap(gRenderer, x, y); break;
    case AppScreen::TERMINAL_SESSION: handleTerminalSessionTap(gRenderer, x, y); break;
    case AppScreen::TAILSCALE:        handleTailscaleTap(gRenderer, x, y); break;
    case AppScreen::WIFI:             handleWifiTap(gRenderer, x, y); break;
    case AppScreen::BLUETOOTH:        handleBluetoothTap(gRenderer, x, y); break;
    case AppScreen::SD_APPS:          handleSdAppsTap(gRenderer, x, y); break;
    case AppScreen::SETTINGS:         handleSettingsTap(gRenderer, x, y); break;
    case AppScreen::PEPE_CHAT:        handlePepeChatTap(gRenderer, x, y); break;
    case AppScreen::PEPE_ROOMS:       handlePepeRoomsTap(gRenderer, x, y); break;
    case AppScreen::NOTES_LIST:       handleNotesListTap(gRenderer, x, y); break;
    case AppScreen::NOTES_EDIT:       handleNotesEditTap(gRenderer, x, y); break;
    case AppScreen::BUS_ARRIVAL:      handleBusArrivalTap(gRenderer, x, y); break;
    case AppScreen::BUS_STOPS:        handleBusStopsTap(gRenderer, x, y); break;
    case AppScreen::SUDOKU:           handleSudokuTap(gRenderer, x, y); break;
    case AppScreen::MP3_PLAYER:       handleMp3Tap(gRenderer, x, y); break;
    case AppScreen::OTA_UPDATE:       handleOtaUpdateTap(gRenderer, x, y); break;
    case AppScreen::SCREENSAVER:      screensaverWake(); break;
    case AppScreen::VOICE_NOTE:       handleVoiceNoteTap(gRenderer, x, y); break;
  }
}

static void dispatchGesture(HalGPIO::TouchGesture g, int x0, int y0, int x1, int y1) {
  screensaverNoteActivity();
  if (screensaverIsActive()) {
    screensaverWake();
    return;
  }
  if (g == HalGPIO::TouchGesture::TAP) {
    // Use initial touch-down point (x0, y0) rather than lift-off (x1, y1)
    // to eliminate finger-roll offset on narrow Portrait keyboard keys.
    dispatchTap(x0, y0);
    return;
  }
  // While OSK modal is open:
  // - Only close on a deliberate long downward swipe starting above the keys.
  // - Treat any other slight drag starting inside the OSK as a key tap at (x0, y0)
  //   so fast thumb typing never drops keys or accidentally dismisses the modal.
  if (gTextInput.isOpen()) {
    const int sh = gRenderer.getScreenHeight();
    const int modalTop = gTextInput.getModalTop(sh);
    const int kbTop = gTextInput.getKbTop(sh);
    const int dy = y1 - y0;
    const int adx = (x1 > x0) ? (x1 - x0) : (x0 - x1);
    if (g == HalGPIO::TouchGesture::SWIPE_DOWN && y0 < kbTop && dy >= 130 && dy >= adx * 2) {
      gTextInput.cancelAndClose();
      return;
    }
    if (y0 >= modalTop) {
      gTextInput.handleTap(gRenderer, x0, y0);
    }
    return;
  }
  // Quick Settings overlay gesture handling
  if (quickSettingsIsOpen()) {
    if (g == HalGPIO::TouchGesture::SWIPE_UP || g == HalGPIO::TouchGesture::SWIPE_UP_BOTTOM_EDGE) {
      quickSettingsClose();
    }
    return;
  }
  if (voiceNoteOverlayActive()) {
    return;  // Swallow swipes while inline voice recording/transcribing popup is active
  }

  // Global Sticky OS edge gestures:
  // 1) Swipe down from top status bar -> Quick Settings overlay
  if (g == HalGPIO::TouchGesture::SWIPE_DOWN_TOP_EDGE) {
    quickSettingsOpen();
    return;
  }
  // 2) Swipe up from bottom edge -> Go Home (saves note if editing)
  if (g == HalGPIO::TouchGesture::SWIPE_UP_BOTTOM_EDGE) {
    goHomeClean();
    return;
  }

  // Horizontal swipes (Official Sticky left/right navigation + sub-screen back)
  if (g == HalGPIO::TouchGesture::SWIPE_LEFT || g == HalGPIO::TouchGesture::SWIPE_RIGHT) {
    bool isRight = (g == HalGPIO::TouchGesture::SWIPE_RIGHT);
    switch (gScreen) {
      case AppScreen::NOTES_EDIT:
        if (isRight) notesSaveAndClose();
        return;
      case AppScreen::BUS_ARRIVAL:
        if (isRight) { gScreen = AppScreen::BUS_STOPS; gScreenDirty = true; }
        return;
      case AppScreen::PEPE_ROOMS:
        if (isRight) { gScreen = AppScreen::PEPE_CHAT; gScreenDirty = true; }
        return;
      case AppScreen::PEPE_CHAT:
        if (isRight) { gScreen = AppScreen::PEPE_ROOMS; gScreenDirty = true; }
        else cycleTopLevelApp(+1);
        return;
      case AppScreen::TERMINAL_EDIT:
        if (isRight) { gScreen = AppScreen::TERMINAL_LIST; gScreenDirty = true; }
        return;
      case AppScreen::TERMINAL_SESSION:
        if (isRight) { terminalDisconnect(); gScreen = AppScreen::TERMINAL_LIST; gScreenDirty = true; }
        return;
      case AppScreen::SUDOKU:
        return;  // Avoid accidental puzzle exit from finger drag on the 9x9 grid
      case AppScreen::MP3_PLAYER:
        if (isRight) { gScreen = AppScreen::SD_APPS; gScreenDirty = true; }
        return;
      case AppScreen::OTA_UPDATE:
      case AppScreen::WIFI:
      case AppScreen::TAILSCALE:
      case AppScreen::BLUETOOTH:
        if (isRight) { gScreen = AppScreen::SETTINGS; gScreenDirty = true; }
        return;
      case AppScreen::VOICE_NOTE:
        if (isRight && !voiceNoteIsBusy()) { gScreen = AppScreen::HOME; gScreenDirty = true; }
        return;
      default:
        cycleTopLevelApp(isRight ? -1 : +1);
        return;
    }
  }

  // Vertical swipes -> natural page scroll in current screen
  bool swipeUp = (g == HalGPIO::TouchGesture::SWIPE_UP);
  switch (gScreen) {
    case AppScreen::SUDOKU:     break;
    case AppScreen::MP3_PLAYER: handleMp3Swipe(swipeUp); break;
    case AppScreen::PEPE_CHAT:  handlePepeChatSwipe(swipeUp); break;
    case AppScreen::PEPE_ROOMS: handlePepeRoomsSwipe(swipeUp); break;
    case AppScreen::NOTES_LIST: handleNotesListSwipe(swipeUp); break;
    case AppScreen::NOTES_EDIT: handleNotesEditSwipe(swipeUp); break;
    case AppScreen::BUS_ARRIVAL: handleBusArrivalSwipe(swipeUp); break;
    case AppScreen::BUS_STOPS:   handleBusStopsSwipe(swipeUp); break;
    case AppScreen::TERMINAL_SESSION: {
      KeyEvent ev;
      ev.hidCode = swipeUp ? HID_KEY_PGDN : HID_KEY_PGUP;
      handleTerminalSessionKey(ev);
      break;
    }
    default: {
      KeyEvent ev;
      ev.hidCode = swipeUp ? HID_KEY_DOWN : HID_KEY_UP;
      dispatchKey(ev);
      break;
    }
  }
}

static void renderCurrentScreen() {
  // Fast path: when OSK is already on-screen and nothing underneath changed,
  // redraw ONLY the OSK modal over the existing framebuffer (saves full app re-render!).
  if (gTextInput.isOpen() && oskOverlayReady && !gForceFullRefresh &&
      gScreen == lastDrawnScreen && !quickSettingsIsOpen() && !voiceNoteOverlayActive()) {
    gTextInput.draw(gRenderer);
    gRenderer.beginRefresh(HalDisplay::FAST_REFRESH);
    return;
  }

  if (gScreen != lastDrawnScreen) {
    oskOverlayReady = false;
    if (gScreen == AppScreen::WIFI && wifiMgrIsEnabled()) wifiMgrOnEnterScreen();
    if (gScreen == AppScreen::BLUETOOTH && bleIsEnabled() && !bleIsConnected() && !bleIsAutoRetrying()) {
      bleKbdStartScan();
    }
    if (gScreen == AppScreen::SD_APPS) sdLauncherRefreshList();
    if (gScreen == AppScreen::NOTES_LIST) notesRefreshList();
    if (gScreen == AppScreen::BUS_ARRIVAL) busOnEnter();
    if (gScreen == AppScreen::SUDOKU) sudokuOnEnter();
    if (gScreen == AppScreen::MP3_PLAYER) mp3OnEnter();
    if (gScreen == AppScreen::OTA_UPDATE) otaUpdateRefreshList();
    if (gScreen == AppScreen::PEPE_CHAT || gScreen == AppScreen::PEPE_ROOMS) pepeChatEnsureConnected();
    lastDrawnScreen = gScreen;
  }

  switch (gScreen) {
    case AppScreen::HOME:             drawHomeScreen(gRenderer, gGpio); break;
    case AppScreen::TERMINAL_LIST:    drawTerminalListScreen(gRenderer, gGpio); break;
    case AppScreen::TERMINAL_EDIT:    drawTerminalEditScreen(gRenderer, gGpio); break;
    case AppScreen::TERMINAL_SESSION: drawTerminalSessionScreen(gRenderer, gGpio); break;
    case AppScreen::TAILSCALE:        drawTailscaleScreen(gRenderer, gGpio); break;
    case AppScreen::WIFI:             drawWifiScreen(gRenderer, gGpio); break;
    case AppScreen::BLUETOOTH:        drawBluetoothScreen(gRenderer, gGpio); break;
    case AppScreen::SD_APPS:          drawSdAppsScreen(gRenderer, gGpio); break;
    case AppScreen::SETTINGS:         drawSettingsScreen(gRenderer, gGpio); break;
    case AppScreen::PEPE_CHAT:        drawPepeChatScreen(gRenderer, gGpio); break;
    case AppScreen::PEPE_ROOMS:       drawPepeRoomsScreen(gRenderer, gGpio); break;
    case AppScreen::NOTES_LIST:       drawNotesListScreen(gRenderer, gGpio); break;
    case AppScreen::NOTES_EDIT:       drawNotesEditScreen(gRenderer, gGpio); break;
    case AppScreen::BUS_ARRIVAL:      drawBusArrivalScreen(gRenderer, gGpio); break;
    case AppScreen::BUS_STOPS:        drawBusStopsScreen(gRenderer, gGpio); break;
    case AppScreen::SUDOKU:           drawSudokuScreen(gRenderer, gGpio); break;
    case AppScreen::MP3_PLAYER:       drawMp3Screen(gRenderer, gGpio); break;
    case AppScreen::OTA_UPDATE:       drawOtaUpdateScreen(gRenderer, gGpio); break;
    case AppScreen::SCREENSAVER:      drawScreensaverScreen(gRenderer, gGpio, false); break;
    case AppScreen::VOICE_NOTE:       drawVoiceNoteScreen(gRenderer, gGpio); break;
  }

  if (quickSettingsIsOpen()) {
    drawQuickSettings(gRenderer, gGpio);
  }

  if (voiceNoteOverlayActive()) {
    drawVoiceNoteOverlay(gRenderer);
  }

  if (gTextInput.isOpen()) {
    gTextInput.draw(gRenderer);
    oskOverlayReady = true;
  } else {
    oskOverlayReady = false;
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
  if (gScreen == AppScreen::NOTES_EDIT) notesSaveAndClose();
  if (gScreen == AppScreen::SUDOKU) sudokuSave();

  // Remember restorable screen & clock display prefs across Deep Sleep
  AppScreen saveScr = screensaverIsActive() ? screensaverGetReturnScreen() : gScreen;
  if (saveScr == AppScreen::SCREENSAVER || saveScr == AppScreen::TERMINAL_SESSION ||
      saveScr == AppScreen::TERMINAL_EDIT || saveScr == AppScreen::OTA_UPDATE ||
      saveScr == AppScreen::VOICE_NOTE) {
    saveScr = AppScreen::HOME;
  }
  rtcWakeMagic = RTC_WAKE_MAGIC;
  rtcWakeScreen = (uint8_t)saveScr;
  rtcWakeOrient = (uint8_t)gConfig.orientation;
  rtcWakeStyle = gConfig.screensaverStyle;
  rtcWakeDark = gConfig.darkMode;
  rtcWakeSsMin = gConfig.screensaverMin;
  rtcWakeBatAutoSleep = gConfig.batteryAutoSleep;
  rtcPartialTicks = 0;

  terminalDisconnect();
  pepeChatDisconnect();
  usbDacStop();
  otaServerStop();
  tailscaleStop();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  NimBLEDevice::deinit(true);

  while (gRenderer.isRefreshing()) {
    gRenderer.pollRefresh();
    delay(2);
  }
  // Draw Smart Hybrid Sleep Cover (initial clean FULL_REFRESH + save RTC snapshot
  // so subsequent 1-minute RTC wakes run flicker-free differential FAST_REFRESH!)
  drawScreensaverScreen(gRenderer, gGpio, true, &rtcPrevSnap);
  gRenderer.displayBuffer(HalDisplay::FULL_REFRESH);
  gDisplay.deepSleep();

  // Arm 1-minute RTC timer wake whenever a Clock is actually displayed on screen
  // (rtcPrevSnap.valid is true for Clock+Info, Minimal Clock, AND SD Photos with 0 photos!).
  // Only skip periodic wakes when an actual BMP photo is shown or battery is confirmed 1..9%.
  const int batPct = gGpio.getBatteryPercentage();
  uint64_t timerSec = 0;
  if (rtcPrevSnap.valid && !(batPct > 0 && batPct < 10)) {
    timerSec = secondsUntilNextMinute();
  }
  Serial.printf("[SYS] Entering Deep Sleep (snapValid=%d bat=%d%% timer=%llus)\n",
                rtcPrevSnap.valid ? 1 : 0, batPct, (unsigned long long)timerSec);
  Serial.flush();
  gGpio.startDeepSleep(timerSec);
}

static void pollPhysicalButtons() {
  gGpio.update();

  if (quickSettingsConsumeSleepRequest()) {
    enterDeepSleepClean();
    return;
  }

  HalGPIO::TouchGesture gest = HalGPIO::TouchGesture::NONE;
  int gx0 = 0, gy0 = 0, gx1 = 0, gy1 = 0;
  while (gGpio.consumeGesture(gest, gx0, gy0, gx1, gy1)) {
    dispatchGesture(gest, gx0, gy0, gx1, gy1);
  }

  bool upDown = gGpio.isPressed(HalGPIO::BTN_UP);
  bool dnDown = gGpio.isPressed(HalGPIO::BTN_DOWN);
  bool pwrDown = gGpio.isPressed(HalGPIO::BTN_POWER);

  // Single press of ANY physical button immediately wakes from Screensaver
  // EXCEPT while MP3 is playing: UP/DOWN adjust volume silently without unlocking!
  if (screensaverIsActive()) {
    if (mp3IsPlaying()) {
      if (gGpio.wasPressed(HalGPIO::BTN_UP)) {
        mp3AdjustVolume(+10);
        return;
      }
      if (gGpio.wasPressed(HalGPIO::BTN_DOWN)) {
        mp3AdjustVolume(-10);
        return;
      }
      if (upDown || dnDown) return;
      if (pwrDown || gGpio.wasPressed(HalGPIO::BTN_POWER)) {
        screensaverWake();
        wakeIgnoreBtnsUntilAllUp = true;
        wakeVoiceGuardUntilMs = millis() + 2000;
        pwrDownMs = 0;
        pwrVoiceStarted = false;
        chordActive = false;
        chordSleepFired = false;
      }
      return;
    }
    if (pwrDown || upDown || dnDown || gGpio.wasAnyPressed()) {
      screensaverWake();
      wakeIgnoreBtnsUntilAllUp = true;
      wakeVoiceGuardUntilMs = millis() + 2000;
      pwrDownMs = 0;
      pwrVoiceStarted = false;
      chordActive = false;
      chordSleepFired = false;
    }
    return;
  }

  // Swallow buttons that were still held down during Sleep/Screensaver wake
  if (wakeIgnoreBtnsUntilAllUp) {
    if (!pwrDown && !upDown && !dnDown) {
      wakeIgnoreBtnsUntilAllUp = false;
    }
    pwrDownMs = 0;
    pwrVoiceStarted = false;
    return;
  }

  // Volume buttons (UP + DOWN held together):
  //   - Short simultaneous press (< 1.8s) -> Go Home (official Sticky chord)
  //   - Long hold (>= 1.8s)               -> Clean Deep Sleep (1m RTC clock cover)
  if (upDown && dnDown) {
    screensaverNoteActivity();
    if (pwrVoiceStarted) {
      pwrVoiceStarted = false;
      pwrDownMs = 0;
      voiceNoteCancel();
    }
    if (!chordActive) {
      chordActive = true;
      chordDownMs = millis();
      chordSleepFired = false;
    } else if (!chordSleepFired && (millis() - chordDownMs >= 1800)) {
      chordSleepFired = true;
      enterDeepSleepClean();
    }
    return;
  } else if (chordActive) {
    // Wait until BOTH volume buttons are released so trailing finger doesn't trigger UP/DOWN
    if (!upDown && !dnDown) {
      chordActive = false;
      if (!chordSleepFired) {
        quickSettingsClose();
        if (gTextInput.isOpen()) gTextInput.close();
        if (screensaverIsActive()) screensaverWake();
        else goHomeClean();
      }
    }
    return;
  }

  if (gGpio.wasPressed(HalGPIO::BTN_UP)) {
    if (mp3IsPlaying()) {
      screensaverNoteActivity();
      mp3AdjustVolume(+10);
    } else {
      KeyEvent ev;
      ev.hidCode = HID_KEY_UP;
      dispatchKey(ev);
    }
  }
  if (gGpio.wasPressed(HalGPIO::BTN_DOWN)) {
    if (mp3IsPlaying()) {
      screensaverNoteActivity();
      mp3AdjustVolume(-10);
    } else {
      KeyEvent ev;
      ev.hidCode = HID_KEY_DOWN;
      dispatchKey(ev);
    }
  }

  // Physical AI / OK / Power button (GPIO4):
  //   - Hold (>= 350ms) -> Push-to-Talk Voice-to-Note (switches to Voice Note, records while held,
  //                        releasing stops recording, transcribes KR/EN, and saves to Notes!)
  //   - Short press     -> Confirm / ENTER (or wake from Screensaver)
  if (pwrIgnoreUntilRelease) {
    if (!gGpio.isPressed(HalGPIO::BTN_POWER)) pwrIgnoreUntilRelease = false;
    return;
  }
  if (gGpio.isPressed(HalGPIO::BTN_POWER)) {
    if (pwrDownMs == 0) {
      pwrDownMs = millis();
      pwrVoiceStarted = false;
    } else if (!pwrVoiceStarted && (millis() - pwrDownMs >= 350)) {
      // Guard against accidental Voice Recording right after waking from sleep
      if (wakeVoiceGuardUntilMs != 0 && (long)(millis() - wakeVoiceGuardUntilMs) < 0) {
        pwrIgnoreUntilRelease = true;
        pwrDownMs = 0;
        return;
      }
      screensaverNoteActivity();
      quickSettingsClose();
      if (gTextInput.isOpen()) gTextInput.close();
      bool started = (gScreen == AppScreen::PEPE_CHAT)
                         ? voiceNoteStartInlineForChat(true)
                         : voiceNoteStartRecording(true);
      if (started) {
        pwrVoiceStarted = true;
      } else {
        // Already busy (transcribing) — ignore release so we don't fire ENTER
        pwrIgnoreUntilRelease = true;
        pwrDownMs = 0;
      }
    }
  } else if (pwrDownMs != 0) {
    unsigned long held = millis() - pwrDownMs;
    pwrDownMs = 0;
    if (pwrVoiceStarted) {
      pwrVoiceStarted = false;
      voiceNoteStopAndTranscribe();
    } else if (held < 350) {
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
      if (serialCmdBuf.length() > 0) screensaverNoteActivity();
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
      } else if (serialCmdBuf == "TS_AUTO ON") {
        gConfig.tailscaleAutoConnect = true;
        storageSaveConfig(gConfig);
        Serial.println("[CMD] TS_AUTO=ON saved");
        if (wifiMgrIsConnected() && !tailscaleIsConnected()) tailscaleStart();
      } else if (serialCmdBuf == "TS_AUTO OFF") {
        gConfig.tailscaleAutoConnect = false;
        storageSaveConfig(gConfig);
        Serial.println("[CMD] TS_AUTO=OFF saved");
      } else if (serialCmdBuf == "SUDOKU_OPEN") {
        gScreen = AppScreen::SUDOKU;
        sudokuOnEnter();
        gScreenDirty = true;
        Serial.println("[CMD] SUDOKU_OPEN triggered");
      } else if (serialCmdBuf == "OTA_SRV ON") {
        otaServerStart();
        Serial.printf("[CMD] OTA_SRV=ON URL=http://%s\n", otaServerUrlShort().c_str());
      } else if (serialCmdBuf == "OTA_SRV OFF") {
        otaServerStop();
        Serial.println("[CMD] OTA_SRV=OFF");
      } else if (serialCmdBuf == "OTA_OPEN") {
        gScreen = AppScreen::OTA_UPDATE;
        otaUpdateRefreshList();
        gScreenDirty = true;
        Serial.println("[CMD] OTA_OPEN triggered");
      } else if (serialCmdBuf == "OTA_STATUS") {
        Serial.printf("[CMD] OTA_SRV=%d URL=%s FILES=%d\n",
                      otaServerIsRunning() ? 1 : 0,
                      otaServerUrlShort().c_str(),
                      otaUpdateFileCount());
      } else if (serialCmdBuf == "SS_OPEN") {
        screensaverEnter();
        Serial.println("[CMD] SS_OPEN triggered");
      } else if (serialCmdBuf == "SS_WAKE") {
        screensaverWake();
        Serial.println("[CMD] SS_WAKE triggered");
      } else if (serialCmdBuf == "SS_INFO") {
        screensaverDumpDebug(gGpio);
      } else if (serialCmdBuf == "VOICE_OPEN") {
        gScreen = AppScreen::VOICE_NOTE;
        gScreenDirty = true;
        Serial.println("[CMD] VOICE_OPEN triggered");
      } else if (serialCmdBuf == "VOICE_TEST") {
        Serial.println("[CMD] VOICE_TEST: recording 2s inline for PePe Chat...");
        gScreen = AppScreen::PEPE_CHAT;
        if (voiceNoteStartInlineForChat(false)) {
          delay(2000);
          voiceNoteStopAndTranscribe();
        } else {
          Serial.println("[CMD] VOICE_TEST skipped (busy)");
        }
      } else if (serialCmdBuf.startsWith("VOICE_STRESS")) {
        int runs = 5;
        if (serialCmdBuf.length() > 12) {
          int v = serialCmdBuf.substring(12).toInt();
          if (v >= 1 && v <= 10) runs = v;
        }
        Serial.printf("[CMD] VOICE_STRESS starting %d sequential inline PePe Chat STT runs...\n", runs);
        gScreen = AppScreen::PEPE_CHAT;
        for (int i = 1; i <= runs; i++) {
          Serial.printf("[STRESS %d/%d] START heap=%u maxBlk=%u psram=%u\n",
                        i, runs,
                        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
          if (!voiceNoteStartInlineForChat(false)) {
            Serial.printf("[STRESS %d/%d] FAILED TO START (busy)\n", i, runs);
            break;
          }
          delay(1500);
          voiceNoteStopAndTranscribe();
          unsigned long w0 = millis();
          while (voiceNoteIsBusy() && (millis() - w0 < 45000)) {
            voiceNoteLoop();
            delay(50);
          }
          voiceNoteLoop();
          Serial.printf("[STRESS %d/%d] END busy=%d heap=%u maxBlk=%u psram=%u\n",
                        i, runs, voiceNoteIsBusy() ? 1 : 0,
                        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
          delay(500);
        }
        Serial.println("[CMD] VOICE_STRESS complete");
      } else if (serialCmdBuf.startsWith("STT_CFG ")) {
        String rest = serialCmdBuf.substring(8);
        int sp = rest.indexOf(' ');
        if (sp > 0) {
          String p = rest.substring(0, sp);
          String k = rest.substring(sp + 1);
          p.trim(); k.trim();
          strncpy(gConfig.sttProvider, p.c_str(), sizeof(gConfig.sttProvider) - 1);
          strncpy(gConfig.sttApiKey, k.c_str(), sizeof(gConfig.sttApiKey) - 1);
          storageSaveConfig(gConfig);
          Serial.printf("[CMD] STT_CFG saved provider=%s keyLen=%u\n",
                        gConfig.sttProvider, (unsigned)strlen(gConfig.sttApiKey));
        }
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
      } else if (serialCmdBuf == "FONT_STATUS") {
        Serial.printf("[CMD] KOREAN_FONT=%d SD=%d\n",
                      koreanFontLoaded() ? 1 : 0, storageIsSdReady() ? 1 : 0);
      } else if (serialCmdBuf.startsWith("BUS_KEY ")) {
        String k = serialCmdBuf.substring(8);
        k.trim();
        if (k.length() > 0) {
          busSetApiKey(k.c_str());
          Serial.println("[CMD] BUS_KEY saved");
        }
      } else if (serialCmdBuf == "BUS_OPEN") {
        gScreen = AppScreen::BUS_STOPS;
        gScreenDirty = true;
        Serial.println("[CMD] BUS_OPEN triggered");
      } else if (serialCmdBuf == "BUS_INFO") {
        busDumpDebug();
      } else if (serialCmdBuf.startsWith("SUBWAY_TEST ")) {
        String kw = serialCmdBuf.substring(12);
        kw.trim();
        busTestSubwaySearch(kw.c_str());
      } else if (serialCmdBuf.startsWith("ORIENT ")) {
        int o = serialCmdBuf.substring(7).toInt();
        if (o >= 0 && o <= 3) {
          gConfig.gyroAuto = false;
          applyOrientation((Orientation)o);
          Serial.printf("[CMD] ORIENT=%d\n", o);
        }
      } else if (serialCmdBuf.startsWith("NAV ")) {
        String dst = serialCmdBuf.substring(4);
        dst.trim();
        quickSettingsClose();
        if (screensaverIsActive() && dst != "SCREENSAVER") screensaverWake();
        if (dst == "HOME") gScreen = AppScreen::HOME;
        else if (dst == "TERMINAL") gScreen = AppScreen::TERMINAL_LIST;
        else if (dst == "TAILSCALE") gScreen = AppScreen::TAILSCALE;
        else if (dst == "WIFI") gScreen = AppScreen::WIFI;
        else if (dst == "BLE") gScreen = AppScreen::BLUETOOTH;
        else if (dst == "SD_APPS") { sdLauncherRefreshList(); gScreen = AppScreen::SD_APPS; }
        else if (dst == "SETTINGS") gScreen = AppScreen::SETTINGS;
        else if (dst == "PEPE") { pepeChatEnsureConnected(); gScreen = AppScreen::PEPE_CHAT; }
        else if (dst == "NOTES") { notesRefreshList(); gScreen = AppScreen::NOTES_LIST; }
        else if (dst == "BUS") { gScreen = AppScreen::BUS_STOPS; }
        else if (dst == "BUS_ARR") { gScreen = AppScreen::BUS_ARRIVAL; busOnEnter(); }
        else if (dst == "SUDOKU") { gScreen = AppScreen::SUDOKU; sudokuOnEnter(); }
        else if (dst == "MP3") { gScreen = AppScreen::MP3_PLAYER; mp3OnEnter(); }
        else if (dst == "OTA") { otaUpdateRefreshList(); gScreen = AppScreen::OTA_UPDATE; }
        else if (dst == "VOICE") gScreen = AppScreen::VOICE_NOTE;
        else if (dst == "SCREENSAVER") screensaverEnter();
        else if (dst == "QUICK") { gScreen = AppScreen::HOME; quickSettingsOpen(); }
        gScreenDirty = true;
        Serial.printf("[CMD] NAV=%s\n", dst.c_str());
      } else if (serialCmdBuf == "OSK_OPEN") {
        gTextInput.open("Message", "Hello", false, [](const std::string& s) {
          Serial.printf("[CMD] OSK_SUBMIT len=%u\n", (unsigned)s.size());
        });
        Serial.println("[CMD] OSK_OPEN triggered");
      } else if (serialCmdBuf.startsWith("TAP ")) {
        int tx = 0, ty = 0;
        if (sscanf(serialCmdBuf.c_str() + 4, "%d %d", &tx, &ty) == 2) {
          dispatchTap(tx, ty);
          Serial.printf("[CMD] TAP %d %d\n", tx, ty);
        }
      } else if (serialCmdBuf.startsWith("OSK_TAP ")) {
        int tx = 0, ty = 0;
        if (sscanf(serialCmdBuf.c_str() + 8, "%d %d", &tx, &ty) == 2) {
          gTextInput.handleTap(gRenderer, tx, ty);
          Serial.printf("[CMD] OSK_TAP %d %d\n", tx, ty);
        }
      } else if (serialCmdBuf == "FB_DUMP") {
        if (gScreenDirty) {
          gScreenDirty = false;
          renderCurrentScreen();
        }
        while (gRenderer.isRefreshing()) { gRenderer.pollRefresh(); delay(2); }
        const uint8_t* fb = gDisplay.getFrameBuffer();
        const size_t total = HalDisplay::BUFFER_SIZE;
        Serial.printf("FB_BEGIN %d %d %u\n",
                      (int)gRenderer.getOrientation(),
                      gConfig.darkMode ? 1 : 0,
                      (unsigned)total);
        char b64[136];
        for (size_t off = 0; off < total; off += 90) {
          size_t chunk = total - off;
          if (chunk > 90) chunk = 90;
          size_t olen = 0;
          mbedtls_base64_encode((unsigned char*)b64, sizeof(b64), &olen, fb + off, chunk);
          b64[olen] = '\0';
          Serial.println(b64);
          if ((off % 1800) == 0) delay(1);
        }
        Serial.println("FB_END");
        Serial.flush();
      } else if (serialCmdBuf.startsWith("SD_PUT ")) {
        // Binary upload over USB serial: "SD_PUT /MUSIC/folder/song name.mp3 <size>"
        String rest = serialCmdBuf.substring(7);
        int sp = rest.lastIndexOf(' ');
        if (sp > 0 && storageIsSdReady()) {
          String path = rest.substring(0, sp);
          size_t expected = (size_t)rest.substring(sp + 1).toInt();
          while (gRenderer.isRefreshing()) { gRenderer.pollRefresh(); delay(2); }
          // Ensure parent directories exist
          int slash = path.indexOf('/', 1);
          while (slash > 0) {
            SdMan.mkdir(path.substring(0, slash).c_str(), true);
            slash = path.indexOf('/', slash + 1);
          }
          SdMan.remove(path.c_str());
          FsFile f;
          if (expected > 0 && SdMan.openFileForWrite("PUT", path.c_str(), f)) {
            Serial.println("READY");
            Serial.flush();
            uint8_t buf[512];
            size_t got = 0;
            unsigned long lastByteMs = millis();
            while (got < expected && (millis() - lastByteMs < 8000)) {
              int avail = Serial.available();
              if (avail > 0) {
                size_t want = expected - got;
                if (want > sizeof(buf)) want = sizeof(buf);
                if ((size_t)avail < want) want = (size_t)avail;
                size_t n = Serial.readBytes(buf, want);
                if (n > 0) {
                  f.write(buf, n);
                  got += n;
                  lastByteMs = millis();
                }
              } else {
                delay(1);
              }
            }
            f.sync();
            f.close();
            if (got == expected) {
              bool fontLoaded = false;
              if (path.endsWith("hangul_16.bin")) {
                fontLoaded = koreanFontBegin();
                gForceFullRefresh = true;
                gScreenDirty = true;
              }
              Serial.printf("[CMD] SD_PUT OK %u bytes (font=%d)\n", (unsigned)got, fontLoaded ? 1 : 0);
            } else {
              Serial.printf("[CMD] SD_PUT SHORT %u/%u\n", (unsigned)got, (unsigned)expected);
            }
          } else {
            Serial.println("[CMD] SD_PUT OPEN_FAILED");
          }
        } else {
          Serial.println("[CMD] SD_PUT BAD_ARGS_OR_NO_SD");
        }
      }
      serialCmdBuf = "";
    } else if (serialCmdBuf.length() < 300) {
      serialCmdBuf += c;
    }
  }
}

static void handleLowPowerClockWake() {
  // Ultra-fast headless 1-minute clock refresh (~0.8s partial / ~1.8s full every 30m,
  // NO Wi-Fi/BLE/SD/Touch!). Uses SSD1677 hardware differential partial refresh (0xFF)
  // by seeding RED RAM with the exact previous frame from RTC memory -> ZERO screen flash!
  gGpio.beginLowPowerClockWake();
  delay(15);  // Allow Wire1 (PCF8563 + BQ27220 + SHT40) pull-ups to settle after wake
  rtcBegin();

  // If ESP32 RC timer woke slightly early (at :57..:59), wait briefly for the minute rollover
  // so we never waste a wake cycle redrawing the old minute!
  {
    time_t now = time(nullptr);
    if (now > 1700000000) {
      struct tm t;
      localtime_r(&now, &t);
      if (t.tm_sec >= 56) {
        delay((unsigned long)(60 - t.tm_sec) * 1000UL + 400UL);
        rtcBegin();
      }
    }
  }

  gConfig.orientation = (Orientation)(rtcWakeOrient <= 3 ? rtcWakeOrient : 0);
  gConfig.screensaverStyle = (rtcWakeStyle <= 2 ? rtcWakeStyle : 0);
  gConfig.darkMode = rtcWakeDark;
  gConfig.screensaverMin = rtcWakeSsMin;
  gConfig.batteryAutoSleep = rtcWakeBatAutoSleep;

  gDisplay.begin();
  uiSetupFonts(gRenderer);
  switch (gConfig.orientation) {
    case Orientation::PORTRAIT:      gRenderer.setOrientation(GfxRenderer::Portrait); break;
    case Orientation::LANDSCAPE_CW:  gRenderer.setOrientation(GfxRenderer::LandscapeClockwise); break;
    case Orientation::PORTRAIT_INV:  gRenderer.setOrientation(GfxRenderer::PortraitInverted); break;
    case Orientation::LANDSCAPE_CCW: gRenderer.setOrientation(GfxRenderer::LandscapeCounterClockwise); break;
  }

  int bat = gGpio.getBatteryPercentage();
  rtcPartialTicks++;
  bool doPartial = (rtcWakeMagic == RTC_WAKE_MAGIC) && rtcPrevSnap.valid && (rtcPartialTicks < 30);

  if (doPartial) {
    // 1) Reconstruct exact previous frame on glass & load into SSD1677 RED RAM (invisible, 21ms)
    drawScreensaverFromSnapshot(gRenderer, rtcPrevSnap, true);
    gDisplay.cleanupGrayscaleBuffers(gDisplay.getFrameBuffer());

    // 2) Draw updated clock/SHT40/battery into BW RAM & run flicker-free differential FAST_REFRESH (0xFF)
    ScreensaverSnap curSnap = {};
    drawScreensaverScreen(gRenderer, gGpio, true, &curSnap);
    rtcPrevSnap = curSnap;
    gDisplay.displayBuffer(HalDisplay::FAST_REFRESH, true);
  } else {
    // Periodic clean full refresh once every 30 minutes (or first wake without snapshot)
    rtcPartialTicks = 0;
    drawScreensaverScreen(gRenderer, gGpio, true, &rtcPrevSnap);
    gDisplay.displayBuffer(HalDisplay::FULL_REFRESH, true);
  }
  gDisplay.deepSleep();

  // Keep periodic 1-minute clock ticks armed unless battery is confirmed critically low (1..9%)
  uint64_t nextSec = !(bat > 0 && bat < 10) ? secondsUntilNextMinute() : 0;
  gGpio.startDeepSleep(nextSec);
}

void setup() {
  // Fast path: 1-minute Deep Sleep RTC timer wake refreshes clock & immediately sleeps again
  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER && rtcWakeMagic == RTC_WAKE_MAGIC) {
    handleLowPowerClockWake();
  }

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
  pepeChatBegin();
  notesBegin();
  busBegin();
  sudokuBegin();
  mp3Begin();
  otaUpdateBegin();
  screensaverBegin();
  voiceNoteBegin();
  if (digitalRead(BTN_PIN_POWER) == LOW ||
      digitalRead(BTN_PIN_UP) == LOW ||
      digitalRead(BTN_PIN_DOWN) == LOW) {
    wakeIgnoreBtnsUntilAllUp = true;
  }

  // Restore previous app screen when waking from Deep Sleep via ANY button (EXT1/EXT0)
  const auto wakeCause = esp_sleep_get_wakeup_cause();
  if ((wakeCause == ESP_SLEEP_WAKEUP_EXT0 || wakeCause == ESP_SLEEP_WAKEUP_EXT1) &&
      rtcWakeMagic == RTC_WAKE_MAGIC) {
    wakeIgnoreBtnsUntilAllUp = true;
    wakeVoiceGuardUntilMs = millis() + 2500;
    AppScreen restored = (AppScreen)rtcWakeScreen;
    if (restored != AppScreen::SCREENSAVER && restored <= AppScreen::MP3_PLAYER) {
      gScreen = restored;
      Serial.printf("[SYS] Woke from Deep Sleep (cause=%d) -> restoring screen %u\n",
                    (int)wakeCause, (unsigned)rtcWakeScreen);
    }
  }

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
  // Drain completed voice results BEFORE polling physical buttons so a quick next press
  // never clobbers pendingPasteToChat / pendingChatError from the just-finished attempt!
  voiceNoteLoop();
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
  pepeChatLoop();
  busLoop(gRenderer.isRefreshing());
  mp3Loop(gRenderer.isRefreshing());
  otaUpdateLoop();

  bool blockAutoSleep = (gScreen == AppScreen::TERMINAL_SESSION) || otaServerIsRunning() ||
                        voiceNoteIsBusy() || mp3IsPlaying();
  if (screensaverLoop(gGpio, blockAutoSleep)) {
    enterDeepSleepClean();
  }

  if (gScreen == AppScreen::HOME && (millis() - lastClockTickMs >= 1000)) {
    lastClockTickMs = millis();
    static unsigned long lastHomeMinKey = 0;
    time_t tnow = time(nullptr);
    unsigned long minKey = (tnow > 1700000000) ? (unsigned long)(tnow / 60) : (millis() / 60000);
    if (minKey != lastHomeMinKey) {
      lastHomeMinKey = minKey;
      gScreenDirty = true;  // Differential FAST_REFRESH: updates only HH:MM without flashing!
    }
  }

  gTextInput.loop(gRenderer.isRefreshing());

  if (gRenderer.isRefreshing()) {
    gRenderer.pollRefresh();
  } else if (gScreenDirty) {
    gScreenDirty = false;
    renderCurrentScreen();
  }

  delay((otaServerIsReceiving() || gTextInput.isOpen() || gRenderer.isRefreshing() || mp3IsPlaying()) ? 2 : 10);
}

static void prodigyMainTask(void*) {
  initArduino();
  setup();
  for (;;) {
    loop();
  }
}

extern "C" void app_main(void) {
  // CRITICAL: Release any deep-sleep hold and latch hardware power rails IMMEDIATELY (<1ms)
  // so battery boot / timer wake never drops out before Arduino setup() runs!
  gpio_deep_sleep_hold_dis();
  gpio_hold_dis((gpio_num_t)PWR_HOLD);
  gpio_hold_dis((gpio_num_t)PWR_LOCK);
  gpio_set_direction((gpio_num_t)PWR_HOLD, GPIO_MODE_OUTPUT);
  gpio_set_level((gpio_num_t)PWR_HOLD, 1);
  gpio_set_direction((gpio_num_t)PWR_LOCK, GPIO_MODE_OUTPUT);
  gpio_set_level((gpio_num_t)PWR_LOCK, 1);

  xTaskCreatePinnedToCore(prodigyMainTask, "prodigy_main", 16384, nullptr, 1, nullptr, 1);
}
