#include "usb_msc_mode.h"
#include "app_config.h"
#include "ui_core.h"
#include "storage_mgr.h"
#include "korean_font.h"
#include "usb_dac.h"
#include "ota_update.h"
#include "terminal_app.h"
#include "pepe_chat.h"

#include <Arduino.h>
#include <SDCardManager.h>
#include <board_pins.h>
#include <esp_system.h>
#include <cstdio>

#if defined(CONFIG_TINYUSB_ENABLED) && defined(CONFIG_TINYUSB_MSC_ENABLED)
#include <USB.h>
#include <USBMSC.h>
#include "tusb.h"

static SdCard* mscCard = nullptr;
static volatile bool mscHostEjected = false;
static volatile uint32_t mscReadOps = 0;
static volatile uint32_t mscWriteOps = 0;
static USBMSC gUsbMsc;

static int32_t mscOnRead(uint32_t lba, uint32_t offset, void* buffer, uint32_t bufsize) {
  if (!mscCard || !buffer || bufsize == 0) return -1;
  if (offset == 0 && (bufsize % 512) == 0) {
    uint32_t cnt = bufsize / 512;
    bool ok = (cnt == 1) ? mscCard->readSector(lba, (uint8_t*)buffer)
                         : mscCard->readSectors(lba, (uint8_t*)buffer, cnt);
    if (!ok) return -1;
    mscReadOps = mscReadOps + 1;
    return (int32_t)bufsize;
  }
  // Sub-sector fallback (rare)
  uint8_t sec[512];
  if (!mscCard->readSector(lba, sec)) return -1;
  uint32_t avail = (offset < 512) ? (512 - offset) : 0;
  uint32_t take = (bufsize < avail) ? bufsize : avail;
  if (take > 0) memcpy(buffer, sec + offset, take);
  mscReadOps = mscReadOps + 1;
  return (int32_t)take;
}

static int32_t mscOnWrite(uint32_t lba, uint32_t offset, uint8_t* buffer, uint32_t bufsize) {
  if (!mscCard || !buffer || bufsize == 0) return -1;
  if (offset == 0 && (bufsize % 512) == 0) {
    uint32_t cnt = bufsize / 512;
    bool ok = (cnt == 1) ? mscCard->writeSector(lba, buffer)
                         : mscCard->writeSectors(lba, buffer, cnt);
    if (!ok) return -1;
    mscWriteOps = mscWriteOps + 1;
    return (int32_t)bufsize;
  }
  uint8_t sec[512];
  if (!mscCard->readSector(lba, sec)) return -1;
  uint32_t avail = (offset < 512) ? (512 - offset) : 0;
  uint32_t take = (bufsize < avail) ? bufsize : avail;
  if (take > 0) memcpy(sec + offset, buffer, take);
  if (!mscCard->writeSector(lba, sec)) return -1;
  mscWriteOps = mscWriteOps + 1;
  return (int32_t)take;
}

static bool mscOnStartStop(uint8_t power_condition, bool start, bool load_eject) {
  (void)power_condition;
  if (!start && load_eject) {
    mscHostEjected = true;
  }
  return true;
}
#endif

static void drawMscStatusScreen(GfxRenderer& r, HalGPIO& gpio,
                                const char* headline, const char* line1,
                                const char* line2, const char* line3) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);
  uiDrawStatusBar(r, gpio, "USB Drive Mode (SD)");

  int cardX = 20;
  int cardW = sw - 40;
  int cardY = STATUS_BAR_H + 34;
  int cardH = sh - cardY - 64;
  if (cardH > 320) cardH = 320;

  r.drawRect(cardX, cardY, cardW, cardH, tc);
  r.drawRect(cardX + 1, cardY + 1, cardW - 2, cardH - 2, tc);
  uiFillRect(r, cardX + 2, cardY + 2, cardW - 4, 38, tc);
  uiText(r, FONT_UI, cardX + 14, cardY + 11, headline, cardW - 28, !tc, EpdFontFamily::BOLD);

  int y = cardY + 60;
  if (line1 && line1[0]) {
    uiText(r, FONT_UI, cardX + 16, y, line1, cardW - 32, tc, EpdFontFamily::BOLD);
    y += 38;
  }
  if (line2 && line2[0]) {
    uiText(r, FONT_SMALL, cardX + 16, y, line2, cardW - 32, tc);
    y += 30;
  }
  if (line3 && line3[0]) {
    uiText(r, FONT_SMALL, cardX + 16, y, line3, cardW - 32, tc);
    y += 30;
  }

  uiText(r, FONT_SMALL, cardX + 16, cardY + cardH - 34,
         "Copy MP3s to /MUSIC/<folder>/ on the mounted drive.",
         cardW - 32, tc);
}

void usbMscRunBlocking(GfxRenderer& r, HalGPIO& gpio) {
#if !defined(CONFIG_TINYUSB_ENABLED) || !defined(CONFIG_TINYUSB_MSC_ENABLED)
  drawMscStatusScreen(r, gpio, "USB Drive Mode Unavailable",
                      "TinyUSB MSC not enabled in build.", "", "");
  while (r.isRefreshing()) { r.pollRefresh(); delay(2); }
  r.displayBuffer(HalDisplay::FAST_REFRESH);
  delay(1500);
  gScreenDirty = true;
  return;
#else
  while (r.isRefreshing()) { r.pollRefresh(); delay(2); }

  SdCard* card = storageIsSdReady() ? SdMan.getCard() : nullptr;
  uint32_t sectors = card ? card->sectorCount() : 0;
  if (!card || sectors == 0) {
    drawMscStatusScreen(r, gpio, "No microSD Card",
                        "Insert a FAT32 microSD card first.",
                        "Returning to Settings...", "");
    r.displayBuffer(HalDisplay::FAST_REFRESH);
    delay(1500);
    gScreenDirty = true;
    return;
  }

  // Stop any competing USB / SD / Network tasks before claiming SPI2 + USB PHY exclusively!
  usbDacStop();
  otaServerStop();
  terminalDisconnect();
  pepeChatDisconnect();

  float gb = (float)((uint64_t)sectors * 512ULL) / (1024.0f * 1024.0f * 1024.0f);
  char capLine[64];
  snprintf(capLine, sizeof(capLine), "microSD Ready: %.1f GB (PRODIGY Sticky)", gb);

  // IMPORTANT: Complete E-Ink refresh BEFORE starting USB MSC so E-Ink NEVER touches
  // the shared SPI2 bus while the PC is reading/writing microSD sectors!
  drawMscStatusScreen(r, gpio, "USB DRIVE ACTIVE",
                      capLine,
                      "1. Connect USB-C to PC -> Drive mounts automatically.",
                      "2. Eject safely on PC (or press any button to exit).");
  r.displayBuffer(HalDisplay::FAST_REFRESH);

  mscCard = card;
  mscHostEjected = false;
  mscReadOps = 0;
  mscWriteOps = 0;

  gUsbMsc.vendorID("PRODIGY");
  gUsbMsc.productID("Sticky microSD");
  gUsbMsc.productRevision("1.0");
  gUsbMsc.onRead(mscOnRead);
  gUsbMsc.onWrite(mscOnWrite);
  gUsbMsc.onStartStop(mscOnStartStop);
  gUsbMsc.isWritable(true);
  gUsbMsc.mediaPresent(true);
  gUsbMsc.begin(sectors, 512);

  USB.productName("Prodigy Sticky USB Drive");
  USB.manufacturerName("Prodigy");
  USB.begin();

  // Wait for any button held during entry to release + 1.5s safety guard
  unsigned long startMs = millis();
  while (millis() - startMs < 1500) {
    delay(20);
  }
  while (digitalRead(BTN_PIN_POWER) == LOW ||
         digitalRead(BTN_PIN_UP) == LOW ||
         digitalRead(BTN_PIN_DOWN) == LOW) {
    delay(20);
  }

  // Exclusive MSC loop: NEVER touch SPI2/E-Ink here — only poll physical buttons & host eject!
  while (!mscHostEjected) {
    if (digitalRead(BTN_PIN_POWER) == LOW ||
        digitalRead(BTN_PIN_UP) == LOW ||
        digitalRead(BTN_PIN_DOWN) == LOW) {
      delay(40);
      if (digitalRead(BTN_PIN_POWER) == LOW ||
          digitalRead(BTN_PIN_UP) == LOW ||
          digitalRead(BTN_PIN_DOWN) == LOW) {
        break;
      }
    }
    delay(20);
  }

  // Safely detach drive from PC, flush SD card, and reboot into normal OS mode
  gUsbMsc.mediaPresent(false);
  delay(200);
  card->syncDevice();
  gUsbMsc.end();
  tud_disconnect();
  delay(250);

  drawMscStatusScreen(r, gpio, "USB Drive Disconnected",
                      "microSD synced cleanly.",
                      "Rebooting Prodigy Sticky OS...", "");
  r.displayBuffer(HalDisplay::FAST_REFRESH);
  delay(400);
  esp_restart();
#endif
}
