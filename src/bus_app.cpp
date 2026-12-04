#include "bus_app.h"
#include "ui_core.h"
#include "osk.h"
#include "korean_font.h"
#include "rtc_clock.h"
#include "storage_mgr.h"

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

struct BusStopInfo {
  std::string arsId;
  std::string name;
  int distM = -1;
};

struct BusArrivalRow {
  std::string route;
  std::string direction;
  std::string nextStop;
  std::string msg1;
  std::string msg2;
  int sec1 = 999999;
  bool arrivingSoon = false;
};

enum class BusReqType : uint8_t {
  FIND_NEAREST = 0,
  FETCH_ARRIVALS,
  SEARCH_NAME
};

struct BusReq {
  BusReqType type = BusReqType::FIND_NEAREST;
  char arg[96] = "";
};

static SemaphoreHandle_t busMutex = nullptr;
static QueueHandle_t busReqQueue = nullptr;
static TaskHandle_t busTaskHandle = nullptr;

// Guarded by busMutex
static std::vector<BusStopInfo> nearbyStops;
static std::vector<BusArrivalRow> arrivals;
static std::string activeArsId;
static std::string activeStopName;
static int activeDistM = -1;
static std::string lastGeoCity;
static std::string lastUpdateTime;
static std::string busStatus = "Tap Refresh";
static volatile bool busBusy = false;

static int arrivalScroll = 0;
static int stopSel = 0;
static unsigned long lastAutoRefreshMs = 0;
static bool initialLoadTriggered = false;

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
    setBusStatus("No stop selected");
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
    // Fallback to m.bus.go.kr if ws.bus.go.kr failed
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
  if (!stopNmFound.empty()) activeStopName = stopNmFound;
  lastUpdateTime = hhmm;
  busStatus = arrivals.empty() ? "No active buses" : "Live OK";
  arrivalScroll = 0;
  xSemaphoreGive(busMutex);

  Serial.printf("[BUS] Loaded %u routes for %s (%s)\n",
                (unsigned)arrivals.size(), activeStopName.c_str(), arsId.c_str());
  return true;
}

static bool findNearestStopsWorker(bool autoPickClosest) {
  if (WiFi.status() != WL_CONNECTED) {
    setBusStatus("No Wi-Fi");
    return false;
  }

  double lat = gConfig.busLat;
  double lon = gConfig.busLon;

  // Auto-detect approximate location via IP geolocation when lat/lon not explicitly set
  if (lat == 0.0 || lon == 0.0) {
    setBusStatus("Locating nearest stop...");
    std::string geoBody;
    if (httpGetJson("http://ip-api.com/json/?fields=status,city,lat,lon", geoBody)) {
      cJSON* g = cJSON_Parse(geoBody.c_str());
      if (g) {
        const cJSON* jlat = cJSON_GetObjectItemCaseSensitive(g, "lat");
        const cJSON* jlon = cJSON_GetObjectItemCaseSensitive(g, "lon");
        const cJSON* jcity = cJSON_GetObjectItemCaseSensitive(g, "city");
        if (cJSON_IsNumber(jlat) && cJSON_IsNumber(jlon)) {
          lat = jlat->valuedouble;
          lon = jlon->valuedouble;
        }
        if (cJSON_IsString(jcity) && jcity->valuestring) {
          xSemaphoreTake(busMutex, portMAX_DELAY);
          lastGeoCity = jcity->valuestring;
          xSemaphoreGive(busMutex);
        }
        cJSON_Delete(g);
      }
    }
    // Default fallback to Seoul City Hall if IP geolocation failed
    if (lat == 0.0 || lon == 0.0) {
      lat = 37.5665;
      lon = 126.9780;
    }
  }

  setBusStatus("Finding nearby stops...");
  char urlBuf[320];
  if (gConfig.busApiKey[0]) {
    snprintf(urlBuf, sizeof(urlBuf),
             "http://ws.bus.go.kr/api/rest/stationinfo/getStationByPos?serviceKey=%s&tmX=%.6f&tmY=%.6f&radius=800&resultType=json",
             gConfig.busApiKey, lon, lat);
  } else {
    snprintf(urlBuf, sizeof(urlBuf),
             "http://m.bus.go.kr/mBus/bus/getStationByPos.bms?tmX=%.6f&tmY=%.6f&radius=800",
             lon, lat);
  }

  std::string body;
  if (!httpGetJson(urlBuf, body)) {
    if (gConfig.busApiKey[0]) {
      snprintf(urlBuf, sizeof(urlBuf),
               "http://m.bus.go.kr/mBus/bus/getStationByPos.bms?tmX=%.6f&tmY=%.6f&radius=800",
               lon, lat);
      if (!httpGetJson(urlBuf, body)) {
        setBusStatus("Nearby stop lookup failed");
        return false;
      }
    } else {
      setBusStatus("Nearby stop lookup failed");
      return false;
    }
  }

  cJSON* root = cJSON_Parse(body.c_str());
  if (!root) {
    setBusStatus("Stop JSON error");
    return false;
  }

  const cJSON* items = extractBusItemArray(root);
  std::vector<BusStopInfo> found;
  if (cJSON_IsArray(items)) {
    const cJSON* el = nullptr;
    cJSON_ArrayForEach(el, items) {
      if (!cJSON_IsObject(el)) continue;
      BusStopInfo st;
      st.arsId = jStr(el, "arsId");
      st.name = jStr(el, "stationNm");
      if (st.name.empty()) st.name = jStr(el, "stNm");
      std::string d = jStr(el, "dist");
      st.distM = d.empty() ? 9999 : atoi(d.c_str());
      // Skip virtual stops with arsId "0" or empty
      if (!st.arsId.empty() && st.arsId != "0" && !st.name.empty()) {
        found.push_back(std::move(st));
      }
      if (found.size() >= 25) break;
    }
  }
  cJSON_Delete(root);

  std::sort(found.begin(), found.end(), [](const BusStopInfo& a, const BusStopInfo& b) {
    return a.distM < b.distM;
  });

  std::string pickId;
  std::string pickName;
  int pickDist = -1;
  if (!found.empty()) {
    pickId = found[0].arsId;
    pickName = found[0].name;
    pickDist = found[0].distM;
  }

  xSemaphoreTake(busMutex, portMAX_DELAY);
  nearbyStops = std::move(found);
  stopSel = 0;
  if (autoPickClosest && !pickId.empty()) {
    activeArsId = pickId;
    activeStopName = pickName;
    activeDistM = pickDist;
  }
  xSemaphoreGive(busMutex);

  Serial.printf("[BUS] Nearby stops=%u (lat=%.4f lon=%.4f, closest=%s [%s] %dm)\n",
                (unsigned)nearbyStops.size(), lat, lon, pickName.c_str(), pickId.c_str(), pickDist);

  if (autoPickClosest && !pickId.empty()) {
    return fetchArrivalsForStopWorker(pickId);
  }
  if (nearbyStops.empty()) {
    setBusStatus("No Seoul stops within 800m");
  }
  return !nearbyStops.empty();
}

static bool searchStopsByNameWorker(const std::string& query) {
  if (query.empty()) return false;
  if (!gConfig.busApiKey[0]) {
    setBusStatus("Set Bus API Key for name search");
    return false;
  }
  setBusStatus("Searching stops...");
  std::string url = "http://ws.bus.go.kr/api/rest/stationinfo/getStationByName?serviceKey=" +
                    std::string(gConfig.busApiKey) + "&stSrch=" + urlEncodeUtf8(query) + "&resultType=json";
  std::string body;
  if (!httpGetJson(url, body)) {
    setBusStatus("Search failed");
    return false;
  }
  cJSON* root = cJSON_Parse(body.c_str());
  if (!root) {
    setBusStatus("Search parse error");
    return false;
  }
  const cJSON* items = extractBusItemArray(root);
  std::vector<BusStopInfo> found;
  if (cJSON_IsArray(items)) {
    const cJSON* el = nullptr;
    cJSON_ArrayForEach(el, items) {
      if (!cJSON_IsObject(el)) continue;
      BusStopInfo st;
      st.arsId = jStr(el, "arsId");
      st.name = jStr(el, "stNm");
      if (st.name.empty()) st.name = jStr(el, "stationNm");
      st.distM = -1;
      if (!st.arsId.empty() && st.arsId != "0" && !st.name.empty()) {
        found.push_back(std::move(st));
      }
      if (found.size() >= 30) break;
    }
  }
  cJSON_Delete(root);

  xSemaphoreTake(busMutex, portMAX_DELAY);
  nearbyStops = std::move(found);
  stopSel = 0;
  busStatus = nearbyStops.empty() ? "No stops found" : "Pick a stop";
  xSemaphoreGive(busMutex);
  return !nearbyStops.empty();
}

static void busNetTask(void*) {
  BusReq req;
  for (;;) {
    if (xQueueReceive(busReqQueue, &req, portMAX_DELAY) == pdTRUE) {
      busBusy = true;
      if (req.type == BusReqType::FIND_NEAREST) {
        findNearestStopsWorker(true);
      } else if (req.type == BusReqType::FETCH_ARRIVALS) {
        std::string id = req.arg;
        if (id.empty()) {
          xSemaphoreTake(busMutex, portMAX_DELAY);
          id = activeArsId;
          xSemaphoreGive(busMutex);
        }
        if (id.empty()) findNearestStopsWorker(true);
        else fetchArrivalsForStopWorker(id);
      } else if (req.type == BusReqType::SEARCH_NAME) {
        searchStopsByNameWorker(req.arg);
      }
      busBusy = false;
      lastAutoRefreshMs = millis();
      if (gScreen == AppScreen::BUS_ARRIVAL || gScreen == AppScreen::BUS_STOPS) {
        gScreenDirty = true;
      }
    }
  }
}

static void enqueueBusReq(BusReqType type, const char* arg = "") {
  if (!busReqQueue) return;
  BusReq r;
  r.type = type;
  if (arg && arg[0]) strncpy(r.arg, arg, sizeof(r.arg) - 1);
  xQueueSend(busReqQueue, &r, 0);
}

// ===========================================================================
// Public Lifecycle
// ===========================================================================

void busBegin() {
  busMutex = xSemaphoreCreateMutex();
  busReqQueue = xQueueCreate(6, sizeof(BusReq));
  if (gConfig.busArsId[0]) {
    activeArsId = gConfig.busArsId;
    activeStopName = gConfig.busStopName[0] ? gConfig.busStopName : gConfig.busArsId;
  }
  xTaskCreatePinnedToCoreWithCaps(
      busNetTask, "bus_net", 20480, nullptr, 2, &busTaskHandle, 0,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void busOnEnter() {
  if (!initialLoadTriggered) {
    initialLoadTriggered = true;
    if (gConfig.busArsId[0]) {
      enqueueBusReq(BusReqType::FETCH_ARRIVALS, gConfig.busArsId);
    } else {
      enqueueBusReq(BusReqType::FIND_NEAREST);
    }
  } else if (millis() - lastAutoRefreshMs > 25000 && !busBusy) {
    enqueueBusReq(BusReqType::FETCH_ARRIVALS);
  }
}

void busLoop() {
  if (gScreen != AppScreen::BUS_ARRIVAL) return;
  if (!busBusy && WiFi.status() == WL_CONNECTED && (millis() - lastAutoRefreshMs >= 45000)) {
    lastAutoRefreshMs = millis();
    enqueueBusReq(BusReqType::FETCH_ARRIVALS);
  }
}

const char* busStatusShort() {
  if (gConfig.busArsId[0]) return gConfig.busArsId;
  return "Nearest Stop";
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
  Serial.printf("[BUS_DBG] status='%s' arsId='%s' stop='%s' dist=%dm nearby=%u routes=%u keyLen=%u\n",
                busStatus.c_str(), activeArsId.c_str(), activeStopName.c_str(),
                activeDistM, (unsigned)nearbyStops.size(), (unsigned)arrivals.size(),
                (unsigned)strlen(gConfig.busApiKey));
  for (size_t i = 0; i < arrivals.size() && i < 8; i++) {
    const auto& a = arrivals[i];
    Serial.printf("[BUS_ROW %u] [%s] %s | next: %s (-> %s)\n",
                  (unsigned)i, a.route.c_str(), a.msg1.c_str(), a.msg2.c_str(), a.direction.c_str());
  }
  xSemaphoreGive(busMutex);
}

// ===========================================================================
// BUS ARRIVAL SCREEN
// ===========================================================================

void drawBusArrivalScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);

  uiDrawStatusBar(r, gpio, "Bus Arrivals");

  std::string arsSnap, nameSnap, updSnap, stSnap, citySnap;
  int distSnap = -1;
  std::vector<BusArrivalRow> rowsSnap;

  xSemaphoreTake(busMutex, portMAX_DELAY);
  arsSnap = activeArsId;
  nameSnap = activeStopName;
  distSnap = activeDistM;
  updSnap = lastUpdateTime;
  stSnap = busStatus;
  citySnap = lastGeoCity;
  rowsSnap = arrivals;
  xSemaphoreGive(busMutex);

  // Stop Header Banner (inverted black card, 52 px tall)
  const int cardY = STATUS_BAR_H + 4;
  const int cardH = 52;
  uiFillRect(r, 6, cardY, sw - 12, cardH, tc);

  std::string titleText = nameSnap.empty() ? "Finding nearest bus stop..." : nameSnap;
  drawUtf8Mono(r, 14, cardY + 7, titleText.c_str(), sw - 110, !tc);
  if (!arsSnap.empty()) {
    char idBadge[20];
    snprintf(idBadge, sizeof(idBadge), "#%s", arsSnap.c_str());
    uiRightText(r, FONT_SMALL, sw - 14, cardY + 8, idBadge, !tc, EpdFontFamily::BOLD, 84);
  }

  char metaLine[96];
  if (distSnap >= 0) {
    snprintf(metaLine, sizeof(metaLine), "Nearest (%dm) | %s | Upd %s",
             distSnap, stSnap.c_str(), updSnap.empty() ? "--:--" : updSnap.c_str());
  } else {
    snprintf(metaLine, sizeof(metaLine), "Saved Stop | %s | Upd %s",
             stSnap.c_str(), updSnap.empty() ? "--:--" : updSnap.c_str());
  }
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
           "Tap 'Nearby' for stops around you or 'Search' for stop name/ID.",
           sw - 32, tc);
  } else {
    int maxScroll = ((int)rowsSnap.size() > maxVis) ? ((int)rowsSnap.size() - maxVis) : 0;
    if (arrivalScroll > maxScroll) arrivalScroll = maxScroll;
    if (arrivalScroll < 0) arrivalScroll = 0;

    for (int i = 0; i < maxVis && (arrivalScroll + i) < (int)rowsSnap.size(); i++) {
      const auto& row = rowsSnap[arrivalScroll + i];
      int y = listTop + i * rowH;

      r.drawRect(6, y, sw - 12, rowH - 4, tc);

      // Left Route Pill (100 px wide, inverted when arriving soon!)
      const int pillW = 98;
      const int pillH = rowH - 12;
      const int pillX = 12;
      const int pillY = y + 4;
      if (row.arrivingSoon) {
        uiFillRect(r, pillX, pillY, pillW, pillH, tc);
      } else {
        r.drawRect(pillX, pillY, pillW, pillH, tc);
      }
      // Compute UTF-8 pixel width to center route name inside pill
      int rpx = 0;
      const char* rp = row.route.c_str();
      while (*rp) {
        uint32_t cp = nextUtf8Codepoint(rp);
        rpx += (cp >= 0x3131 && cp <= 0xD7A3 && koreanFontLoaded()) ? 16 : 8;
      }
      int rtx = pillX + (pillW - rpx) / 2;
      if (rtx < pillX + 4) rtx = pillX + 4;
      drawUtf8Mono(r, rtx, pillY + (pillH - 16) / 2, row.route.c_str(), pillW - 8, row.arrivingSoon ? !tc : tc);

      // Right area: Line 1 = 1st Bus ETA, Line 2 = Direction + 2nd Bus ETA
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

  uiDrawBottomBar(r, "Refresh", "Nearby", "Search", "Home");
}

static void openStopSearchInput() {
  gTextInput.open("Stop Name (KR) or 5-digit ARS-ID", "", false, [](const std::string& v) {
    if (v.empty()) return;
    // If all digits (4-6 chars), treat as direct ARS-ID!
    bool allDigits = (v.size() >= 4 && v.size() <= 6);
    for (char c : v) if (c < '0' || c > '9') allDigits = false;
    if (allDigits) {
      strncpy(gConfig.busArsId, v.c_str(), sizeof(gConfig.busArsId) - 1);
      gConfig.busArsId[sizeof(gConfig.busArsId) - 1] = '\0';
      gConfig.busStopName[0] = '\0';
      storageSaveConfig(gConfig);
      xSemaphoreTake(busMutex, portMAX_DELAY);
      activeArsId = v;
      activeDistM = -1;
      xSemaphoreGive(busMutex);
      enqueueBusReq(BusReqType::FETCH_ARRIVALS, v.c_str());
      gScreen = AppScreen::BUS_ARRIVAL;
      gScreenDirty = true;
    } else {
      gScreen = AppScreen::BUS_STOPS;
      gScreenDirty = true;
      enqueueBusReq(BusReqType::SEARCH_NAME, v.c_str());
    }
  });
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
      enqueueBusReq(BusReqType::FETCH_ARRIVALS);
    } else if (bar == 1) {
      gScreen = AppScreen::BUS_STOPS;
      xSemaphoreTake(busMutex, portMAX_DELAY);
      bool empty = nearbyStops.empty();
      xSemaphoreGive(busMutex);
      if (empty) enqueueBusReq(BusReqType::FIND_NEAREST);
      gScreenDirty = true;
    } else if (bar == 2) {
      openStopSearchInput();
    } else if (bar == 3) {
      gScreen = AppScreen::HOME;
      gScreenDirty = true;
    }
    return;
  }

  // Tap stop header banner -> Nearby Stops
  if (y >= STATUS_BAR_H && y <= STATUS_BAR_H + 58) {
    gScreen = AppScreen::BUS_STOPS;
    xSemaphoreTake(busMutex, portMAX_DELAY);
    bool empty = nearbyStops.empty();
    xSemaphoreGive(busMutex);
    if (empty) enqueueBusReq(BusReqType::FIND_NEAREST);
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
  if (ev.hidCode == HID_KEY_ESCAPE) { gScreen = AppScreen::HOME; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_UP || ev.hidCode == HID_KEY_PGUP) { handleBusArrivalSwipe(false); }
  else if (ev.hidCode == HID_KEY_DOWN || ev.hidCode == HID_KEY_PGDN) { handleBusArrivalSwipe(true); }
  else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == 'r' || ev.ascii == 'R') {
    enqueueBusReq(BusReqType::FETCH_ARRIVALS);
  } else if (ev.ascii == 's' || ev.ascii == 'S') {
    openStopSearchInput();
  }
}

// ===========================================================================
// NEARBY / SEARCH STOPS SCREEN
// ===========================================================================

static void pickStopAtIndex(int idx) {
  BusStopInfo picked;
  xSemaphoreTake(busMutex, portMAX_DELAY);
  if (idx >= 0 && idx < (int)nearbyStops.size()) {
    picked = nearbyStops[idx];
    activeArsId = picked.arsId;
    activeStopName = picked.name;
    activeDistM = picked.distM;
  }
  xSemaphoreGive(busMutex);

  if (!picked.arsId.empty()) {
    strncpy(gConfig.busArsId, picked.arsId.c_str(), sizeof(gConfig.busArsId) - 1);
    gConfig.busArsId[sizeof(gConfig.busArsId) - 1] = '\0';
    strncpy(gConfig.busStopName, picked.name.c_str(), sizeof(gConfig.busStopName) - 1);
    gConfig.busStopName[sizeof(gConfig.busStopName) - 1] = '\0';
    storageSaveConfig(gConfig);
    enqueueBusReq(BusReqType::FETCH_ARRIVALS, picked.arsId.c_str());
    gScreen = AppScreen::BUS_ARRIVAL;
    gScreenDirty = true;
  }
}

void drawBusStopsScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);

  std::vector<BusStopInfo> stopsSnap;
  std::string curIdSnap, stSnap;
  xSemaphoreTake(busMutex, portMAX_DELAY);
  stopsSnap = nearbyStops;
  curIdSnap = activeArsId;
  stSnap = busStatus;
  xSemaphoreGive(busMutex);

  char hdr[40];
  snprintf(hdr, sizeof(hdr), "Bus Stops (%u)", (unsigned)stopsSnap.size());
  uiDrawStatusBar(r, gpio, hdr);

  const int listTop = STATUS_BAR_H + 8;
  const int lineH = 46;
  int maxVis = (sh - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;

  if (stopSel >= (int)stopsSnap.size()) stopSel = stopsSnap.empty() ? 0 : (int)stopsSnap.size() - 1;
  if (stopSel < 0) stopSel = 0;
  int startIdx = (stopSel >= maxVis) ? (stopSel - maxVis + 1) : 0;

  if (stopsSnap.empty()) {
    uiText(r, FONT_UI, 16, listTop + 20, busBusy ? "Searching stops..." : stSnap.c_str(), sw - 32, tc, EpdFontFamily::BOLD);
    uiText(r, FONT_SMALL, 16, listTop + 48, "Tap 'AutoNear' for nearest stops or 'Search' by name/ID.", sw - 32, tc);
  } else {
    for (int i = 0; i < maxVis && (startIdx + i) < (int)stopsSnap.size(); i++) {
      int idx = startIdx + i;
      int y = listTop + i * lineH;
      bool sel = (idx == stopSel);
      const auto& st = stopsSnap[idx];

      if (sel) uiFillRect(r, 6, y, sw - 12, lineH - 4, tc);
      else r.drawRect(6, y, sw - 12, lineH - 4, tc);

      drawUtf8Mono(r, 12, y + 5, st.name.c_str(), sw - 96, sel ? !tc : tc);

      char rightMeta[24];
      if (st.distM >= 0) snprintf(rightMeta, sizeof(rightMeta), "%dm", st.distM);
      else snprintf(rightMeta, sizeof(rightMeta), "#%s", st.arsId.c_str());
      uiRightText(r, FONT_SMALL, sw - 14, y + 7, rightMeta, sel ? !tc : tc, EpdFontFamily::BOLD, 76);

      char sub[48];
      snprintf(sub, sizeof(sub), "ARS #%s%s", st.arsId.c_str(), (st.arsId == curIdSnap) ? "  [ACTIVE]" : "");
      uiText(r, FONT_SMALL, 14, y + 25, sub, sw - 28, sel ? !tc : tc);
    }
  }

  uiDrawBottomBar(r, "Select", "AutoNear", "Search", "Back");
}

void handleBusStopsSwipe(bool up) {
  xSemaphoreTake(busMutex, portMAX_DELAY);
  int cnt = (int)nearbyStops.size();
  xSemaphoreGive(busMutex);
  if (cnt <= 0) return;
  if (up) stopSel = (stopSel + 4 < cnt) ? (stopSel + 4) : (cnt - 1);
  else stopSel = (stopSel >= 4) ? (stopSel - 4) : 0;
  gScreenDirty = true;
}

void handleBusStopsTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) {
      pickStopAtIndex(stopSel);
    } else if (bar == 1) {
      gConfig.busArsId[0] = '\0';
      gConfig.busStopName[0] = '\0';
      gConfig.busLat = 0.0;
      gConfig.busLon = 0.0;
      storageSaveConfig(gConfig);
      enqueueBusReq(BusReqType::FIND_NEAREST);
      gScreen = AppScreen::BUS_ARRIVAL;
      gScreenDirty = true;
    } else if (bar == 2) {
      openStopSearchInput();
    } else if (bar == 3) {
      gScreen = AppScreen::BUS_ARRIVAL;
      gScreenDirty = true;
    }
    return;
  }

  const int listTop = STATUS_BAR_H + 8;
  const int lineH = 46;
  int maxVis = (r.getScreenHeight() - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;
  int startIdx = (stopSel >= maxVis) ? (stopSel - maxVis + 1) : 0;
  if (y >= listTop && y < r.getScreenHeight() - BOTTOM_BAR_H) {
    int row = (y - listTop) / lineH;
    if (row >= 0 && row < maxVis) {
      int idx = startIdx + row;
      xSemaphoreTake(busMutex, portMAX_DELAY);
      int cnt = (int)nearbyStops.size();
      xSemaphoreGive(busMutex);
      if (idx >= 0 && idx < cnt) {
        stopSel = idx;
        pickStopAtIndex(idx);
      }
    }
  }
}

void handleBusStopsKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  xSemaphoreTake(busMutex, portMAX_DELAY);
  int cnt = (int)nearbyStops.size();
  xSemaphoreGive(busMutex);
  if (ev.hidCode == HID_KEY_ESCAPE) { gScreen = AppScreen::BUS_ARRIVAL; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_UP && cnt > 0) { stopSel = (stopSel + cnt - 1) % cnt; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_DOWN && cnt > 0) { stopSel = (stopSel + 1) % cnt; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') { pickStopAtIndex(stopSel); }
}
