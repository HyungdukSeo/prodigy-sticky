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

// Draw either live Desk Screensaver (sleepCover=false) or Deep Sleep Cover (sleepCover=true)
void drawScreensaverScreen(GfxRenderer& r, HalGPIO& gpio, bool sleepCover = false);

// Cycle settings helpers
const char* screensaverTimeoutLabel(uint16_t mins);
uint16_t screensaverNextTimeout(uint16_t mins);
const char* screensaverStyleLabel(uint8_t style);
void screensaverDumpDebug(const HalGPIO& gpio);
