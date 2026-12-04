#include "bus_app.h"
#include "ui_core.h"
#include "osk.h"
#include "korean_font.h"
#include "rtc_clock.h"
#include "storage_mgr.h"
#include "wifi_mgr.h"

#include <Arduino.h>
#include <WiFi.h>
#include <cJSON.h>
#include <esp_http_client.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>
#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>

struct BusArrivalRow {
  std::string route;
  std::string direction;
  std::string nextStop;
  std::string msg1;
  std::string msg2;
  int sec1 = 999999;
  bool arrivingSoon = false;
};

struct BusReq {
  char arsId[16] = "";
};

static SemaphoreHandle_t busMutex = nullptr;
static QueueHandle_t busReqQueue = nullptr;
static TaskHandle_t busTaskHandle = nullptr;

// Guarded by busMutex
static std::vector<BusArrivalRow> arrivals;
static std::string activeArsId;
static std::string activeStopName;
static std::string lastUpdateTime;
static std::string busStatus = "Ready";
static volatile bool busBusy = false;

// Auto-filled official stop name (stNm) saved back to config.json on main loop (SPI-safe!)
static bool pendingAutoNameSave = false;
static std::string pendingAutoNameArs;
static std::string pendingAutoNameVal;

static int arrivalScroll = 0;
static int stopSel = 0;
static bool deleteMode = false;
static unsigned long lastAutoRefreshMs = 0;
static char busShortBuf[24] = "";

static std::string urlEncodeUtf8(const std::string& s) {
  static const char* DIGITS = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size() * 3);
  for (unsigned char c : s) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back((char)c);
    } else {
      out.push_back('%');
      out.push_back(DIGITS[c >> 4]);
      out.push_back(DIGITS[c & 0x0F]);
    }
  }
  return out;
}

static void setBusStatus(const std::string& st) {
  if (!busMutex) return;
  xSemaphoreTake(busMutex, portMAX_DELAY);
  busStatus = st;
  xSemaphoreGive(busMutex);
  if (gScreen == AppScreen::BUS_ARRIVAL || gScreen == AppScreen::BUS_STOPS) {
    gScreenDirty = true;
  }
}

static bool httpGetJson(const std::string& url, std::string& outBody) {
  outBody.clear();
  esp_http_client_config_t cfg = {};
  cfg.url = url.c_str();
  cfg.method = HTTP_METHOD_GET;
  cfg.timeout_ms = 10000;
  cfg.buffer_size = 2048;

  esp_http_client_handle_t cli = esp_http_client_init(&cfg);
  if (!cli) return false;
  esp_http_client_set_header(cli, "Connection", "close");

  esp_err_t err = esp_http_client_open(cli, 0);
  if (err != ESP_OK) {
    Serial.printf("[BUS] HTTP open err=%d url=%.80s\n", (int)err, url.c_str());
    esp_http_client_cleanup(cli);
    return false;
  }

  unsigned long t0 = millis();
  int hdrLen = -1;
  while ((hdrLen = esp_http_client_fetch_headers(cli)) == -ESP_ERR_HTTP_EAGAIN &&
         (millis() - t0 < 12000)) {
    vTaskDelay(pdMS_TO_TICKS(15));
  }
  int status = (hdrLen >= 0) ? esp_http_client_get_status_code(cli) : -1;
  if (status < 200 || status >= 300) {
    Serial.printf("[BUS] HTTP status=%d hdrLen=%d\n", status, hdrLen);
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    return false;
  }

  outBody.reserve(8192);
  char buf[1024];
  unsigned long lastRx = millis();
  while (outBody.size() < 98304) {
    int n = esp_http_client_read(cli, buf, sizeof(buf));
    if (n > 0) {
      outBody.append(buf, (size_t)n);
      lastRx = millis();
    } else if (n == -ESP_ERR_HTTP_EAGAIN && (millis() - lastRx < 10000)) {
      vTaskDelay(pdMS_TO_TICKS(15));
    } else {
      break;
    }
  }
  esp_http_client_close(cli);
  esp_http_client_cleanup(cli);
  return !outBody.empty();
}

static const cJSON* extractBusItemArray(const cJSON* root) {
  if (!root) return nullptr;
  // Seoul OpenAPI: { "msgBody": { "itemList": [...] } }
  const cJSON* mb = cJSON_GetObjectItemCaseSensitive(root, "msgBody");
  if (cJSON_IsObject(mb)) {
    const cJSON* il = cJSON_GetObjectItemCaseSensitive(mb, "itemList");
    if (cJSON_IsArray(il)) return il;
  }
  // m.bus.go.kr fallback: { "resultList": [...] }
  const cJSON* rl = cJSON_GetObjectItemCaseSensitive(root, "resultList");
  if (cJSON_IsArray(rl)) return rl;
  return nullptr;
}

static std::string jStr(const cJSON* obj, const char* key) {
  const cJSON* v = cJSON_GetObjectItemCaseSensitive(obj, key);
  if (cJSON_IsString(v) && v->valuestring) return v->valuestring;
  return "";
}

static bool fetchArrivalsForStopWorker(const std::string& arsId) {
  if (arsId.empty()) {
    setBusStatus("Select a registered stop");
    return false;
  }
  if (!wifiMgrIsConnected()) {
    setBusStatus("Wi-Fi not connected");
    return false;
  }
  setBusStatus("Fetching arrivals...");

  std::string url;
  if (gConfig.busApiKey[0]) {
    url = "http://ws.bus.go.kr/api/rest/stationinfo/getStationByUid?serviceKey=" +
          std::string(gConfig.busApiKey) + "&arsId=" + urlEncodeUtf8(arsId) + "&resultType=json";
  } else {
    url = "http://m.bus.go.kr/mBus/bus/getStationByUid.bms?arsId=" + urlEncodeUtf8(arsId);
  }

  std::string body;
  if (!httpGetJson(url, body)) {
    if (gConfig.busApiKey[0]) {
      url = "http://m.bus.go.kr/mBus/bus/getStationByUid.bms?arsId=" + urlEncodeUtf8(arsId);
      if (!httpGetJson(url, body)) {
        setBusStatus("Network error");
        return false;
      }
    } else {
      setBusStatus("Network error");
      return false;
    }
  }

  cJSON* root = cJSON_Parse(body.c_str());
  if (!root) {
    setBusStatus("JSON parse error");
    return false;
  }

  const cJSON* items = extractBusItemArray(root);
  std::vector<BusArrivalRow> parsed;
  std::string stopNmFound;

  if (cJSON_IsArray(items)) {
    const cJSON* el = nullptr;
    cJSON_ArrayForEach(el, items) {
      if (!cJSON_IsObject(el)) continue;
      if (stopNmFound.empty()) stopNmFound = jStr(el, "stNm");
      BusArrivalRow row;
      row.route = jStr(el, "rtNm");
      if (row.route.empty()) row.route = jStr(el, "busRouteAbrv");
      row.direction = jStr(el, "adirection");
      row.nextStop = jStr(el, "nxtStn");
      row.msg1 = jStr(el, "arrmsg1");
      row.msg2 = jStr(el, "arrmsg2");
      std::string t1 = jStr(el, "traTime1");
      int sec = t1.empty() ? 0 : atoi(t1.c_str());

      if (row.msg1.find("곧 도착") != std::string::npos || (sec > 0 && sec <= 180)) {
        row.arrivingSoon = true;
      }
      if (row.msg1.find("곧 도착") != std::string::npos) {
        row.sec1 = 1;
      } else if (sec > 0) {
        row.sec1 = sec;
      } else {
        row.sec1 = 999999;  // 운행종료 / 출발대기
      }

      if (!row.route.empty()) parsed.push_back(std::move(row));
    }
  }
  cJSON_Delete(root);

  std::sort(parsed.begin(), parsed.end(), [](const BusArrivalRow& a, const BusArrivalRow& b) {
    if (a.sec1 != b.sec1) return a.sec1 < b.sec1;
    return a.route < b.route;
  });

  char hhmm[8];
  rtcFormatHHMM(hhmm, sizeof(hhmm));

  xSemaphoreTake(busMutex, portMAX_DELAY);
  arrivals = std::move(parsed);
  activeArsId = arsId;
  if (!stopNmFound.empty()) {
    if (activeStopName.empty() || activeStopName == arsId) {
      activeStopName = stopNmFound;
    }
    pendingAutoNameArs = arsId;
    pendingAutoNameVal = stopNmFound;
    pendingAutoNameSave = true;
  }
  lastUpdateTime = hhmm;
  busStatus = arrivals.empty() ? "No active buses" : "Live OK";
  arrivalScroll = 0;
  std::string logName = activeStopName;
  size_t logCnt = arrivals.size();
  xSemaphoreGive(busMutex);

  Serial.printf("[BUS] Loaded %u routes for %s (%s)\n",
                (unsigned)logCnt, logName.c_str(), arsId.c_str());
  return true;
}

static void busNetTask(void*) {
  BusReq req;
  for (;;) {
    if (xQueueReceive(busReqQueue, &req, portMAX_DELAY) == pdTRUE) {
      busBusy = true;
      std::string id = req.arsId;
      if (id.empty()) {
        xSemaphoreTake(busMutex, portMAX_DELAY);
        id = activeArsId;
        xSemaphoreGive(busMutex);
      }
      if (!id.empty()) {
        fetchArrivalsForStopWorker(id);
      }
      busBusy = false;
      lastAutoRefreshMs = millis();
      if (gScreen == AppScreen::BUS_ARRIVAL || gScreen == AppScreen::BUS_STOPS) {
        gScreenDirty = true;
      }
    }
  }
}

static void enqueueBusFetch(const char* arsId = "") {
  if (!busReqQueue) return;
  BusReq r;
  if (arsId && arsId[0]) {
    strncpy(r.arsId, arsId, sizeof(r.arsId) - 1);
    r.arsId[sizeof(r.arsId) - 1] = '\0';
  }
  xQueueSend(busReqQueue, &r, 0);
}

// ===========================================================================
// Registered Bus Stops Helpers (Max 10)
// ===========================================================================

static std::string cleanArsId(const std::string& raw) {
  std::string out;
  for (char c : raw) {
    if (c >= '0' && c <= '9') out.push_back(c);
  }
  if (out.size() > 12) out.resize(12);
  return out;
}

static int findSavedStopByArs(const std::string& arsId) {
  for (int i = 0; i < (int)gConfig.busStops.size(); i++) {
    if (arsId == gConfig.busStops[i].arsId) return i;
  }
  return -1;
}

static void openRegisteredStop(int idx) {
  if (idx < 0 || idx >= (int)gConfig.busStops.size()) return;
  const SavedBusStop& st = gConfig.busStops[idx];
  if (!st.arsId[0]) return;

  stopSel = idx;
  deleteMode = false;

  strncpy(gConfig.busArsId, st.arsId, sizeof(gConfig.busArsId) - 1);
  gConfig.busArsId[sizeof(gConfig.busArsId) - 1] = '\0';
  strncpy(gConfig.busStopName, st.name, sizeof(gConfig.busStopName) - 1);
  gConfig.busStopName[sizeof(gConfig.busStopName) - 1] = '\0';

  xSemaphoreTake(busMutex, portMAX_DELAY);
  activeArsId = st.arsId;
  activeStopName = st.name[0] ? st.name : st.arsId;
  arrivals.clear();
  arrivalScroll = 0;
  busStatus = "Fetching arrivals...";
  xSemaphoreGive(busMutex);

  lastAutoRefreshMs = millis();
  enqueueBusFetch(st.arsId);
  gScreen = AppScreen::BUS_ARRIVAL;
  gScreenDirty = true;
}

static void openAddStopFlow() {
  if ((int)gConfig.busStops.size() >= MAX_BUS_STOPS) return;
  deleteMode = false;
  gTextInput.open("Add Bus Stop: ARS-ID (5 digits)", "", false, [](const std::string& rawId) {
    std::string id = cleanArsId(rawId);
    if (id.size() < 4) return;

    int existing = findSavedStopByArs(id);
    if (existing >= 0) {
      openRegisteredStop(existing);
      return;
    }
    if ((int)gConfig.busStops.size() >= MAX_BUS_STOPS) return;

    gTextInput.open(("Label for #" + id + " (blank=Auto)").c_str(), "", false, [id](const std::string& label) {
      if ((int)gConfig.busStops.size() >= MAX_BUS_STOPS) return;
      SavedBusStop bs;
      strncpy(bs.arsId, id.c_str(), sizeof(bs.arsId) - 1);
      bs.arsId[sizeof(bs.arsId) - 1] = '\0';
      if (!label.empty()) {
        strncpy(bs.name, label.c_str(), sizeof(bs.name) - 1);
        bs.name[sizeof(bs.name) - 1] = '\0';
      }
      gConfig.busStops.push_back(bs);
      storageSaveConfig(gConfig);
      int newIdx = (int)gConfig.busStops.size() - 1;
      stopSel = newIdx;
      // Fetch immediately so official Korean stop name (stNm) auto-fills when blank!
      openRegisteredStop(newIdx);
    });
  });
}

static void openRenameStopFlow(int idx) {
  if (idx < 0 || idx >= (int)gConfig.busStops.size()) return;
  SavedBusStop cur = gConfig.busStops[idx];
  std::string title = std::string("Label for #") + cur.arsId;
  gTextInput.open(title.c_str(), cur.name, false, [idx](const std::string& label) {
    if (idx < 0 || idx >= (int)gConfig.busStops.size()) return;
    strncpy(gConfig.busStops[idx].name, label.c_str(), sizeof(gConfig.busStops[idx].name) - 1);
    gConfig.busStops[idx].name[sizeof(gConfig.busStops[idx].name) - 1] = '\0';
    storageSaveConfig(gConfig);
    xSemaphoreTake(busMutex, portMAX_DELAY);
    if (activeArsId == gConfig.busStops[idx].arsId) {
      activeStopName = label.empty() ? activeArsId : label;
    }
    xSemaphoreGive(busMutex);
    gScreenDirty = true;
  });
}

static void deleteStopAtIndex(int idx) {
  if (idx < 0 || idx >= (int)gConfig.busStops.size()) return;
  gConfig.busStops.erase(gConfig.busStops.begin() + idx);
  if (gConfig.busStops.empty()) {
    gConfig.busArsId[0] = '\0';
    gConfig.busStopName[0] = '\0';
    deleteMode = false;
    stopSel = 0;
  } else {
    if (stopSel >= (int)gConfig.busStops.size()) stopSel = (int)gConfig.busStops.size() - 1;
  }
  storageSaveConfig(gConfig);
  gScreenDirty = true;
}

// ===========================================================================
// Public Lifecycle
// ===========================================================================

void busBegin() {
  busMutex = xSemaphoreCreateMutex();
  busReqQueue = xQueueCreate(6, sizeof(BusReq));
  if (!gConfig.busStops.empty()) {
    activeArsId = gConfig.busStops[0].arsId;
    activeStopName = gConfig.busStops[0].name[0] ? gConfig.busStops[0].name : gConfig.busStops[0].arsId;
  }
  xTaskCreatePinnedToCoreWithCaps(
      busNetTask, "bus_net", 20480, nullptr, 2, &busTaskHandle, 0,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void busOnEnter() {
  // Refresh active stop when entering BUS_ARRIVAL
  if (gScreen == AppScreen::BUS_ARRIVAL && !activeArsId.empty() && !busBusy) {
    if (arrivals.empty() || millis() - lastAutoRefreshMs > 25000) {
      enqueueBusFetch(activeArsId.c_str());
    }
  }
}

void busLoop() {
  // Persist auto-discovered official Korean stop name (stNm) safely on main loop
  bool doSaveName = false;
  std::string arsToFill, nameToFill;
  if (busMutex && xSemaphoreTake(busMutex, 0) == pdTRUE) {
    if (pendingAutoNameSave) {
      pendingAutoNameSave = false;
      arsToFill = pendingAutoNameArs;
      nameToFill = pendingAutoNameVal;
      doSaveName = true;
    }
    xSemaphoreGive(busMutex);
  }
  if (doSaveName && !arsToFill.empty() && !nameToFill.empty()) {
    int idx = findSavedStopByArs(arsToFill);
    if (idx >= 0 && gConfig.busStops[idx].name[0] == '\0') {
      strncpy(gConfig.busStops[idx].name, nameToFill.c_str(), sizeof(gConfig.busStops[idx].name) - 1);
      gConfig.busStops[idx].name[sizeof(gConfig.busStops[idx].name) - 1] = '\0';
      storageSaveConfig(gConfig);
      if (gScreen == AppScreen::BUS_STOPS) gScreenDirty = true;
    }
  }

  if (gScreen != AppScreen::BUS_ARRIVAL) return;
  if (!busBusy && !activeArsId.empty() && wifiMgrIsConnected() &&
      (millis() - lastAutoRefreshMs >= 45000)) {
    lastAutoRefreshMs = millis();
    enqueueBusFetch(activeArsId.c_str());
  }
}

const char* busStatusShort() {
  size_t n = gConfig.busStops.size();
  if (n == 0) return "Add Stops";
  snprintf(busShortBuf, sizeof(busShortBuf), "%u / %d stops", (unsigned)n, MAX_BUS_STOPS);
  return busShortBuf;
}

void busSetApiKey(const char* key) {
  if (!key) return;
  strncpy(gConfig.busApiKey, key, sizeof(gConfig.busApiKey) - 1);
  gConfig.busApiKey[sizeof(gConfig.busApiKey) - 1] = '\0';
  storageSaveConfig(gConfig);
  Serial.println("[BUS] API key saved to config.json");
}

void busDumpDebug() {
  xSemaphoreTake(busMutex, portMAX_DELAY);
  Serial.printf("[BUS_DBG] saved=%u status='%s' arsId='%s' stop='%s' routes=%u keyLen=%u\n",
                (unsigned)gConfig.busStops.size(),
                busStatus.c_str(), activeArsId.c_str(), activeStopName.c_str(),
                (unsigned)arrivals.size(), (unsigned)strlen(gConfig.busApiKey));
  for (size_t i = 0; i < gConfig.busStops.size(); i++) {
    Serial.printf("[BUS_STOP %u] #%s '%s'\n",
                  (unsigned)i + 1, gConfig.busStops[i].arsId, gConfig.busStops[i].name);
  }
  for (size_t i = 0; i < arrivals.size() && i < 8; i++) {
    const auto& a = arrivals[i];
    Serial.printf("[BUS_ROW %u] [%s] %s | next: %s (-> %s)\n",
                  (unsigned)i, a.route.c_str(), a.msg1.c_str(), a.msg2.c_str(), a.direction.c_str());
  }
  xSemaphoreGive(busMutex);
}

// ===========================================================================
// REGISTERED BUS STOPS BIG-BUTTON GRID SCREEN (Up to 10 Stops)
// ===========================================================================

static void busStopGridMetrics(GfxRenderer& r, int& cols, int& rows,
                               int& gx, int& gy, int& cw, int& ch) {
  int sw = r.getScreenWidth();
  int sh = r.getScreenHeight();
  if (sw > sh) {
    cols = 5;
    rows = 2;
  } else {
    cols = 2;
    rows = 5;
  }
  int pad = 10;
  gx = pad;
  gy = STATUS_BAR_H + (deleteMode ? 32 : 10);
  int availW = sw - pad * 2;
  int availH = sh - gy - BOTTOM_BAR_H - 10;
  cw = availW / cols;
  ch = availH / rows;
}

static int measureUtf8MonoPx(const char* s) {
  if (!s) return 0;
  int px = 0;
  const char* p = s;
  while (*p) {
    uint32_t cp = nextUtf8Codepoint(p);
    px += (cp >= 0x80) ? 16 : 8;
  }
  return px;
}

void drawBusStopsScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;
  const int cnt = (int)gConfig.busStops.size();

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);

  char hdr[48];
  snprintf(hdr, sizeof(hdr), "Bus Stops (%d/%d)", cnt, MAX_BUS_STOPS);
  uiDrawStatusBar(r, gpio, hdr);

  if (deleteMode) {
    uiFillRect(r, 8, STATUS_BAR_H + 4, sw - 16, 22, tc);
    uiText(r, FONT_SMALL, 16, STATUS_BAR_H + 8,
           "DELETE MODE: Tap any stop button to remove it", sw - 32, !tc, EpdFontFamily::BOLD);
  }

  if (stopSel >= MAX_BUS_STOPS) stopSel = MAX_BUS_STOPS - 1;
  if (stopSel < 0) stopSel = 0;

  int cols, rows, gx, gy, cw, ch;
  busStopGridMetrics(r, cols, rows, gx, gy, cw, ch);

  for (int i = 0; i < MAX_BUS_STOPS; i++) {
    int c = i % cols;
    int row = i / cols;
    int x = gx + c * cw + 4;
    int y = gy + row * ch + 4;
    int w = cw - 8;
    int h = ch - 8;

    if (i < cnt) {
      // Registered Bus Stop Big Button
      const SavedBusStop& st = gConfig.busStops[i];
      bool sel = (i == stopSel);
      bool invert = sel && !deleteMode;

      if (invert) {
        uiFillRect(r, x, y, w, h, tc);
      } else {
        r.drawRect(x, y, w, h, tc);
        r.drawRect(x + 1, y + 1, w - 2, h - 2, tc);
        if (deleteMode) r.drawRect(x + 2, y + 2, w - 4, h - 4, tc);
      }

      // Top corner slot badge
      char badge[12];
      if (deleteMode) snprintf(badge, sizeof(badge), "X #%d", i + 1);
      else snprintf(badge, sizeof(badge), "%d", i + 1);
      uiText(r, FONT_SMALL, x + 8, y + 6, badge, w - 16, invert ? !tc : tc, EpdFontFamily::BOLD);

      // Centered Stop Name (UTF-8 Korean or ARS-ID) + ARS number below
      const char* dispTitle = st.name[0] ? st.name : st.arsId;
      char arsSub[24];
      snprintf(arsSub, sizeof(arsSub), "ARS %s", st.arsId);

      int titleH = 18;
      int subH = r.getTextHeight(FONT_SMALL);
      int gap = 8;
      int blockY = y + (h - (titleH + gap + subH)) / 2 + 4;

      int tPx = measureUtf8MonoPx(dispTitle);
      int tx = x + (w - tPx) / 2;
      if (tx < x + 6) tx = x + 6;
      drawUtf8Mono(r, tx, blockY, dispTitle, w - 12, invert ? !tc : tc);

      int swSub = r.getTextWidth(FONT_SMALL, arsSub);
      int sx = x + (w - swSub) / 2;
      if (sx < x + 6) sx = x + 6;
      uiText(r, FONT_SMALL, sx, blockY + titleH + gap, arsSub, w - 12, invert ? !tc : tc);

    } else if (i == cnt && cnt < MAX_BUS_STOPS) {
      // Big "+ Add Stop" button in the next available slot
      bool sel = (i == stopSel);
      if (sel) {
        uiFillRect(r, x, y, w, h, tc);
      } else {
        r.drawRect(x, y, w, h, tc);
      }
      const char* plusTitle = "+ Add Stop";
      const char* plusSub = "Enter ARS-ID";
      int th1 = r.getTextHeight(FONT_UI);
      int th2 = r.getTextHeight(FONT_SMALL);
      int by = y + (h - (th1 + 6 + th2)) / 2;
      int tw1 = r.getTextWidth(FONT_UI, plusTitle, EpdFontFamily::BOLD);
      int tw2 = r.getTextWidth(FONT_SMALL, plusSub);
      uiText(r, FONT_UI, x + (w - tw1) / 2, by, plusTitle, w - 10, sel ? !tc : tc, EpdFontFamily::BOLD);
      uiText(r, FONT_SMALL, x + (w - tw2) / 2, by + th1 + 6, plusSub, w - 10, sel ? !tc : tc);

    } else {
      // Subtle empty slot placeholder (tapping also opens Add Stop)
      r.drawRect(x, y, w, h, tc);
      char slotNum[16];
      snprintf(slotNum, sizeof(slotNum), "Slot %d", i + 1);
      int tw = r.getTextWidth(FONT_SMALL, slotNum);
      uiText(r, FONT_SMALL, x + (w - tw) / 2, uiCenterY(r, FONT_SMALL, y, h), slotNum, w - 8, tc);
    }
  }

  const char* b0 = (cnt < MAX_BUS_STOPS) ? "Add" : "Full";
  const char* b1 = (cnt > 0) ? (deleteMode ? "Cancel" : "Delete") : "";
  const char* b2 = (cnt > 0) ? "Rename" : "";
  uiDrawBottomBar(r, b0, b1, b2, "Home");
}

void handleBusStopsSwipe(bool up) {
  (void)up;
  // All 10 big buttons fit on one screen (2x5 portrait / 5x2 landscape)
}

void handleBusStopsTap(GfxRenderer& r, int x, int y) {
  const int cnt = (int)gConfig.busStops.size();
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) {
      if (cnt < MAX_BUS_STOPS) openAddStopFlow();
    } else if (bar == 1 && cnt > 0) {
      deleteMode = !deleteMode;
      gScreenDirty = true;
    } else if (bar == 2 && cnt > 0) {
      deleteMode = false;
      int target = (stopSel >= 0 && stopSel < cnt) ? stopSel : 0;
      openRenameStopFlow(target);
    } else if (bar == 3) {
      deleteMode = false;
      gScreen = AppScreen::HOME;
      gScreenDirty = true;
    }
    return;
  }

  int cols, rows, gx, gy, cw, ch;
  busStopGridMetrics(r, cols, rows, gx, gy, cw, ch);
  if (x >= gx && y >= gy && y < gy + rows * ch) {
    int c = (x - gx) / cw;
    int row = (y - gy) / ch;
    if (c >= 0 && c < cols && row >= 0 && row < rows) {
      int idx = row * cols + c;
      if (idx >= 0 && idx < MAX_BUS_STOPS) {
        if (idx < cnt) {
          if (deleteMode) {
            deleteStopAtIndex(idx);
          } else {
            openRegisteredStop(idx);
          }
        } else {
          // Tapping "+ Add Stop" or any empty slot opens Add Stop registration
          if (cnt < MAX_BUS_STOPS) openAddStopFlow();
        }
      }
    }
  }
}

void handleBusStopsKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  const int cnt = (int)gConfig.busStops.size();
  const int navCount = (cnt < MAX_BUS_STOPS) ? (cnt + 1) : MAX_BUS_STOPS;

  if (ev.hidCode == HID_KEY_ESCAPE) {
    if (deleteMode) {
      deleteMode = false;
      gScreenDirty = true;
    } else {
      gScreen = AppScreen::HOME;
      gScreenDirty = true;
    }
    return;
  }
  if (ev.hidCode == HID_KEY_UP || ev.hidCode == HID_KEY_LEFT) {
    stopSel = (stopSel + navCount - 1) % navCount;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_DOWN || ev.hidCode == HID_KEY_RIGHT || ev.hidCode == HID_KEY_TAB) {
    stopSel = (stopSel + 1) % navCount;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
    if (stopSel < cnt) {
      if (deleteMode) deleteStopAtIndex(stopSel);
      else openRegisteredStop(stopSel);
    } else if (cnt < MAX_BUS_STOPS) {
      openAddStopFlow();
    }
  } else if ((ev.ascii == 'a' || ev.ascii == 'A') && cnt < MAX_BUS_STOPS) {
    openAddStopFlow();
  } else if ((ev.ascii == 'd' || ev.ascii == 'D') && cnt > 0) {
    deleteMode = !deleteMode;
    gScreenDirty = true;
  }
}

// ===========================================================================
// BUS ARRIVAL SCREEN (Live Arrivals for Selected Registered Stop)
// ===========================================================================

void drawBusArrivalScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);

  uiDrawStatusBar(r, gpio, "Bus Arrivals");

  std::string arsSnap, nameSnap, updSnap, stSnap;
  std::vector<BusArrivalRow> rowsSnap;

  xSemaphoreTake(busMutex, portMAX_DELAY);
  arsSnap = activeArsId;
  nameSnap = activeStopName;
  updSnap = lastUpdateTime;
  stSnap = busStatus;
  rowsSnap = arrivals;
  xSemaphoreGive(busMutex);

  // Stop Header Banner (inverted black card, 52 px tall — tap to go back to Stops grid)
  const int cardY = STATUS_BAR_H + 4;
  const int cardH = 52;
  uiFillRect(r, 6, cardY, sw - 12, cardH, tc);

  std::string titleText = nameSnap.empty() ? (arsSnap.empty() ? "No Stop Selected" : ("ARS " + arsSnap)) : nameSnap;
  drawUtf8Mono(r, 14, cardY + 7, titleText.c_str(), sw - 110, !tc);
  if (!arsSnap.empty()) {
    char idBadge[20];
    snprintf(idBadge, sizeof(idBadge), "#%s", arsSnap.c_str());
    uiRightText(r, FONT_SMALL, sw - 14, cardY + 8, idBadge, !tc, EpdFontFamily::BOLD, 84);
  }

  char metaLine[96];
  snprintf(metaLine, sizeof(metaLine), "Saved Stop | %s | Upd %s",
           stSnap.c_str(), updSnap.empty() ? "--:--" : updSnap.c_str());
  uiText(r, FONT_SMALL, 14, cardY + 30, metaLine, sw - 28, !tc);

  // Arrivals list
  const int listTop = cardY + cardH + 6;
  const int rowH = 54;
  int maxVis = (sh - listTop - BOTTOM_BAR_H - 4) / rowH;
  if (maxVis < 1) maxVis = 1;

  if (rowsSnap.empty()) {
    uiText(r, FONT_UI, 16, listTop + 20,
           busBusy ? "Loading live bus arrivals..." : stSnap.c_str(),
           sw - 32, tc, EpdFontFamily::BOLD);
    uiText(r, FONT_SMALL, 16, listTop + 48,
           "Tap 'Refresh' to retry or 'Stops' to pick another registered stop.",
           sw - 32, tc);
  } else {
    int maxScroll = ((int)rowsSnap.size() > maxVis) ? ((int)rowsSnap.size() - maxVis) : 0;
    if (arrivalScroll > maxScroll) arrivalScroll = maxScroll;
    if (arrivalScroll < 0) arrivalScroll = 0;

    for (int i = 0; i < maxVis && (arrivalScroll + i) < (int)rowsSnap.size(); i++) {
      const auto& row = rowsSnap[arrivalScroll + i];
      int y = listTop + i * rowH;

      r.drawRect(6, y, sw - 12, rowH - 4, tc);

      // Left Route Pill (inverted when arriving soon!)
      const int pillW = 98;
      const int pillH = rowH - 12;
      const int pillX = 12;
      const int pillY = y + 4;
      if (row.arrivingSoon) {
        uiFillRect(r, pillX, pillY, pillW, pillH, tc);
      } else {
        r.drawRect(pillX, pillY, pillW, pillH, tc);
      }
      int rpx = 0;
      const char* rp = row.route.c_str();
      while (*rp) {
        uint32_t cp = nextUtf8Codepoint(rp);
        rpx += (cp >= 0x3131 && cp <= 0xD7A3 && koreanFontLoaded()) ? 16 : 8;
      }
      int rtx = pillX + (pillW - rpx) / 2;
      if (rtx < pillX + 4) rtx = pillX + 4;
      drawUtf8Mono(r, rtx, pillY + (pillH - 16) / 2, row.route.c_str(), pillW - 8, row.arrivingSoon ? !tc : tc);

      const int infoX = pillX + pillW + 10;
      const int infoW = sw - infoX - 12;
      std::string eta1 = row.msg1.empty() ? "정보없음" : row.msg1;
      drawUtf8Mono(r, infoX, y + 6, eta1.c_str(), infoW, tc);

      std::string sub;
      if (!row.direction.empty()) sub += "-> " + row.direction;
      if (!row.msg2.empty()) {
        if (!sub.empty()) sub += " | ";
        sub += row.msg2;
      }
      drawUtf8Mono(r, infoX, y + 28, sub.c_str(), infoW, tc);
    }
  }

  uiDrawBottomBar(r, "Refresh", "Stops", "Rename", "Home");
}

void handleBusArrivalSwipe(bool up) {
  if (up) arrivalScroll += 3;
  else arrivalScroll = (arrivalScroll >= 3) ? (arrivalScroll - 3) : 0;
  gScreenDirty = true;
}

void handleBusArrivalTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) {
      enqueueBusFetch(activeArsId.c_str());
    } else if (bar == 1) {
      gScreen = AppScreen::BUS_STOPS;
      gScreenDirty = true;
    } else if (bar == 2) {
      int idx = findSavedStopByArs(activeArsId);
      if (idx >= 0) openRenameStopFlow(idx);
    } else if (bar == 3) {
      gScreen = AppScreen::HOME;
      gScreenDirty = true;
    }
    return;
  }

  // Tap stop header banner -> back to Registered Stops grid
  if (y >= STATUS_BAR_H && y <= STATUS_BAR_H + 58) {
    gScreen = AppScreen::BUS_STOPS;
    gScreenDirty = true;
    return;
  }

  // Tap upper/lower half -> scroll
  int midY = (STATUS_BAR_H + 60 + (r.getScreenHeight() - BOTTOM_BAR_H)) / 2;
  if (y < midY) arrivalScroll = (arrivalScroll >= 3) ? (arrivalScroll - 3) : 0;
  else arrivalScroll += 3;
  gScreenDirty = true;
}

void handleBusArrivalKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  if (ev.hidCode == HID_KEY_ESCAPE) { gScreen = AppScreen::BUS_STOPS; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_UP || ev.hidCode == HID_KEY_PGUP) { handleBusArrivalSwipe(false); }
  else if (ev.hidCode == HID_KEY_DOWN || ev.hidCode == HID_KEY_PGDN) { handleBusArrivalSwipe(true); }
  else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == 'r' || ev.ascii == 'R') {
    enqueueBusFetch(activeArsId.c_str());
  }
}
