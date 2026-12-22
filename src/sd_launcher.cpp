#include "sd_launcher.h"
#include "sudoku_app.h"
#include "mp3_app.h"
#include "ui_core.h"
#include "storage_mgr.h"

#include <Arduino.h>
#include <SDCardManager.h>
#include <board_pins.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_app_format.h>
#include <esp_heap_caps.h>
#include <string>
#include <vector>

struct SdAppEntry {
  std::string filename;
  std::string fullPath;
  uint32_t sizeBytes = 0;
  bool validHeader = false;
};

static std::vector<SdAppEntry> sdApps;
static int sdAppSel = 0;
static std::string launcherStatus = "Put ESP32-S3 .bin apps in /apps/ on microSD";
static bool listScanned = false;

void sdLauncherCheckRecoveryBoot() {
  pinMode(BTN_PIN_UP, INPUT_PULLUP);
  pinMode(BTN_PIN_DOWN, INPUT_PULLUP);
  delay(10);
  if (digitalRead(BTN_PIN_UP) == LOW && digitalRead(BTN_PIN_DOWN) == LOW) {
    const esp_partition_t* running = esp_ota_get_running_partition();
    const esp_partition_t* fallback = esp_ota_get_next_update_partition(running);
    if (fallback && running && fallback != running) {
      Serial.printf("[SD-OTA] Recovery combo UP+DOWN held -> switching %s -> %s!\n",
                    running->label, fallback->label);
      if (esp_ota_set_boot_partition(fallback) == ESP_OK) {
        delay(200);
        esp_restart();
      }
    }
  }
}

void sdLauncherRefreshList() {
  sdApps.clear();
  sdAppSel = 0;
  listScanned = true;

  if (!storageIsSdReady()) {
    launcherStatus = "No microSD card detected";
    return;
  }
  if (!SdMan.exists("/apps")) {
    SdMan.mkdir("/apps");
  }

  FsFile dir;
  if (!SdMan.openFileForRead("OTA", "/apps", dir)) {
    launcherStatus = "Cannot open /apps on microSD";
    return;
  }

  FsFile entry;
  char nameBuf[96];
  while (entry.openNext(&dir, O_RDONLY)) {
    if (!entry.isDir()) {
      entry.getName(nameBuf, sizeof(nameBuf));
      std::string fname = nameBuf;
      if (fname.size() > 4 && fname[0] != '.' &&
          (fname.substr(fname.size() - 4) == ".bin" || fname.substr(fname.size() - 4) == ".BIN")) {
        SdAppEntry app;
        app.filename = fname;
        app.fullPath = "/apps/" + fname;
        app.sizeBytes = (uint32_t)entry.fileSize();
        esp_image_header_t hdr = {};
        if (entry.read(&hdr, sizeof(hdr)) == (int)sizeof(hdr) &&
            hdr.magic == ESP_IMAGE_HEADER_MAGIC &&
            hdr.chip_id == ESP_CHIP_ID_ESP32S3) {
          app.validHeader = true;
        }
        sdApps.push_back(app);
      }
    }
    entry.close();
  }
  dir.close();

  char msg[64];
  snprintf(msg, sizeof(msg), "Found %d sideloadable app(s) in /apps/", (int)sdApps.size());
  launcherStatus = msg;
}

static void flashAndBootApp(GfxRenderer& r, HalGPIO& gpio, int idx) {
  if (idx < 0 || idx >= (int)sdApps.size()) return;
  const SdAppEntry& app = sdApps[idx];
  if (!app.validHeader) {
    launcherStatus = "Invalid ESP32-S3 app binary (bad magic)";
    gScreenDirty = true;
    return;
  }

  // Always sideload into the INACTIVE OTA slot (usually ota_1, leaving ota_0 intact!)
  const esp_partition_t* running = esp_ota_get_running_partition();
  const esp_partition_t* target = esp_ota_get_next_update_partition(running);
  if (!target) {
    launcherStatus = "No target OTA partition available";
    gScreenDirty = true;
    return;
  }
  if (app.sizeBytes > target->size) {
    launcherStatus = "App binary exceeds 8MB OTA slot!";
    gScreenDirty = true;
    return;
  }

  FsFile f;
  if (!SdMan.openFileForRead("OTA", app.fullPath.c_str(), f)) {
    launcherStatus = "Failed to open .bin on microSD";
    gScreenDirty = true;
    return;
  }

  esp_ota_handle_t otaHandle = 0;
  esp_err_t err = esp_ota_begin(target, app.sizeBytes, &otaHandle);
  if (err != ESP_OK) {
    f.close();
    launcherStatus = "esp_ota_begin failed";
    gScreenDirty = true;
    return;
  }

  static constexpr size_t CHUNK = 16384;
  uint8_t* buf = (uint8_t*)heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf) buf = (uint8_t*)malloc(4096);
  size_t bufSz = buf ? (heap_caps_get_allocated_size(buf) >= CHUNK ? CHUNK : 4096) : 0;

  uint32_t written = 0;
  int lastPct = -10;
  while (written < app.sizeBytes && bufSz > 0) {
    int n = f.read(buf, bufSz);
    if (n <= 0) break;
    err = esp_ota_write(otaHandle, buf, (size_t)n);
    if (err != ESP_OK) break;
    written += (uint32_t)n;

    int pct = (int)((uint64_t)written * 100ULL / app.sizeBytes);
    if (pct - lastPct >= 20 || pct == 100) {
      lastPct = pct;
      char pmsg[64];
      snprintf(pmsg, sizeof(pmsg), "Sideloading %s: %d%%", app.filename.c_str(), pct);
      launcherStatus = pmsg;
      while (r.isRefreshing()) { r.pollRefresh(); delay(2); }
      drawSdAppsScreen(r, gpio);
      r.displayBuffer(HalDisplay::FAST_REFRESH);
    }
  }
  f.close();
  if (buf) free(buf);

  if (err != ESP_OK || written != app.sizeBytes) {
    esp_ota_abort(otaHandle);
    launcherStatus = "Sideload write error!";
    gScreenDirty = true;
    return;
  }

  err = esp_ota_end(otaHandle);
  if (err != ESP_OK) {
    launcherStatus = "OTA image validation failed!";
    gScreenDirty = true;
    return;
  }

  err = esp_ota_set_boot_partition(target);
  if (err != ESP_OK) {
    launcherStatus = "Failed to set boot partition!";
    gScreenDirty = true;
    return;
  }

  launcherStatus = "Booting sideloaded app... (Auto-rollback if unconfirmed)";
  while (r.isRefreshing()) { r.pollRefresh(); delay(2); }
  drawSdAppsScreen(r, gpio);
  r.displayBuffer(HalDisplay::FAST_REFRESH);
  delay(500);
  esp_restart();
}

static constexpr int BUILTIN_APP_COUNT = 2;  // 0: Sudoku 9x9, 1: MP3 Player (iPod)

static void launchSelectedSdApp(GfxRenderer& r, HalGPIO& gpio) {
  if (sdAppSel == 0) {
    gScreen = AppScreen::SUDOKU;
    sudokuOnEnter();
    gScreenDirty = true;
    return;
  }
  if (sdAppSel == 1) {
    gScreen = AppScreen::MP3_PLAYER;
    mp3OnEnter();
    gScreenDirty = true;
    return;
  }
  flashAndBootApp(r, gpio, sdAppSel - BUILTIN_APP_COUNT);
}

void drawSdAppsScreen(GfxRenderer& r, HalGPIO& gpio) {
  if (!listScanned) sdLauncherRefreshList();

  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);
  uiDrawStatusBar(r, gpio, "SD Apps & Games");

  const esp_partition_t* running = esp_ota_get_running_partition();
  char info[96];
  snprintf(info, sizeof(info), "Slot: %s | %s",
           running ? running->label : "?", launcherStatus.c_str());
  uiText(r, FONT_SMALL, 10, STATUS_BAR_H + 8, info, sw - 20, tc);
  uiLine(r, 6, STATUS_BAR_H + 30, sw - 6, STATUS_BAR_H + 30, tc);

  const int listTop = STATUS_BAR_H + 36;
  const int lineH = 42;
  int maxVis = (sh - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;

  int totalItems = BUILTIN_APP_COUNT + (int)sdApps.size();
  if (sdAppSel >= totalItems) sdAppSel = 0;

  int startIdx = (sdAppSel >= maxVis) ? (sdAppSel - maxVis + 1) : 0;
  int drawnRows = 0;
  for (int i = 0; i < maxVis && (startIdx + i) < totalItems; i++) {
    int idx = startIdx + i;
    int y = listTop + i * lineH;
    bool sel = (idx == sdAppSel);
    if (sel) uiFillRect(r, 6, y, sw - 12, lineH - 2, tc);
    else r.drawRect(6, y, sw - 12, lineH - 2, tc);

    if (idx == 0) {
      uiText(r, FONT_UI, 14, uiCenterY(r, FONT_UI, y, lineH - 2),
             "[Game] Sudoku 9x9 (1-9)", sw - 118, sel ? !tc : tc, EpdFontFamily::BOLD);
      uiRightText(r, FONT_SMALL, sw - 14, uiCenterY(r, FONT_SMALL, y, lineH - 2),
                  "Built-in", sel ? !tc : tc, EpdFontFamily::REGULAR, 96);
    } else if (idx == 1) {
      uiText(r, FONT_UI, 14, uiCenterY(r, FONT_UI, y, lineH - 2),
             "[Audio] MP3 Player (iPod)", sw - 148, sel ? !tc : tc, EpdFontFamily::BOLD);
      uiRightText(r, FONT_SMALL, sw - 14, uiCenterY(r, FONT_SMALL, y, lineH - 2),
                  mp3StatusShort(), sel ? !tc : tc, EpdFontFamily::REGULAR, 128);
    } else {
      const auto& a = sdApps[idx - BUILTIN_APP_COUNT];
      char label[80];
      snprintf(label, sizeof(label), "%s%s", a.validHeader ? "" : "[!] ", a.filename.c_str());
      uiText(r, FONT_UI, 14, uiCenterY(r, FONT_UI, y, lineH - 2), label, sw - 108, sel ? !tc : tc);

      char sz[24];
      snprintf(sz, sizeof(sz), "%.1f KB", a.sizeBytes / 1024.0f);
      uiRightText(r, FONT_SMALL, sw - 14, uiCenterY(r, FONT_SMALL, y, lineH - 2),
                  sz, sel ? !tc : tc, EpdFontFamily::REGULAR, 86);
    }
    drawnRows++;
  }

  if (sdApps.empty()) {
    int hintY = listTop + drawnRows * lineH + 14;
    if (hintY + 46 < sh - BOTTOM_BAR_H) {
      uiText(r, FONT_SMALL, 14, hintY, "No .bin apps in /apps/ on microSD.", sw - 28, tc);
      uiText(r, FONT_SMALL, 14, hintY + 22, "Copy ESP32-S3 .bin to /apps/ to sideload (UP+DOWN restores).", sw - 28, tc);
    }
  }

  uiDrawBottomBar(r, "Rescan", "Boot ota0", "Home", (sdAppSel < BUILTIN_APP_COUNT) ? "Open" : "Sideload");
}

void handleSdAppsTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) {
      sdLauncherRefreshList();
      gScreenDirty = true;
    } else if (bar == 1) {
      const esp_partition_t* ota0 = esp_partition_find_first(
          ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, nullptr);
      if (ota0) {
        esp_ota_set_boot_partition(ota0);
        esp_restart();
      }
    } else if (bar == 2) {
      gScreen = AppScreen::HOME;
      gScreenDirty = true;
    } else if (bar == 3) {
      extern HalGPIO gGpio;
      launchSelectedSdApp(r, gGpio);
    }
    return;
  }

  const int listTop = STATUS_BAR_H + 36;
  const int lineH = 42;
  int maxVis = (r.getScreenHeight() - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;
  int totalItems = BUILTIN_APP_COUNT + (int)sdApps.size();
  int startIdx = (sdAppSel >= maxVis) ? (sdAppSel - maxVis + 1) : 0;
  if (y >= listTop && y < r.getScreenHeight() - BOTTOM_BAR_H) {
    int row = (y - listTop) / lineH;
    if (row >= 0 && row < maxVis) {
      int idx = startIdx + row;
      if (idx >= 0 && idx < totalItems) {
        sdAppSel = idx;
        if (idx < BUILTIN_APP_COUNT) {
          // Direct tap on built-in apps launches immediately
          extern HalGPIO gGpio;
          launchSelectedSdApp(r, gGpio);
        } else {
          gScreenDirty = true;
        }
      }
    }
  }
}

void handleSdAppsKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  int totalItems = BUILTIN_APP_COUNT + (int)sdApps.size();
  if (ev.hidCode == HID_KEY_ESCAPE) { gScreen = AppScreen::HOME; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_UP && totalItems > 0) {
    sdAppSel = (sdAppSel + totalItems - 1) % totalItems;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_DOWN && totalItems > 0) {
    sdAppSel = (sdAppSel + 1) % totalItems;
    gScreenDirty = true;
  } else if ((ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') && totalItems > 0) {
    extern GfxRenderer gRenderer;
    extern HalGPIO gGpio;
    launchSelectedSdApp(gRenderer, gGpio);
  }
}
