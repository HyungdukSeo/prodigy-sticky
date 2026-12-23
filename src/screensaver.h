#pragma once

#include "app_config.h"
#include <GfxRenderer.h>
#include <HalGPIO.h>

enum class ScreensaverStyle : uint8_t {
  CLOCK_INFO = 0,
  SD_PHOTOS  = 1,
  MINIMAL    = 2
};

void screensaverBegin();
void screensaverNoteActivity();
bool screensaverIsActive();
bool screensaverIsUsbPowered(const HalGPIO& gpio);

// Called from main loop: returns true if battery auto-sleep should trigger now
bool screensaverLoop(const HalGPIO& gpio, bool blockSleep);

// Enter/exit live Desk Screensaver (keeps Wi-Fi/Tailscale alive, updates every minute)
void screensaverEnter();
void screensaverWake();
AppScreen screensaverGetReturnScreen();

// Snapshot of rendered sleep cover (stored in RTC slow RAM across Deep Sleep
// so 1-minute RTC wakes can seed SSD1677 RED RAM and run flicker-free FAST_REFRESH!)
struct ScreensaverSnap {
  bool valid = false;
  char timeStr[16] = "";
  char dateStr[40] = "";
  bool shtValid = false;
  float tempC = 0.0f;
  float humPct = 0.0f;
  int batPct = 0;
  bool usbOn = false;
  uint16_t ssMin = 5;
  bool batAutoSleep = true;
  bool musicActive = false;
  bool musicPlaying = false;
  char musicTitle[64] = "";
  char musicSub[48] = "";
  char musicLyric[96] = "";
};

// Draw either live Desk Screensaver (sleepCover=false) or Deep Sleep Cover (sleepCover=true).
// If outSnap != nullptr, records exact rendered values for next differential partial refresh.
void drawScreensaverScreen(GfxRenderer& r, HalGPIO& gpio, bool sleepCover = false,
                           ScreensaverSnap* outSnap = nullptr);

// Re-render exact previous sleep cover frame from RTC snapshot (for seeding SSD1677 RED RAM)
void drawScreensaverFromSnapshot(GfxRenderer& r, const ScreensaverSnap& snap, bool sleepCover = true);

// Cycle settings helpers
const char* screensaverTimeoutLabel(uint16_t mins);
uint16_t screensaverNextTimeout(uint16_t mins);
const char* screensaverStyleLabel(uint8_t style);
void screensaverDumpDebug(const HalGPIO& gpio);
