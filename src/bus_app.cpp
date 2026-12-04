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
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <cstdlib>
#include <ctime>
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

struct SubwayStationCand {
  std::string stationId;
  std::string stationName;
  std::string routeName;
};

enum class BusReqKind : uint8_t {
  BUS_ARRIVALS = 0,
  SUBWAY_SEARCH = 1,
  SUBWAY_PROBE_DIRS = 2,
  SUBWAY_ARRIVALS = 3,
  BG_CACHE_BUS = 4,
  BG_CACHE_SUBWAY = 5
};

struct BusReq {
  BusReqKind kind = BusReqKind::BUS_ARRIVALS;
  char id[24] = "";        // Bus ARS-ID or TAGO subwayStationId
  char query[48] = "";     // Subway search keyword
  char upDown[4] = "";     // Subway: "U" or "D"
  char dayCode[4] = "";    // Subway: "01" | "02" | "03" (blank = today)
  char lineName[32] = "";  // Subway route name
  char dirName[40] = "";   // Subway direction text
};

struct PendingCacheWrite {
  std::string path;
  std::string json;
};

enum class StopsSubMode : uint8_t {
  GRID = 0,
  PICK_TYPE = 1,
  SUBWAY_SEARCH = 2,
  SUBWAY_DIR = 3
};

static SemaphoreHandle_t busMutex = nullptr;
static QueueHandle_t busReqQueue = nullptr;
static TaskHandle_t busTaskHandle = nullptr;

// Guarded by busMutex
static std::vector<BusArrivalRow> arrivals;
static TransitType activeType = TransitType::BUS;
static std::string activeArsId;
static std::string activeStopName;
static std::string activeLineName;
static std::string activeUpDown;
static std::string activeDirName;
static std::string lastUpdateTime;
static std::string busStatus = "Ready";
static volatile bool busBusy = false;

// Subway 3-step wizard state (search results & direction probe guarded by busMutex)
static StopsSubMode subMode = StopsSubMode::GRID;
static int typePickSel = 0;  // 0=Bus, 1=Subway
static std::string subwaySearchQuery;
static std::vector<SubwayStationCand> subwaySearchResults;
static std::string subwaySearchStatus;
static int subwaySearchSel = 0;

static SubwayStationCand pickedSubway;
static std::string probeDirU;
static std::string probeDirD;
static int probeCountU = 0;
static int probeCountD = 0;
static std::string probeStatus;
static int dirPickSel = 0;  // 0=U, 1=D

// Auto-filled official bus stop name (stNm) saved back to config.json on main loop (SPI-safe!)
static bool pendingAutoNameSave = false;
static std::string pendingAutoNameArs;
static std::string pendingAutoNameVal;

// SPI-safe microSD offline transit cache state
static std::vector<PendingCacheWrite> pendingCacheWrites;  // guarded by busMutex
static bool pendingOfflineFallback = false;                // guarded by busMutex
static bool showingOffline = false;
static unsigned long lastOfflineTickMs = 0;
static unsigned long lastBgSyncMs = 0;
static std::vector<std::string> bgCheckedKeys;

static int arrivalScroll = 0;
static int stopSel = 0;
static int activeStopIdx = -1;
static bool deleteMode = false;
static unsigned long lastAutoRefreshMs = 0;
static char busShortBuf[28] = "";

// ===========================================================================
// URL / JSON / Time Helpers
// ===========================================================================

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

static std::string formatServiceKey(const char* raw) {
  if (!raw || !raw[0]) return "";
  std::string s(raw);
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.erase(s.begin());
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.pop_back();
  if (s.empty()) return "";
  // Avoid double-encoding if user pasted an already URL-encoded data.go.kr key
  if (s.find('%') != std::string::npos) return s;
  return urlEncodeUtf8(s);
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

static bool httpGetJson(const std::string& url, std::string& outBody, int* outHttpStatus = nullptr) {
  outBody.clear();
  if (outHttpStatus) *outHttpStatus = -1;
  esp_http_client_config_t cfg = {};
  cfg.url = url.c_str();
  cfg.method = HTTP_METHOD_GET;
  cfg.timeout_ms = 12000;
  cfg.buffer_size = 2048;
  cfg.buffer_size_tx = 1024;
  if (url.rfind("https://", 0) == 0) {
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
  }

  esp_http_client_handle_t cli = esp_http_client_init(&cfg);
  if (!cli) return false;
  esp_http_client_set_header(cli, "Connection", "close");
  esp_http_client_set_header(cli, "Accept", "application/json, */*");

  esp_err_t err = esp_http_client_open(cli, 0);
  if (err != ESP_OK) {
    Serial.printf("[TRANSIT] HTTP open err=%d\n", (int)err);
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
  if (outHttpStatus) *outHttpStatus = status;

  // Read body even on HTTP 4xx/5xx so data.go.kr JSON error messages (e.g. 403 SERVICE_KEY) are parsed!
  size_t maxCap = (status >= 200 && status < 300) ? 163840 : 4096;
  outBody.reserve((status >= 200 && status < 300) ? 16384 : 512);
  char buf[1024];
  unsigned long lastRx = millis();
  while (outBody.size() < maxCap) {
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

  if (status < 200 || status >= 300) {
    Serial.printf("[TRANSIT] HTTP status=%d hdrLen=%d body=%.200s\n", status, hdrLen, outBody.c_str());
    return false;
  }
  return !outBody.empty();
}

static std::string jStr(const cJSON* obj, const char* key) {
  const cJSON* v = cJSON_GetObjectItemCaseSensitive(obj, key);
  if (cJSON_IsString(v) && v->valuestring) return v->valuestring;
  return "";
}

// Case-insensitive JSON value extractor that also converts numbers (e.g. TAGO arrTime/depTime)
static std::string jStrCI(const cJSON* obj, const char* key, bool padTime6 = false) {
  if (!cJSON_IsObject(obj) || !key) return "";
  const cJSON* v = cJSON_GetObjectItem(obj, key);  // cJSON_GetObjectItem is case-insensitive
  if (!v) return "";
  if (cJSON_IsString(v) && v->valuestring) return v->valuestring;
  if (cJSON_IsNumber(v)) {
    char tmp[32];
    if (padTime6) snprintf(tmp, sizeof(tmp), "%06ld", (long)(v->valuedouble + 0.5));
    else snprintf(tmp, sizeof(tmp), "%ld", (long)(v->valuedouble + 0.5));
    return tmp;
  }
  return "";
}

static const cJSON* extractBusItemArray(const cJSON* root) {
  if (!root) return nullptr;
  const cJSON* mb = cJSON_GetObjectItemCaseSensitive(root, "msgBody");
  if (cJSON_IsObject(mb)) {
    const cJSON* il = cJSON_GetObjectItemCaseSensitive(mb, "itemList");
    if (cJSON_IsArray(il)) return il;
  }
  const cJSON* rl = cJSON_GetObjectItemCaseSensitive(root, "resultList");
  if (cJSON_IsArray(rl)) return rl;
  return nullptr;
}

static std::string extractDataGoKrError(const cJSON* root) {
  if (!root) return "";
  const cJSON* oasr = cJSON_GetObjectItem(root, "OpenAPI_ServiceResponse");
  if (cJSON_IsObject(oasr)) {
    const cJSON* hdr = cJSON_GetObjectItem(oasr, "cmmMsgHeader");
    if (cJSON_IsObject(hdr)) {
      std::string em = jStrCI(hdr, "errMsg");
      std::string am = jStrCI(hdr, "returnAuthMsg");
      if (em.find("SERVICE_KEY") != std::string::npos) return "API Key 미등록 (data.go.kr)";
      if (!am.empty()) return am;
      if (!em.empty()) return em;
    }
  }
  const cJSON* resp = cJSON_GetObjectItem(root, "response");
  if (cJSON_IsObject(resp)) {
    const cJSON* hdr = cJSON_GetObjectItem(resp, "header");
    if (cJSON_IsObject(hdr)) {
      std::string rc = jStrCI(hdr, "resultCode");
      if (!rc.empty() && rc != "00" && rc != "0") {
        std::string rm = jStrCI(hdr, "resultMsg");
        return rm.empty() ? ("API Err " + rc) : rm;
      }
    }
  }
  return "";
}

template <typename Fn>
static void forEachTagoItem(const cJSON* root, Fn&& fn) {
  if (!cJSON_IsObject(root)) return;
  const cJSON* resp = cJSON_GetObjectItem(root, "response");
  if (!cJSON_IsObject(resp)) return;
  const cJSON* body = cJSON_GetObjectItem(resp, "body");
  if (!cJSON_IsObject(body)) return;
  const cJSON* items = cJSON_GetObjectItem(body, "items");
  if (!cJSON_IsObject(items)) return;
  const cJSON* item = cJSON_GetObjectItem(items, "item");
  if (cJSON_IsArray(item)) {
    const cJSON* el = nullptr;
    cJSON_ArrayForEach(el, item) {
      if (cJSON_IsObject(el)) fn(el);
    }
  } else if (cJSON_IsObject(item)) {
    fn(item);
  }
}

static const char* todayDailyTypeCode() {
  time_t now = time(nullptr);
  if (now < 1700000000) return "01";
  struct tm t;
  localtime_r(&now, &t);
  if (t.tm_wday == 6) return "02";  // Saturday
  if (t.tm_wday == 0) return "03";  // Sunday
  return "01";                      // Weekday
}

static const char* dailyTypeLabel(const char* code) {
  if (strcmp(code, "02") == 0) return "토요일";
  if (strcmp(code, "03") == 0) return "휴일";
  return "평일";
}

static int parseHmsToSec(const std::string& raw) {
  std::string d;
  d.reserve(6);
  for (char c : raw) {
    if (c >= '0' && c <= '9') d.push_back(c);
  }
  if (d.size() == 5) d = "0" + d;
  if (d.size() == 4) d += "00";
  if (d.size() < 6) return -1;
  int hh = (d[0] - '0') * 10 + (d[1] - '0');
  int mm = (d[2] - '0') * 10 + (d[3] - '0');
  int ss = (d[4] - '0') * 10 + (d[5] - '0');
  if (hh < 0 || hh > 28 || mm < 0 || mm > 59 || ss < 0 || ss > 59) return -1;
  return hh * 3600 + mm * 60 + ss;
}

static std::string formatSecHHMM(int sec) {
  int hh = (sec / 3600) % 24;
  int mm = (sec % 3600) / 60;
  char buf[8];
  snprintf(buf, sizeof(buf), "%02d:%02d", hh, mm);
  return buf;
}

static int measureUtf8MonoPx(const char* s) {
  if (!s) return 0;
  int px = 0;
  const char* p = s;
  while (*p) {
    uint32_t cp = nextUtf8Codepoint(p);
    px += (cp >= 0x80 && koreanFontLoaded()) ? 16 : 8;
  }
  return px;
}

// ===========================================================================
// Offline SD Cache Path, Serialization, and RTC Estimation Helpers
// ===========================================================================

static std::string sanitizeCacheToken(const std::string& raw) {
  std::string out;
  out.reserve(raw.size());
  for (char c : raw) {
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
        (c >= 'a' && c <= 'z') || c == '_' || c == '-') {
      out.push_back(c);
    }
  }
  return out;
}

static std::string busCachePath(const std::string& arsId) {
  return "/prodigy/transit/bus_" + sanitizeCacheToken(arsId) + ".json";
}

static std::string subwayCachePath(const std::string& stationId,
                                   const std::string& upDown,
                                   const char* dayCode) {
  std::string ud = (upDown == "D") ? "D" : "U";
  std::string dc = (dayCode && dayCode[0]) ? dayCode : "01";
  return "/prodigy/transit/sub_" + sanitizeCacheToken(stationId) + "_" + ud + "_" + dc + ".json";
}

static void queueCacheWrite(const std::string& path, std::string&& json) {
  if (path.empty() || json.empty() || !busMutex) return;
  xSemaphoreTake(busMutex, portMAX_DELAY);
  // Replace if same path is already queued; cap queue at 8 entries
  for (auto& pw : pendingCacheWrites) {
    if (pw.path == path) {
      pw.json = std::move(json);
      xSemaphoreGive(busMutex);
      return;
    }
  }
  if (pendingCacheWrites.size() < 8) {
    pendingCacheWrites.push_back({path, std::move(json)});
  }
  xSemaphoreGive(busMutex);
}

// Parse bus firstTm/lastTm: handles "0600  " (4 digits) or "20261204043000" (14 digits) or "04:30"
static std::string normalizeHm4(const std::string& raw) {
  std::string d;
  d.reserve(14);
  for (char c : raw) {
    if (c >= '0' && c <= '9') d.push_back(c);
  }
  if (d.size() >= 12) return d.substr(8, 4);  // YYYYMMDDHHMM(SS) -> HHMM
  if (d.size() == 6) return d.substr(0, 4);   // HHMMSS -> HHMM
  if (d.size() == 5) return "0" + d.substr(0, 3);
  if (d.size() == 4) return d;
  if (d.size() == 3) return "0" + d;
  return "";
}

static int parseHm4ToSec(const std::string& hm4) {
  if (hm4.size() < 4) return -1;
  int hh = (hm4[0] - '0') * 10 + (hm4[1] - '0');
  int mm = (hm4[2] - '0') * 10 + (hm4[3] - '0');
  if (hh < 0 || hh > 28 || mm < 0 || mm > 59) return -1;
  return hh * 3600 + mm * 60;
}

static bool isSameLocalDay(time_t a, time_t b) {
  struct tm ta, tb;
  localtime_r(&a, &ta);
  localtime_r(&b, &tb);
  return ta.tm_year == tb.tm_year && ta.tm_yday == tb.tm_yday;
}

// SPI-safe: called ONLY from main loop when !spiBusy
static bool loadBusOfflineArrivals(const std::string& arsId) {
  if (arsId.empty()) return false;
  std::string raw;
  std::string path = busCachePath(arsId);
  if (!storageReadCacheFile(path.c_str(), raw)) return false;

  cJSON* root = cJSON_Parse(raw.c_str());
  if (!root) return false;

  std::string cachedStop = jStrCI(root, "stop");
  const cJSON* routes = cJSON_GetObjectItem(root, "routes");

  time_t nowEpoch = time(nullptr);
  bool hasRtc = (nowEpoch > 1700000000);
  int nowSec = 0;
  if (hasRtc) {
    struct tm t;
    localtime_r(&nowEpoch, &t);
    nowSec = t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;
  }

  std::vector<BusArrivalRow> est;
  if (cJSON_IsArray(routes)) {
    const cJSON* el = nullptr;
    cJSON_ArrayForEach(el, routes) {
      if (!cJSON_IsObject(el)) continue;
      std::string rt = jStrCI(el, "r");
      if (rt.empty()) continue;
      std::string dir = jStrCI(el, "d");
      std::string fStr = normalizeHm4(jStrCI(el, "f"));
      std::string lStr = normalizeHm4(jStrCI(el, "l"));
      const cJSON* tv = cJSON_GetObjectItem(el, "t");
      int termMin = cJSON_IsNumber(tv) ? tv->valueint : 0;
      const cJSON* ov = cJSON_GetObjectItem(el, "obs");
      time_t obsEpoch = cJSON_IsNumber(ov) ? (time_t)(ov->valuedouble) : 0;

      int firstSec = parseHm4ToSec(fStr);
      int lastSec = parseHm4ToSec(lStr);
      if (firstSec < 0) firstSec = 5 * 3600;
      if (lastSec < 0) lastSec = 23 * 3600 + 30 * 60;
      if (lastSec <= firstSec) lastSec += 24 * 3600;  // Post-midnight last bus (e.g. 00:30)

      BusArrivalRow row;
      row.route = rt;
      row.direction = dir;

      if (!hasRtc || termMin <= 0) {
        char buf[64];
        if (termMin > 0) snprintf(buf, sizeof(buf), "배차 %d분 (%s~%s)", termMin,
                                  formatSecHHMM(firstSec).c_str(), formatSecHHMM(lastSec).c_str());
        else snprintf(buf, sizeof(buf), "첫차 %s / 막차 %s",
                      formatSecHHMM(firstSec).c_str(), formatSecHHMM(lastSec).c_str());
        row.msg1 = buf;
        row.msg2 = "오프라인 캐시";
        row.sec1 = 999999;
      } else {
        int cmpNow = nowSec;
        if (lastSec >= 24 * 3600 && nowSec < 4 * 3600) cmpNow = nowSec + 24 * 3600;

        if (cmpNow < firstSec) {
          int eta = firstSec - cmpNow;
          row.msg1 = "첫차 예정 (" + formatSecHHMM(firstSec) + ")";
          char m2[48];
          snprintf(m2, sizeof(m2), "배차 %d분 · 오프라인 예상", termMin);
          row.msg2 = m2;
          row.sec1 = eta;
          row.arrivingSoon = (eta <= 180);
        } else if (cmpNow > lastSec) {
          row.msg1 = "운행종료 (막차 " + formatSecHHMM(lastSec) + ")";
          row.msg2 = "첫차 " + formatSecHHMM(firstSec) + " · 오프라인";
          row.sec1 = 999999;
        } else {
          int termSec = termMin * 60;
          int anchorSec = firstSec;
          if (obsEpoch > 1700000000 && isSameLocalDay(obsEpoch, nowEpoch)) {
            long delta = (long)(nowEpoch - obsEpoch);
            if (delta >= -3600 && delta <= 6 * 3600) {
              struct tm to;
              localtime_r(&obsEpoch, &to);
              anchorSec = to.tm_hour * 3600 + to.tm_min * 60 + to.tm_sec;
              if (lastSec >= 24 * 3600 && anchorSec < 4 * 3600) anchorSec += 24 * 3600;
            }
          }
          // Find smallest nextSec = anchorSec + k*termSec >= cmpNow
          int diff = cmpNow - anchorSec;
          int rem;
          if (diff >= 0) {
            int mod = diff % termSec;
            rem = (mod == 0) ? 0 : (termSec - mod);
          } else {
            rem = (-diff) % termSec;
          }
          int nextSec = cmpNow + rem;
          int next2Sec = nextSec + termSec;
          row.sec1 = (rem < 1) ? 1 : rem;
          row.arrivingSoon = (rem <= 180);

          if (rem <= 60) {
            row.msg1 = "~곧 도착 (" + formatSecHHMM(nextSec) + ")";
          } else {
            char m1[48];
            snprintf(m1, sizeof(m1), "~%d분 후 (%s)", (rem + 30) / 60, formatSecHHMM(nextSec).c_str());
            row.msg1 = m1;
          }

          char m2[56];
          if (next2Sec <= lastSec) {
            snprintf(m2, sizeof(m2), "다음 ~%s (배차 %d분)", formatSecHHMM(next2Sec).c_str(), termMin);
          } else {
            snprintf(m2, sizeof(m2), "막차 %s (배차 %d분)", formatSecHHMM(lastSec).c_str(), termMin);
          }
          row.msg2 = m2;
        }
      }
      est.push_back(std::move(row));
    }
  }
  cJSON_Delete(root);

  if (est.empty()) return false;

  std::sort(est.begin(), est.end(), [](const BusArrivalRow& a, const BusArrivalRow& b) {
    if (a.sec1 != b.sec1) return a.sec1 < b.sec1;
    return a.route < b.route;
  });

  char hhmm[8];
  rtcFormatHHMM(hhmm, sizeof(hhmm));

  xSemaphoreTake(busMutex, portMAX_DELAY);
  arrivals = std::move(est);
  activeType = TransitType::BUS;
  activeArsId = arsId;
  if (!cachedStop.empty() && (activeStopName.empty() || activeStopName == arsId)) {
    activeStopName = cachedStop;
  }
  lastUpdateTime = hhmm;
  busStatus = "OFFLINE 예상";
  arrivalScroll = 0;
  size_t cnt = arrivals.size();
  xSemaphoreGive(busMutex);

  showingOffline = true;
  lastOfflineTickMs = millis();
  Serial.printf("[BUS] OFFLINE estimated %u routes from SD (%s)\n", (unsigned)cnt, path.c_str());
  return true;
}

// SPI-safe: called ONLY from main loop when !spiBusy
static bool loadSubwayOfflineArrivals(const std::string& stationId, const std::string& upDown) {
  if (stationId.empty()) return false;
  const char* dayCode = todayDailyTypeCode();
  const char* usedDay = dayCode;
  std::string path = subwayCachePath(stationId, upDown, dayCode);
  std::string raw;
  if (!storageReadCacheFile(path.c_str(), raw)) {
    // Fallback to weekday schedule ("01") if weekend/holiday file not cached yet
    if (strcmp(dayCode, "01") != 0) {
      usedDay = "01";
      path = subwayCachePath(stationId, upDown, "01");
      if (!storageReadCacheFile(path.c_str(), raw)) return false;
    } else {
      return false;
    }
  }

  cJSON* root = cJSON_Parse(raw.c_str());
  if (!root) return false;
  const cJSON* arr = cJSON_GetObjectItem(root, "t");

  time_t nowEpoch = time(nullptr);
  bool hasRtc = (nowEpoch > 1700000000);
  int nowSec = 0;
  if (hasRtc) {
    struct tm t;
    localtime_r(&nowEpoch, &t);
    nowSec = t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;
  }

  const char* dayName = dailyTypeLabel(usedDay);
  const char* udLabel = (upDown == "D") ? "하행(외선)" : "상행(내선)";
  std::vector<BusArrivalRow> parsed;
  int totalRaw = 0;

  if (cJSON_IsArray(arr)) {
    const cJSON* el = nullptr;
    cJSON_ArrayForEach(el, arr) {
      if (!cJSON_IsString(el) || !el->valuestring) continue;
      totalRaw++;
      std::string entry = el->valuestring;
      size_t bar = entry.find('|');
      std::string tStr = (bar != std::string::npos) ? entry.substr(0, bar) : entry;
      std::string endNm = (bar != std::string::npos) ? entry.substr(bar + 1) : "";
      int tSec = parseHmsToSec(tStr);
      if (tSec < 0) continue;

      int diff = 0;
      if (hasRtc) {
        int cmpNow = nowSec;
        if (nowSec < 4 * 3600 && tSec >= 24 * 3600) cmpNow = nowSec + 24 * 3600;
        diff = tSec - cmpNow;
        if (diff < -30) continue;
      } else {
        diff = tSec;
      }

      BusArrivalRow row;
      row.route = formatSecHHMM(tSec);
      row.sec1 = (diff < 1) ? 1 : diff;
      row.arrivingSoon = (hasRtc && diff <= 180);

      if (!hasRtc) {
        row.msg1 = row.route + " 출발 예정";
      } else if (diff <= 60) {
        row.msg1 = "곧 도착 (" + row.route + ")";
      } else if (diff < 3600) {
        char buf[40];
        snprintf(buf, sizeof(buf), "%d분 후 (%s)", (diff + 30) / 60, row.route.c_str());
        row.msg1 = buf;
      } else {
        char buf[48];
        snprintf(buf, sizeof(buf), "%d시간 %d분 후 (%s)", diff / 3600, (diff % 3600) / 60, row.route.c_str());
        row.msg1 = buf;
      }
      row.direction = endNm.empty() ? udLabel : (endNm + " 행");
      row.msg2 = std::string(udLabel) + " · " + dayName;
      parsed.push_back(std::move(row));
    }
  }
  cJSON_Delete(root);

  std::sort(parsed.begin(), parsed.end(), [](const BusArrivalRow& a, const BusArrivalRow& b) {
    return a.sec1 < b.sec1;
  });
  if (parsed.size() > 25) parsed.resize(25);

  char hhmm[8];
  rtcFormatHHMM(hhmm, sizeof(hhmm));

  xSemaphoreTake(busMutex, portMAX_DELAY);
  arrivals = std::move(parsed);
  activeType = TransitType::SUBWAY;
  activeArsId = stationId;
  lastUpdateTime = hhmm;
  if (arrivals.empty()) {
    busStatus = (totalRaw > 0) ? "OFFLINE 운행 종료" : "OFFLINE 시간표 없음";
  } else {
    busStatus = std::string("OFFLINE ") + dayName + " 시간표";
  }
  arrivalScroll = 0;
  size_t cnt = arrivals.size();
  xSemaphoreGive(busMutex);

  showingOffline = true;
  lastOfflineTickMs = millis();
  Serial.printf("[SUBWAY] OFFLINE loaded %u trains from SD (%s)\n", (unsigned)cnt, path.c_str());
  return (totalRaw > 0);
}

static bool isCacheFresh(const std::string& path, long maxAgeSec) {
  std::string raw;
  if (!storageReadCacheFile(path.c_str(), raw)) return false;
  cJSON* root = cJSON_Parse(raw.c_str());
  if (!root) return false;
  const cJSON* ts = cJSON_GetObjectItem(root, "ts");
  time_t cachedAt = cJSON_IsNumber(ts) ? (time_t)(ts->valuedouble) : 0;
  cJSON_Delete(root);
  time_t now = time(nullptr);
  if (now < 1700000000 || cachedAt < 1700000000) return true;  // Have cache, no valid RTC to expire
  return (now - cachedAt) < maxAgeSec;
}

// ===========================================================================
// Network Workers: Bus Arrivals + TAGO Subway Search / Dir Probe / Schedule
// ===========================================================================

static bool fetchBusArrivalsWorker(const std::string& arsId, bool backgroundOnly = false) {
  if (arsId.empty()) {
    if (!backgroundOnly) setBusStatus("Select a registered stop");
    return false;
  }
  if (!wifiMgrIsConnected()) {
    if (!backgroundOnly) {
      xSemaphoreTake(busMutex, portMAX_DELAY);
      pendingOfflineFallback = true;
      xSemaphoreGive(busMutex);
    }
    return false;
  }
  if (!backgroundOnly) setBusStatus("Fetching bus arrivals...");

  std::string url;
  if (gConfig.busApiKey[0]) {
    url = "http://ws.bus.go.kr/api/rest/stationinfo/getStationByUid?serviceKey=" +
          formatServiceKey(gConfig.busApiKey) + "&arsId=" + urlEncodeUtf8(arsId) + "&resultType=json";
  } else {
    url = "http://m.bus.go.kr/mBus/bus/getStationByUid.bms?arsId=" + urlEncodeUtf8(arsId);
  }

  std::string body;
  if (!httpGetJson(url, body)) {
    if (gConfig.busApiKey[0]) {
      url = "http://m.bus.go.kr/mBus/bus/getStationByUid.bms?arsId=" + urlEncodeUtf8(arsId);
      if (!httpGetJson(url, body)) {
        if (!backgroundOnly) {
          xSemaphoreTake(busMutex, portMAX_DELAY);
          busStatus = "Network error";
          pendingOfflineFallback = true;
          xSemaphoreGive(busMutex);
        }
        return false;
      }
    } else {
      if (!backgroundOnly) {
        xSemaphoreTake(busMutex, portMAX_DELAY);
        busStatus = "Network error";
        pendingOfflineFallback = true;
        xSemaphoreGive(busMutex);
      }
      return false;
    }
  }

  cJSON* root = cJSON_Parse(body.c_str());
  if (!root) {
    if (!backgroundOnly) {
      xSemaphoreTake(busMutex, portMAX_DELAY);
      busStatus = "JSON parse error";
      pendingOfflineFallback = true;
      xSemaphoreGive(busMutex);
    }
    return false;
  }

  const cJSON* items = extractBusItemArray(root);
  std::vector<BusArrivalRow> parsed;
  std::string stopNmFound;
  time_t nowEpoch = time(nullptr);

  // Build compact offline schedule cache JSON (firstTm, lastTm, term, last observed arrival)
  cJSON* cacheRoot = cJSON_CreateObject();
  cJSON* cacheRoutes = cJSON_CreateArray();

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
        row.sec1 = 999999;
      }

      if (!row.route.empty()) {
        if (cacheRoutes) {
          std::string fHm = normalizeHm4(jStrCI(el, "firstTm"));
          std::string lHm = normalizeHm4(jStrCI(el, "lastTm"));
          std::string termStr = jStrCI(el, "term");
          int termMin = termStr.empty() ? 0 : atoi(termStr.c_str());
          cJSON* cr = cJSON_CreateObject();
          cJSON_AddStringToObject(cr, "r", row.route.c_str());
          if (!row.direction.empty()) cJSON_AddStringToObject(cr, "d", row.direction.c_str());
          if (!fHm.empty()) cJSON_AddStringToObject(cr, "f", fHm.c_str());
          if (!lHm.empty()) cJSON_AddStringToObject(cr, "l", lHm.c_str());
          if (termMin > 0) cJSON_AddNumberToObject(cr, "t", termMin);
          if (nowEpoch > 1700000000 && sec > 0 && sec < 7200) {
            cJSON_AddNumberToObject(cr, "obs", (double)(nowEpoch + sec));
          }
          cJSON_AddItemToArray(cacheRoutes, cr);
        }
        parsed.push_back(std::move(row));
      }
    }
  }
  cJSON_Delete(root);

  // Queue SPI-safe SD cache write whenever we got at least 1 route
  if (cacheRoot && cacheRoutes) {
    if (cJSON_GetArraySize(cacheRoutes) > 0) {
      cJSON_AddNumberToObject(cacheRoot, "ts", (double)nowEpoch);
      if (!stopNmFound.empty()) cJSON_AddStringToObject(cacheRoot, "stop", stopNmFound.c_str());
      cJSON_AddItemToObject(cacheRoot, "routes", cacheRoutes);
      char* dumped = cJSON_PrintUnformatted(cacheRoot);
      if (dumped) {
        queueCacheWrite(busCachePath(arsId), std::string(dumped));
        free(dumped);
      }
    } else {
      cJSON_Delete(cacheRoutes);
    }
    cJSON_Delete(cacheRoot);
  }

  if (backgroundOnly) {
    if (!stopNmFound.empty()) {
      xSemaphoreTake(busMutex, portMAX_DELAY);
      pendingAutoNameArs = arsId;
      pendingAutoNameVal = stopNmFound;
      pendingAutoNameSave = true;
      xSemaphoreGive(busMutex);
    }
    Serial.printf("[BUS] BG cached %u routes for #%s\n", (unsigned)parsed.size(), arsId.c_str());
    return !parsed.empty();
  }

  std::sort(parsed.begin(), parsed.end(), [](const BusArrivalRow& a, const BusArrivalRow& b) {
    if (a.sec1 != b.sec1) return a.sec1 < b.sec1;
    return a.route < b.route;
  });

  char hhmm[8];
  rtcFormatHHMM(hhmm, sizeof(hhmm));

  xSemaphoreTake(busMutex, portMAX_DELAY);
  arrivals = std::move(parsed);
  activeType = TransitType::BUS;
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
  pendingOfflineFallback = false;
  std::string logName = activeStopName;
  size_t logCnt = arrivals.size();
  xSemaphoreGive(busMutex);
  showingOffline = false;

  Serial.printf("[BUS] Loaded %u routes for %s (%s)\n",
                (unsigned)logCnt, logName.c_str(), arsId.c_str());
  return true;
}

static bool fetchSubwaySearchWorker(const std::string& keyword) {
  auto setSearchRes = [&](std::vector<SubwayStationCand>&& list, const std::string& st) {
    xSemaphoreTake(busMutex, portMAX_DELAY);
    subwaySearchResults = std::move(list);
    subwaySearchStatus = st;
    subwaySearchSel = 0;
    xSemaphoreGive(busMutex);
  };

  if (keyword.empty()) {
    setSearchRes({}, "역 이름을 입력하세요");
    return false;
  }
  if (!wifiMgrIsConnected()) {
    setSearchRes({}, "Wi-Fi 미연결");
    return false;
  }
  if (!gConfig.busApiKey[0]) {
    setSearchRes({}, "Settings > Transit API Key 설정 필요");
    return false;
  }

  std::string url = "https://apis.data.go.kr/1613000/SubwayInfo/GetKwrdFndSubwaySttnList?serviceKey=" +
                    formatServiceKey(gConfig.busApiKey) +
                    "&_type=json&numOfRows=30&pageNo=1&subwayStationName=" +
                    urlEncodeUtf8(keyword);

  std::string body;
  int httpStatus = -1;
  bool ok = httpGetJson(url, body, &httpStatus);
  if (!ok && httpStatus < 0) {
    // Fallback to plain HTTP if TLS handshake fails
    url = "http://apis.data.go.kr/1613000/SubwayInfo/GetKwrdFndSubwaySttnList?serviceKey=" +
          formatServiceKey(gConfig.busApiKey) +
          "&_type=json&numOfRows=30&pageNo=1&subwayStationName=" +
          urlEncodeUtf8(keyword);
    ok = httpGetJson(url, body, &httpStatus);
  }
  if (!ok) {
    if (!body.empty()) {
      cJSON* eroot = cJSON_Parse(body.c_str());
      if (eroot) {
        std::string apiErr = extractDataGoKrError(eroot);
        cJSON_Delete(eroot);
        if (!apiErr.empty()) {
          setSearchRes({}, apiErr);
          return false;
        }
      }
      if (body.find("SERVICE_KEY_IS_NOT_REGISTERED") != std::string::npos || httpStatus == 403 || httpStatus == 401) {
        setSearchRes({}, "TAGO API 키 미승인 (data.go.kr 활용신청)");
        return false;
      }
    }
    char ebuf[48];
    snprintf(ebuf, sizeof(ebuf), "TAGO 오류 (HTTP %d)", httpStatus);
    setSearchRes({}, ebuf);
    return false;
  }

  cJSON* root = cJSON_Parse(body.c_str());
  if (!root) {
    setSearchRes({}, "TAGO 응답 파싱 오류 (API Key 확인)");
    return false;
  }

  std::string apiErr = extractDataGoKrError(root);
  if (!apiErr.empty()) {
    cJSON_Delete(root);
    setSearchRes({}, apiErr);
    return false;
  }

  std::vector<SubwayStationCand> found;
  forEachTagoItem(root, [&](const cJSON* el) {
    SubwayStationCand c;
    c.stationId = jStrCI(el, "subwayStationId");
    c.stationName = jStrCI(el, "subwayStationName");
    c.routeName = jStrCI(el, "subwayRouteName");
    if (!c.stationId.empty() && !c.stationName.empty()) {
      found.push_back(std::move(c));
    }
  });
  cJSON_Delete(root);

  char stBuf[48];
  if (found.empty()) {
    snprintf(stBuf, sizeof(stBuf), "'%s' 검색 결과 없음", keyword.c_str());
  } else {
    snprintf(stBuf, sizeof(stBuf), "%u개 역 발견 - 선택하세요", (unsigned)found.size());
  }
  Serial.printf("[SUBWAY] Search '%s' -> %u stations\n", keyword.c_str(), (unsigned)found.size());
  setSearchRes(std::move(found), stBuf);
  return true;
}

static void probeOneSubwayDir(const std::string& stationId, const char* dayCode,
                              const char* udCode, std::string& outDirText, int& outCount,
                              std::string& outErr) {
  outDirText.clear();
  outCount = 0;

  std::string url = "https://apis.data.go.kr/1613000/SubwayInfo/GetSubwaySttnAcctoSchdulList?serviceKey=" +
                    formatServiceKey(gConfig.busApiKey) +
                    "&_type=json&numOfRows=60&pageNo=1&subwayStationId=" +
                    urlEncodeUtf8(stationId) +
                    "&dailyTypeCode=" + dayCode +
                    "&upDownTypeCode=" + udCode;

  std::string body;
  int httpStatus = -1;
  if (!httpGetJson(url, body, &httpStatus)) {
    if (!body.empty()) {
      cJSON* eroot = cJSON_Parse(body.c_str());
      if (eroot) {
        std::string ae = extractDataGoKrError(eroot);
        cJSON_Delete(eroot);
        if (!ae.empty() && outErr.empty()) outErr = ae;
      }
    }
    if (outErr.empty()) {
      char eb[40];
      snprintf(eb, sizeof(eb), "TAGO 오류 (HTTP %d)", httpStatus);
      outErr = eb;
    }
    return;
  }

  cJSON* root = cJSON_Parse(body.c_str());
  if (!root) {
    if (outErr.empty()) outErr = "응답 파싱 오류";
    return;
  }

  std::string apiErr = extractDataGoKrError(root);
  if (!apiErr.empty()) {
    if (outErr.empty()) outErr = apiErr;
    cJSON_Delete(root);
    return;
  }

  std::vector<std::string> dests;
  forEachTagoItem(root, [&](const cJSON* el) {
    outCount++;
    std::string dest = jStrCI(el, "endSubwayStationNm");
    if (!dest.empty() && dests.size() < 3) {
      bool dup = false;
      for (const auto& d : dests) {
        if (d == dest) { dup = true; break; }
      }
      if (!dup) dests.push_back(dest);
    }
  });
  cJSON_Delete(root);

  for (size_t i = 0; i < dests.size(); i++) {
    if (i > 0) outDirText += " / ";
    outDirText += dests[i];
  }
  if (!outDirText.empty()) outDirText += " 방면";
}

static bool fetchSubwayProbeDirsWorker(const std::string& stationId) {
  if (!wifiMgrIsConnected() || !gConfig.busApiKey[0] || stationId.empty()) {
    xSemaphoreTake(busMutex, portMAX_DELAY);
    probeDirU = "상행 / 내선 방면";
    probeDirD = "하행 / 외선 방면";
    probeCountU = 0;
    probeCountD = 0;
    probeStatus = !gConfig.busApiKey[0] ? "API Key 미설정" : "방면을 선택하세요";
    xSemaphoreGive(busMutex);
    return false;
  }

  const char* dayCode = todayDailyTypeCode();
  std::string dirU, dirD, err;
  int cntU = 0, cntD = 0;
  probeOneSubwayDir(stationId, dayCode, "U", dirU, cntU, err);
  probeOneSubwayDir(stationId, dayCode, "D", dirD, cntD, err);

  if (dirU.empty()) dirU = "상행 / 내선 방면";
  if (dirD.empty()) dirD = "하행 / 외선 방면";

  xSemaphoreTake(busMutex, portMAX_DELAY);
  probeDirU = dirU;
  probeDirD = dirD;
  probeCountU = cntU;
  probeCountD = cntD;
  probeStatus = err.empty() ? "방면을 선택하면 등록됩니다" : err;
  xSemaphoreGive(busMutex);

  Serial.printf("[SUBWAY] Dir probe %s -> U:'%s'(%d) D:'%s'(%d)\n",
                stationId.c_str(), dirU.c_str(), cntU, dirD.c_str(), cntD);
  return true;
}

static bool fetchSubwayArrivalsWorker(const BusReq& req, bool backgroundOnly = false) {
  std::string stationId = req.id;
  std::string ud = req.upDown[0] ? req.upDown : "U";
  if (stationId.empty()) {
    if (!backgroundOnly) setBusStatus("Select a subway station");
    return false;
  }
  if (!wifiMgrIsConnected()) {
    if (!backgroundOnly) {
      xSemaphoreTake(busMutex, portMAX_DELAY);
      pendingOfflineFallback = true;
      xSemaphoreGive(busMutex);
    }
    return false;
  }
  if (!gConfig.busApiKey[0]) {
    if (!backgroundOnly) setBusStatus("Settings > Transit API Key 설정 필요");
    return false;
  }
  if (!backgroundOnly) setBusStatus("시간표 조회 중...");

  const char* dayCode = req.dayCode[0] ? req.dayCode : todayDailyTypeCode();
  const char* dayName = dailyTypeLabel(dayCode);
  const char* udLabel = (ud == "D") ? "하행(외선)" : "상행(내선)";

  std::string url = "https://apis.data.go.kr/1613000/SubwayInfo/GetSubwaySttnAcctoSchdulList?serviceKey=" +
                    formatServiceKey(gConfig.busApiKey) +
                    "&_type=json&numOfRows=350&pageNo=1&subwayStationId=" +
                    urlEncodeUtf8(stationId) +
                    "&dailyTypeCode=" + dayCode +
                    "&upDownTypeCode=" + ud;

  std::string body;
  int httpStatus = -1;
  if (!httpGetJson(url, body, &httpStatus)) {
    if (!backgroundOnly) {
      std::string errMsg;
      if (!body.empty()) {
        cJSON* eroot = cJSON_Parse(body.c_str());
        if (eroot) {
          errMsg = extractDataGoKrError(eroot);
          cJSON_Delete(eroot);
        }
      }
      if (errMsg.empty()) {
        char eb[40];
        snprintf(eb, sizeof(eb), "TAGO 오류 (HTTP %d)", httpStatus);
        errMsg = eb;
      }
      xSemaphoreTake(busMutex, portMAX_DELAY);
      busStatus = errMsg;
      pendingOfflineFallback = true;
      xSemaphoreGive(busMutex);
    }
    return false;
  }

  cJSON* root = cJSON_Parse(body.c_str());
  if (!root) {
    if (!backgroundOnly) {
      xSemaphoreTake(busMutex, portMAX_DELAY);
      busStatus = "TAGO JSON 파싱 오류";
      pendingOfflineFallback = true;
      xSemaphoreGive(busMutex);
    }
    return false;
  }

  std::string apiErr = extractDataGoKrError(root);
  if (!apiErr.empty()) {
    cJSON_Delete(root);
    if (!backgroundOnly) setBusStatus(apiErr);
    return false;
  }

  time_t nowEpoch = time(nullptr);
  bool hasRtc = (nowEpoch > 1700000000);
  int nowSec = 0;
  if (hasRtc) {
    struct tm t;
    localtime_r(&nowEpoch, &t);
    nowSec = t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;
  }

  std::vector<BusArrivalRow> parsed;
  int totalRaw = 0;
  cJSON* cacheRoot = cJSON_CreateObject();
  cJSON* cacheTimes = cJSON_CreateArray();

  forEachTagoItem(root, [&](const cJSON* el) {
    totalRaw++;
    std::string dep = jStrCI(el, "depTime", true);
    std::string arr = jStrCI(el, "arrTime", true);
    std::string endNm = jStrCI(el, "endSubwayStationNm");
    std::string useTime = !dep.empty() ? dep : arr;
    int tSec = parseHmsToSec(useTime);
    if (tSec < 0) return;

    // Save compact "HHMMSS|종착역" entry to SD offline timetable cache
    if (cacheTimes) {
      char t6[8];
      snprintf(t6, sizeof(t6), "%02d%02d%02d", tSec / 3600, (tSec % 3600) / 60, tSec % 60);
      std::string entry = std::string(t6) + "|" + endNm;
      cJSON_AddItemToArray(cacheTimes, cJSON_CreateString(entry.c_str()));
    }

    if (backgroundOnly) return;

    int diff = 0;
    if (hasRtc) {
      int cmpNow = nowSec;
      if (nowSec < 4 * 3600 && tSec >= 24 * 3600) cmpNow = nowSec + 24 * 3600;
      diff = tSec - cmpNow;
      if (diff < -30) return;  // Already departed
    } else {
      diff = tSec;
    }

    BusArrivalRow row;
    row.route = formatSecHHMM(tSec);
    row.sec1 = (diff < 1) ? 1 : diff;
    row.arrivingSoon = (hasRtc && diff <= 180);

    if (!hasRtc) {
      row.msg1 = row.route + " 출발 예정";
    } else if (diff <= 60) {
      row.msg1 = "곧 도착 (" + row.route + ")";
    } else if (diff < 3600) {
      char buf[40];
      snprintf(buf, sizeof(buf), "%d분 후 (%s)", (diff + 30) / 60, row.route.c_str());
      row.msg1 = buf;
    } else {
      char buf[48];
      snprintf(buf, sizeof(buf), "%d시간 %d분 후 (%s)", diff / 3600, (diff % 3600) / 60, row.route.c_str());
      row.msg1 = buf;
    }

    row.direction = endNm.empty() ? udLabel : (endNm + " 행");
    row.msg2 = std::string(udLabel) + " · " + dayName;
    parsed.push_back(std::move(row));
  });
  cJSON_Delete(root);

  // Queue SPI-safe SD timetable write whenever valid schedules were returned
  if (cacheRoot && cacheTimes) {
    if (cJSON_GetArraySize(cacheTimes) > 0) {
      cJSON_AddNumberToObject(cacheRoot, "ts", (double)nowEpoch);
      cJSON_AddItemToObject(cacheRoot, "t", cacheTimes);
      char* dumped = cJSON_PrintUnformatted(cacheRoot);
      if (dumped) {
        queueCacheWrite(subwayCachePath(stationId, ud, dayCode), std::string(dumped));
        free(dumped);
      }
    } else {
      cJSON_Delete(cacheTimes);
    }
    cJSON_Delete(cacheRoot);
  }

  if (backgroundOnly) {
    Serial.printf("[SUBWAY] BG cached %d trains for %s (%s day=%s)\n",
                  totalRaw, stationId.c_str(), ud.c_str(), dayCode);
    return totalRaw > 0;
  }

  std::sort(parsed.begin(), parsed.end(), [](const BusArrivalRow& a, const BusArrivalRow& b) {
    return a.sec1 < b.sec1;
  });
  if (parsed.size() > 25) parsed.resize(25);

  char hhmm[8];
  rtcFormatHHMM(hhmm, sizeof(hhmm));

  xSemaphoreTake(busMutex, portMAX_DELAY);
  arrivals = std::move(parsed);
  activeType = TransitType::SUBWAY;
  activeArsId = stationId;
  lastUpdateTime = hhmm;
  if (arrivals.empty()) {
    busStatus = (totalRaw > 0) ? "오늘 운행 종료" : "시간표 데이터 없음";
  } else {
    busStatus = std::string(dayName) + " 시간표";
  }
  arrivalScroll = 0;
  pendingOfflineFallback = false;
  size_t logCnt = arrivals.size();
  std::string logName = activeStopName;
  xSemaphoreGive(busMutex);
  showingOffline = false;

  Serial.printf("[SUBWAY] Loaded %u upcoming trains (raw=%d) for %s (%s %s)\n",
                (unsigned)logCnt, totalRaw, logName.c_str(), stationId.c_str(), ud.c_str());
  return true;
}

static void busNetTask(void*) {
  BusReq req;
  for (;;) {
    if (xQueueReceive(busReqQueue, &req, portMAX_DELAY) == pdTRUE) {
      busBusy = true;
      bool silentBg = false;
      switch (req.kind) {
        case BusReqKind::BUS_ARRIVALS: {
          std::string id = req.id;
          if (id.empty()) {
            xSemaphoreTake(busMutex, portMAX_DELAY);
            id = activeArsId;
            xSemaphoreGive(busMutex);
          }
          if (!id.empty()) fetchBusArrivalsWorker(id, false);
          lastAutoRefreshMs = millis();
          break;
        }
        case BusReqKind::SUBWAY_SEARCH:
          fetchSubwaySearchWorker(req.query);
          break;
        case BusReqKind::SUBWAY_PROBE_DIRS:
          fetchSubwayProbeDirsWorker(req.id);
          break;
        case BusReqKind::SUBWAY_ARRIVALS:
          fetchSubwayArrivalsWorker(req, false);
          lastAutoRefreshMs = millis();
          break;
        case BusReqKind::BG_CACHE_BUS:
          silentBg = true;
          if (req.id[0]) fetchBusArrivalsWorker(req.id, true);
          break;
        case BusReqKind::BG_CACHE_SUBWAY:
          silentBg = true;
          if (req.id[0]) fetchSubwayArrivalsWorker(req, true);
          break;
      }
      busBusy = false;
      if (!silentBg && (gScreen == AppScreen::BUS_ARRIVAL || gScreen == AppScreen::BUS_STOPS)) {
        gScreenDirty = true;
      }
    }
  }
}

static void enqueueBusFetch(const char* arsId = "") {
  if (!busReqQueue) return;
  BusReq r;
  r.kind = BusReqKind::BUS_ARRIVALS;
  if (arsId && arsId[0]) {
    strncpy(r.id, arsId, sizeof(r.id) - 1);
  }
  xQueueSend(busReqQueue, &r, 0);
}

static void enqueueSubwaySearch(const std::string& keyword) {
  if (!busReqQueue) return;
  BusReq r;
  r.kind = BusReqKind::SUBWAY_SEARCH;
  strncpy(r.query, keyword.c_str(), sizeof(r.query) - 1);
  xQueueSend(busReqQueue, &r, 0);
}

static void enqueueSubwayProbeDirs(const std::string& stationId) {
  if (!busReqQueue) return;
  BusReq r;
  r.kind = BusReqKind::SUBWAY_PROBE_DIRS;
  strncpy(r.id, stationId.c_str(), sizeof(r.id) - 1);
  xQueueSend(busReqQueue, &r, 0);
}

static void enqueueSubwayArrivals(const std::string& stationId, const std::string& upDown) {
  if (!busReqQueue) return;
  BusReq r;
  r.kind = BusReqKind::SUBWAY_ARRIVALS;
  strncpy(r.id, stationId.c_str(), sizeof(r.id) - 1);
  strncpy(r.upDown, upDown.c_str(), sizeof(r.upDown) - 1);
  xQueueSend(busReqQueue, &r, 0);
}

static void enqueueActiveRefresh() {
  xSemaphoreTake(busMutex, portMAX_DELAY);
  TransitType t = activeType;
  std::string id = activeArsId;
  std::string ud = activeUpDown;
  if (!wifiMgrIsConnected()) {
    pendingOfflineFallback = true;
    xSemaphoreGive(busMutex);
    return;
  }
  xSemaphoreGive(busMutex);
  if (id.empty()) return;
  if (t == TransitType::SUBWAY) enqueueSubwayArrivals(id, ud);
  else enqueueBusFetch(id.c_str());
}

static void enqueueBgCacheBus(const char* arsId) {
  if (!busReqQueue || !arsId || !arsId[0]) return;
  BusReq r;
  r.kind = BusReqKind::BG_CACHE_BUS;
  strncpy(r.id, arsId, sizeof(r.id) - 1);
  xQueueSend(busReqQueue, &r, 0);
}

static void enqueueBgCacheSubway(const char* stationId, const char* upDown, const char* dayCode) {
  if (!busReqQueue || !stationId || !stationId[0]) return;
  BusReq r;
  r.kind = BusReqKind::BG_CACHE_SUBWAY;
  strncpy(r.id, stationId, sizeof(r.id) - 1);
  strncpy(r.upDown, (upDown && upDown[0]) ? upDown : "U", sizeof(r.upDown) - 1);
  strncpy(r.dayCode, (dayCode && dayCode[0]) ? dayCode : "01", sizeof(r.dayCode) - 1);
  xQueueSend(busReqQueue, &r, 0);
}

// ===========================================================================
// Registered Stops Helpers (Mixed Bus + Subway, Max 10)
// ===========================================================================

static std::string cleanArsId(const std::string& raw) {
  std::string out;
  for (char c : raw) {
    if (c >= '0' && c <= '9') out.push_back(c);
  }
  if (out.size() > 12) out.resize(12);
  return out;
}

static int findSavedBusStopByArs(const std::string& arsId) {
  for (int i = 0; i < (int)gConfig.busStops.size(); i++) {
    if (gConfig.busStops[i].type == TransitType::BUS && arsId == gConfig.busStops[i].arsId) {
      return i;
    }
  }
  return -1;
}

static int findSavedSubwayStop(const std::string& stationId, const std::string& upDown) {
  for (int i = 0; i < (int)gConfig.busStops.size(); i++) {
    const auto& st = gConfig.busStops[i];
    if (st.type == TransitType::SUBWAY && stationId == st.arsId && upDown == st.upDown) {
      return i;
    }
  }
  return -1;
}

static void openRegisteredStop(int idx) {
  if (idx < 0 || idx >= (int)gConfig.busStops.size()) return;
  const SavedBusStop& st = gConfig.busStops[idx];
  if (!st.arsId[0]) return;

  stopSel = idx;
  activeStopIdx = idx;
  deleteMode = false;
  subMode = StopsSubMode::GRID;

  if (st.type == TransitType::BUS) {
    strncpy(gConfig.busArsId, st.arsId, sizeof(gConfig.busArsId) - 1);
    gConfig.busArsId[sizeof(gConfig.busArsId) - 1] = '\0';
    strncpy(gConfig.busStopName, st.name, sizeof(gConfig.busStopName) - 1);
    gConfig.busStopName[sizeof(gConfig.busStopName) - 1] = '\0';
  }

  xSemaphoreTake(busMutex, portMAX_DELAY);
  activeType = st.type;
  activeArsId = st.arsId;
  activeStopName = st.name[0] ? st.name : st.arsId;
  activeLineName = st.lineName;
  activeUpDown = st.upDown;
  activeDirName = st.dirName;
  arrivals.clear();
  arrivalScroll = 0;
  if (!wifiMgrIsConnected()) {
    busStatus = "오프라인 캐시 로딩...";
    pendingOfflineFallback = true;
  } else {
    busStatus = (st.type == TransitType::SUBWAY) ? "시간표 조회 중..." : "Fetching arrivals...";
    pendingOfflineFallback = false;
  }
  xSemaphoreGive(busMutex);
  showingOffline = false;

  lastAutoRefreshMs = millis();
  if (wifiMgrIsConnected()) {
    if (st.type == TransitType::SUBWAY) {
      enqueueSubwayArrivals(st.arsId, st.upDown[0] ? st.upDown : "U");
    } else {
      enqueueBusFetch(st.arsId);
    }
  }
  gScreen = AppScreen::BUS_ARRIVAL;
  gScreenDirty = true;
}

// Existing Bus Registration UI (unchanged flow!)
static void openAddBusStopFlow() {
  if ((int)gConfig.busStops.size() >= MAX_BUS_STOPS) return;
  deleteMode = false;
  subMode = StopsSubMode::GRID;
  gTextInput.open("Add Bus Stop: ARS-ID (5 digits)", "", false, [](const std::string& rawId) {
    std::string id = cleanArsId(rawId);
    if (id.size() < 4) return;

    int existing = findSavedBusStopByArs(id);
    if (existing >= 0) {
      openRegisteredStop(existing);
      return;
    }
    if ((int)gConfig.busStops.size() >= MAX_BUS_STOPS) return;

    gTextInput.open(("Label for #" + id + " (blank=Auto)").c_str(), "", false, [id](const std::string& label) {
      if ((int)gConfig.busStops.size() >= MAX_BUS_STOPS) return;
      SavedBusStop bs;
      bs.type = TransitType::BUS;
      strncpy(bs.arsId, id.c_str(), sizeof(bs.arsId) - 1);
      if (!label.empty()) {
        strncpy(bs.name, label.c_str(), sizeof(bs.name) - 1);
      }
      gConfig.busStops.push_back(bs);
      storageSaveConfig(gConfig);
      int newIdx = (int)gConfig.busStops.size() - 1;
      stopSel = newIdx;
      openRegisteredStop(newIdx);
    });
  });
}

// Step 1 of 3: Subway Station Keyword Search
static void openSubwaySearchInput() {
  if ((int)gConfig.busStops.size() >= MAX_BUS_STOPS) return;
  deleteMode = false;
  gTextInput.open("지하철역 검색 (예: 강남)", subwaySearchQuery, false, [](const std::string& kw) {
    if (kw.empty()) {
      subMode = StopsSubMode::GRID;
      gScreenDirty = true;
      return;
    }
    subwaySearchQuery = kw;
    xSemaphoreTake(busMutex, portMAX_DELAY);
    subwaySearchResults.clear();
    subwaySearchStatus = "TAGO 역 검색 중...";
    subwaySearchSel = 0;
    xSemaphoreGive(busMutex);
    subMode = StopsSubMode::SUBWAY_SEARCH;
    enqueueSubwaySearch(kw);
    gScreenDirty = true;
  }, []() {
    if (subwaySearchResults.empty()) subMode = StopsSubMode::GRID;
    gScreenDirty = true;
  });
}

// Step 2 of 3: Probe Up/Down Direction Destinations
static void enterSubwayDirPicker(const SubwayStationCand& cand) {
  pickedSubway = cand;
  dirPickSel = 0;
  xSemaphoreTake(busMutex, portMAX_DELAY);
  probeDirU = "방면 조회 중...";
  probeDirD = "방면 조회 중...";
  probeCountU = 0;
  probeCountD = 0;
  probeStatus = "상행/하행 방면 정보 조회 중...";
  xSemaphoreGive(busMutex);
  subMode = StopsSubMode::SUBWAY_DIR;
  enqueueSubwayProbeDirs(cand.stationId);
  gScreenDirty = true;
}

// Step 3 of 3: Register Selected Station + Direction & Open Arrivals
static void registerSubwayDirection(bool isDown) {
  if ((int)gConfig.busStops.size() >= MAX_BUS_STOPS) return;
  const char* udCode = isDown ? "D" : "U";

  int existing = findSavedSubwayStop(pickedSubway.stationId, udCode);
  if (existing >= 0) {
    openRegisteredStop(existing);
    return;
  }

  std::string dirTxt;
  xSemaphoreTake(busMutex, portMAX_DELAY);
  dirTxt = isDown ? probeDirD : probeDirU;
  xSemaphoreGive(busMutex);
  if (dirTxt == "방면 조회 중..." || dirTxt.empty()) {
    dirTxt = isDown ? "하행 / 외선 방면" : "상행 / 내선 방면";
  }

  SavedBusStop st;
  st.type = TransitType::SUBWAY;
  strncpy(st.arsId, pickedSubway.stationId.c_str(), sizeof(st.arsId) - 1);
  strncpy(st.name, pickedSubway.stationName.c_str(), sizeof(st.name) - 1);
  strncpy(st.lineName, pickedSubway.routeName.c_str(), sizeof(st.lineName) - 1);
  strncpy(st.upDown, udCode, sizeof(st.upDown) - 1);
  strncpy(st.dirName, dirTxt.c_str(), sizeof(st.dirName) - 1);

  gConfig.busStops.push_back(st);
  storageSaveConfig(gConfig);
  int newIdx = (int)gConfig.busStops.size() - 1;
  stopSel = newIdx;
  subMode = StopsSubMode::GRID;
  openRegisteredStop(newIdx);
}

// Entry point for "+" / "Add" -> Choose Bus or Subway
static void openAddTransitPicker() {
  if ((int)gConfig.busStops.size() >= MAX_BUS_STOPS) return;
  deleteMode = false;
  typePickSel = 0;
  subMode = StopsSubMode::PICK_TYPE;
  gScreenDirty = true;
}

static void openRenameStopFlow(int idx) {
  if (idx < 0 || idx >= (int)gConfig.busStops.size()) return;
  SavedBusStop cur = gConfig.busStops[idx];
  std::string title = (cur.type == TransitType::SUBWAY)
                          ? ("지하철 표시 이름 (" + std::string(cur.name) + ")")
                          : (std::string("Label for #") + cur.arsId);
  gTextInput.open(title.c_str(), cur.name, false, [idx](const std::string& label) {
    if (idx < 0 || idx >= (int)gConfig.busStops.size()) return;
    strncpy(gConfig.busStops[idx].name, label.c_str(), sizeof(gConfig.busStops[idx].name) - 1);
    gConfig.busStops[idx].name[sizeof(gConfig.busStops[idx].name) - 1] = '\0';
    storageSaveConfig(gConfig);
    xSemaphoreTake(busMutex, portMAX_DELAY);
    if (activeStopIdx == idx) {
      activeStopName = label.empty() ? activeArsId : label;
    }
    xSemaphoreGive(busMutex);
    gScreenDirty = true;
  });
}

static void deleteStopAtIndex(int idx) {
  if (idx < 0 || idx >= (int)gConfig.busStops.size()) return;
  gConfig.busStops.erase(gConfig.busStops.begin() + idx);
  if (activeStopIdx == idx) activeStopIdx = -1;
  else if (activeStopIdx > idx) activeStopIdx--;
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
  busReqQueue = xQueueCreate(8, sizeof(BusReq));
  if (!gConfig.busStops.empty()) {
    const auto& st = gConfig.busStops[0];
    activeStopIdx = 0;
    activeType = st.type;
    activeArsId = st.arsId;
    activeStopName = st.name[0] ? st.name : st.arsId;
    activeLineName = st.lineName;
    activeUpDown = st.upDown;
    activeDirName = st.dirName;
  }
  xTaskCreatePinnedToCoreWithCaps(
      busNetTask, "bus_net", 24576, nullptr, 2, &busTaskHandle, 0,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void busOnEnter() {
  if (gScreen == AppScreen::BUS_ARRIVAL && !activeArsId.empty() && !busBusy) {
    if (arrivals.empty() || millis() - lastAutoRefreshMs > 25000) {
      enqueueActiveRefresh();
    }
  }
}

static bool isBgChecked(const std::string& key) {
  for (const auto& k : bgCheckedKeys) {
    if (k == key) return true;
  }
  return false;
}

static void runOfflineFallbackForActive() {
  xSemaphoreTake(busMutex, portMAX_DELAY);
  TransitType t = activeType;
  std::string id = activeArsId;
  std::string ud = activeUpDown.empty() ? "U" : activeUpDown;
  xSemaphoreGive(busMutex);

  bool ok = (t == TransitType::SUBWAY)
                ? loadSubwayOfflineArrivals(id, ud)
                : loadBusOfflineArrivals(id);
  if (!ok) {
    showingOffline = true;
    lastOfflineTickMs = millis();
    setBusStatus(wifiMgrIsConnected() ? "네트워크 오류 (캐시 없음)" : "오프라인 (Wi-Fi 연결 후 캐시 필요)");
  } else {
    gScreenDirty = true;
  }
}

void busLoop(bool spiBusy) {
  // 1) SPI-safe main-loop SD operations (only run when E-Ink is NOT using SPI2!)
  if (!spiBusy) {
    // 1a) Persist auto-discovered official Korean bus stop name (stNm)
    bool doSaveName = false;
    std::string arsToFill, nameToFill;
    // 1b) Pop 1 queued SD transit cache write
    bool doCacheWrite = false;
    PendingCacheWrite cw;
    // 1c) Check if offline SD fallback was requested
    bool doOffline = false;

    if (busMutex && xSemaphoreTake(busMutex, 0) == pdTRUE) {
      if (pendingAutoNameSave) {
        pendingAutoNameSave = false;
        arsToFill = pendingAutoNameArs;
        nameToFill = pendingAutoNameVal;
        doSaveName = true;
      }
      if (!pendingCacheWrites.empty()) {
        cw = std::move(pendingCacheWrites.front());
        pendingCacheWrites.erase(pendingCacheWrites.begin());
        doCacheWrite = true;
      }
      if (pendingOfflineFallback) {
        pendingOfflineFallback = false;
        doOffline = true;
      }
      xSemaphoreGive(busMutex);
    }

    if (doSaveName && !arsToFill.empty() && !nameToFill.empty()) {
      int idx = findSavedBusStopByArs(arsToFill);
      if (idx >= 0 && gConfig.busStops[idx].name[0] == '\0') {
        strncpy(gConfig.busStops[idx].name, nameToFill.c_str(), sizeof(gConfig.busStops[idx].name) - 1);
        gConfig.busStops[idx].name[sizeof(gConfig.busStops[idx].name) - 1] = '\0';
        storageSaveConfig(gConfig);
        if (gScreen == AppScreen::BUS_STOPS) gScreenDirty = true;
      }
    }

    if (doCacheWrite && !cw.path.empty() && !cw.json.empty()) {
      bool ok = storageWriteCacheFile(cw.path.c_str(), cw.json.c_str(), cw.json.size());
      Serial.printf("[TRANSIT_CACHE] Saved %s (%uB, ok=%d)\n",
                    cw.path.c_str(), (unsigned)cw.json.size(), ok ? 1 : 0);
    }

    if (doOffline) {
      runOfflineFallbackForActive();
    }

    // 1d) Quiet background SD cache sync when Wi-Fi is connected (1 stop every 4s after 12s boot)
    const unsigned long now = millis();
    if (wifiMgrIsConnected() && !busBusy && now > 12000 &&
        (lastBgSyncMs == 0 || (now - lastBgSyncMs) >= 4000) &&
        !gConfig.busStops.empty()) {
      lastBgSyncMs = now;
      for (const auto& st : gConfig.busStops) {
        if (!st.arsId[0]) continue;
        if (st.type == TransitType::BUS) {
          std::string key = std::string("B:") + st.arsId;
          if (isBgChecked(key)) continue;
          bgCheckedKeys.push_back(key);
          std::string path = busCachePath(st.arsId);
          if (!isCacheFresh(path, 24L * 3600L)) {
            enqueueBgCacheBus(st.arsId);
            break;
          }
        } else if (gConfig.busApiKey[0]) {
          static const char* DAY_CODES[3] = { "01", "02", "03" };
          std::string ud = st.upDown[0] ? st.upDown : "U";
          bool enqueued = false;
          for (int d = 0; d < 3; d++) {
            std::string key = std::string("S:") + st.arsId + ":" + ud + ":" + DAY_CODES[d];
            if (isBgChecked(key)) continue;
            bgCheckedKeys.push_back(key);
            std::string path = subwayCachePath(st.arsId, ud, DAY_CODES[d]);
            if (!isCacheFresh(path, 7L * 24L * 3600L)) {
              enqueueBgCacheSubway(st.arsId, ud.c_str(), DAY_CODES[d]);
              enqueued = true;
              break;
            }
          }
          if (enqueued) break;
        }
      }
    }
  }

  if (gScreen != AppScreen::BUS_ARRIVAL) return;

  // 2) If currently displaying offline data and Wi-Fi comes back online -> upgrade to live data!
  if (showingOffline && wifiMgrIsConnected() && !busBusy && !activeArsId.empty()) {
    showingOffline = false;
    lastAutoRefreshMs = millis();
    enqueueActiveRefresh();
    return;
  }

  // 3) Offline periodic countdown recalculation from RTC every 30s
  if (showingOffline && !wifiMgrIsConnected() && !spiBusy &&
      (millis() - lastOfflineTickMs >= 30000)) {
    lastOfflineTickMs = millis();
    runOfflineFallbackForActive();
    return;
  }

  // 4) Online live auto-refresh every 45s
  if (!busBusy && !activeArsId.empty() && wifiMgrIsConnected() &&
      (millis() - lastAutoRefreshMs >= 45000)) {
    lastAutoRefreshMs = millis();
    enqueueActiveRefresh();
  }
}

const char* busStatusShort() {
  size_t n = gConfig.busStops.size();
  if (n == 0) return "Bus / Subway";
  int nBus = 0, nSub = 0;
  for (const auto& s : gConfig.busStops) {
    if (s.type == TransitType::SUBWAY) nSub++;
    else nBus++;
  }
  if (nSub > 0 && nBus > 0) {
    snprintf(busShortBuf, sizeof(busShortBuf), "%dB %dS / %d", nBus, nSub, MAX_BUS_STOPS);
  } else if (nSub > 0) {
    snprintf(busShortBuf, sizeof(busShortBuf), "%d subway / %d", nSub, MAX_BUS_STOPS);
  } else {
    snprintf(busShortBuf, sizeof(busShortBuf), "%d bus / %d", nBus, MAX_BUS_STOPS);
  }
  return busShortBuf;
}

void busSetApiKey(const char* key) {
  if (!key) return;
  strncpy(gConfig.busApiKey, key, sizeof(gConfig.busApiKey) - 1);
  gConfig.busApiKey[sizeof(gConfig.busApiKey) - 1] = '\0';
  storageSaveConfig(gConfig);
  Serial.println("[TRANSIT] API key saved to config.json");
}

void busTestSubwaySearch(const char* kw) {
  if (!kw || !kw[0]) return;
  subwaySearchQuery = kw;
  enqueueSubwaySearch(kw);
  Serial.printf("[CMD] SUBWAY_TEST '%s' queued\n", kw);
}

void busDumpDebug() {
  xSemaphoreTake(busMutex, portMAX_DELAY);
  Serial.printf("[TRANSIT_DBG] saved=%u type=%s offline=%d status='%s' id='%s' name='%s' rows=%u keyLen=%u\n",
                (unsigned)gConfig.busStops.size(),
                activeType == TransitType::SUBWAY ? "SUB" : "BUS",
                showingOffline ? 1 : 0,
                busStatus.c_str(), activeArsId.c_str(), activeStopName.c_str(),
                (unsigned)arrivals.size(), (unsigned)strlen(gConfig.busApiKey));
  for (size_t i = 0; i < gConfig.busStops.size(); i++) {
    const auto& s = gConfig.busStops[i];
    std::string cp = (s.type == TransitType::SUBWAY)
                         ? subwayCachePath(s.arsId, s.upDown[0] ? s.upDown : "U", todayDailyTypeCode())
                         : busCachePath(s.arsId);
    Serial.printf("[STOP %u] [%s] id=%s name='%s' cache=%d\n",
                  (unsigned)i + 1, s.type == TransitType::SUBWAY ? "SUB" : "BUS",
                  s.arsId, s.name, storageCacheExists(cp.c_str()) ? 1 : 0);
  }
  for (size_t i = 0; i < arrivals.size() && i < 5; i++) {
    const auto& a = arrivals[i];
    Serial.printf("[ROW %u] [%s] %s | %s (%s)\n",
                  (unsigned)i, a.route.c_str(), a.msg1.c_str(), a.msg2.c_str(), a.direction.c_str());
  }
  xSemaphoreGive(busMutex);
}

// ===========================================================================
// TRANSIT MAIN SCREEN (Grid + Type Picker + Subway Search + Subway Direction)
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

static void drawCenteredMixed(GfxRenderer& r, int x, int y, int w, const char* text,
                              bool color, int scale = 1) {
  if (!text || !text[0]) return;
  int px = measureUtf8MonoPx(text) * scale;
  int tx = x + (w - px) / 2;
  if (tx < x + 6) tx = x + 6;
  drawUtf8MonoScaled(r, tx, y, text, w - 12, color, scale);
}

static void drawTwoCardMetrics(GfxRenderer& r, int topY, int& x0, int& y0,
                               int& x1, int& y1, int& cw, int& ch) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const int pad = 16;
  const int gap = 16;
  const int availW = sw - pad * 2;
  const int availH = sh - topY - BOTTOM_BAR_H - 16;
  if (sw > sh) {
    cw = (availW - gap) / 2;
    ch = availH;
    x0 = pad;
    y0 = topY;
    x1 = pad + cw + gap;
    y1 = topY;
  } else {
    cw = availW;
    ch = (availH - gap) / 2;
    x0 = pad;
    y0 = topY;
    x1 = pad;
    y1 = topY + ch + gap;
  }
}

static void drawPickTypeView(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);
  uiDrawStatusBar(r, gpio, koreanFontLoaded() ? "대중교통 추가" : "Add Transit");

  const int hdrY = STATUS_BAR_H + 14;
  drawCenteredMixed(r, 10, hdrY, sw - 20,
                    koreanFontLoaded() ? "등록할 교통수단을 선택하세요" : "Select transit type to add",
                    tc, 1);

  int x0, y0, x1, y1, cw, ch;
  drawTwoCardMetrics(r, hdrY + 34, x0, y0, x1, y1, cw, ch);

  auto drawChoiceCard = [&](int x, int y, int w, int h, bool sel,
                            const char* title, const char* sub1, const char* sub2) {
    if (sel) {
      uiFillRect(r, x, y, w, h, tc);
    } else {
      r.drawRect(x, y, w, h, tc);
      r.drawRect(x + 1, y + 1, w - 2, h - 2, tc);
    }
    bool fg = sel ? !tc : tc;
    int tScale = (koreanFontLoaded() && w >= 200 && h >= 140) ? 2 : 1;
    int th = 16 * tScale;
    int totalH = th + 16 + 16 + 10 + 16;
    int cy = y + (h - totalH) / 2;
    if (cy < y + 12) cy = y + 12;
    drawCenteredMixed(r, x, cy, w, title, fg, tScale);
    drawCenteredMixed(r, x, cy + th + 16, w, sub1, fg, 1);
    drawCenteredMixed(r, x, cy + th + 42, w, sub2, fg, 1);
  };

  drawChoiceCard(x0, y0, cw, ch, typePickSel == 0,
                 koreanFontLoaded() ? "버스 (Bus)" : "Bus Stop",
                 koreanFontLoaded() ? "정류장 ARS-ID (5자리)" : "Enter 5-digit ARS-ID",
                 koreanFontLoaded() ? "실시간 버스 도착정보" : "Live Seoul Bus Arrivals");

  drawChoiceCard(x1, y1, cw, ch, typePickSel == 1,
                 koreanFontLoaded() ? "지하철 (Subway)" : "Subway Station",
                 koreanFontLoaded() ? "역 검색 -> 방면 선택 -> 등록" : "Search -> Direction -> Save",
                 koreanFontLoaded() ? "TAGO 도시철도 시간표 도착" : "TAGO Subway Schedule");

  uiDrawBottomBar(r, "Bus", "Subway", "Cancel", "Home");
}

static void drawSubwaySearchView(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);
  uiDrawStatusBar(r, gpio, koreanFontLoaded() ? "1/3 지하철역 검색" : "1/3 Subway Search");

  std::vector<SubwayStationCand> listSnap;
  std::string stSnap;
  xSemaphoreTake(busMutex, portMAX_DELAY);
  listSnap = subwaySearchResults;
  stSnap = subwaySearchStatus;
  xSemaphoreGive(busMutex);

  // Top query bar (tap to re-search)
  const int qY = STATUS_BAR_H + 6;
  const int qH = 42;
  r.drawRect(8, qY, sw - 16, qH, tc);
  r.drawRect(9, qY + 1, sw - 18, qH - 2, tc);
  std::string qLabel = (koreanFontLoaded() ? "검색어: " : "Query: ") + subwaySearchQuery;
  drawUtf8Mono(r, 16, qY + 13, qLabel.c_str(), sw - 120, tc);
  uiButton(r, sw - 96, qY + 6, 82, qH - 12, "Search", false);

  // Status line
  const int stY = qY + qH + 6;
  drawUtf8Mono(r, 12, stY, busBusy ? "TAGO 역 목록 검색 중..." : stSnap.c_str(), sw - 24, tc);
  uiLine(r, 8, stY + 22, sw - 8, stY + 22, tc);

  const int listTop = stY + 28;
  const int rowH = 48;
  int maxVis = (sh - listTop - BOTTOM_BAR_H - 4) / rowH;
  if (maxVis < 1) maxVis = 1;

  if (listSnap.empty()) {
    if (!busBusy) {
      drawUtf8Mono(r, 16, listTop + 18,
                   koreanFontLoaded() ? "하단 'Search'를 눌러 다시 검색하세요."
                                      : "Tap 'Search' below to try another keyword.",
                   sw - 32, tc);
    }
  } else {
    if (subwaySearchSel >= (int)listSnap.size()) subwaySearchSel = (int)listSnap.size() - 1;
    if (subwaySearchSel < 0) subwaySearchSel = 0;
    int startIdx = (subwaySearchSel >= maxVis) ? (subwaySearchSel - maxVis + 1) : 0;

    for (int i = 0; i < maxVis && (startIdx + i) < (int)listSnap.size(); i++) {
      int idx = startIdx + i;
      const auto& c = listSnap[idx];
      int y = listTop + i * rowH;
      bool sel = (idx == subwaySearchSel);

      if (sel) uiFillRect(r, 8, y, sw - 16, rowH - 4, tc);
      else r.drawRect(8, y, sw - 16, rowH - 4, tc);

      bool fg = sel ? !tc : tc;
      std::string line1 = c.stationName;
      if (!c.routeName.empty()) line1 += "  [" + c.routeName + "]";
      drawUtf8Mono(r, 16, y + 6, line1.c_str(), sw - 32, fg);
      uiText(r, FONT_SMALL, 16, y + 26, c.stationId.c_str(), sw - 32, fg);
    }
  }

  uiDrawBottomBar(r, "Search", "Up", "Down", "Back");
}

static void drawSubwayDirView(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);
  uiDrawStatusBar(r, gpio, koreanFontLoaded() ? "2/3 방면 선택" : "2/3 Direction");

  std::string dirU, dirD, stSnap;
  int cntU = 0, cntD = 0;
  xSemaphoreTake(busMutex, portMAX_DELAY);
  dirU = probeDirU;
  dirD = probeDirD;
  cntU = probeCountU;
  cntD = probeCountD;
  stSnap = probeStatus;
  xSemaphoreGive(busMutex);

  // Selected station header card
  const int cardY = STATUS_BAR_H + 6;
  const int cardH = 54;
  uiFillRect(r, 8, cardY, sw - 16, cardH, tc);
  std::string title = pickedSubway.stationName;
  if (!pickedSubway.routeName.empty()) title += " (" + pickedSubway.routeName + ")";
  drawUtf8Mono(r, 16, cardY + 8, title.c_str(), sw - 32, !tc);
  drawUtf8Mono(r, 16, cardY + 30, busBusy ? "상행/하행 시간표 방면 조회 중..." : stSnap.c_str(), sw - 32, !tc);

  int x0, y0, x1, y1, cw, ch;
  drawTwoCardMetrics(r, cardY + cardH + 14, x0, y0, x1, y1, cw, ch);

  auto drawDirCard = [&](int x, int y, int w, int h, bool sel,
                         const char* titleText, const char* codeTag,
                         const std::string& destText, int cnt) {
    if (sel) {
      uiFillRect(r, x, y, w, h, tc);
    } else {
      r.drawRect(x, y, w, h, tc);
      r.drawRect(x + 1, y + 1, w - 2, h - 2, tc);
    }
    bool fg = sel ? !tc : tc;
    int tScale = (koreanFontLoaded() && w >= 200 && h >= 140) ? 2 : 1;
    int th = 16 * tScale;
    int cy = y + (h - (th + 14 + 16 + 10 + 16)) / 2;
    if (cy < y + 12) cy = y + 12;
    drawCenteredMixed(r, x, cy, w, titleText, fg, tScale);
    drawCenteredMixed(r, x, cy + th + 14, w, destText.c_str(), fg, 1);
    char meta[40];
    if (cnt > 0) snprintf(meta, sizeof(meta), "%s | %d편 시간표 확인", codeTag, cnt);
    else snprintf(meta, sizeof(meta), "%s | 탭하여 등록", codeTag);
    drawCenteredMixed(r, x, cy + th + 40, w, meta, fg, 1);
  };

  drawDirCard(x0, y0, cw, ch, dirPickSel == 0,
              koreanFontLoaded() ? "상행 / 내선" : "Upbound (U)",
              "Code U", dirU, cntU);
  drawDirCard(x1, y1, cw, ch, dirPickSel == 1,
              koreanFontLoaded() ? "하행 / 외선" : "Downbound (D)",
              "Code D", dirD, cntD);

  uiDrawBottomBar(r, "Up (U)", "Down (D)", "Back", "Cancel");
}

void drawBusStopsScreen(GfxRenderer& r, HalGPIO& gpio) {
  if (subMode == StopsSubMode::PICK_TYPE) { drawPickTypeView(r, gpio); return; }
  if (subMode == StopsSubMode::SUBWAY_SEARCH) { drawSubwaySearchView(r, gpio); return; }
  if (subMode == StopsSubMode::SUBWAY_DIR) { drawSubwayDirView(r, gpio); return; }

  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;
  const int cnt = (int)gConfig.busStops.size();

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);

  char hdr[48];
  snprintf(hdr, sizeof(hdr), "%s (%d/%d)",
           koreanFontLoaded() ? "대중교통" : "Transit", cnt, MAX_BUS_STOPS);
  uiDrawStatusBar(r, gpio, hdr);

  if (deleteMode) {
    uiFillRect(r, 8, STATUS_BAR_H + 4, sw - 16, 22, tc);
    uiText(r, FONT_SMALL, 16, STATUS_BAR_H + 8,
           "DELETE MODE: Tap any tile to remove it", sw - 32, !tc, EpdFontFamily::BOLD);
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
      const SavedBusStop& st = gConfig.busStops[i];
      bool isSub = (st.type == TransitType::SUBWAY);
      bool sel = (i == stopSel);
      bool invert = sel && !deleteMode;

      if (invert) {
        uiFillRect(r, x, y, w, h, tc);
      } else {
        r.drawRect(x, y, w, h, tc);
        r.drawRect(x + 1, y + 1, w - 2, h - 2, tc);
        if (deleteMode) r.drawRect(x + 2, y + 2, w - 4, h - 4, tc);
      }

      // Top corner badge ([BUS] / [SUB] + slot #)
      char badge[20];
      if (deleteMode) snprintf(badge, sizeof(badge), "X #%d", i + 1);
      else snprintf(badge, sizeof(badge), "%s %d", isSub ? "[SUB]" : "[BUS]", i + 1);
      uiText(r, FONT_SMALL, x + 8, y + 6, badge, w - 16, invert ? !tc : tc, EpdFontFamily::BOLD);

      // Centered title + subtitle
      const char* dispTitle = st.name[0] ? st.name : st.arsId;
      std::string subLine;
      if (isSub) {
        const char* udTag = (strcmp(st.upDown, "D") == 0) ? "하행" : "상행";
        if (st.lineName[0]) {
          subLine = std::string(st.lineName) + " " + udTag;
        } else if (st.dirName[0]) {
          subLine = st.dirName;
        } else {
          subLine = udTag;
        }
      } else {
        subLine = std::string("ARS ") + st.arsId;
      }

      int titleH = 18;
      int subH = isSub ? 16 : r.getTextHeight(FONT_SMALL);
      int gap = 8;
      int blockY = y + (h - (titleH + gap + subH)) / 2 + 5;

      drawCenteredMixed(r, x, blockY, w, dispTitle, invert ? !tc : tc, 1);
      if (isSub) {
        drawCenteredMixed(r, x, blockY + titleH + gap, w, subLine.c_str(), invert ? !tc : tc, 1);
      } else {
        int swSub = r.getTextWidth(FONT_SMALL, subLine.c_str());
        int sx = x + (w - swSub) / 2;
        if (sx < x + 6) sx = x + 6;
        uiText(r, FONT_SMALL, sx, blockY + titleH + gap, subLine.c_str(), w - 12, invert ? !tc : tc);
      }

    } else if (i == cnt && cnt < MAX_BUS_STOPS) {
      bool sel = (i == stopSel);
      if (sel) uiFillRect(r, x, y, w, h, tc);
      else r.drawRect(x, y, w, h, tc);

      const char* plusTitle = koreanFontLoaded() ? "+ 추가" : "+ Add";
      const char* plusSub = "Bus / Subway";
      int th1 = 16;
      int th2 = r.getTextHeight(FONT_SMALL);
      int by = y + (h - (th1 + 8 + th2)) / 2;
      drawCenteredMixed(r, x, by, w, plusTitle, sel ? !tc : tc, 1);
      int tw2 = r.getTextWidth(FONT_SMALL, plusSub);
      uiText(r, FONT_SMALL, x + (w - tw2) / 2, by + th1 + 8, plusSub, w - 10, sel ? !tc : tc);

    } else {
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
  if (subMode == StopsSubMode::SUBWAY_SEARCH) {
    xSemaphoreTake(busMutex, portMAX_DELAY);
    int n = (int)subwaySearchResults.size();
    xSemaphoreGive(busMutex);
    if (n > 0) {
      if (up) subwaySearchSel = std::min(n - 1, subwaySearchSel + 3);
      else subwaySearchSel = std::max(0, subwaySearchSel - 3);
      gScreenDirty = true;
    }
  }
}

void handleBusStopsTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);

  // ---- Sub-view: Pick Bus vs Subway ----
  if (subMode == StopsSubMode::PICK_TYPE) {
    if (bar >= 0) {
      if (bar == 0) openAddBusStopFlow();
      else if (bar == 1) openSubwaySearchInput();
      else if (bar == 2) { subMode = StopsSubMode::GRID; gScreenDirty = true; }
      else if (bar == 3) { subMode = StopsSubMode::GRID; gScreen = AppScreen::HOME; gScreenDirty = true; }
      return;
    }
    int x0, y0, x1, y1, cw, ch;
    drawTwoCardMetrics(r, STATUS_BAR_H + 48, x0, y0, x1, y1, cw, ch);
    if (x >= x0 && x <= x0 + cw && y >= y0 && y <= y0 + ch) {
      typePickSel = 0;
      openAddBusStopFlow();
    } else if (x >= x1 && x <= x1 + cw && y >= y1 && y <= y1 + ch) {
      typePickSel = 1;
      openSubwaySearchInput();
    }
    return;
  }

  // ---- Sub-view: Step 1/3 Subway Station Search Results ----
  if (subMode == StopsSubMode::SUBWAY_SEARCH) {
    if (bar >= 0) {
      if (bar == 0) {
        openSubwaySearchInput();
      } else if (bar == 1) {
        if (subwaySearchSel > 0) { subwaySearchSel--; gScreenDirty = true; }
      } else if (bar == 2) {
        xSemaphoreTake(busMutex, portMAX_DELAY);
        int n = (int)subwaySearchResults.size();
        xSemaphoreGive(busMutex);
        if (subwaySearchSel + 1 < n) { subwaySearchSel++; gScreenDirty = true; }
      } else if (bar == 3) {
        subMode = StopsSubMode::PICK_TYPE;
        gScreenDirty = true;
      }
      return;
    }

    const int qY = STATUS_BAR_H + 6;
    const int qH = 42;
    if (y >= qY && y <= qY + qH) {
      openSubwaySearchInput();
      return;
    }

    const int listTop = qY + qH + 34;
    const int rowH = 48;
    int maxVis = (r.getScreenHeight() - listTop - BOTTOM_BAR_H - 4) / rowH;
    if (maxVis < 1) maxVis = 1;

    if (y >= listTop && y < r.getScreenHeight() - BOTTOM_BAR_H) {
      int row = (y - listTop) / rowH;
      if (row >= 0 && row < maxVis) {
        SubwayStationCand chosen;
        bool ok = false;
        xSemaphoreTake(busMutex, portMAX_DELAY);
        int n = (int)subwaySearchResults.size();
        int startIdx = (subwaySearchSel >= maxVis) ? (subwaySearchSel - maxVis + 1) : 0;
        int idx = startIdx + row;
        if (idx >= 0 && idx < n) {
          subwaySearchSel = idx;
          chosen = subwaySearchResults[idx];
          ok = true;
        }
        xSemaphoreGive(busMutex);
        if (ok) enterSubwayDirPicker(chosen);
      }
    }
    return;
  }

  // ---- Sub-view: Step 2/3 Subway Direction Picker ----
  if (subMode == StopsSubMode::SUBWAY_DIR) {
    if (bar >= 0) {
      if (bar == 0) registerSubwayDirection(false);
      else if (bar == 1) registerSubwayDirection(true);
      else if (bar == 2) { subMode = StopsSubMode::SUBWAY_SEARCH; gScreenDirty = true; }
      else if (bar == 3) { subMode = StopsSubMode::GRID; gScreenDirty = true; }
      return;
    }
    int x0, y0, x1, y1, cw, ch;
    drawTwoCardMetrics(r, STATUS_BAR_H + 74, x0, y0, x1, y1, cw, ch);
    if (x >= x0 && x <= x0 + cw && y >= y0 && y <= y0 + ch) {
      dirPickSel = 0;
      registerSubwayDirection(false);
    } else if (x >= x1 && x <= x1 + cw && y >= y1 && y <= y1 + ch) {
      dirPickSel = 1;
      registerSubwayDirection(true);
    }
    return;
  }

  // ---- Main Grid View ----
  const int cnt = (int)gConfig.busStops.size();
  if (bar >= 0) {
    if (bar == 0) {
      if (cnt < MAX_BUS_STOPS) openAddTransitPicker();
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
          if (deleteMode) deleteStopAtIndex(idx);
          else openRegisteredStop(idx);
        } else {
          if (cnt < MAX_BUS_STOPS) openAddTransitPicker();
        }
      }
    }
  }
}

void handleBusStopsKey(const KeyEvent& ev) {
  if (!ev.pressed) return;

  if (subMode == StopsSubMode::PICK_TYPE) {
    if (ev.hidCode == HID_KEY_ESCAPE) { subMode = StopsSubMode::GRID; gScreenDirty = true; }
    else if (ev.hidCode == HID_KEY_UP || ev.hidCode == HID_KEY_DOWN ||
             ev.hidCode == HID_KEY_LEFT || ev.hidCode == HID_KEY_RIGHT) {
      typePickSel = 1 - typePickSel;
      gScreenDirty = true;
    } else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
      if (typePickSel == 0) openAddBusStopFlow();
      else openSubwaySearchInput();
    }
    return;
  }

  if (subMode == StopsSubMode::SUBWAY_SEARCH) {
    if (ev.hidCode == HID_KEY_ESCAPE) { subMode = StopsSubMode::PICK_TYPE; gScreenDirty = true; return; }
    xSemaphoreTake(busMutex, portMAX_DELAY);
    int n = (int)subwaySearchResults.size();
    xSemaphoreGive(busMutex);
    if (ev.hidCode == HID_KEY_UP && n > 0) {
      subwaySearchSel = (subwaySearchSel + n - 1) % n;
      gScreenDirty = true;
    } else if (ev.hidCode == HID_KEY_DOWN && n > 0) {
      subwaySearchSel = (subwaySearchSel + 1) % n;
      gScreenDirty = true;
    } else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
      if (n == 0) {
        openSubwaySearchInput();
      } else {
        SubwayStationCand chosen;
        xSemaphoreTake(busMutex, portMAX_DELAY);
        if (subwaySearchSel >= 0 && subwaySearchSel < (int)subwaySearchResults.size()) {
          chosen = subwaySearchResults[subwaySearchSel];
        }
        xSemaphoreGive(busMutex);
        if (!chosen.stationId.empty()) enterSubwayDirPicker(chosen);
      }
    }
    return;
  }

  if (subMode == StopsSubMode::SUBWAY_DIR) {
    if (ev.hidCode == HID_KEY_ESCAPE) { subMode = StopsSubMode::SUBWAY_SEARCH; gScreenDirty = true; }
    else if (ev.hidCode == HID_KEY_UP || ev.hidCode == HID_KEY_DOWN ||
             ev.hidCode == HID_KEY_LEFT || ev.hidCode == HID_KEY_RIGHT) {
      dirPickSel = 1 - dirPickSel;
      gScreenDirty = true;
    } else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
      registerSubwayDirection(dirPickSel == 1);
    }
    return;
  }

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
      openAddTransitPicker();
    }
  } else if ((ev.ascii == 'a' || ev.ascii == 'A') && cnt < MAX_BUS_STOPS) {
    openAddTransitPicker();
  } else if ((ev.ascii == 'd' || ev.ascii == 'D') && cnt > 0) {
    deleteMode = !deleteMode;
    gScreenDirty = true;
  }
}

// ===========================================================================
// UNIFIED ARRIVAL SCREEN (Live Bus Arrivals + TAGO Subway Schedule Arrivals)
// ===========================================================================

void drawBusArrivalScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);

  TransitType typeSnap;
  std::string arsSnap, nameSnap, lineSnap, udSnap, dirSnap, updSnap, stSnap;
  std::vector<BusArrivalRow> rowsSnap;

  xSemaphoreTake(busMutex, portMAX_DELAY);
  typeSnap = activeType;
  arsSnap = activeArsId;
  nameSnap = activeStopName;
  lineSnap = activeLineName;
  udSnap = activeUpDown;
  dirSnap = activeDirName;
  updSnap = lastUpdateTime;
  stSnap = busStatus;
  rowsSnap = arrivals;
  xSemaphoreGive(busMutex);

  const bool isSub = (typeSnap == TransitType::SUBWAY);
  uiDrawStatusBar(r, gpio,
                  koreanFontLoaded()
                      ? (isSub ? "대중교통 · 지하철" : "대중교통 · 버스")
                      : (isSub ? "Transit - Subway" : "Transit - Bus"));

  // Header Banner (inverted black card, 54 px tall — tap to go back to Transit grid)
  const int cardY = STATUS_BAR_H + 4;
  const int cardH = 54;
  uiFillRect(r, 6, cardY, sw - 12, cardH, tc);

  std::string titleText = nameSnap.empty()
                              ? (arsSnap.empty() ? "No Stop Selected" : arsSnap)
                              : nameSnap;
  if (isSub && !lineSnap.empty()) {
    titleText += " (" + lineSnap + ")";
  }
  drawUtf8Mono(r, 14, cardY + 7, titleText.c_str(), sw - 110, !tc);

  if (isSub) {
    const char* udBadge = (udSnap == "D") ? "하행(D)" : "상행(U)";
    if (koreanFontLoaded()) {
      int bpx = measureUtf8MonoPx(udBadge);
      drawUtf8Mono(r, sw - 14 - bpx, cardY + 7, udBadge, 90, !tc);
    } else {
      uiRightText(r, FONT_SMALL, sw - 14, cardY + 8, udSnap == "D" ? "DOWN(D)" : "UP(U)", !tc, EpdFontFamily::BOLD, 84);
    }
  } else if (!arsSnap.empty()) {
    char idBadge[28];
    snprintf(idBadge, sizeof(idBadge), "#%s", arsSnap.c_str());
    uiRightText(r, FONT_SMALL, sw - 14, cardY + 8, idBadge, !tc, EpdFontFamily::BOLD, 84);
  }

  std::string metaLine;
  if (isSub) {
    if (!dirSnap.empty()) metaLine = dirSnap + " | ";
    metaLine += stSnap + " | Upd " + (updSnap.empty() ? "--:--" : updSnap);
    drawUtf8Mono(r, 14, cardY + 30, metaLine.c_str(), sw - 28, !tc);
  } else {
    char mBuf[96];
    snprintf(mBuf, sizeof(mBuf), "Saved Bus | %s | Upd %s",
             stSnap.c_str(), updSnap.empty() ? "--:--" : updSnap.c_str());
    uiText(r, FONT_SMALL, 14, cardY + 32, mBuf, sw - 28, !tc);
  }

  // Arrivals list
  const int listTop = cardY + cardH + 6;
  const int rowH = 54;
  int maxVis = (sh - listTop - BOTTOM_BAR_H - 4) / rowH;
  if (maxVis < 1) maxVis = 1;

  if (rowsSnap.empty()) {
    drawUtf8Mono(r, 16, listTop + 20,
                 busBusy ? (isSub ? "지하철 시간표 조회 중..." : "버스 도착정보 조회 중...")
                         : stSnap.c_str(),
                 sw - 32, tc);
    uiText(r, FONT_SMALL, 16, listTop + 48,
           "Tap 'Refresh' to retry or 'List' to pick another stop.",
           sw - 32, tc);
  } else {
    int maxScroll = ((int)rowsSnap.size() > maxVis) ? ((int)rowsSnap.size() - maxVis) : 0;
    if (arrivalScroll > maxScroll) arrivalScroll = maxScroll;
    if (arrivalScroll < 0) arrivalScroll = 0;

    for (int i = 0; i < maxVis && (arrivalScroll + i) < (int)rowsSnap.size(); i++) {
      const auto& row = rowsSnap[arrivalScroll + i];
      int y = listTop + i * rowH;

      r.drawRect(6, y, sw - 12, rowH - 4, tc);

      // Left Pill (Bus route number OR Subway departure HH:MM — inverted when arriving soon!)
      const int pillW = 98;
      const int pillH = rowH - 12;
      const int pillX = 12;
      const int pillY = y + 4;
      if (row.arrivingSoon) {
        uiFillRect(r, pillX, pillY, pillW, pillH, tc);
      } else {
        r.drawRect(pillX, pillY, pillW, pillH, tc);
      }
      int rpx = measureUtf8MonoPx(row.route.c_str());
      int rtx = pillX + (pillW - rpx) / 2;
      if (rtx < pillX + 4) rtx = pillX + 4;
      drawUtf8Mono(r, rtx, pillY + (pillH - 16) / 2, row.route.c_str(), pillW - 8,
                   row.arrivingSoon ? !tc : tc);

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

  uiDrawBottomBar(r, "Refresh", "List", "Rename", "Home");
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
      enqueueActiveRefresh();
    } else if (bar == 1) {
      subMode = StopsSubMode::GRID;
      gScreen = AppScreen::BUS_STOPS;
      gScreenDirty = true;
    } else if (bar == 2) {
      int idx = activeStopIdx;
      if (idx < 0 || idx >= (int)gConfig.busStops.size()) {
        idx = (activeType == TransitType::SUBWAY)
                  ? findSavedSubwayStop(activeArsId, activeUpDown)
                  : findSavedBusStopByArs(activeArsId);
      }
      if (idx >= 0) openRenameStopFlow(idx);
    } else if (bar == 3) {
      gScreen = AppScreen::HOME;
      gScreenDirty = true;
    }
    return;
  }

  // Tap stop header banner -> back to Transit grid
  if (y >= STATUS_BAR_H && y <= STATUS_BAR_H + 60) {
    subMode = StopsSubMode::GRID;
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
  if (ev.hidCode == HID_KEY_ESCAPE) {
    subMode = StopsSubMode::GRID;
    gScreen = AppScreen::BUS_STOPS;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_UP || ev.hidCode == HID_KEY_PGUP) {
    handleBusArrivalSwipe(false);
  } else if (ev.hidCode == HID_KEY_DOWN || ev.hidCode == HID_KEY_PGDN) {
    handleBusArrivalSwipe(true);
  } else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == 'r' || ev.ascii == 'R') {
    enqueueActiveRefresh();
  }
}
