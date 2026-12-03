#pragma once

#include "app_config.h"
#include <GfxRenderer.h>
#include <HalGPIO.h>

static constexpr int STATUS_BAR_H = 34;
static constexpr int BOTTOM_BAR_H = 52;

void uiSetupFonts(GfxRenderer& r);

// Safe clipped drawing helpers
void uiText(GfxRenderer& r, int font, int x, int y, const char* text,
            int maxW = 0, bool black = true,
            EpdFontFamily::Style style = EpdFontFamily::REGULAR);
void uiRightText(GfxRenderer& r, int font, int rightEdge, int y, const char* text,
                 bool black = true, EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                 int maxW = 0);
void uiLine(GfxRenderer& r, int x1, int y1, int x2, int y2, bool state = true);
void uiFillRect(GfxRenderer& r, int x, int y, int w, int h, bool state = true);
int uiCenterY(GfxRenderer& r, int font, int rowTop, int rowH);
void uiButton(GfxRenderer& r, int x, int y, int w, int h, const char* label, bool inverted = false);

// Standard chrome
void uiDrawStatusBar(GfxRenderer& r, HalGPIO& gpio, const char* pageTitle);
void uiDrawBottomBar(GfxRenderer& r, const char* b0, const char* b1, const char* b2, const char* b3);
// Returns 0..3 if (x,y) is in the bottom bar, else -1
int uiHitBottomBar(GfxRenderer& r, int x, int y);

// QR Code renderer (centered in box at x,y with maxSize px)
void uiDrawQrCode(GfxRenderer& r, const char* data, int cx, int yTop, int maxSize);

// Home & Settings screens
void drawHomeScreen(GfxRenderer& r, HalGPIO& gpio);
void handleHomeTap(GfxRenderer& r, int x, int y);
void handleHomeKey(const KeyEvent& ev);

void drawSettingsScreen(GfxRenderer& r, HalGPIO& gpio);
void handleSettingsTap(GfxRenderer& r, int x, int y);
void handleSettingsKey(const KeyEvent& ev);

// Quick Settings Overlay (Official Sticky Swipe-Down from Status Bar)
bool quickSettingsIsOpen();
void quickSettingsOpen();
void quickSettingsClose();
void drawQuickSettings(GfxRenderer& r, HalGPIO& gpio);
void handleQuickSettingsTap(GfxRenderer& r, int x, int y);
void handleQuickSettingsKey(const KeyEvent& ev);
bool quickSettingsConsumeSleepRequest();
