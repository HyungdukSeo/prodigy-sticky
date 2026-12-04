#include "pepe_chat.h"
#include "ui_core.h"
#include "osk.h"
#include "korean_font.h"
#include "storage_mgr.h"
#include "tailscale_mgr.h"
#include "hangul_ime.h"

#include <Arduino.h>
#include <WiFi.h>
#include <cJSON.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netdb.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>

struct PepeRoomSummary {
  std::string id;
  std::string title;
  std::string agent;
  bool streaming = false;
  bool pinned = false;
};

struct PepeMessage {
  std::string id;
  std::string role;   // "user" | "assistant" | ...
  std::string agent;
  std::string content;
};

struct PepeApproval {
  bool active = false;
  std::string approvalId;
  std::string toolName;
  std::string input;
};

enum class PepeCmdType : uint8_t {
  SEND = 0,
  STOP,
  APPROVE_ALLOW,
  APPROVE_DENY,
  PLAN_ALLOW,
  PLAN_DENY
};

struct PepeCmd {
  PepeCmdType type = PepeCmdType::SEND;
  char roomId[96] = "";
  char arg[512] = "";   // text for SEND, approvalId for APPROVE_*
};

static SemaphoreHandle_t pepeMutex = nullptr;
static SemaphoreHandle_t pepeWakeSem = nullptr;
static QueueHandle_t pepeCmdQueue = nullptr;
static TaskHandle_t pepeSseTaskHandle = nullptr;
static TaskHandle_t pepeCmdTaskHandle = nullptr;

static volatile bool pepeEnabled = false;
static volatile bool pepeConnected = false;
static volatile bool pepeReconnectReq = false;
static volatile bool pepeUiDirty = false;
static volatile bool pepeForceImmediateUi = false;

static unsigned long lastPepeRedrawMs = 0;

// Guarded by pepeMutex
static std::vector<PepeRoomSummary> rooms;
static std::string curRoomId;
static std::string curRoomTitle;
static std::string curRoomAgent;
static bool curStreaming = false;
static bool curTruncated = false;
static int curQueued = 0;
static std::string curToolLabel;
static PepeApproval curApproval;
static std::string curPlan;
static std::vector<PepeMessage> messages;

static std::string connStatus = "Idle";
static std::string toastMsg;
static unsigned long toastUntilMs = 0;
static std::string draftText;
static bool draftKoreanMode = false;
static HangulIme draftIme;
static int chatScrollLines = 0;  // 0 = pinned to bottom
static int lastInfoBarH = 24;
static int roomListSel = 0;

struct ParsedPepeUrl {
  bool valid = false;
  std::string host;
  uint16_t port = 80;
  std::string key;
};

static ParsedPepeUrl parsePepeUrl(const char* rawUrl) {
  ParsedPepeUrl out;
  if (!rawUrl || !rawUrl[0]) return out;
  std::string s = rawUrl;
  // Trim whitespace
  while (!s.empty() && (s.front() == ' ' || s.front() == '\r' || s.front() == '\n')) s.erase(s.begin());
  while (!s.empty() && (s.back() == ' ' || s.back() == '\r' || s.back() == '\n')) s.pop_back();
  if (s.empty()) return out;

  size_t schemePos = s.find("://");
  size_t hostStart = (schemePos == std::string::npos) ? 0 : (schemePos + 3);
  size_t pathStart = s.find_first_of("/?#", hostStart);
  std::string hostPort = (pathStart == std::string::npos)
                             ? s.substr(hostStart)
                             : s.substr(hostStart, pathStart - hostStart);
  size_t colon = hostPort.rfind(':');
  if (colon != std::string::npos) {
    out.host = hostPort.substr(0, colon);
    int p = atoi(hostPort.substr(colon + 1).c_str());
    if (p > 0 && p <= 65535) out.port = (uint16_t)p;
  } else {
    out.host = hostPort;
    out.port = 80;
  }

  // Extract ?k=... or &k=...
  size_t qpos = s.find('?');
  if (qpos != std::string::npos) {
    std::string query = s.substr(qpos + 1);
    size_t hashPos = query.find('#');
    if (hashPos != std::string::npos) query = query.substr(0, hashPos);
    size_t pos = 0;
    while (pos < query.size()) {
      size_t amp = query.find('&', pos);
      std::string pair = (amp == std::string::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
      if (pair.rfind("k=", 0) == 0) {
        out.key = pair.substr(2);
        break;
      }
      if (amp == std::string::npos) break;
      pos = amp + 1;
    }
  }

  out.valid = !out.host.empty();
  return out;
}

static std::string urlEncode(const std::string& s) {
  static const char* HEX_DIGITS = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size() * 2);
  for (unsigned char c : s) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back((char)c);
    } else {
      out.push_back('%');
      out.push_back(HEX_DIGITS[c >> 4]);
      out.push_back(HEX_DIGITS[c & 0x0F]);
    }
  }
  return out;
}

static void setConnStatus(const std::string& st, bool immediate = false) {
  if (!pepeMutex) return;
  xSemaphoreTake(pepeMutex, portMAX_DELAY);
  connStatus = st;
  xSemaphoreGive(pepeMutex);
  pepeUiDirty = true;
  if (immediate) pepeForceImmediateUi = true;
}

static void showToast(const std::string& msg) {
  if (!pepeMutex) return;
  xSemaphoreTake(pepeMutex, portMAX_DELAY);
  toastMsg = msg;
  toastUntilMs = millis() + 3500;
  xSemaphoreGive(pepeMutex);
  pepeUiDirty = true;
  pepeForceImmediateUi = true;
}

static int pepeTcpConnect(const std::string& host, uint16_t port, int timeoutSec, bool checkSseCancel) {
  std::string resolvedHost = host;
  std::string wgIf;
  uint32_t localVpnIp = 0;
  if (tailscaleIsConnected()) {
    tailscaleEnsurePeer(host.c_str(), resolvedHost, localVpnIp, wgIf, 10000);
  }

  struct addrinfo hints = {};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  char portStr[8];
  snprintf(portStr, sizeof(portStr), "%u", (unsigned)port);
  struct addrinfo* res = nullptr;
  if (getaddrinfo(resolvedHost.c_str(), portStr, &hints, &res) != 0 || !res) {
    Serial.printf("[PEPE] DNS failed for %s\n", resolvedHost.c_str());
    return -1;
  }

  int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (sock < 0) {
    freeaddrinfo(res);
    return -1;
  }

  if (!wgIf.empty()) {
    struct ifreq ifr = {};
    strncpy(ifr.ifr_name, wgIf.c_str(), sizeof(ifr.ifr_name) - 1);
    setsockopt(sock, SOL_SOCKET, SO_BINDTODEVICE, &ifr, sizeof(ifr));
  }
  if (localVpnIp != 0) {
    struct sockaddr_in src = {};
    src.sin_family = AF_INET;
    src.sin_port = 0;
    src.sin_addr.s_addr = htonl(localVpnIp);
    bind(sock, (struct sockaddr*)&src, sizeof(src));
  }

  int flags = fcntl(sock, F_GETFL, 0);
  fcntl(sock, F_SETFL, flags | O_NONBLOCK);

  int rc = connect(sock, res->ai_addr, res->ai_addrlen);
  int cerr = errno;
  freeaddrinfo(res);

  if (rc < 0 && cerr != EINPROGRESS) {
    Serial.printf("[PEPE] connect(%s:%u) immediate err=%d\n", resolvedHost.c_str(), (unsigned)port, cerr);
    close(sock);
    return -1;
  }

  if (rc != 0) {
    int waited = 0;
    bool ok = false;
    while (waited < timeoutSec * 1000) {
      if (checkSseCancel && (!pepeEnabled || pepeReconnectReq)) break;
      fd_set wfds;
      FD_ZERO(&wfds);
      FD_SET(sock, &wfds);
      struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
      rc = select(sock + 1, nullptr, &wfds, nullptr, &tv);
      if (rc > 0) {
        int soErr = 0;
        socklen_t slen = sizeof(soErr);
        getsockopt(sock, SOL_SOCKET, SO_ERROR, &soErr, &slen);
        ok = (soErr == 0);
        if (!ok) Serial.printf("[PEPE] connect(%s:%u) soErr=%d\n", resolvedHost.c_str(), (unsigned)port, soErr);
        break;
      } else if (rc < 0) {
        break;
      }
      waited += 200;
    }
    if (!ok) {
      close(sock);
      return -1;
    }
  }

  fcntl(sock, F_SETFL, flags);
  struct timeval stv = { .tv_sec = 8, .tv_usec = 0 };
  setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &stv, sizeof(stv));
  return sock;
}

static bool sendAll(int sock, const char* data, size_t len) {
  size_t sent = 0;
  while (sent < len) {
    int n = send(sock, data + sent, len - sent, 0);
    if (n <= 0) return false;
    sent += (size_t)n;
  }
  return true;
}

static void applyMetaLocked(const cJSON* meta) {
  if (!cJSON_IsObject(meta)) return;
  const cJSON* v = cJSON_GetObjectItemCaseSensitive(meta, "streaming");
  if (cJSON_IsBool(v)) {
    bool wasStreaming = curStreaming;
    curStreaming = cJSON_IsTrue(v);
    if (wasStreaming && !curStreaming) pepeForceImmediateUi = true;
  }
  v = cJSON_GetObjectItemCaseSensitive(meta, "queued");
  if (cJSON_IsNumber(v)) curQueued = v->valueint;
  v = cJSON_GetObjectItemCaseSensitive(meta, "title");
  if (cJSON_IsString(v) && v->valuestring) curRoomTitle = v->valuestring;
  v = cJSON_GetObjectItemCaseSensitive(meta, "agent");
  if (cJSON_IsString(v) && v->valuestring) curRoomAgent = v->valuestring;

  const cJSON* tools = cJSON_GetObjectItemCaseSensitive(meta, "tools");
  if (cJSON_IsArray(tools)) {
    curToolLabel.clear();
    const cJSON* t = nullptr;
    cJSON_ArrayForEach(t, tools) {
      const cJSON* st = cJSON_GetObjectItemCaseSensitive(t, "status");
      const cJSON* lb = cJSON_GetObjectItemCaseSensitive(t, "label");
      if (cJSON_IsString(st) && strcmp(st->valuestring, "running") == 0 &&
          cJSON_IsString(lb) && lb->valuestring) {
        curToolLabel = lb->valuestring;
      }
    }
  }

  const cJSON* appr = cJSON_GetObjectItemCaseSensitive(meta, "approval");
  if (appr) {
    if (cJSON_IsObject(appr)) {
      curApproval.active = true;
      const cJSON* aid = cJSON_GetObjectItemCaseSensitive(appr, "approvalId");
      const cJSON* tn = cJSON_GetObjectItemCaseSensitive(appr, "toolName");
      const cJSON* inp = cJSON_GetObjectItemCaseSensitive(appr, "input");
      curApproval.approvalId = (cJSON_IsString(aid) && aid->valuestring) ? aid->valuestring : "";
      curApproval.toolName = (cJSON_IsString(tn) && tn->valuestring) ? tn->valuestring : "Tool";
      curApproval.input = (cJSON_IsString(inp) && inp->valuestring) ? inp->valuestring : "";
      pepeForceImmediateUi = true;
    } else {
      curApproval.active = false;
    }
  }

  const cJSON* plan = cJSON_GetObjectItemCaseSensitive(meta, "plan");
  if (plan) {
    if (cJSON_IsString(plan) && plan->valuestring && plan->valuestring[0]) {
      curPlan = plan->valuestring;
      pepeForceImmediateUi = true;
    } else {
      curPlan.clear();
    }
  }
}

static void handleSseJsonEvent(const std::string& jsonStr) {
  if (jsonStr.empty()) return;
  cJSON* ev = cJSON_Parse(jsonStr.c_str());
  if (!ev) return;

  const cJSON* tObj = cJSON_GetObjectItemCaseSensitive(ev, "t");
  if (!cJSON_IsString(tObj) || !tObj->valuestring) {
    cJSON_Delete(ev);
    return;
  }
  const char* t = tObj->valuestring;

  if (strcmp(t, "rooms") == 0) {
    const cJSON* arr = cJSON_GetObjectItemCaseSensitive(ev, "rooms");
    if (cJSON_IsArray(arr)) {
      bool needOpenFirst = false;
      xSemaphoreTake(pepeMutex, portMAX_DELAY);
      rooms.clear();
      const cJSON* el = nullptr;
      cJSON_ArrayForEach(el, arr) {
        if (rooms.size() >= 40) break;
        PepeRoomSummary r;
        const cJSON* id = cJSON_GetObjectItemCaseSensitive(el, "id");
        const cJSON* title = cJSON_GetObjectItemCaseSensitive(el, "title");
        const cJSON* agent = cJSON_GetObjectItemCaseSensitive(el, "agent");
        const cJSON* st = cJSON_GetObjectItemCaseSensitive(el, "streaming");
        const cJSON* pin = cJSON_GetObjectItemCaseSensitive(el, "pinned");
        if (cJSON_IsString(id) && id->valuestring) r.id = id->valuestring;
        if (cJSON_IsString(title) && title->valuestring) r.title = title->valuestring;
        if (cJSON_IsString(agent) && agent->valuestring) r.agent = agent->valuestring;
        if (cJSON_IsBool(st)) r.streaming = cJSON_IsTrue(st);
        if (cJSON_IsBool(pin)) r.pinned = cJSON_IsTrue(pin);
        if (!r.id.empty()) rooms.push_back(std::move(r));
      }
      if (curRoomId.empty() && !rooms.empty()) {
        curRoomId = rooms[0].id;
        curRoomTitle = rooms[0].title;
        curRoomAgent = rooms[0].agent;
        needOpenFirst = true;
      }
      size_t roomCntLog = rooms.size();
      std::string curRoomLog = curRoomId;
      xSemaphoreGive(pepeMutex);
      Serial.printf("[PEPE] Received %u rooms (curRoom='%s')\n",
                    (unsigned)roomCntLog, curRoomLog.c_str());
      if (needOpenFirst) {
        pepeReconnectReq = true;
      }
      pepeUiDirty = true;
      pepeForceImmediateUi = true;
    }
  } else if (strcmp(t, "loading") == 0) {
    xSemaphoreTake(pepeMutex, portMAX_DELAY);
    messages.clear();
    curApproval.active = false;
    curPlan.clear();
    connStatus = "Loading room...";
    xSemaphoreGive(pepeMutex);
    pepeUiDirty = true;
    pepeForceImmediateUi = true;
  } else if (strcmp(t, "snap") == 0) {
    const cJSON* roomObj = cJSON_GetObjectItemCaseSensitive(ev, "room");
    if (cJSON_IsObject(roomObj)) {
      const cJSON* rid = cJSON_GetObjectItemCaseSensitive(roomObj, "roomId");
      xSemaphoreTake(pepeMutex, portMAX_DELAY);
      if (cJSON_IsString(rid) && rid->valuestring && curRoomId == rid->valuestring) {
        const cJSON* title = cJSON_GetObjectItemCaseSensitive(roomObj, "title");
        const cJSON* agent = cJSON_GetObjectItemCaseSensitive(roomObj, "agent");
        const cJSON* trunc = cJSON_GetObjectItemCaseSensitive(roomObj, "truncated");
        if (cJSON_IsString(title) && title->valuestring) curRoomTitle = title->valuestring;
        if (cJSON_IsString(agent) && agent->valuestring) curRoomAgent = agent->valuestring;
        curTruncated = cJSON_IsBool(trunc) && cJSON_IsTrue(trunc);
        curStreaming = false;
        curQueued = 0;
        curToolLabel.clear();
        curApproval.active = false;
        curPlan.clear();
        applyMetaLocked(roomObj);

        messages.clear();
        const cJSON* msgs = cJSON_GetObjectItemCaseSensitive(roomObj, "messages");
        if (cJSON_IsArray(msgs)) {
          const cJSON* m = nullptr;
          cJSON_ArrayForEach(m, msgs) {
            PepeMessage pm;
            const cJSON* mid = cJSON_GetObjectItemCaseSensitive(m, "id");
            const cJSON* mrole = cJSON_GetObjectItemCaseSensitive(m, "role");
            const cJSON* mag = cJSON_GetObjectItemCaseSensitive(m, "agent");
            const cJSON* mc = cJSON_GetObjectItemCaseSensitive(m, "content");
            if (cJSON_IsString(mid) && mid->valuestring) pm.id = mid->valuestring;
            if (cJSON_IsString(mrole) && mrole->valuestring) pm.role = mrole->valuestring;
            if (cJSON_IsString(mag) && mag->valuestring) pm.agent = mag->valuestring;
            if (cJSON_IsString(mc) && mc->valuestring) pm.content = mc->valuestring;
            messages.push_back(std::move(pm));
            if (messages.size() > 60) messages.erase(messages.begin());
          }
        }
        connStatus = "Connected";
        chatScrollLines = 0;
      }
      std::string titleLog = curRoomTitle;
      size_t msgCntLog = messages.size();
      bool streamLog = curStreaming;
      xSemaphoreGive(pepeMutex);
      Serial.printf("[PEPE] Snap loaded: room='%s' msgs=%u streaming=%d\n",
                    titleLog.c_str(), (unsigned)msgCntLog, streamLog ? 1 : 0);
      pepeUiDirty = true;
      pepeForceImmediateUi = true;
    }
  } else if (strcmp(t, "append") == 0 || strcmp(t, "tail") == 0) {
    bool isAppend = (strcmp(t, "append") == 0);
    const cJSON* idObj = cJSON_GetObjectItemCaseSensitive(ev, "id");
    const cJSON* metaObj = cJSON_GetObjectItemCaseSensitive(ev, "meta");
    bool needResync = false;
    xSemaphoreTake(pepeMutex, portMAX_DELAY);
    if (!messages.empty() && cJSON_IsString(idObj) && idObj->valuestring &&
        messages.back().id == idObj->valuestring) {
      if (isAppend) {
        const cJSON* fromObj = cJSON_GetObjectItemCaseSensitive(ev, "from");
        const cJSON* textObj = cJSON_GetObjectItemCaseSensitive(ev, "text");
        if (cJSON_IsNumber(fromObj) && (size_t)fromObj->valueint == messages.back().content.size() &&
            cJSON_IsString(textObj) && textObj->valuestring) {
          messages.back().content += textObj->valuestring;
        } else {
          needResync = true;
        }
      } else {
        const cJSON* cObj = cJSON_GetObjectItemCaseSensitive(ev, "content");
        if (cJSON_IsString(cObj) && cObj->valuestring) {
          messages.back().content = cObj->valuestring;
        }
      }
      applyMetaLocked(metaObj);
    } else {
      needResync = true;
    }
    xSemaphoreGive(pepeMutex);
    if (needResync) {
      pepeReconnectReq = true;
    } else {
      pepeUiDirty = true;
    }
  } else if (strcmp(t, "state") == 0) {
    const cJSON* metaObj = cJSON_GetObjectItemCaseSensitive(ev, "meta");
    xSemaphoreTake(pepeMutex, portMAX_DELAY);
    applyMetaLocked(metaObj);
    xSemaphoreGive(pepeMutex);
    pepeUiDirty = true;
  }

  cJSON_Delete(ev);
}

// Feed decoded HTTP body bytes into SSE line parser (handles "data: ...\n")
struct SseLineParser {
  std::string line;
  static constexpr size_t MAX_LINE = 524288;  // 512 KB in PSRAM

  void feed(const char* data, size_t len) {
    for (size_t i = 0; i < len; i++) {
      char c = data[i];
      if (c == '\r') continue;
      if (c == '\n') {
        if (line.rfind("data:", 0) == 0) {
          size_t start = 5;
          while (start < line.size() && line[start] == ' ') start++;
          if (start < line.size()) {
            handleSseJsonEvent(line.substr(start));
          }
        }
        line.clear();
      } else if (line.size() < MAX_LINE) {
        line.push_back(c);
      }
    }
  }
};

// Incremental HTTP/1.1 Transfer-Encoding: chunked decoder
struct ChunkedDecoder {
  enum State { SIZE_LINE, DATA, DATA_CR, DATA_LF, DONE };
  State state = SIZE_LINE;
  std::string sizeLine;
  size_t remaining = 0;

  void feed(const char* data, size_t len, SseLineParser& sse) {
    size_t i = 0;
    while (i < len && state != DONE) {
      if (state == SIZE_LINE) {
        char c = data[i++];
        if (c == '\r') continue;
        if (c == '\n') {
          if (sizeLine.empty()) continue;
          size_t semi = sizeLine.find(';');
          if (semi != std::string::npos) sizeLine.resize(semi);
          remaining = (size_t)strtoul(sizeLine.c_str(), nullptr, 16);
          sizeLine.clear();
          if (remaining == 0) state = DONE;
          else state = DATA;
        } else if (sizeLine.size() < 32) {
          sizeLine.push_back(c);
        }
      } else if (state == DATA) {
        size_t take = (len - i < remaining) ? (len - i) : remaining;
        sse.feed(data + i, take);
        i += take;
        remaining -= take;
        if (remaining == 0) state = DATA_CR;
      } else if (state == DATA_CR) {
        char c = data[i++];
        if (c == '\r') state = DATA_LF;
        else if (c == '\n') state = SIZE_LINE;
      } else if (state == DATA_LF) {
        char c = data[i++];
        if (c == '\n') state = SIZE_LINE;
        else { state = SIZE_LINE; if (c != '\r') sizeLine.push_back(c); }
      }
    }
  }
};

static void pepeSseTask(void*) {
  for (;;) {
    while (!pepeEnabled) {
      pepeConnected = false;
      xSemaphoreTake(pepeWakeSem, pdMS_TO_TICKS(500));
    }
    pepeReconnectReq = false;

    if (WiFi.status() != WL_CONNECTED) {
      setConnStatus("No Wi-Fi", true);
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }

    ParsedPepeUrl pu = parsePepeUrl(gConfig.pepeUrl);
    if (!pu.valid) {
      setConnStatus("Set PePe URL", true);
      vTaskDelay(pdMS_TO_TICKS(1500));
      continue;
    }

    std::string subRoom;
    xSemaphoreTake(pepeMutex, portMAX_DELAY);
    subRoom = curRoomId;
    xSemaphoreGive(pepeMutex);

    setConnStatus("Connecting...", true);
    int sock = pepeTcpConnect(pu.host, pu.port, 10, true);
    if (sock < 0) {
      pepeConnected = false;
      setConnStatus("Connect failed (retry...)", true);
      for (int i = 0; i < 15 && pepeEnabled && !pepeReconnectReq; i++) {
        vTaskDelay(pdMS_TO_TICKS(200));
      }
      continue;
    }

    std::string req = "GET /events?room=" + urlEncode(subRoom) + " HTTP/1.1\r\n";
    req += "Host: " + pu.host + ":" + std::to_string(pu.port) + "\r\n";
    req += "Accept: text/event-stream\r\n";
    req += "Cache-Control: no-cache\r\n";
    if (!pu.key.empty()) {
      req += "Cookie: pepe_m=" + pu.key + "\r\n";
    }
    req += "Connection: close\r\n\r\n";

    if (!sendAll(sock, req.c_str(), req.size())) {
      close(sock);
      pepeConnected = false;
      setConnStatus("Send failed", true);
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }

    // Read response headers
    std::string hdrBuf;
    hdrBuf.reserve(1024);
    size_t hdrEnd = std::string::npos;
    char rxBuf[1024];
    int statusCode = 0;
    bool chunked = false;
    unsigned long hdrStart = millis();

    while (pepeEnabled && !pepeReconnectReq && (millis() - hdrStart < 12000)) {
      fd_set rfds;
      FD_ZERO(&rfds);
      FD_SET(sock, &rfds);
      struct timeval tv = { .tv_sec = 0, .tv_usec = 250000 };
      int sel = select(sock + 1, &rfds, nullptr, nullptr, &tv);
      if (sel < 0) break;
      if (sel == 0) continue;
      int n = recv(sock, rxBuf, sizeof(rxBuf), 0);
      if (n <= 0) break;
      hdrBuf.append(rxBuf, (size_t)n);
      hdrEnd = hdrBuf.find("\r\n\r\n");
      if (hdrEnd != std::string::npos) break;
      if (hdrBuf.size() > 8192) break;
    }

    if (hdrEnd == std::string::npos) {
      close(sock);
      pepeConnected = false;
      setConnStatus("No HTTP response", true);
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }

    // Parse status code & headers
    {
      size_t sp1 = hdrBuf.find(' ');
      if (sp1 != std::string::npos) statusCode = atoi(hdrBuf.c_str() + sp1 + 1);
      std::string lowHdr = hdrBuf.substr(0, hdrEnd);
      for (char& c : lowHdr) if (c >= 'A' && c <= 'Z') c += 32;
      if (lowHdr.find("transfer-encoding:") != std::string::npos &&
          lowHdr.find("chunked") != std::string::npos) {
        chunked = true;
      }
    }

    Serial.printf("[PEPE] SSE HTTP %d (chunked=%d, room='%s')\n",
                  statusCode, chunked ? 1 : 0, subRoom.c_str());

    if (statusCode == 401 || statusCode == 403) {
      close(sock);
      pepeConnected = false;
      setConnStatus("Auth failed (check ?k= key)", true);
      for (int i = 0; i < 25 && pepeEnabled && !pepeReconnectReq; i++) {
        vTaskDelay(pdMS_TO_TICKS(200));
      }
      continue;
    }
    if (statusCode != 200) {
      close(sock);
      pepeConnected = false;
      char b[48];
      snprintf(b, sizeof(b), "HTTP %d (retry...)", statusCode);
      setConnStatus(b, true);
      for (int i = 0; i < 15 && pepeEnabled && !pepeReconnectReq; i++) {
        vTaskDelay(pdMS_TO_TICKS(200));
      }
      continue;
    }

    pepeConnected = true;
    setConnStatus("Connected", true);

    SseLineParser sse;
    ChunkedDecoder dec;
    if (hdrBuf.size() > hdrEnd + 4) {
      const char* extra = hdrBuf.data() + hdrEnd + 4;
      size_t extraLen = hdrBuf.size() - (hdrEnd + 4);
      if (chunked) dec.feed(extra, extraLen, sse);
      else sse.feed(extra, extraLen);
    }
    hdrBuf.clear();
    hdrBuf.shrink_to_fit();

    // Stream SSE until disconnect, room switch, or disabled
    while (pepeEnabled && !pepeReconnectReq) {
      fd_set rfds;
      FD_ZERO(&rfds);
      FD_SET(sock, &rfds);
      struct timeval tv = { .tv_sec = 0, .tv_usec = 250000 };
      int sel = select(sock + 1, &rfds, nullptr, nullptr, &tv);
      if (sel < 0) break;
      if (sel == 0) continue;
      int n = recv(sock, rxBuf, sizeof(rxBuf), 0);
      if (n <= 0) break;
      if (chunked) {
        dec.feed(rxBuf, (size_t)n, sse);
        if (dec.state == ChunkedDecoder::DONE) break;
      } else {
        sse.feed(rxBuf, (size_t)n);
      }
    }

    close(sock);
    pepeConnected = false;
    if (pepeEnabled && !pepeReconnectReq) {
      setConnStatus("Reconnecting...", true);
      for (int i = 0; i < 10 && pepeEnabled && !pepeReconnectReq; i++) {
        vTaskDelay(pdMS_TO_TICKS(200));
      }
    }
  }
}

static void executePepeCmd(const PepeCmd& cmd) {
  ParsedPepeUrl pu = parsePepeUrl(gConfig.pepeUrl);
  if (!pu.valid || !cmd.roomId[0]) {
    showToast("No room selected");
    return;
  }

  cJSON* root = cJSON_CreateObject();
  if (!root) return;
  cJSON_AddStringToObject(root, "roomId", cmd.roomId);
  switch (cmd.type) {
    case PepeCmdType::SEND:
      cJSON_AddStringToObject(root, "type", "send");
      cJSON_AddStringToObject(root, "text", cmd.arg);
      break;
    case PepeCmdType::STOP:
      cJSON_AddStringToObject(root, "type", "stop");
      break;
    case PepeCmdType::APPROVE_ALLOW:
      cJSON_AddStringToObject(root, "type", "approve");
      cJSON_AddStringToObject(root, "approvalId", cmd.arg);
      cJSON_AddStringToObject(root, "decision", "allow");
      break;
    case PepeCmdType::APPROVE_DENY:
      cJSON_AddStringToObject(root, "type", "approve");
      cJSON_AddStringToObject(root, "approvalId", cmd.arg);
      cJSON_AddStringToObject(root, "decision", "deny");
      break;
    case PepeCmdType::PLAN_ALLOW:
      cJSON_AddStringToObject(root, "type", "plan");
      cJSON_AddStringToObject(root, "decision", "allow");
      break;
    case PepeCmdType::PLAN_DENY:
      cJSON_AddStringToObject(root, "type", "plan");
      cJSON_AddStringToObject(root, "decision", "deny");
      break;
  }
  char* bodyStr = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!bodyStr) return;
  std::string body(bodyStr);
  free(bodyStr);

  int sock = pepeTcpConnect(pu.host, pu.port, 10, false);
  if (sock < 0) {
    showToast("Send failed (connect)");
    return;
  }

  std::string req = "POST /api/cmd HTTP/1.1\r\n";
  req += "Host: " + pu.host + ":" + std::to_string(pu.port) + "\r\n";
  req += "Content-Type: application/json\r\n";
  req += "x-pepe-mobile: 1\r\n";
  if (!pu.key.empty()) req += "Cookie: pepe_m=" + pu.key + "\r\n";
  req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  req += "Connection: close\r\n\r\n";
  req += body;

  if (!sendAll(sock, req.c_str(), req.size())) {
    close(sock);
    showToast("Send failed (tx)");
    return;
  }

  std::string resp;
  char buf[512];
  for (;;) {
    int n = recv(sock, buf, sizeof(buf), 0);
    if (n <= 0) break;
    resp.append(buf, (size_t)n);
    if (resp.size() > 8192) break;
  }
  close(sock);

  size_t bodyPos = resp.find("\r\n\r\n");
  if (bodyPos == std::string::npos) {
    showToast("No server reply");
    return;
  }
  std::string jsonBody = resp.substr(bodyPos + 4);
  // Strip simple chunk framing if response was chunked
  size_t brace = jsonBody.find('{');
  size_t rbrace = jsonBody.rfind('}');
  if (brace != std::string::npos && rbrace != std::string::npos && rbrace >= brace) {
    jsonBody = jsonBody.substr(brace, rbrace - brace + 1);
  }

  cJSON* j = cJSON_Parse(jsonBody.c_str());
  if (!j) {
    showToast("Sent");
    return;
  }
  const cJSON* ok = cJSON_GetObjectItemCaseSensitive(j, "ok");
  const cJSON* note = cJSON_GetObjectItemCaseSensitive(j, "note");
  const cJSON* err = cJSON_GetObjectItemCaseSensitive(j, "error");
  if (cJSON_IsTrue(ok)) {
    if (cJSON_IsString(note) && note->valuestring) {
      if (strcmp(note->valuestring, "queued") == 0) showToast("Queued (AI busy)");
      else if (strcmp(note->valuestring, "switched") == 0) showToast("Switched PC room & sent");
      else showToast("Sent");
    } else {
      showToast("OK");
    }
  } else {
    std::string em = "Failed";
    if (cJSON_IsString(err) && err->valuestring) {
      em = std::string("Err: ") + err->valuestring;
    }
    showToast(em);
  }
  cJSON_Delete(j);
}

static void pepeCmdTask(void*) {
  PepeCmd cmd;
  for (;;) {
    if (xQueueReceive(pepeCmdQueue, &cmd, portMAX_DELAY) == pdTRUE) {
      Serial.printf("[PEPE] Executing cmd type=%d room='%s'\n", (int)cmd.type, cmd.roomId);
      executePepeCmd(cmd);
    }
  }
}

static void enqueuePepeCmd(PepeCmdType type, const std::string& arg = "") {
  if (!pepeCmdQueue) return;
  PepeCmd c;
  c.type = type;
  xSemaphoreTake(pepeMutex, portMAX_DELAY);
  strncpy(c.roomId, curRoomId.c_str(), sizeof(c.roomId) - 1);
  xSemaphoreGive(pepeMutex);
  if (!c.roomId[0]) {
    showToast("Pick a room first");
    return;
  }
  strncpy(c.arg, arg.c_str(), sizeof(c.arg) - 1);
  xQueueSend(pepeCmdQueue, &c, 0);
}

// ===========================================================================
// Public Lifecycle
// ===========================================================================

void pepeChatBegin() {
  pepeMutex = xSemaphoreCreateMutex();
  pepeWakeSem = xSemaphoreCreateBinary();
  pepeCmdQueue = xQueueCreate(8, sizeof(PepeCmd));

  xTaskCreatePinnedToCoreWithCaps(
      pepeSseTask, "pepe_sse", 24576, nullptr, 2, &pepeSseTaskHandle, 0,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  xTaskCreatePinnedToCoreWithCaps(
      pepeCmdTask, "pepe_cmd", 16384, nullptr, 2, &pepeCmdTaskHandle, 0,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void pepeChatEnsureConnected() {
  if (!pepeEnabled) {
    pepeEnabled = true;
    if (pepeWakeSem) xSemaphoreGive(pepeWakeSem);
  }
}

void pepeChatDisconnect() {
  pepeEnabled = false;
  pepeReconnectReq = true;
}

bool pepeChatIsConnected() {
  return pepeConnected;
}

const char* pepeChatStatusShort() {
  if (pepeConnected) return curStreaming ? "AI Working..." : "Connected";
  if (pepeEnabled) return "Connecting...";
  return "Tap to Chat";
}

void pepeChatOpenWithUrl(const char* url) {
  if (url && url[0]) {
    strncpy(gConfig.pepeUrl, url, sizeof(gConfig.pepeUrl) - 1);
    gConfig.pepeUrl[sizeof(gConfig.pepeUrl) - 1] = '\0';
    storageSaveConfig(gConfig);
  }
  xSemaphoreTake(pepeMutex, portMAX_DELAY);
  curRoomId.clear();
  curRoomTitle.clear();
  messages.clear();
  rooms.clear();
  xSemaphoreGive(pepeMutex);
  pepeEnabled = true;
  pepeReconnectReq = true;
  if (pepeWakeSem) xSemaphoreGive(pepeWakeSem);
  gScreen = AppScreen::PEPE_CHAT;
  gScreenDirty = true;
}

void pepeChatShowToast(const std::string& msg) {
  showToast(msg);
}

void pepeChatAppendDraft(const std::string& text) {
  if (text.empty()) return;
  xSemaphoreTake(pepeMutex, portMAX_DELAY);
  draftIme.commit(draftText);
  if (!draftText.empty() && draftText.back() != ' ' && draftText.back() != '\n') {
    draftText.push_back(' ');
  }
  draftText += text;
  if (draftText.size() > 480) {
    size_t cut = 480;
    // Walk back UTF-8 continuation bytes so Korean 3-byte chars are never split mid-sequence
    while (cut > 0 && (((unsigned char)draftText[cut]) & 0xC0) == 0x80) cut--;
    draftText.resize(cut);
  }
  xSemaphoreGive(pepeMutex);
  chatScrollLines = 0;
  gScreenDirty = true;
}

void pepeChatLoop() {
  if (gScreen != AppScreen::PEPE_CHAT && gScreen != AppScreen::PEPE_ROOMS) return;
  if (pepeUiDirty) {
    unsigned long now = millis();
    unsigned long minInterval = pepeForceImmediateUi ? 150 : 1200;
    if (now - lastPepeRedrawMs >= minInterval) {
      pepeUiDirty = false;
      pepeForceImmediateUi = false;
      lastPepeRedrawMs = now;
      gScreenDirty = true;
    }
  }
}

// ===========================================================================
// UTF-8 Line Wrapping (ASCII = 8px, Korean/Multi-byte = 16px)
// ===========================================================================

struct VisualLine {
  std::string text;
  bool isHeader = false;
  bool isUser = false;
};

static size_t utf8CharLen(unsigned char b) {
  if (b < 0x80) return 1;
  if ((b & 0xE0) == 0xC0) return 2;
  if ((b & 0xF0) == 0xE0) return 3;
  if ((b & 0xF8) == 0xF0) return 4;
  return 1;
}

static void wrapUtf8Paragraph(const std::string& para, int maxPx, bool isUser, std::vector<VisualLine>& out) {
  if (para.empty()) {
    out.push_back({"", false, isUser});
    return;
  }
  std::string line;
  int px = 0;
  size_t i = 0;
  while (i < para.size()) {
    unsigned char b = (unsigned char)para[i];
    if (b == '\r') { i++; continue; }
    if (b == '\n') {
      out.push_back({line, false, isUser});
      line.clear();
      px = 0;
      i++;
      continue;
    }
    if (b == '\t') {
      if (px + 16 > maxPx) {
        out.push_back({line, false, isUser});
        line.clear();
        px = 0;
      }
      line += "  ";
      px += 16;
      i++;
      continue;
    }
    size_t clen = utf8CharLen(b);
    if (i + clen > para.size()) clen = para.size() - i;
    int cw = (clen == 1) ? 8 : 16;
    if (px + cw > maxPx && !line.empty()) {
      out.push_back({line, false, isUser});
      line.clear();
      px = 0;
    }
    line.append(para, i, clen);
    px += cw;
    i += clen;
  }
  if (!line.empty()) {
    out.push_back({line, false, isUser});
  }
}

// ===========================================================================
// PEPE CHAT SCREEN
// ===========================================================================

void drawPepeChatScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);

  // Snapshot state under mutex
  std::string roomIdSnap, titleSnap, agentSnap, statusSnap, toolSnap, planSnap, toastSnap, draftSnap;
  bool streamingSnap = false, truncSnap = false;
  int queuedSnap = 0;
  PepeApproval apprSnap;
  std::vector<PepeMessage> msgsSnap;
  int roomCountSnap = 0;

  xSemaphoreTake(pepeMutex, portMAX_DELAY);
  roomIdSnap = curRoomId;
  titleSnap = curRoomTitle.empty() ? "PePe AI Chat" : curRoomTitle;
  agentSnap = curRoomAgent;
  statusSnap = connStatus;
  toolSnap = curToolLabel;
  planSnap = curPlan;
  streamingSnap = curStreaming;
  truncSnap = curTruncated;
  queuedSnap = curQueued;
  apprSnap = curApproval;
  msgsSnap = messages;
  roomCountSnap = (int)rooms.size();
  draftSnap = draftText + draftIme.composingUtf8();
  if (toastUntilMs > millis()) toastSnap = toastMsg;
  xSemaphoreGive(pepeMutex);

  // Top status bar
  char hdr[48];
  snprintf(hdr, sizeof(hdr), "PePe [%s]", streamingSnap ? "BUSY" : (pepeConnected ? "ON" : "OFF"));
  uiDrawStatusBar(r, gpio, hdr);

  // Sub-header bar: Room title (with Korean UTF-8 support!) + activity
  const int subBarY = STATUS_BAR_H;
  const int subBarH = 28;
  r.drawLine(0, subBarY + subBarH - 1, sw - 1, subBarY + subBarH - 1, tc);
  std::string roomHeader = titleSnap;
  if (!agentSnap.empty()) roomHeader = "[" + agentSnap + "] " + roomHeader;
  drawUtf8Mono(r, 8, subBarY + 6, roomHeader.c_str(), sw - 16, tc);

  // Reserve bottom space for:
  // 1) bottom action bar (BOTTOM_BAR_H)
  // 2) optional draft/toast/activity bar (expands 1..3 lines for voice/typed drafts)
  // 3) optional approval/plan card (66 px)
  int bottomY = sh - BOTTOM_BAR_H;
  std::vector<VisualLine> draftLines;
  if (!draftSnap.empty()) {
    std::string fullDraft = (draftKoreanMode ? "[KR] > " : "> ") + draftSnap + "_";
    wrapUtf8Paragraph(fullDraft, sw - 16, false, draftLines);
    if (draftLines.size() > 3) {
      draftLines.erase(draftLines.begin(), draftLines.end() - 3);
    }
  }
  const int infoBarH = draftLines.empty() ? 24 : ((int)draftLines.size() * 20 + 8);
  lastInfoBarH = infoBarH;
  bottomY -= infoBarH;

  bool hasDecisionCard = apprSnap.active || !planSnap.empty();
  int cardH = hasDecisionCard ? 66 : 0;
  bottomY -= cardH;

  // Build visual lines
  const int chatTop = subBarY + subBarH + 4;
  const int chatH = bottomY - chatTop - 2;
  const int lineH = 21;
  const int maxVisRows = (chatH > lineH) ? (chatH / lineH) : 1;
  const int maxPx = sw - 16;

  std::vector<VisualLine> vlines;
  if (msgsSnap.empty()) {
    std::string note;
    if (!pepeConnected) {
      note = "Status: " + statusSnap;
      if (roomCountSnap == 0) note += " | Check Tailscale & URL";
    } else if (roomIdSnap.empty()) {
      note = "Tap Rooms to pick a conversation.";
    } else {
      note = "(No messages in this room yet. Tap Send or type on BLE KB)";
    }
    wrapUtf8Paragraph(note, maxPx, false, vlines);
  } else {
    if (truncSnap) {
      vlines.push_back({"--- Earlier messages on PC ---", true, false});
    }
    for (const auto& m : msgsSnap) {
      bool isUser = (m.role == "user");
      std::string who = isUser ? "[You]" : ("[" + (m.agent.empty() ? std::string("AI") : m.agent) + "]");
      vlines.push_back({who, true, isUser});
      wrapUtf8Paragraph(m.content, maxPx, isUser, vlines);
      vlines.push_back({"", false, false});
    }
  }

  int total = (int)vlines.size();
  int maxScroll = (total > maxVisRows) ? (total - maxVisRows) : 0;
  if (chatScrollLines > maxScroll) chatScrollLines = maxScroll;
  if (chatScrollLines < 0) chatScrollLines = 0;

  int endIdx = total - chatScrollLines;
  int startIdx = endIdx - maxVisRows;
  if (startIdx < 0) startIdx = 0;

  for (int row = 0; row < maxVisRows && (startIdx + row) < endIdx; row++) {
    const VisualLine& vl = vlines[startIdx + row];
    int y = chatTop + row * lineH;
    if (vl.isHeader) {
      if (vl.isUser) {
        uiFillRect(r, 6, y, 56, 18, tc);
        drawUtf8Mono(r, 10, y + 1, vl.text.c_str(), maxPx, !tc);
      } else {
        r.drawLine(6, y + 17, sw - 6, y + 17, tc);
        drawUtf8Mono(r, 8, y, vl.text.c_str(), maxPx, tc);
      }
    } else if (!vl.text.empty()) {
      drawUtf8Mono(r, 8, y + 1, vl.text.c_str(), maxPx, tc);
    }
  }

  // Optional Approval or Plan Card
  if (hasDecisionCard) {
    int cy = bottomY;
    uiFillRect(r, 4, cy + 2, sw - 8, cardH - 4, !tc);
    r.drawRect(4, cy + 2, sw - 8, cardH - 4, tc);
    r.drawRect(5, cy + 3, sw - 10, cardH - 6, tc);
    if (apprSnap.active) {
      std::string tline = "APPROVE TOOL: " + apprSnap.toolName;
      drawUtf8Mono(r, 10, cy + 6, tline.c_str(), sw - 20, tc);
      std::string preview = apprSnap.input;
      for (char& c : preview) if (c == '\n' || c == '\r') c = ' ';
      drawUtf8Mono(r, 10, cy + 26, preview.c_str(), sw - 20, tc);
      drawUtf8Mono(r, 10, cy + 44, "Tap Allow / Deny (or Y / N)", sw - 20, tc);
    } else {
      drawUtf8Mono(r, 10, cy + 6, "PLAN APPROVAL REQUIRED", sw - 20, tc);
      std::string preview = planSnap;
      for (char& c : preview) if (c == '\n' || c == '\r') c = ' ';
      drawUtf8Mono(r, 10, cy + 26, preview.c_str(), sw - 20, tc);
      drawUtf8Mono(r, 10, cy + 44, "Tap Allow / Deny (or Y / N)", sw - 20, tc);
    }
  }

  // Info / Live Draft bar (expands 1..3 lines when voice/typed draft is present)
  int iy = sh - BOTTOM_BAR_H - infoBarH;
  r.drawLine(0, iy, sw - 1, iy, tc);
  if (!draftLines.empty()) {
    r.drawLine(0, iy + 1, sw - 1, iy + 1, tc);
    for (size_t li = 0; li < draftLines.size(); li++) {
      drawUtf8Mono(r, 8, iy + 5 + (int)li * 20, draftLines[li].text.c_str(), sw - 16, tc);
    }
  } else {
    std::string infoLine;
    if (!toastSnap.empty()) {
      infoLine = "* " + toastSnap;
    } else if (streamingSnap) {
      infoLine = "Working...";
      if (!toolSnap.empty()) infoLine += " | " + toolSnap;
      if (queuedSnap > 0) infoLine += " | Q:" + std::to_string(queuedSnap);
    } else {
      infoLine = statusSnap;
      if (chatScrollLines > 0) infoLine += " | Scroll +" + std::to_string(chatScrollLines);
    }
    drawUtf8Mono(r, 8, iy + 4, infoLine.c_str(), sw - 16, tc);
  }

  // Bottom bar
  if (hasDecisionCard) {
    uiDrawBottomBar(r, "Allow", "Deny", "Rooms", "Home");
  } else {
    const char* b1 = streamingSnap ? "Stop" : (!draftLines.empty() ? "Clear" : "Reload");
    uiDrawBottomBar(r, "Send", b1, "Rooms", "Home");
  }
}

static void openSendInput() {
  std::string initial;
  xSemaphoreTake(pepeMutex, portMAX_DELAY);
  initial = draftText;
  xSemaphoreGive(pepeMutex);
  gTextInput.open("Send to PePe AI", initial, false, [](const std::string& txt) {
    if (!txt.empty()) {
      xSemaphoreTake(pepeMutex, portMAX_DELAY);
      draftText.clear();
      xSemaphoreGive(pepeMutex);
      enqueuePepeCmd(PepeCmdType::SEND, txt);
      chatScrollLines = 0;
    }
  });
}

static void handleDecision(bool allow) {
  bool isAppr = false;
  std::string aid;
  bool isPlan = false;
  xSemaphoreTake(pepeMutex, portMAX_DELAY);
  if (curApproval.active) {
    isAppr = true;
    aid = curApproval.approvalId;
  } else if (!curPlan.empty()) {
    isPlan = true;
  }
  xSemaphoreGive(pepeMutex);

  if (isAppr) {
    enqueuePepeCmd(allow ? PepeCmdType::APPROVE_ALLOW : PepeCmdType::APPROVE_DENY, aid);
  } else if (isPlan) {
    enqueuePepeCmd(allow ? PepeCmdType::PLAN_ALLOW : PepeCmdType::PLAN_DENY);
  }
}

void handlePepeChatTap(GfxRenderer& r, int x, int y) {
  bool hasDecision = false;
  bool streamingSnap = false;
  xSemaphoreTake(pepeMutex, portMAX_DELAY);
  hasDecision = curApproval.active || !curPlan.empty();
  streamingSnap = curStreaming;
  xSemaphoreGive(pepeMutex);

  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (hasDecision) {
      if (bar == 0) handleDecision(true);
      else if (bar == 1) handleDecision(false);
      else if (bar == 2) { gScreen = AppScreen::PEPE_ROOMS; gScreenDirty = true; }
      else if (bar == 3) { gScreen = AppScreen::HOME; gScreenDirty = true; }
    } else {
      if (bar == 0) {
        std::string toSend;
        xSemaphoreTake(pepeMutex, portMAX_DELAY);
        draftIme.commit(draftText);
        toSend = draftText;
        if (!toSend.empty()) draftText.clear();
        xSemaphoreGive(pepeMutex);
        if (!toSend.empty()) {
          enqueuePepeCmd(PepeCmdType::SEND, toSend);
          chatScrollLines = 0;
          gScreenDirty = true;
        } else {
          openSendInput();
        }
      } else if (bar == 1) {
        if (streamingSnap) {
          enqueuePepeCmd(PepeCmdType::STOP);
        } else {
          bool hadDraft = false;
          xSemaphoreTake(pepeMutex, portMAX_DELAY);
          if (!draftText.empty() || draftIme.hasComposition()) {
            draftIme.reset();
            draftText.clear();
            hadDraft = true;
          }
          xSemaphoreGive(pepeMutex);
          if (hadDraft) {
            gScreenDirty = true;
          } else {
            pepeReconnectReq = true;
            pepeChatEnsureConnected();
            showToast("Reconnecting...");
          }
        }
      } else if (bar == 2) {
        gScreen = AppScreen::PEPE_ROOMS;
        gScreenDirty = true;
      } else if (bar == 3) {
        gScreen = AppScreen::HOME;
        gScreenDirty = true;
      }
    }
    return;
  }

  // Tap sub-header -> Rooms
  if (y >= STATUS_BAR_H && y < STATUS_BAR_H + 28) {
    gScreen = AppScreen::PEPE_ROOMS;
    gScreenDirty = true;
    return;
  }

  // Tap info/draft bar -> Open OSK to edit or compose (exact cached height so Approval card isn't shadowed)
  if (y >= r.getScreenHeight() - BOTTOM_BAR_H - lastInfoBarH && y < r.getScreenHeight() - BOTTOM_BAR_H) {
    openSendInput();
    return;
  }

  // Tap upper half = scroll up, lower half = scroll down
  int midY = (STATUS_BAR_H + 28 + (r.getScreenHeight() - BOTTOM_BAR_H - 28)) / 2;
  if (y < midY) chatScrollLines += 8;
  else chatScrollLines = (chatScrollLines > 8) ? (chatScrollLines - 8) : 0;
  gScreenDirty = true;
}

void handlePepeChatSwipe(bool up) {
  if (up) chatScrollLines = (chatScrollLines > 8) ? (chatScrollLines - 8) : 0;
  else chatScrollLines += 8;
  gScreenDirty = true;
}

void handlePepeChatKey(const KeyEvent& ev) {
  if (!ev.pressed) return;

  bool ctrl = (ev.modifiers & 0x11) != 0;
  bool shift = (ev.modifiers & 0x22) != 0;
  if ((ctrl || shift) && ev.hidCode == HID_KEY_SPACE) {
    xSemaphoreTake(pepeMutex, portMAX_DELAY);
    draftIme.commit(draftText);
    draftKoreanMode = !draftKoreanMode;
    xSemaphoreGive(pepeMutex);
    showToast(draftKoreanMode ? "Korean (2-beolsik)" : "English");
    return;
  }

  bool hasDecision = false;
  xSemaphoreTake(pepeMutex, portMAX_DELAY);
  hasDecision = curApproval.active || !curPlan.empty();
  bool hasDraft = !draftText.empty() || draftIme.hasComposition();
  xSemaphoreGive(pepeMutex);

  if (ev.hidCode == HID_KEY_ESCAPE) {
    if (hasDraft) {
      xSemaphoreTake(pepeMutex, portMAX_DELAY);
      draftIme.reset();
      draftText.clear();
      xSemaphoreGive(pepeMutex);
      gScreenDirty = true;
    } else {
      gScreen = AppScreen::HOME;
      gScreenDirty = true;
    }
    return;
  }

  if (ev.hidCode == HID_KEY_PGUP || ev.hidCode == HID_KEY_UP) {
    chatScrollLines += 8;
    gScreenDirty = true;
    return;
  }
  if (ev.hidCode == HID_KEY_PGDN || ev.hidCode == HID_KEY_DOWN) {
    chatScrollLines = (chatScrollLines > 8) ? (chatScrollLines - 8) : 0;
    gScreenDirty = true;
    return;
  }

  if (hasDecision && !hasDraft) {
    if (ev.ascii == 'y' || ev.ascii == 'Y') { handleDecision(true); return; }
    if (ev.ascii == 'n' || ev.ascii == 'N') { handleDecision(false); return; }
  }

  if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
    std::string toSend;
    xSemaphoreTake(pepeMutex, portMAX_DELAY);
    draftIme.commit(draftText);
    toSend = draftText;
    draftText.clear();
    xSemaphoreGive(pepeMutex);
    if (!toSend.empty()) {
      enqueuePepeCmd(PepeCmdType::SEND, toSend);
      chatScrollLines = 0;
      gScreenDirty = true;
    } else {
      openSendInput();
    }
    return;
  }

  if (ev.hidCode == HID_KEY_BACKSPACE) {
    xSemaphoreTake(pepeMutex, portMAX_DELAY);
    draftIme.backspace(draftText);
    xSemaphoreGive(pepeMutex);
    gScreenDirty = true;
    return;
  }

  if (ev.ascii >= 0x20 && ev.ascii <= 0x7E) {
    xSemaphoreTake(pepeMutex, portMAX_DELAY);
    if (draftText.size() < 480) {
      if (draftKoreanMode) {
        if (!draftIme.feedAscii(ev.ascii, draftText)) draftText.push_back(ev.ascii);
      } else {
        draftIme.commit(draftText);
        draftText.push_back(ev.ascii);
      }
    }
    xSemaphoreGive(pepeMutex);
    gScreenDirty = true;
  }
}

// ===========================================================================
// PEPE ROOMS SCREEN
// ===========================================================================

static void selectRoomByIndex(int idx) {
  std::string newId, newTitle, newAgent;
  xSemaphoreTake(pepeMutex, portMAX_DELAY);
  if (idx >= 0 && idx < (int)rooms.size()) {
    newId = rooms[idx].id;
    newTitle = rooms[idx].title;
    newAgent = rooms[idx].agent;
    if (curRoomId != newId) {
      curRoomId = newId;
      curRoomTitle = newTitle;
      curRoomAgent = newAgent;
      messages.clear();
      curApproval.active = false;
      curPlan.clear();
      chatScrollLines = 0;
      pepeReconnectReq = true;
    }
  }
  xSemaphoreGive(pepeMutex);
  if (!newId.empty()) {
    pepeChatEnsureConnected();
    gScreen = AppScreen::PEPE_CHAT;
    gScreenDirty = true;
  }
}

void drawPepeRoomsScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);

  std::vector<PepeRoomSummary> snap;
  std::string curIdSnap;
  xSemaphoreTake(pepeMutex, portMAX_DELAY);
  snap = rooms;
  curIdSnap = curRoomId;
  xSemaphoreGive(pepeMutex);

  char hdr[48];
  snprintf(hdr, sizeof(hdr), "PePe Rooms (%u)", (unsigned)snap.size());
  uiDrawStatusBar(r, gpio, hdr);

  const int listTop = STATUS_BAR_H + 8;
  const int lineH = 46;
  int maxVis = (sh - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;

  if (roomListSel >= (int)snap.size()) roomListSel = snap.empty() ? 0 : (int)snap.size() - 1;
  if (roomListSel < 0) roomListSel = 0;
  int startIdx = (roomListSel >= maxVis) ? (roomListSel - maxVis + 1) : 0;

  if (snap.empty()) {
    uiText(r, FONT_UI, 16, listTop + 24, "No rooms received yet.", sw - 32, tc);
    uiText(r, FONT_SMALL, 16, listTop + 52, gConfig.pepeUrl, sw - 32, tc);
    uiText(r, FONT_SMALL, 16, listTop + 76, "Ensure Tailscale is ON & tap Reconnect or Set URL.", sw - 32, tc);
  } else {
    for (int i = 0; i < maxVis && (startIdx + i) < (int)snap.size(); i++) {
      int idx = startIdx + i;
      int y = listTop + i * lineH;
      bool sel = (idx == roomListSel);
      const auto& rm = snap[idx];

      if (sel) uiFillRect(r, 6, y, sw - 12, lineH - 4, tc);
      else r.drawRect(6, y, sw - 12, lineH - 4, tc);

      std::string line1 = (rm.pinned ? "* " : "");
      if (rm.id == curIdSnap) line1 += "> ";
      line1 += rm.title.empty() ? rm.id : rm.title;
      drawUtf8Mono(r, 12, y + 5, line1.c_str(), sw - 24, sel ? !tc : tc);

      std::string line2 = rm.agent.empty() ? "AI" : rm.agent;
      if (rm.streaming) line2 += "  [WORKING]";
      if (rm.id == curIdSnap) line2 += "  [OPEN]";
      uiText(r, FONT_SMALL, 14, y + 25, line2.c_str(), sw - 28, sel ? !tc : tc);
    }
  }

  uiDrawBottomBar(r, "Open", "Set URL", "Reconnect", "Back");
}

void handlePepeRoomsTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) {
      selectRoomByIndex(roomListSel);
    } else if (bar == 1) {
      gTextInput.open("PePe Chat URL (?k=...)", gConfig.pepeUrl, false, [](const std::string& v) {
        if (!v.empty()) pepeChatOpenWithUrl(v.c_str());
      });
    } else if (bar == 2) {
      pepeReconnectReq = true;
      pepeChatEnsureConnected();
      gScreen = AppScreen::PEPE_CHAT;
      gScreenDirty = true;
    } else if (bar == 3) {
      gScreen = AppScreen::PEPE_CHAT;
      gScreenDirty = true;
    }
    return;
  }

  const int listTop = STATUS_BAR_H + 8;
  const int lineH = 46;
  int maxVis = (r.getScreenHeight() - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;
  int startIdx = (roomListSel >= maxVis) ? (roomListSel - maxVis + 1) : 0;

  if (y >= listTop && y < r.getScreenHeight() - BOTTOM_BAR_H) {
    int row = (y - listTop) / lineH;
    if (row >= 0 && row < maxVis) {
      int idx = startIdx + row;
      xSemaphoreTake(pepeMutex, portMAX_DELAY);
      int cnt = (int)rooms.size();
      xSemaphoreGive(pepeMutex);
      if (idx >= 0 && idx < cnt) {
        roomListSel = idx;
        selectRoomByIndex(idx);
      }
    }
  }
}

void handlePepeRoomsSwipe(bool up) {
  xSemaphoreTake(pepeMutex, portMAX_DELAY);
  int cnt = (int)rooms.size();
  xSemaphoreGive(pepeMutex);
  if (cnt <= 0) return;
  if (up) roomListSel = (roomListSel + 4 < cnt) ? (roomListSel + 4) : (cnt - 1);
  else roomListSel = (roomListSel >= 4) ? (roomListSel - 4) : 0;
  gScreenDirty = true;
}

void handlePepeRoomsKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  xSemaphoreTake(pepeMutex, portMAX_DELAY);
  int cnt = (int)rooms.size();
  xSemaphoreGive(pepeMutex);

  if (ev.hidCode == HID_KEY_ESCAPE) { gScreen = AppScreen::PEPE_CHAT; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_UP && cnt > 0) { roomListSel = (roomListSel + cnt - 1) % cnt; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_DOWN && cnt > 0) { roomListSel = (roomListSel + 1) % cnt; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') { selectRoomByIndex(roomListSel); }
}

// ===========================================================================
// Serial Diagnostics
// ===========================================================================

void pepeChatDumpDebug() {
  xSemaphoreTake(pepeMutex, portMAX_DELAY);
  Serial.printf("[PEPE_DBG] enabled=%d connected=%d status='%s' url='%s'\n",
                pepeEnabled ? 1 : 0, pepeConnected ? 1 : 0, connStatus.c_str(), gConfig.pepeUrl);
  Serial.printf("[PEPE_DBG] rooms=%u curRoom='%s' ('%s') msgs=%u streaming=%d\n",
                (unsigned)rooms.size(), curRoomId.c_str(), curRoomTitle.c_str(),
                (unsigned)messages.size(), curStreaming ? 1 : 0);
  for (size_t i = 0; i < rooms.size() && i < 6; i++) {
    Serial.printf("[PEPE_ROOM %u] id='%s' agent='%s' title='%.48s'\n",
                  (unsigned)i, rooms[i].id.c_str(), rooms[i].agent.c_str(), rooms[i].title.c_str());
  }
  size_t mStart = (messages.size() > 4) ? (messages.size() - 4) : 0;
  for (size_t i = mStart; i < messages.size(); i++) {
    Serial.printf("[PEPE_MSG %u] role=%s len=%u: %.80s\n",
                  (unsigned)i, messages[i].role.c_str(),
                  (unsigned)messages[i].content.size(), messages[i].content.c_str());
  }
  xSemaphoreGive(pepeMutex);
}

void pepeChatSelectRoomIndex(int idx) {
  selectRoomByIndex(idx);
}
