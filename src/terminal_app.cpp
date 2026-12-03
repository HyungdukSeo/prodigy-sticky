#include "terminal_app.h"
#include "ui_core.h"
#include "osk.h"
#include "korean_font.h"
#include "storage_mgr.h"
#include "tailscale_mgr.h"

#include <Arduino.h>
#include <libssh2_esp.h>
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
#include <deque>
#include <string>

static int termListSel = 0;
static int termEditSlot = 0;
static int termEditField = 0;
static TerminalProfile editDraft;

static constexpr size_t MAX_SCROLLBACK_LINES = 240;
static SemaphoreHandle_t termMutex = nullptr;
static SemaphoreHandle_t termStartSem = nullptr;
static QueueHandle_t txQueue = nullptr;
static TaskHandle_t termTaskHandle = nullptr;
static volatile bool sessionRunning = false;
static volatile bool sessionConnected = false;
static volatile bool stopRequested = false;
static volatile bool termOutputDirty = false;
static volatile int activePtyCols = 58;
static volatile int activePtyRows = 36;
static unsigned long lastTermDrawMs = 0;
static TerminalProfile activeProfile;
static std::string termStatus = "Idle";
static std::deque<std::string> termLines;
static std::string curLine;
static int scrollOffset = 0;
static bool pendingCr = false;

enum class AnsiState : uint8_t { NORMAL, ESC, CSI, OSC };
static AnsiState ansiState = AnsiState::NORMAL;
static std::string csiBuf;
static std::string kbdPassForCallback;

static void setTermStatus(const std::string& st) {
  if (!termMutex) return;
  xSemaphoreTake(termMutex, portMAX_DELAY);
  termStatus = st;
  xSemaphoreGive(termMutex);
}

static void termAppendLocal(const std::string& msg) {
  if (!termMutex) return;
  xSemaphoreTake(termMutex, portMAX_DELAY);
  if (!curLine.empty()) {
    termLines.push_back(curLine);
    curLine.clear();
  }
  termLines.push_back(msg);
  while (termLines.size() > MAX_SCROLLBACK_LINES) termLines.pop_front();
  scrollOffset = 0;
  termOutputDirty = true;
  xSemaphoreGive(termMutex);
}

static void termFeedBytes(const uint8_t* data, size_t len) {
  if (!termMutex || len == 0) return;
  xSemaphoreTake(termMutex, portMAX_DELAY);
  for (size_t i = 0; i < len; i++) {
    uint8_t c = data[i];
    if (ansiState == AnsiState::NORMAL) {
      if (pendingCr) {
        pendingCr = false;
        if (c == '\n') {
          termLines.push_back(curLine);
          curLine.clear();
          while (termLines.size() > MAX_SCROLLBACK_LINES) termLines.pop_front();
          continue;
        }
        curLine.clear();
      }
      if (c == 0x1B) {
        ansiState = AnsiState::ESC;
      } else if (c == '\r') {
        pendingCr = true;
      } else if (c == '\n') {
        termLines.push_back(curLine);
        curLine.clear();
        while (termLines.size() > MAX_SCROLLBACK_LINES) termLines.pop_front();
      } else if (c == '\b' || c == 0x7F) {
        if (!curLine.empty()) curLine.pop_back();
      } else if (c == '\t') {
        int sp = 4 - ((int)curLine.size() % 4);
        curLine.append((size_t)sp, ' ');
      } else if (c >= 0x20 || c >= 0x80) {
        curLine.push_back((char)c);
        if (curLine.size() > 240) {
          termLines.push_back(curLine);
          curLine.clear();
        }
      }
    } else if (ansiState == AnsiState::ESC) {
      if (c == '[') {
        ansiState = AnsiState::CSI;
        csiBuf.clear();
      } else if (c == ']') {
        ansiState = AnsiState::OSC;
      } else {
        ansiState = AnsiState::NORMAL;
      }
    } else if (ansiState == AnsiState::CSI) {
      if (c >= 0x40 && c <= 0x7E) {
        if (c == 'J' && (csiBuf == "2" || csiBuf == "3")) {
          termLines.clear();
          curLine.clear();
        }
        ansiState = AnsiState::NORMAL;
      } else if (csiBuf.size() < 24) {
        csiBuf.push_back((char)c);
      }
    } else if (ansiState == AnsiState::OSC) {
      if (c == 0x07 || c == 0x9C || c == 0x1B) ansiState = AnsiState::NORMAL;
    }
  }
  scrollOffset = 0;
  termOutputDirty = true;
  xSemaphoreGive(termMutex);
}

static void txSendBytes(const char* buf, size_t len) {
  if (!txQueue || !sessionRunning) return;
  for (size_t i = 0; i < len; i++) {
    uint8_t b = (uint8_t)buf[i];
    xQueueSend(txQueue, &b, 0);
  }
}

static void sshKbdInteractiveCb(const char*, int, const char*, int, int num_prompts,
                                const LIBSSH2_USERAUTH_KBDINT_PROMPT*,
                                LIBSSH2_USERAUTH_KBDINT_RESPONSE* responses, void**) {
  for (int i = 0; i < num_prompts; i++) {
    responses[i].text = strdup(kbdPassForCallback.c_str());
    responses[i].length = (unsigned int)kbdPassForCallback.size();
  }
}

static void* sshPsramAlloc(size_t count, void**) {
  void* p = heap_caps_malloc(count, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : malloc(count);
}
static void sshPsramFree(void* ptr, void**) {
  free(ptr);
}
static void* sshPsramRealloc(void* ptr, size_t count, void**) {
  void* p = heap_caps_realloc(ptr, count, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : realloc(ptr, count);
}

static int tcpConnectInterruptible(const char* host, uint16_t port,
                                   uint32_t bindLocalVpnIp, const std::string& bindIfName,
                                   int timeoutSec, std::string& outErrDetail) {
  outErrDetail.clear();
  struct sockaddr_in directAddr = {};
  struct addrinfo* res = nullptr;
  struct sockaddr* targetAddr = nullptr;
  socklen_t targetLen = 0;
  char resolvedIpStr[32] = "";

  // Fast path: numeric IPv4 address bypasses DNS/getaddrinfo completely
  if (inet_pton(AF_INET, host, &directAddr.sin_addr) == 1) {
    directAddr.sin_family = AF_INET;
    directAddr.sin_port = htons(port);
    targetAddr = (struct sockaddr*)&directAddr;
    targetLen = sizeof(directAddr);
    strncpy(resolvedIpStr, host, sizeof(resolvedIpStr) - 1);
  } else {
    struct addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char portStr[8];
    snprintf(portStr, sizeof(portStr), "%u", (unsigned)port);
    int gaiRc = getaddrinfo(host, portStr, &hints, &res);
    if (gaiRc != 0 || !res) {
      char b[96];
      snprintf(b, sizeof(b), "DNS/getaddrinfo(%s) failed rc=%d", host, gaiRc);
      outErrDetail = b;
      Serial.printf("[TERM] %s\n", b);
      return -1;
    }
    targetAddr = res->ai_addr;
    targetLen = res->ai_addrlen;
    if (res->ai_family == AF_INET) {
      struct sockaddr_in* sin = (struct sockaddr_in*)res->ai_addr;
      inet_ntop(AF_INET, &sin->sin_addr, resolvedIpStr, sizeof(resolvedIpStr));
    }
  }

  Serial.printf("[TERM] Resolved %s -> %s:%u (if='%s' vpnIp=0x%08lX)\n",
                host, resolvedIpStr, (unsigned)port, bindIfName.c_str(),
                (unsigned long)bindLocalVpnIp);

  int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (sock < 0) {
    char b[64];
    snprintf(b, sizeof(b), "socket() failed errno=%d", errno);
    outErrDetail = b;
    Serial.printf("[TERM] %s\n", b);
    if (res) freeaddrinfo(res);
    return -1;
  }

  // Bind socket directly to WG netif (required for Tailscale Exit Node routing!)
  if (!bindIfName.empty()) {
    struct ifreq ifr = {};
    strncpy(ifr.ifr_name, bindIfName.c_str(), sizeof(ifr.ifr_name) - 1);
    int brc = setsockopt(sock, SOL_SOCKET, SO_BINDTODEVICE, &ifr, sizeof(ifr));
    Serial.printf("[TERM] SO_BINDTODEVICE('%s') rc=%d errno=%d\n",
                  ifr.ifr_name, brc, (brc < 0) ? errno : 0);
  }
  if (bindLocalVpnIp != 0) {
    struct sockaddr_in src = {};
    src.sin_family = AF_INET;
    src.sin_port = 0;
    src.sin_addr.s_addr = htonl(bindLocalVpnIp);
    int brc = bind(sock, (struct sockaddr*)&src, sizeof(src));
    Serial.printf("[TERM] bind(vpnIp) rc=%d errno=%d\n", brc, (brc < 0) ? errno : 0);
  }

  int flags = fcntl(sock, F_GETFL, 0);
  fcntl(sock, F_SETFL, flags | O_NONBLOCK);

  int rc = connect(sock, targetAddr, targetLen);
  int connErrno = errno;
  if (res) freeaddrinfo(res);

  if (rc < 0 && connErrno != EINPROGRESS) {
    char b[80];
    snprintf(b, sizeof(b), "connect(%s:%u) immediate err=%d", resolvedIpStr, (unsigned)port, connErrno);
    outErrDetail = b;
    Serial.printf("[TERM] %s\n", b);
    close(sock);
    return -1;
  }
  if (rc != 0) {
    int waitedMs = 0;
    bool connected = false;
    int lastSoErr = ETIMEDOUT;
    while (waitedMs < timeoutSec * 1000 && !stopRequested) {
      fd_set wfds;
      FD_ZERO(&wfds);
      FD_SET(sock, &wfds);
      struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
      rc = select(sock + 1, nullptr, &wfds, nullptr, &tv);
      if (rc > 0) {
        int soErr = 0;
        socklen_t slen = sizeof(soErr);
        getsockopt(sock, SOL_SOCKET, SO_ERROR, &soErr, &slen);
        lastSoErr = soErr;
        connected = (soErr == 0);
        break;
      } else if (rc < 0) {
        lastSoErr = errno;
        break;
      }
      waitedMs += 200;
    }
    if (!connected) {
      char b[96];
      snprintf(b, sizeof(b), "connect(%s:%u) failed soErr=%d after %dms",
               resolvedIpStr, (unsigned)port, lastSoErr, waitedMs);
      outErrDetail = b;
      Serial.printf("[TERM] %s\n", b);
      close(sock);
      return -1;
    }
  }

  Serial.printf("[TERM] TCP connected to %s:%u (fd=%d)\n", resolvedIpStr, (unsigned)port, sock);
  fcntl(sock, F_SETFL, flags);
  struct timeval rtv = { .tv_sec = 8, .tv_usec = 0 };
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
  setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &rtv, sizeof(rtv));
  return sock;
}

static void runTelnetSession(int sock) {
  sessionConnected = true;
  setTermStatus("Telnet connected");
  termAppendLocal("[Connected via Telnet]");

  int flags = fcntl(sock, F_GETFL, 0);
  fcntl(sock, F_SETFL, flags | O_NONBLOCK);

  uint8_t rxBuf[512];
  uint8_t cleanBuf[512];
  int iacState = 0;  // 0=normal, 1=got 0xFF, 2=got cmd
  uint8_t iacCmd = 0;

  while (!stopRequested) {
    uint8_t txBuf[64];
    size_t txLen = 0;
    while (txLen < sizeof(txBuf) && xQueueReceive(txQueue, &txBuf[txLen], 0) == pdTRUE) txLen++;
    if (txLen > 0) send(sock, txBuf, txLen, 0);

    int n = recv(sock, rxBuf, sizeof(rxBuf), 0);
    if (n > 0) {
      size_t outLen = 0;
      for (int i = 0; i < n; i++) {
        uint8_t b = rxBuf[i];
        if (iacState == 0) {
          if (b == 0xFF) iacState = 1;
          else cleanBuf[outLen++] = b;
        } else if (iacState == 1) {
          if (b == 0xFF) { cleanBuf[outLen++] = 0xFF; iacState = 0; }
          else if (b >= 0xFB && b <= 0xFE) { iacCmd = b; iacState = 2; }
          else iacState = 0;
        } else {
          uint8_t rep[3] = { 0xFF, (uint8_t)((iacCmd == 0xFD || iacCmd == 0xFE) ? 0xFC : 0xFE), b };
          send(sock, rep, 3, 0);
          iacState = 0;
        }
      }
      if (outLen > 0) termFeedBytes(cleanBuf, outLen);
    } else if (n == 0) {
      termAppendLocal("[Remote closed connection]");
      break;
    } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
      termAppendLocal("[Socket error]");
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(15));
  }
}

static void runSshSession(int sock) {
  static bool sshInited = false;
  if (!sshInited) {
    libssh2_esp_init();
    sshInited = true;
  }

  setTermStatus("SSH handshake...");
  termAppendLocal("[SSH2 handshake...]");
  gScreenDirty = true;

  // Allocate 100% of libssh2 session/KEX/channel buffers in 8MB PSRAM so internal SRAM
  // stays free for Wi-Fi + Tailscale + PePe Chat!
  LIBSSH2_SESSION* session = libssh2_session_init_ex(sshPsramAlloc, sshPsramFree, sshPsramRealloc, nullptr);
  if (!session) {
    termAppendLocal("[ERROR] libssh2_session_init failed");
    return;
  }
  libssh2_session_set_timeout(session, 20000);

  int hsRc = libssh2_session_handshake(session, sock);
  if (hsRc != 0) {
    char* errmsg = nullptr;
    int errmsgLen = 0;
    int lastErr = libssh2_session_last_error(session, &errmsg, &errmsgLen, 0);
    char buf[140];
    snprintf(buf, sizeof(buf), "[ERROR] SSH handshake rc=%d (%d: %s)",
             hsRc, lastErr, errmsg ? errmsg : "none");
    Serial.printf("[TERM] %s\n", buf);
    termAppendLocal(buf);
    libssh2_session_free(session);
    return;
  }

  Serial.printf("[TERM] SSH handshake OK! kex=%s hostkey=%s crypt=%s\n",
                libssh2_session_methods(session, LIBSSH2_METHOD_KEX) ?: "?",
                libssh2_session_methods(session, LIBSSH2_METHOD_HOSTKEY) ?: "?",
                libssh2_session_methods(session, LIBSSH2_METHOD_CRYPT_CS) ?: "?");

  setTermStatus("Authenticating...");
  termAppendLocal("[Authenticating user...]");
  gScreenDirty = true;

  const char* authList = libssh2_userauth_list(session, activeProfile.user, (unsigned)strlen(activeProfile.user));
  Serial.printf("[TERM] SSH user='%s' auth_methods='%s'\n",
                activeProfile.user, authList ? authList : "(null/none)");

  int authRc = 0;
  if (!libssh2_userauth_authenticated(session)) {
    kbdPassForCallback = activeProfile.pass;
    authRc = libssh2_userauth_password(session, activeProfile.user, activeProfile.pass);
    Serial.printf("[TERM] userauth_password rc=%d\n", authRc);
    if (authRc != 0) {
      authRc = libssh2_userauth_keyboard_interactive(session, activeProfile.user, &sshKbdInteractiveCb);
      Serial.printf("[TERM] userauth_kbdint rc=%d\n", authRc);
    }
  }
  if (authRc != 0) {
    char* errmsg = nullptr;
    int errmsgLen = 0;
    int lastErr = libssh2_session_last_error(session, &errmsg, &errmsgLen, 0);
    char buf[140];
    snprintf(buf, sizeof(buf), "[ERROR] Auth failed rc=%d (%s) methods=%s",
             lastErr, errmsg ? errmsg : "check ID/Pass", authList ? authList : "?");
    Serial.printf("[TERM] %s\n", buf);
    termAppendLocal(buf);
    libssh2_session_disconnect(session, "Auth failed");
    libssh2_session_free(session);
    return;
  }

  LIBSSH2_CHANNEL* channel = libssh2_channel_open_session(session);
  if (!channel) {
    termAppendLocal("[ERROR] Failed to open SSH channel");
    libssh2_session_disconnect(session, "Bye");
    libssh2_session_free(session);
    return;
  }

  int curCols = activePtyCols;
  int curRows = activePtyRows;
  libssh2_channel_request_pty_ex(channel, "vt100", 5, nullptr, 0, curCols, curRows, 0, 0);
  if (libssh2_channel_shell(channel) != 0) {
    termAppendLocal("[ERROR] Failed to start shell");
    libssh2_channel_free(channel);
    libssh2_session_disconnect(session, "Bye");
    libssh2_session_free(session);
    return;
  }

  libssh2_session_set_blocking(session, 0);
  sessionConnected = true;
  setTermStatus("SSH connected");
  termAppendLocal("[SSH2 shell ready]");
  gScreenDirty = true;

  char rxBuf[512];
  while (!stopRequested) {
    // Dynamic PTY resize when gyro rotates screen!
    if (activePtyCols != curCols || activePtyRows != curRows) {
      curCols = activePtyCols;
      curRows = activePtyRows;
      libssh2_channel_request_pty_size(channel, curCols, curRows);
    }

    char txBuf[64];
    size_t txLen = 0;
    while (txLen < sizeof(txBuf) && xQueueReceive(txQueue, &txBuf[txLen], 0) == pdTRUE) txLen++;
    if (txLen > 0) {
      size_t sent = 0;
      while (sent < txLen && !stopRequested) {
        ssize_t w = libssh2_channel_write(channel, txBuf + sent, txLen - sent);
        if (w > 0) sent += (size_t)w;
        else if (w == LIBSSH2_ERROR_EAGAIN) vTaskDelay(pdMS_TO_TICKS(5));
        else break;
      }
    }

    ssize_t n = libssh2_channel_read(channel, rxBuf, sizeof(rxBuf));
    if (n > 0) termFeedBytes((const uint8_t*)rxBuf, (size_t)n);
    else if (n < 0 && n != LIBSSH2_ERROR_EAGAIN) {
      termAppendLocal("[SSH read closed]");
      break;
    }

    ssize_t e = libssh2_channel_read_stderr(channel, rxBuf, sizeof(rxBuf));
    if (e > 0) termFeedBytes((const uint8_t*)rxBuf, (size_t)e);

    if (libssh2_channel_eof(channel)) {
      termAppendLocal("[Session ended (EOF)]");
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(15));
  }

  libssh2_channel_send_eof(channel);
  libssh2_channel_close(channel);
  libssh2_channel_free(channel);
  libssh2_session_disconnect(session, "Normal Shutdown");
  libssh2_session_free(session);
}

static void termIoTask(void*) {
  for (;;) {
    xSemaphoreTake(termStartSem, portMAX_DELAY);
    sessionRunning = true;
    sessionConnected = false;
    stopRequested = false;

    Serial.printf("[TERM] Session start: proto=%s host='%s' port=%u user='%s' heap=%u maxBlk=%u psram=%u\n",
                  activeProfile.proto == TermProto::SSH ? "SSH" : "Telnet",
                  activeProfile.host, (unsigned)activeProfile.port, activeProfile.user,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    // Wake WireGuard tunnel & resolve MagicDNS (or route via active Exit Node!)
    std::string resolvedHost = activeProfile.host;
    std::string wgIfName;
    uint32_t bindVpnIp = 0;
    if (tailscaleIsConnected()) {
      setTermStatus("Checking Tailscale...");
      if (tailscaleEnsurePeer(activeProfile.host, resolvedHost, bindVpnIp, wgIfName, 15000)) {
        char tsMsg[96];
        snprintf(tsMsg, sizeof(tsMsg), "[Tailscale %s via %s ready]", resolvedHost.c_str(), wgIfName.c_str());
        Serial.printf("[TERM] %s\n", tsMsg);
        termAppendLocal(tsMsg);
      } else {
        Serial.printf("[TERM] Direct Wi-Fi route for '%s' (exitNode=%s)\n",
                      activeProfile.host, tailscaleGetExitNodeIp().c_str());
      }
    }

    char intro[96];
    snprintf(intro, sizeof(intro), "Connecting %s %s:%u...",
             activeProfile.proto == TermProto::SSH ? "SSH" : "Telnet",
             resolvedHost.c_str(), (unsigned)activeProfile.port);
    setTermStatus(intro);
    termAppendLocal(intro);
    gScreenDirty = true;

    std::string connErr;
    int sock = stopRequested ? -1 : tcpConnectInterruptible(resolvedHost.c_str(), activeProfile.port, bindVpnIp, wgIfName, 15, connErr);
    if (sock < 0 && !stopRequested && !wgIfName.empty()) {
      // One automatic retry after re-poking WireGuard tunnel (helps on mobile hotspot / DERP)
      termAppendLocal("[Retrying via Tailscale...]");
      tailscaleEnsurePeer(activeProfile.host, resolvedHost, bindVpnIp, wgIfName, 8000);
      sock = stopRequested ? -1 : tcpConnectInterruptible(resolvedHost.c_str(), activeProfile.port, bindVpnIp, wgIfName, 12, connErr);
    }
    if (sock < 0) {
      setTermStatus("Connect failed");
      std::string errLine = "[ERROR] TCP failed: " + (connErr.empty() ? std::string("cancelled/unknown") : connErr);
      termAppendLocal(errLine);
    } else {
      if (activeProfile.proto == TermProto::SSH) runSshSession(sock);
      else runTelnetSession(sock);
      close(sock);
    }

    sessionConnected = false;
    sessionRunning = false;
    setTermStatus("Disconnected");
    gScreenDirty = true;
    Serial.println("[TERM] Session ended");
  }
}

void terminalBegin() {
  termMutex = xSemaphoreCreateMutex();
  termStartSem = xSemaphoreCreateBinary();
  txQueue = xQueueCreate(256, sizeof(uint8_t));

  // Persistent worker task in PSRAM (24 KB stack) so internal SRAM fragmentation
  // when Tailscale is connected can NEVER prevent terminal connections!
  BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
      termIoTask, "term_io", 24576, nullptr, 3, &termTaskHandle, 0,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (ok != pdPASS) {
    Serial.println("[TERM] WARN: PSRAM task alloc failed, falling back to internal RAM");
    xTaskCreatePinnedToCore(termIoTask, "term_io", 12288, nullptr, 3, &termTaskHandle, 0);
  }
}

bool terminalIsConnected() { return sessionConnected; }
void terminalDisconnect() { stopRequested = true; }

static void startSession(const TerminalProfile& prof) {
  if (sessionRunning) {
    stopRequested = true;
    unsigned long t0 = millis();
    while (sessionRunning && millis() - t0 < 3000) delay(25);
    if (sessionRunning) {
      termAppendLocal("[Still closing previous session, try again]");
      gScreenDirty = true;
      return;
    }
  }
  activeProfile = prof;
  xQueueReset(txQueue);
  xSemaphoreTake(termMutex, portMAX_DELAY);
  termLines.clear();
  curLine.clear();
  ansiState = AnsiState::NORMAL;
  pendingCr = false;
  scrollOffset = 0;
  termStatus = "Starting...";
  xSemaphoreGive(termMutex);

  gScreen = AppScreen::TERMINAL_SESSION;
  gScreenDirty = true;
  if (termTaskHandle == nullptr || termStartSem == nullptr) {
    Serial.println("[TERM] ERROR: worker task not initialized!");
    termAppendLocal("[ERROR] Terminal worker unavailable");
    return;
  }
  xSemaphoreGive(termStartSem);
}

void terminalDumpDebug() {
  Serial.printf("[TERM_DBG] running=%d connected=%d status='%s' task=%p\n",
                sessionRunning ? 1 : 0, sessionConnected ? 1 : 0,
                termStatus.c_str(), (void*)termTaskHandle);
  for (int i = 0; i < MAX_TERMINAL_PROFILES; i++) {
    const auto& p = gConfig.terminals[i];
    if (p.used) {
      Serial.printf("[TERM_DBG] slot %d: [%s] name='%s' host='%s' port=%u user='%s' passLen=%u\n",
                    i + 1, p.proto == TermProto::SSH ? "SSH" : "TEL",
                    p.name, p.host, (unsigned)p.port, p.user, (unsigned)strlen(p.pass));
    }
  }
  if (termMutex) {
    xSemaphoreTake(termMutex, portMAX_DELAY);
    int start = (termLines.size() > 15) ? (int)termLines.size() - 15 : 0;
    for (int i = start; i < (int)termLines.size(); i++) {
      Serial.printf("[TERM_LINE %d] %s\n", i, termLines[i].c_str());
    }
    xSemaphoreGive(termMutex);
  }
}

void terminalGetDebugSnapshot(std::string& outStatus, std::vector<std::string>& outLines) {
  outLines.clear();
  if (!termMutex) return;
  xSemaphoreTake(termMutex, portMAX_DELAY);
  outStatus = termStatus;
  int start = (termLines.size() > 15) ? (int)termLines.size() - 15 : 0;
  for (int i = start; i < (int)termLines.size(); i++) {
    outLines.push_back(termLines[i]);
  }
  xSemaphoreGive(termMutex);
}

void terminalTestConnectSlot(int slotOneBased) {
  int idx = slotOneBased - 1;
  if (idx < 0 || idx >= MAX_TERMINAL_PROFILES || !gConfig.terminals[idx].used || !gConfig.terminals[idx].host[0]) {
    Serial.printf("[TERM_DBG] Invalid or empty slot %d\n", slotOneBased);
    return;
  }
  Serial.printf("[TERM_DBG] Triggering connect for slot %d (%s:%u)\n",
                slotOneBased, gConfig.terminals[idx].host, (unsigned)gConfig.terminals[idx].port);
  startSession(gConfig.terminals[idx]);
}

void terminalLoop() {
  if (gScreen == AppScreen::TERMINAL_SESSION && termOutputDirty) {
    if (millis() - lastTermDrawMs >= 250) {
      termOutputDirty = false;
      lastTermDrawMs = millis();
      gScreenDirty = true;
    }
  }
}

void terminalQuickConnect(const char* host, const char* label) {
  int slot = MAX_TERMINAL_PROFILES - 1;
  for (int i = 0; i < MAX_TERMINAL_PROFILES; i++) {
    if (!gConfig.terminals[i].used || strcmp(gConfig.terminals[i].host, host) == 0) {
      slot = i;
      break;
    }
  }
  termEditSlot = slot;
  editDraft = gConfig.terminals[slot];
  editDraft.used = true;
  if (!editDraft.name[0]) strncpy(editDraft.name, label ? label : host, sizeof(editDraft.name) - 1);
  strncpy(editDraft.host, host, sizeof(editDraft.host) - 1);
  if (editDraft.port == 0) editDraft.port = 22;
  termEditField = 4;
  gScreen = AppScreen::TERMINAL_EDIT;
  gScreenDirty = true;
}

void drawTerminalListScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);
  uiDrawStatusBar(r, gpio, "Terminal Profiles (10)");

  const int listTop = STATUS_BAR_H + 8;
  const int lineH = (sh >= 600) ? 46 : 36;
  int maxVis = (sh - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;
  int startIdx = (termListSel >= maxVis) ? (termListSel - maxVis + 1) : 0;

  for (int i = 0; i < maxVis && (startIdx + i) < MAX_TERMINAL_PROFILES; i++) {
    int idx = startIdx + i;
    int y = listTop + i * lineH;
    bool sel = (idx == termListSel);
    const TerminalProfile& t = gConfig.terminals[idx];

    if (sel) uiFillRect(r, 6, y, sw - 12, lineH - 3, tc);
    else r.drawRect(6, y, sw - 12, lineH - 3, tc);

    char title[64];
    char sub[96];
    if (t.used && t.host[0]) {
      snprintf(title, sizeof(title), "%d. [%s] %s", idx + 1,
               t.proto == TermProto::SSH ? "SSH" : "TEL",
               t.name[0] ? t.name : t.host);
      snprintf(sub, sizeof(sub), "%s%s%s:%u",
               t.user[0] ? t.user : "",
               t.user[0] ? "@" : "",
               t.host, (unsigned)t.port);
    } else {
      snprintf(title, sizeof(title), "%d. <Empty Slot>", idx + 1);
      snprintf(sub, sizeof(sub), "Tap Edit to add host/IP");
    }

    if (lineH >= 42) {
      uiText(r, FONT_UI, 14, y + 3, title, sw - 28, sel ? !tc : tc, EpdFontFamily::BOLD);
      uiText(r, FONT_SMALL, 18, y + 25, sub, sw - 32, sel ? !tc : tc);
    } else {
      uiText(r, FONT_SMALL, 14, uiCenterY(r, FONT_SMALL, y, lineH - 3), title, sw / 2 - 18, sel ? !tc : tc, EpdFontFamily::BOLD);
      uiRightText(r, FONT_SMALL, sw - 14, uiCenterY(r, FONT_SMALL, y, lineH - 3), sub, sel ? !tc : tc, EpdFontFamily::REGULAR, sw / 2 - 18);
    }
  }

  uiDrawBottomBar(r, "Connect", "Edit", "Home", "Delete");
}

static void openEditorForSlot(int slot) {
  termEditSlot = slot;
  editDraft = gConfig.terminals[slot];
  if (!editDraft.used) {
    editDraft.used = true;
    snprintf(editDraft.name, sizeof(editDraft.name), "Server %d", slot + 1);
    editDraft.proto = TermProto::SSH;
    editDraft.port = 22;
  }
  termEditField = 0;
  gScreen = AppScreen::TERMINAL_EDIT;
  gScreenDirty = true;
}

void handleTerminalListTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) {
      if (gConfig.terminals[termListSel].used && gConfig.terminals[termListSel].host[0]) {
        startSession(gConfig.terminals[termListSel]);
      } else {
        openEditorForSlot(termListSel);
      }
    } else if (bar == 1) {
      openEditorForSlot(termListSel);
    } else if (bar == 2) {
      gScreen = AppScreen::HOME;
      gScreenDirty = true;
    } else if (bar == 3) {
      gConfig.terminals[termListSel] = TerminalProfile{};
      storageSaveTerminals(gConfig);
      gScreenDirty = true;
    }
    return;
  }

  const int listTop = STATUS_BAR_H + 8;
  const int lineH = (r.getScreenHeight() >= 600) ? 46 : 36;
  int maxVis = (r.getScreenHeight() - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;
  int startIdx = (termListSel >= maxVis) ? (termListSel - maxVis + 1) : 0;
  if (y >= listTop && y < r.getScreenHeight() - BOTTOM_BAR_H) {
    int idx = startIdx + (y - listTop) / lineH;
    if (idx >= 0 && idx < MAX_TERMINAL_PROFILES) {
      if (idx == termListSel && gConfig.terminals[idx].used && gConfig.terminals[idx].host[0]) {
        startSession(gConfig.terminals[idx]);
      } else {
        termListSel = idx;
        if (!gConfig.terminals[idx].used) openEditorForSlot(idx);
        else gScreenDirty = true;
      }
    }
  }
}

void handleTerminalListKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  if (ev.hidCode == HID_KEY_ESCAPE) { gScreen = AppScreen::HOME; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_UP) {
    termListSel = (termListSel + MAX_TERMINAL_PROFILES - 1) % MAX_TERMINAL_PROFILES;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_DOWN) {
    termListSel = (termListSel + 1) % MAX_TERMINAL_PROFILES;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
    if (gConfig.terminals[termListSel].used && gConfig.terminals[termListSel].host[0]) {
      startSession(gConfig.terminals[termListSel]);
    } else {
      openEditorForSlot(termListSel);
    }
  } else if (ev.ascii == 'e' || ev.ascii == 'E') {
    openEditorForSlot(termListSel);
  }
}

static const char* EDIT_LABELS[6] = {
  "Name", "Protocol", "Host / IP", "Port", "Username", "Password"
};

void drawTerminalEditScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);
  char hdr[40];
  snprintf(hdr, sizeof(hdr), "Edit Slot #%d", termEditSlot + 1);
  uiDrawStatusBar(r, gpio, hdr);

  const int listTop = STATUS_BAR_H + 12;
  const int lineH = 42;

  for (int i = 0; i < 6; i++) {
    int y = listTop + i * lineH;
    bool sel = (i == termEditField);
    if (sel) uiFillRect(r, 6, y, sw - 12, lineH - 4, tc);
    else r.drawRect(6, y, sw - 12, lineH - 4, tc);

    int ty = uiCenterY(r, FONT_UI, y, lineH - 4);
    uiText(r, FONT_UI, 14, ty, EDIT_LABELS[i], 122, sel ? !tc : tc, EpdFontFamily::BOLD);

    char val[80] = "";
    switch (i) {
      case 0: strncpy(val, editDraft.name, sizeof(val) - 1); break;
      case 1: strcpy(val, editDraft.proto == TermProto::SSH ? "SSH2" : "Telnet"); break;
      case 2: strncpy(val, editDraft.host, sizeof(val) - 1); break;
      case 3: snprintf(val, sizeof(val), "%u", (unsigned)editDraft.port); break;
      case 4: strncpy(val, editDraft.user, sizeof(val) - 1); break;
      case 5: {
        size_t n = strlen(editDraft.pass);
        if (n > 20) n = 20;
        memset(val, '*', n);
        val[n] = '\0';
        break;
      }
    }
    uiRightText(r, FONT_UI, sw - 14, ty, val[0] ? val : "<tap to set>", sel ? !tc : tc, EpdFontFamily::REGULAR, sw - 154);
  }

  uiDrawBottomBar(r, "Save", "Save+Conn", "Cancel", "Edit");
}

static void editField(int f) {
  switch (f) {
    case 0:
      gTextInput.open("Profile Name", editDraft.name, false, [](const std::string& v) {
        strncpy(editDraft.name, v.c_str(), sizeof(editDraft.name) - 1);
      });
      break;
    case 1:
      editDraft.proto = (editDraft.proto == TermProto::SSH) ? TermProto::TELNET : TermProto::SSH;
      if (editDraft.proto == TermProto::SSH && editDraft.port == 23) editDraft.port = 22;
      if (editDraft.proto == TermProto::TELNET && editDraft.port == 22) editDraft.port = 23;
      gScreenDirty = true;
      break;
    case 2:
      gTextInput.open("Host or Tailscale IP", editDraft.host, false, [](const std::string& v) {
        strncpy(editDraft.host, v.c_str(), sizeof(editDraft.host) - 1);
      });
      break;
    case 3: {
      char pbuf[12];
      snprintf(pbuf, sizeof(pbuf), "%u", (unsigned)editDraft.port);
      gTextInput.open("Port (e.g. 22)", pbuf, false, [](const std::string& v) {
        int p = atoi(v.c_str());
        if (p > 0 && p <= 65535) editDraft.port = (uint16_t)p;
      });
      break;
    }
    case 4:
      gTextInput.open("Username", editDraft.user, false, [](const std::string& v) {
        strncpy(editDraft.user, v.c_str(), sizeof(editDraft.user) - 1);
      });
      break;
    case 5:
      gTextInput.open("Password", editDraft.pass, true, [](const std::string& v) {
        strncpy(editDraft.pass, v.c_str(), sizeof(editDraft.pass) - 1);
      });
      break;
  }
}

void handleTerminalEditTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) {
      gConfig.terminals[termEditSlot] = editDraft;
      storageSaveTerminals(gConfig);
      gScreen = AppScreen::TERMINAL_LIST;
      gScreenDirty = true;
    } else if (bar == 1) {
      gConfig.terminals[termEditSlot] = editDraft;
      storageSaveTerminals(gConfig);
      if (editDraft.host[0]) startSession(editDraft);
    } else if (bar == 2) {
      gScreen = AppScreen::TERMINAL_LIST;
      gScreenDirty = true;
    } else if (bar == 3) {
      editField(termEditField);
    }
    return;
  }

  const int listTop = STATUS_BAR_H + 12;
  const int lineH = 42;
  if (y >= listTop && y < listTop + 6 * lineH) {
    int f = (y - listTop) / lineH;
    if (f >= 0 && f < 6) {
      termEditField = f;
      editField(f);
    }
  }
}

void handleTerminalEditKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  if (ev.hidCode == HID_KEY_ESCAPE) { gScreen = AppScreen::TERMINAL_LIST; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_UP) { termEditField = (termEditField + 5) % 6; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_DOWN || ev.hidCode == HID_KEY_TAB) { termEditField = (termEditField + 1) % 6; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') { editField(termEditField); }
}

void drawTerminalSessionScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  const int termTop = STATUS_BAR_H + 4;
  const int lineH = 18;
  const int maxRows = (sh - termTop - BOTTOM_BAR_H - 4) / lineH;
  const int maxW = sw - 12;

  // Keep SSH PTY size synchronized with current screen orientation!
  int cols = maxW / 8;
  if (cols < 30) cols = 30;
  activePtyCols = cols;
  activePtyRows = (maxRows > 8) ? maxRows : 8;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);

  xSemaphoreTake(termMutex, portMAX_DELAY);
  std::string statusSnap = termStatus;
  char hdr[64];
  snprintf(hdr, sizeof(hdr), "%s (%s)",
           activeProfile.name[0] ? activeProfile.name : activeProfile.host,
           statusSnap.c_str());
  uiDrawStatusBar(r, gpio, hdr);

  int total = (int)termLines.size() + 1;
  if (scrollOffset > total - maxRows) scrollOffset = (total > maxRows) ? (total - maxRows) : 0;
  if (scrollOffset < 0) scrollOffset = 0;

  int endIdx = total - scrollOffset;
  int startIdx = endIdx - maxRows;
  if (startIdx < 0) startIdx = 0;

  for (int row = 0; row < maxRows && (startIdx + row) < endIdx; row++) {
    int lineIdx = startIdx + row;
    int y = termTop + row * lineH;
    const std::string& line = (lineIdx < (int)termLines.size()) ? termLines[lineIdx] : curLine;
    int drawnW = drawUtf8Mono(r, 6, y, line.c_str(), maxW, tc);

    if (lineIdx == (int)termLines.size() && sessionConnected) {
      uiFillRect(r, 6 + drawnW, y, 8, 16, tc);
    }
  }
  xSemaphoreGive(termMutex);

  uiDrawBottomBar(r, "Ctrl+C", "Type Cmd", "Tab/Esc", "Close");
}

void handleTerminalSessionTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) {
      char ctrlC = 0x03;
      txSendBytes(&ctrlC, 1);
    } else if (bar == 1) {
      gTextInput.open("Send Command", "", false, [](const std::string& cmd) {
        txSendBytes(cmd.c_str(), cmd.size());
        char cr = '\r';
        txSendBytes(&cr, 1);
      });
    } else if (bar == 2) {
      char tab = '\t';
      txSendBytes(&tab, 1);
    } else if (bar == 3) {
      terminalDisconnect();
      gScreen = AppScreen::TERMINAL_LIST;
      gScreenDirty = true;
    }
    return;
  }

  int midY = (STATUS_BAR_H + (r.getScreenHeight() - BOTTOM_BAR_H)) / 2;
  xSemaphoreTake(termMutex, portMAX_DELAY);
  if (y < midY) scrollOffset += 6;
  else scrollOffset = (scrollOffset > 6) ? (scrollOffset - 6) : 0;
  xSemaphoreGive(termMutex);
  gScreenDirty = true;
}

void handleTerminalSessionKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  if (!sessionRunning) {
    if (ev.hidCode == HID_KEY_ESCAPE) {
      gScreen = AppScreen::TERMINAL_LIST;
      gScreenDirty = true;
    }
    return;
  }

  if (ev.hidCode == HID_KEY_PGUP) {
    xSemaphoreTake(termMutex, portMAX_DELAY);
    scrollOffset += 10;
    xSemaphoreGive(termMutex);
    gScreenDirty = true;
    return;
  }
  if (ev.hidCode == HID_KEY_PGDN) {
    xSemaphoreTake(termMutex, portMAX_DELAY);
    scrollOffset = (scrollOffset > 10) ? (scrollOffset - 10) : 0;
    xSemaphoreGive(termMutex);
    gScreenDirty = true;
    return;
  }

  switch (ev.hidCode) {
    case HID_KEY_UP:       txSendBytes("\x1b[A", 3); return;
    case HID_KEY_DOWN:     txSendBytes("\x1b[B", 3); return;
    case HID_KEY_RIGHT:    txSendBytes("\x1b[C", 3); return;
    case HID_KEY_LEFT:     txSendBytes("\x1b[D", 3); return;
    case HID_KEY_HOME:     txSendBytes("\x1b[H", 3); return;
    case HID_KEY_END:      txSendBytes("\x1b[F", 3); return;
    case HID_KEY_DELETE:   txSendBytes("\x1b[3~", 4); return;
    case HID_KEY_ENTER:    { char c = '\r'; txSendBytes(&c, 1); return; }
    case HID_KEY_BACKSPACE:{ char c = 0x7F; txSendBytes(&c, 1); return; }
    case HID_KEY_TAB:      { char c = '\t'; txSendBytes(&c, 1); return; }
    case HID_KEY_ESCAPE:   { char c = 0x1B; txSendBytes(&c, 1); return; }
    default: break;
  }
  if (ev.ascii != 0) txSendBytes(&ev.ascii, 1);
}
