#include "browser_app.h"
#include "ui_core.h"
#include "osk.h"
#include "korean_font.h"
#include "storage_mgr.h"
#include "tailscale_mgr.h"
#include "pepe_chat.h"

#include <Arduino.h>
#include <WiFi.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <net/if.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>
#include <cstring>
#include <string>
#include <vector>

static constexpr int URL_BAR_H = 34;
static constexpr size_t MAX_REMOTE_FRAME_BYTES = 48000;  // 800 * 480 / 8

enum class BrowserReqType : uint8_t {
  NAVIGATE = 0,
  FRAME,
  CLICK,
  SCROLL,
  TYPE_TEXT,
  PRESS_KEY,
  LITE_FETCH
};

struct BrowserReq {
  BrowserReqType type = BrowserReqType::FRAME;
  char str[256] = "";
  int x = 0;
  int y = 0;
  int dy = 0;
  int w = 480;
  int h = 640;
};

static SemaphoreHandle_t browserMutex = nullptr;
static QueueHandle_t browserReqQueue = nullptr;
static TaskHandle_t browserNetTaskHandle = nullptr;

static std::string currentUrl;
static std::string pageTitle = "Browser";
static std::string browserStatus = "Ready";
static volatile bool browserBusy = false;
static bool showBookmarks = false;
static bool showQrModal = false;
static int bookmarkSel = 0;
static int lastViewW = 480;
static int lastViewH = 640;

// Remote 1-bit frame buffer (stored in PSRAM, guarded by browserMutex)
static uint8_t* remoteFrame = nullptr;
static int remoteW = 0;
static int remoteH = 0;
static bool remoteFrameValid = false;

// BLE typing buffer for Remote mode
static std::string pendingTypeBuf;
static unsigned long lastTypeMs = 0;

struct LiteLink {
  std::string text;
  std::string href;
};
static std::vector<std::string> liteLines;
static std::vector<LiteLink> liteLinks;
static int liteScroll = 0;

static std::string jsonEscape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (char c : s) {
    if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else if ((uint8_t)c >= 0x20) out.push_back(c);
  }
  return out;
}

// Parse host from URL and wake Tailscale WireGuard tunnel (direct peer OR Exit Node).
// Rewrites MagicDNS hostname to resolved 100.x.y.z IP and returns wg interface name if via WG.
static std::string prepareUrlForTailscale(const std::string& url, std::string& outWgIf) {
  outWgIf.clear();
  size_t schemeEnd = url.find("://");
  if (schemeEnd == std::string::npos) return url;
  size_t hostStart = schemeEnd + 3;
  size_t hostEnd = url.find_first_of(":/", hostStart);
  std::string host = (hostEnd == std::string::npos)
                         ? url.substr(hostStart)
                         : url.substr(hostStart, hostEnd - hostStart);
  if (host.empty()) return url;

  std::string resolvedIp;
  uint32_t localVpnIp = 0;
  if (tailscaleEnsurePeer(host.c_str(), resolvedIp, localVpnIp, outWgIf, 10000) && !resolvedIp.empty()) {
    if (resolvedIp != host) {
      return url.substr(0, hostStart) + resolvedIp +
             (hostEnd == std::string::npos ? "" : url.substr(hostEnd));
    }
  }
  return url;
}

static void setBrowserStatus(const std::string& s) {
  if (browserMutex) xSemaphoreTake(browserMutex, portMAX_DELAY);
  browserStatus = s;
  if (browserMutex) xSemaphoreGive(browserMutex);
}

static bool companionPostWorker(const char* endpoint, const std::string& jsonBody) {
  if (WiFi.status() != WL_CONNECTED) {
    setBrowserStatus("No Wi-Fi");
    return false;
  }
  std::string wgIf;
  std::string url = prepareUrlForTailscale(std::string(gConfig.companionUrl) + endpoint, wgIf);

  struct ifreq ifr = {};
  esp_http_client_config_t cfg = {};
  cfg.url = url.c_str();
  cfg.method = HTTP_METHOD_POST;
  cfg.timeout_ms = 12000;
  cfg.crt_bundle_attach = esp_crt_bundle_attach;
  if (!wgIf.empty()) {
    strncpy(ifr.ifr_name, wgIf.c_str(), sizeof(ifr.ifr_name) - 1);
    cfg.if_name = &ifr;
  }

  esp_http_client_handle_t cli = esp_http_client_init(&cfg);
  if (!cli) {
    setBrowserStatus("Bridge init failed");
    return false;
  }
  esp_http_client_set_header(cli, "Content-Type", "application/json");
  esp_http_client_set_post_field(cli, jsonBody.c_str(), (int)jsonBody.size());

  esp_err_t err = esp_http_client_perform(cli);
  int status = esp_http_client_get_status_code(cli);
  esp_http_client_cleanup(cli);

  if (err != ESP_OK || status < 200 || status >= 400) {
    char buf[64];
    snprintf(buf, sizeof(buf), "Bridge err %d/%d (check Companion)", (int)err, status);
    setBrowserStatus(buf);
    return false;
  }
  return true;
}

struct FrameHdrCtx {
  std::string title;
  std::string url;
};

static esp_err_t frameEventHandler(esp_http_client_event_t* evt) {
  auto* ctx = (FrameHdrCtx*)evt->user_data;
  if (evt->event_id == HTTP_EVENT_ON_HEADER && ctx && evt->header_key && evt->header_value) {
    if (strcasecmp(evt->header_key, "X-Page-Title") == 0) ctx->title = evt->header_value;
    else if (strcasecmp(evt->header_key, "X-Page-URL") == 0) ctx->url = evt->header_value;
  }
  return ESP_OK;
}

static bool fetchRemoteFrameWorker(int w, int h) {
  if (WiFi.status() != WL_CONNECTED) {
    setBrowserStatus("No Wi-Fi");
    return false;
  }
  w = (w / 8) * 8;
  if (w < 200) w = 200;
  if (w > 800) w = 800;
  if (h < 200) h = 200;
  if (h > 800) h = 800;
  size_t need = (size_t)(w / 8) * (size_t)h;
  if (need > MAX_REMOTE_FRAME_BYTES) {
    // Clamp height so w*h/8 never overflows 48,000-byte E-Ink buffer
    h = (int)(MAX_REMOTE_FRAME_BYTES / (size_t)(w / 8));
    need = (size_t)(w / 8) * (size_t)h;
  }

  uint8_t* tmp = (uint8_t*)heap_caps_malloc(need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!tmp) {
    setBrowserStatus("Out of PSRAM");
    return false;
  }

  char rawUrl[256];
  snprintf(rawUrl, sizeof(rawUrl), "%s/frame?w=%d&h=%d&dither=1", gConfig.companionUrl, w, h);
  std::string wgIf;
  std::string url = prepareUrlForTailscale(rawUrl, wgIf);

  FrameHdrCtx hctx;
  struct ifreq ifr = {};
  esp_http_client_config_t cfg = {};
  cfg.url = url.c_str();
  cfg.method = HTTP_METHOD_GET;
  cfg.timeout_ms = 12000;
  cfg.event_handler = frameEventHandler;
  cfg.user_data = &hctx;
  cfg.crt_bundle_attach = esp_crt_bundle_attach;
  if (!wgIf.empty()) {
    strncpy(ifr.ifr_name, wgIf.c_str(), sizeof(ifr.ifr_name) - 1);
    cfg.if_name = &ifr;
  }

  esp_http_client_handle_t cli = esp_http_client_init(&cfg);
  if (!cli) {
    free(tmp);
    setBrowserStatus("Bridge init failed");
    return false;
  }

  esp_err_t err = esp_http_client_open(cli, 0);
  if (err != ESP_OK) {
    free(tmp);
    setBrowserStatus("Bridge connect failed (run companion/server.py)");
    esp_http_client_cleanup(cli);
    return false;
  }

  esp_http_client_fetch_headers(cli);
  int status = esp_http_client_get_status_code(cli);
  if (status != 200) {
    free(tmp);
    char buf[64];
    snprintf(buf, sizeof(buf), "Bridge HTTP %d (check companion/server.py)", status);
    setBrowserStatus(buf);
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    return false;
  }

  size_t got = 0;
  while (got < need) {
    int n = esp_http_client_read(cli, (char*)(tmp + got), (int)(need - got));
    if (n <= 0) break;
    got += (size_t)n;
  }
  esp_http_client_close(cli);
  esp_http_client_cleanup(cli);

  if (got >= need) {
    xSemaphoreTake(browserMutex, portMAX_DELAY);
    if (!remoteFrame) {
      remoteFrame = (uint8_t*)heap_caps_malloc(MAX_REMOTE_FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (remoteFrame) {
      memcpy(remoteFrame, tmp, need);
      remoteW = w;
      remoteH = h;
      remoteFrameValid = true;
    }
    if (!hctx.title.empty()) pageTitle = hctx.title;
    if (!hctx.url.empty()) currentUrl = hctx.url;
    browserStatus = "Remote OK";
    xSemaphoreGive(browserMutex);
    free(tmp);
    return true;
  }

  free(tmp);
  setBrowserStatus("Incomplete frame");
  return false;
}

static void parseLiteHtmlWorker(const std::string& html, int charsPerRow) {
  std::vector<std::string> lines;
  std::vector<LiteLink> links;
  bool inTag = false, inScript = false, inStyle = false, inTitle = false;
  std::string tagBuf, curLine, parsedTitle;

  auto flushLine = [&]() {
    while (!curLine.empty() && curLine.back() == ' ') curLine.pop_back();
    if (!curLine.empty()) {
      lines.push_back(curLine);
      curLine.clear();
    }
  };

  for (size_t i = 0; i < html.size() && lines.size() < 400; i++) {
    char c = html[i];
    if (c == '<') { inTag = true; tagBuf.clear(); continue; }
    if (inTag) {
      if (c == '>') {
        inTag = false;
        std::string low = tagBuf;
        for (char& ch : low) if (ch >= 'A' && ch <= 'Z') ch += 32;
        if (low.rfind("script", 0) == 0) inScript = true;
        else if (low.rfind("/script", 0) == 0) inScript = false;
        else if (low.rfind("style", 0) == 0) inStyle = true;
        else if (low.rfind("/style", 0) == 0) inStyle = false;
        else if (low.rfind("title", 0) == 0) inTitle = true;
        else if (low.rfind("/title", 0) == 0) inTitle = false;
        else if (low.rfind("br", 0) == 0 || low.rfind("p", 0) == 0 || low.rfind("/p", 0) == 0 ||
                 low.rfind("div", 0) == 0 || low.rfind("/div", 0) == 0 || low.rfind("li", 0) == 0 ||
                 low.rfind("h1", 0) == 0 || low.rfind("h2", 0) == 0 || low.rfind("h3", 0) == 0 ||
                 low.rfind("tr", 0) == 0) {
          flushLine();
        } else if (low.rfind("a ", 0) == 0 && links.size() < 9) {
          size_t hp = low.find("href=");
          if (hp != std::string::npos && hp + 6 < tagBuf.size()) {
            char q = tagBuf[hp + 5];
            size_t start = (q == '"' || q == '\'') ? hp + 6 : hp + 5;
            size_t end = tagBuf.find((q == '"' || q == '\'') ? q : ' ', start);
            if (end == std::string::npos) end = tagBuf.size();
            std::string href = tagBuf.substr(start, end - start);
            if (!href.empty() && href[0] != '#' && href.rfind("javascript:", 0) != 0) {
              LiteLink lk;
              lk.href = href;
              char idxTag[8];
              snprintf(idxTag, sizeof(idxTag), "[%d]", (int)links.size() + 1);
              lk.text = idxTag;
              links.push_back(lk);
              curLine += idxTag;
            }
          }
        }
      } else if (tagBuf.size() < 256) {
        tagBuf.push_back(c);
      }
      continue;
    }

    if (inScript || inStyle) continue;
    if (inTitle) {
      if (c >= 0x20 && parsedTitle.size() < 60) parsedTitle.push_back(c);
      continue;
    }
    if (c == '&') {
      size_t semi = html.find(';', i);
      if (semi != std::string::npos && semi - i <= 8) {
        std::string ent = html.substr(i + 1, semi - i - 1);
        if (ent == "amp") c = '&';
        else if (ent == "lt") c = '<';
        else if (ent == "gt") c = '>';
        else if (ent == "quot") c = '"';
        else c = ' ';
        i = semi;
      }
    }
    if (c == '\r' || c == '\n' || c == '\t') c = ' ';
    if (c == ' ' && (curLine.empty() || curLine.back() == ' ')) continue;
    curLine.push_back(c);
    if ((int)curLine.size() >= charsPerRow) flushLine();
  }
  flushLine();

  xSemaphoreTake(browserMutex, portMAX_DELAY);
  liteLines = std::move(lines);
  liteLinks = std::move(links);
  liteScroll = 0;
  if (!parsedTitle.empty()) pageTitle = parsedTitle;
  xSemaphoreGive(browserMutex);
}

struct LiteHdrCtx {
  std::string location;
  std::string cookies;
  bool isPepeAuth = false;
};

static esp_err_t liteEventHandler(esp_http_client_event_t* evt) {
  auto* ctx = (LiteHdrCtx*)evt->user_data;
  if (evt->event_id == HTTP_EVENT_ON_HEADER && ctx && evt->header_key && evt->header_value) {
    if (strcasecmp(evt->header_key, "Location") == 0) {
      ctx->location = evt->header_value;
    } else if (strcasecmp(evt->header_key, "Set-Cookie") == 0) {
      std::string sc = evt->header_value;
      size_t semi = sc.find(';');
      std::string kv = (semi == std::string::npos) ? sc : sc.substr(0, semi);
      if (!kv.empty()) {
        if (!ctx->cookies.empty()) ctx->cookies += "; ";
        ctx->cookies += kv;
        if (kv.rfind("pepe_m=", 0) == 0) ctx->isPepeAuth = true;
      }
    }
  }
  return ESP_OK;
}

static std::string resolveRedirectUrl(const std::string& curUrl, const std::string& loc) {
  if (loc.find("://") != std::string::npos) return loc;
  size_t schemeEnd = curUrl.find("://");
  if (schemeEnd == std::string::npos) return loc;
  size_t pathStart = curUrl.find('/', schemeEnd + 3);
  std::string origin = (pathStart == std::string::npos) ? curUrl : curUrl.substr(0, pathStart);
  if (!loc.empty() && loc[0] == '/') return origin + loc;
  return origin + "/" + loc;
}

static bool fetchLitePageWorker(const std::string& rawUrl, int viewW) {
  if (WiFi.status() != WL_CONNECTED) {
    setBrowserStatus("No Wi-Fi");
    return false;
  }

  std::string curUrl = rawUrl;
  std::string cookieJar;
  int status = 0;
  std::string raw;
  raw.reserve(16384);

  for (int hop = 0; hop < 6; hop++) {
    std::string wgIf;
    std::string url = prepareUrlForTailscale(curUrl, wgIf);

    LiteHdrCtx hctx;
    struct ifreq ifr = {};
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.method = HTTP_METHOD_GET;
    cfg.timeout_ms = 12000;
    cfg.event_handler = liteEventHandler;
    cfg.user_data = &hctx;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.disable_auto_redirect = true;
    if (!wgIf.empty()) {
      strncpy(ifr.ifr_name, wgIf.c_str(), sizeof(ifr.ifr_name) - 1);
      cfg.if_name = &ifr;
    }

    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) {
      setBrowserStatus("Invalid URL");
      return false;
    }
    if (!cookieJar.empty()) {
      esp_http_client_set_header(cli, "Cookie", cookieJar.c_str());
    }

    esp_err_t err = esp_http_client_open(cli, 0);
    if (err != ESP_OK) {
      char b[48];
      snprintf(b, sizeof(b), "Connect error %d", (int)err);
      Serial.printf("[BROWSER] Lite open(%s) err=%d\n", url.c_str(), (int)err);
      setBrowserStatus(b);
      esp_http_client_cleanup(cli);
      return false;
    }
    esp_http_client_fetch_headers(cli);
    status = esp_http_client_get_status_code(cli);

    if (!hctx.cookies.empty()) {
      if (!cookieJar.empty()) cookieJar += "; ";
      cookieJar += hctx.cookies;
    }

    // Auto-detect PePe AI Chat pairing URL and switch straight to native PePe AI Chat app!
    if (hctx.isPepeAuth) {
      esp_http_client_close(cli);
      esp_http_client_cleanup(cli);
      Serial.printf("[BROWSER] Detected PePe AI Chat pairing URL -> launching native PePe Chat!\n");
      pepeChatOpenWithUrl(rawUrl.c_str());
      return true;
    }

    if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308) &&
        !hctx.location.empty()) {
      esp_http_client_close(cli);
      esp_http_client_cleanup(cli);
      curUrl = resolveRedirectUrl(curUrl, hctx.location);
      Serial.printf("[BROWSER] Lite redirect %d -> %s\n", status, curUrl.c_str());
      continue;
    }

    raw.clear();
    char chunk[1024];
    while (raw.size() < 65536) {
      int n = esp_http_client_read(cli, chunk, sizeof(chunk));
      if (n <= 0) break;
      raw.append(chunk, (size_t)n);
    }
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    break;
  }

  int cols = (viewW - 12) / 8;
  if (cols < 20) cols = 20;
  parseLiteHtmlWorker(raw, cols);
  char b[48];
  snprintf(b, sizeof(b), "HTTP %d (%d lines)", status, (int)liteLines.size());
  setBrowserStatus(b);
  return true;
}

static void browserNetTask(void*) {
  BrowserReq req;
  for (;;) {
    if (xQueueReceive(browserReqQueue, &req, portMAX_DELAY) == pdTRUE) {
      browserBusy = true;
      switch (req.type) {
        case BrowserReqType::NAVIGATE: {
          setBrowserStatus("Loading remote...");
          std::string body = "{\"url\":\"" + jsonEscape(req.str) + "\"}";
          if (companionPostWorker("/navigate", body)) {
            fetchRemoteFrameWorker(req.w, req.h);
          }
          break;
        }
        case BrowserReqType::FRAME:
          fetchRemoteFrameWorker(req.w, req.h);
          break;
        case BrowserReqType::CLICK: {
          char body[128];
          snprintf(body, sizeof(body), "{\"type\":\"click\",\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d}",
                   req.x, req.y, req.w, req.h);
          if (companionPostWorker("/action", body)) fetchRemoteFrameWorker(req.w, req.h);
          break;
        }
        case BrowserReqType::SCROLL: {
          char body[96];
          snprintf(body, sizeof(body), "{\"type\":\"scroll\",\"dy\":%d}", req.dy);
          if (companionPostWorker("/action", body)) fetchRemoteFrameWorker(req.w, req.h);
          break;
        }
        case BrowserReqType::TYPE_TEXT: {
          std::string body = "{\"type\":\"type\",\"text\":\"" + jsonEscape(req.str) + "\"}";
          if (companionPostWorker("/action", body)) fetchRemoteFrameWorker(req.w, req.h);
          break;
        }
        case BrowserReqType::PRESS_KEY: {
          std::string body = "{\"type\":\"key\",\"key\":\"" + jsonEscape(req.str) + "\"}";
          if (companionPostWorker("/action", body)) {
            vTaskDelay(pdMS_TO_TICKS(200));
            fetchRemoteFrameWorker(req.w, req.h);
          }
          break;
        }
        case BrowserReqType::LITE_FETCH:
          setBrowserStatus("Loading page...");
          fetchLitePageWorker(req.str, req.w);
          break;
      }
      browserBusy = false;
      if (gScreen == AppScreen::BROWSER) gScreenDirty = true;
    }
  }
}

static void enqueueBrowserReq(const BrowserReq& req) {
  if (!browserReqQueue) return;
  xQueueSend(browserReqQueue, &req, 0);
}

static void navigateToAsync(const std::string& url, int viewW, int viewH) {
  if (url.empty()) return;
  std::string norm = url;
  if (norm.find("://") == std::string::npos) norm = "http://" + norm;

  xSemaphoreTake(browserMutex, portMAX_DELAY);
  currentUrl = norm;
  xSemaphoreGive(browserMutex);
  showBookmarks = false;
  showQrModal = false;

  BrowserReq req;
  req.type = gConfig.browserRemoteMode ? BrowserReqType::NAVIGATE : BrowserReqType::LITE_FETCH;
  strncpy(req.str, norm.c_str(), sizeof(req.str) - 1);
  req.w = viewW;
  req.h = viewH;
  setBrowserStatus("Loading...");
  enqueueBrowserReq(req);
  gScreenDirty = true;
}

void browserBegin() {
  browserMutex = xSemaphoreCreateMutex();
  browserReqQueue = xQueueCreate(8, sizeof(BrowserReq));
  currentUrl = gConfig.browserHomeUrl;
  BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
      browserNetTask, "browser_net", 16384, nullptr, 2, &browserNetTaskHandle, 0,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (ok != pdPASS) {
    xTaskCreatePinnedToCore(browserNetTask, "browser_net", 12288, nullptr, 2, &browserNetTaskHandle, 0);
  }
}

void browserOpenUrl(const char* url) {
  if (url && url[0]) {
    xSemaphoreTake(browserMutex, portMAX_DELAY);
    currentUrl = url;
    remoteFrameValid = false;
    xSemaphoreGive(browserMutex);
  }
  gScreen = AppScreen::BROWSER;
  showBookmarks = false;
  showQrModal = false;
  gScreenDirty = true;
}

void browserLoop() {
  if (gScreen != AppScreen::BROWSER) return;
  if (gConfig.browserRemoteMode && !pendingTypeBuf.empty() && (millis() - lastTypeMs >= 350)) {
    BrowserReq req;
    req.type = BrowserReqType::TYPE_TEXT;
    strncpy(req.str, pendingTypeBuf.c_str(), sizeof(req.str) - 1);
    req.w = lastViewW;
    req.h = lastViewH;
    pendingTypeBuf.clear();
    enqueueBrowserReq(req);
  }
}

void drawBrowserScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  const int urlTop = STATUS_BAR_H + 2;
  const int viewTop = urlTop + URL_BAR_H;
  const int viewH = sh - viewTop - BOTTOM_BAR_H;
  lastViewW = sw;
  lastViewH = viewH;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);

  xSemaphoreTake(browserMutex, portMAX_DELAY);
  std::string titleSnap = pageTitle;
  std::string urlSnap = currentUrl;
  std::string statusSnap = browserStatus;
  xSemaphoreGive(browserMutex);

  char hdr[64];
  snprintf(hdr, sizeof(hdr), "[%s]%s %s",
           gConfig.browserRemoteMode ? "Chrome" : "Lite",
           browserBusy ? "*" : "",
           titleSnap.c_str());
  uiDrawStatusBar(r, gpio, hdr);

  r.drawRect(6, urlTop, sw - 92, URL_BAR_H - 4, tc);
  uiText(r, FONT_SMALL, 12, uiCenterY(r, FONT_SMALL, urlTop, URL_BAR_H - 4),
         urlSnap.c_str(), sw - 104, tc);
  uiButton(r, sw - 82, urlTop, 76, URL_BAR_H - 4, "Go", true);

  if (showQrModal) {
    uiText(r, FONT_UI, 12, viewTop + 10, "Open current URL on phone:", sw - 24, tc, EpdFontFamily::BOLD);
    int qrMax = viewH - 70;
    if (qrMax > 260) qrMax = 260;
    uiDrawQrCode(r, urlSnap.c_str(), sw / 2, viewTop + 36, qrMax);
    uiText(r, FONT_SMALL, 12, viewTop + 42 + qrMax, urlSnap.c_str(), sw - 24, tc);
  } else if (showBookmarks) {
    uiText(r, FONT_UI, 12, viewTop + 6, "Bookmarks (tap to open):", sw - 24, tc, EpdFontFamily::BOLD);
    int listY = viewTop + 32;
    int lineH = 38;
    for (int i = 0; i < (int)gConfig.bookmarks.size(); i++) {
      int y = listY + i * lineH;
      if (y + lineH > sh - BOTTOM_BAR_H) break;
      bool sel = (i == bookmarkSel);
      if (sel) uiFillRect(r, 6, y, sw - 12, lineH - 2, tc);
      else r.drawRect(6, y, sw - 12, lineH - 2, tc);
      uiText(r, FONT_UI, 14, y + 3, gConfig.bookmarks[i].title, sw - 28, sel ? !tc : tc, EpdFontFamily::BOLD);
      uiText(r, FONT_SMALL, 14, y + 20, gConfig.bookmarks[i].url, sw - 28, sel ? !tc : tc);
    }
  } else if (gConfig.browserRemoteMode) {
    xSemaphoreTake(browserMutex, portMAX_DELAY);
    if (remoteFrameValid && remoteFrame) {
      int drawW = (remoteW < sw) ? remoteW : sw;
      int drawH = (remoteH < viewH) ? remoteH : viewH;
      int rowBytes = remoteW / 8;
      // Clear viewport to white (or black in darkMode) first, then draw both polarities cleanly!
      uiFillRect(r, 0, viewTop, sw, viewH, gConfig.darkMode);
      for (int py = 0; py < drawH; py++) {
        const uint8_t* row = remoteFrame + py * rowBytes;
        for (int px = 0; px < drawW; px++) {
          bool isWhite = (row[px >> 3] & (0x80 >> (px & 7))) != 0;
          bool black = gConfig.darkMode ? isWhite : !isWhite;
          if (black != gConfig.darkMode) {
            r.drawPixel(px, viewTop + py, black);
          }
        }
      }
    } else {
      uiText(r, FONT_UI, 14, viewTop + 16, "Remote Chromium Web AI Chat Viewer", sw - 28, tc, EpdFontFamily::BOLD);
      char info[256];
      snprintf(info, sizeof(info), "Bridge: %s\nStatus: %s", gConfig.companionUrl, statusSnap.c_str());
      uiText(r, FONT_SMALL, 14, viewTop + 44, info, sw - 28, tc);
      uiText(r, FONT_SMALL, 14, viewTop + 84,
             "1) Run companion/server.py on your Tailscale PC/server\n"
             "2) Tap 'Go' to open Web AI Chat, type with BLE keyboard\n"
             "3) Or tap 'Mode' for standalone Lite HTML browser.",
             sw - 28, tc);
    }
    xSemaphoreGive(browserMutex);
  } else {
    xSemaphoreTake(browserMutex, portMAX_DELAY);
    if (liteLines.empty()) {
      uiText(r, FONT_UI, 14, viewTop + 16, "Lite On-Device HTML Browser", sw - 28, tc, EpdFontFamily::BOLD);
      uiText(r, FONT_SMALL, 14, viewTop + 44, statusSnap.c_str(), sw - 28, tc);
      uiText(r, FONT_SMALL, 14, viewTop + 70, "Tap URL bar or 'Go' to load (keys 1-9 open links).", sw - 28, tc);
    } else {
      const int lineH = 18;
      int maxRows = (viewH - 8) / lineH;
      if (liteScroll > (int)liteLines.size() - maxRows) {
        liteScroll = ((int)liteLines.size() > maxRows) ? ((int)liteLines.size() - maxRows) : 0;
      }
      if (liteScroll < 0) liteScroll = 0;
      for (int row = 0; row < maxRows && (liteScroll + row) < (int)liteLines.size(); row++) {
        drawUtf8Mono(r, 6, viewTop + 4 + row * lineH, liteLines[liteScroll + row].c_str(), sw - 12, tc);
      }
    }
    xSemaphoreGive(browserMutex);
  }

  uiDrawBottomBar(r,
                  showBookmarks ? "Close" : "Marks",
                  gConfig.browserRemoteMode ? "Mode:Chr" : "Mode:Lite",
                  "Home",
                  showQrModal ? "Back" : "Reload");
}

void handleBrowserTap(GfxRenderer& r, int x, int y) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const int urlTop = STATUS_BAR_H + 2;
  const int viewTop = urlTop + URL_BAR_H;
  const int viewH = sh - viewTop - BOTTOM_BAR_H;

  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) {
      showQrModal = false;
      showBookmarks = !showBookmarks;
      gScreenDirty = true;
    } else if (bar == 1) {
      gConfig.browserRemoteMode = !gConfig.browserRemoteMode;
      storageSaveConfig(gConfig);
      xSemaphoreTake(browserMutex, portMAX_DELAY);
      remoteFrameValid = false;
      xSemaphoreGive(browserMutex);
      gScreenDirty = true;
    } else if (bar == 2) {
      gScreen = AppScreen::HOME;
      gScreenDirty = true;
    } else if (bar == 3) {
      if (showQrModal) {
        showQrModal = false;
        gScreenDirty = true;
      } else if (gConfig.browserRemoteMode) {
        xSemaphoreTake(browserMutex, portMAX_DELAY);
        bool hasFrame = remoteFrameValid;
        std::string urlSnap = currentUrl;
        xSemaphoreGive(browserMutex);
        if (hasFrame) {
          BrowserReq req;
          req.type = BrowserReqType::FRAME;
          req.w = sw;
          req.h = viewH;
          enqueueBrowserReq(req);
        } else {
          navigateToAsync(urlSnap, sw, viewH);
        }
      } else {
        xSemaphoreTake(browserMutex, portMAX_DELAY);
        std::string urlSnap = currentUrl;
        xSemaphoreGive(browserMutex);
        navigateToAsync(urlSnap, sw, viewH);
      }
    }
    return;
  }

  if (y >= urlTop && y < viewTop) {
    xSemaphoreTake(browserMutex, portMAX_DELAY);
    std::string urlSnap = currentUrl;
    xSemaphoreGive(browserMutex);
    if (x >= sw - 82) {
      navigateToAsync(urlSnap, sw, viewH);
    } else {
      gTextInput.open("Enter URL", urlSnap, false, [sw, viewH](const std::string& u) {
        navigateToAsync(u, sw, viewH);
      });
    }
    return;
  }

  if (showBookmarks) {
    int listY = viewTop + 32;
    int lineH = 38;
    int idx = (y - listY) / lineH;
    if (idx >= 0 && idx < (int)gConfig.bookmarks.size()) {
      bookmarkSel = idx;
      navigateToAsync(gConfig.bookmarks[idx].url, sw, viewH);
    }
    return;
  }

  if (gConfig.browserRemoteMode) {
    xSemaphoreTake(browserMutex, portMAX_DELAY);
    bool hasFrame = remoteFrameValid;
    std::string urlSnap = currentUrl;
    xSemaphoreGive(browserMutex);
    if (!hasFrame) {
      navigateToAsync(urlSnap, sw, viewH);
      return;
    }
    BrowserReq req;
    req.type = BrowserReqType::CLICK;
    req.x = x;
    req.y = y - viewTop;
    req.w = sw;
    req.h = viewH;
    enqueueBrowserReq(req);
  } else {
    int midY = viewTop + viewH / 2;
    xSemaphoreTake(browserMutex, portMAX_DELAY);
    if (y < midY) liteScroll = (liteScroll > 10) ? (liteScroll - 10) : 0;
    else liteScroll += 10;
    xSemaphoreGive(browserMutex);
    gScreenDirty = true;
  }
}

void handleBrowserKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  if (isCtrl(ev.modifiers) && (ev.ascii == 0x0C)) {  // Ctrl+L = URL bar
    xSemaphoreTake(browserMutex, portMAX_DELAY);
    std::string urlSnap = currentUrl;
    xSemaphoreGive(browserMutex);
    gTextInput.open("Enter URL", urlSnap, false, [](const std::string& u) {
      navigateToAsync(u, lastViewW, lastViewH);
    });
    return;
  }
  if (isCtrl(ev.modifiers) && (ev.ascii == 0x11)) {  // Ctrl+Q = QR handoff
    showQrModal = !showQrModal;
    gScreenDirty = true;
    return;
  }

  if (gConfig.browserRemoteMode) {
    xSemaphoreTake(browserMutex, portMAX_DELAY);
    bool hasFrame = remoteFrameValid;
    xSemaphoreGive(browserMutex);
    if (!hasFrame) {
      if (ev.hidCode == HID_KEY_ESCAPE) { gScreen = AppScreen::HOME; gScreenDirty = true; }
      return;
    }

    auto flushText = [&]() {
      if (!pendingTypeBuf.empty()) {
        BrowserReq treq;
        treq.type = BrowserReqType::TYPE_TEXT;
        strncpy(treq.str, pendingTypeBuf.c_str(), sizeof(treq.str) - 1);
        treq.w = lastViewW;
        treq.h = lastViewH;
        pendingTypeBuf.clear();
        enqueueBrowserReq(treq);
      }
    };

    const char* keyName = nullptr;
    if (ev.hidCode == HID_KEY_ENTER) keyName = "Enter";
    else if (ev.hidCode == HID_KEY_BACKSPACE) keyName = "Backspace";
    else if (ev.hidCode == HID_KEY_TAB) keyName = "Tab";
    else if (ev.hidCode == HID_KEY_ESCAPE) keyName = "Escape";
    else if (ev.hidCode == HID_KEY_UP || ev.hidCode == HID_KEY_DOWN) {
      flushText();
      BrowserReq sreq;
      sreq.type = BrowserReqType::SCROLL;
      sreq.dy = (ev.hidCode == HID_KEY_UP) ? -260 : 260;
      sreq.w = lastViewW;
      sreq.h = lastViewH;
      enqueueBrowserReq(sreq);
      return;
    }

    if (keyName) {
      flushText();
      BrowserReq kreq;
      kreq.type = BrowserReqType::PRESS_KEY;
      strncpy(kreq.str, keyName, sizeof(kreq.str) - 1);
      kreq.w = lastViewW;
      kreq.h = lastViewH;
      enqueueBrowserReq(kreq);
      return;
    }

    if (ev.ascii >= 0x20 && ev.ascii <= 0x7E) {
      pendingTypeBuf.push_back(ev.ascii);
      lastTypeMs = millis();
      return;
    }
  } else {
    if (ev.hidCode == HID_KEY_ESCAPE) { gScreen = AppScreen::HOME; gScreenDirty = true; }
    else if (ev.hidCode == HID_KEY_UP) {
      xSemaphoreTake(browserMutex, portMAX_DELAY);
      liteScroll = (liteScroll > 5) ? (liteScroll - 5) : 0;
      xSemaphoreGive(browserMutex);
      gScreenDirty = true;
    } else if (ev.hidCode == HID_KEY_DOWN) {
      xSemaphoreTake(browserMutex, portMAX_DELAY);
      liteScroll += 5;
      xSemaphoreGive(browserMutex);
      gScreenDirty = true;
    } else if (ev.ascii >= '1' && ev.ascii <= '9') {
      int idx = ev.ascii - '1';
      std::string href;
      std::string base;
      xSemaphoreTake(browserMutex, portMAX_DELAY);
      if (idx < (int)liteLinks.size()) href = liteLinks[idx].href;
      base = currentUrl;
      xSemaphoreGive(browserMutex);
      if (!href.empty()) {
        if (href.find("://") == std::string::npos && href[0] == '/') {
          size_t sp = base.find("://");
          size_t sl = (sp != std::string::npos) ? base.find('/', sp + 3) : std::string::npos;
          href = (sl != std::string::npos ? base.substr(0, sl) : base) + href;
        }
        navigateToAsync(href, lastViewW, lastViewH);
      }
    }
  }
}
