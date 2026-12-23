#include "mp3_app.h"
#include "usb_dac.h"
#include "ota_update.h"
#include "ui_core.h"
#include "korean_font.h"
#include "storage_mgr.h"
#include "wifi_mgr.h"
#include "tailscale_mgr.h"
#include "screensaver.h"

#define MINIMP3_IMPLEMENTATION
#include <minimp3.h>

#include <Arduino.h>
#include <WiFi.h>
#include <SDCardManager.h>
#include <esp_http_server.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

// ===========================================================================
// Data Types & State
// ===========================================================================

enum class Mp3Repeat : uint8_t {
  OFF = 0,
  ALL = 1,
  ONE = 2
};

enum class Mp3OutputPref : uint8_t {
  AUTO = 0,  // USB DAC first if plugged in, else Wi-Fi Web Stream
  USB = 1,   // Force USB-C DAC Host mode
  WIFI = 2   // Force Wi-Fi Web Streamer
};

enum class Mp3View : uint8_t {
  PLAYER = 0,   // Classic iPod Now Playing + Click Wheel
  BROWSER = 1,  // /MUSIC folder & track browser
  WIFI_QR = 2   // QR code + URL for Wi-Fi audio receiver
};

struct Mp3TrackInfo {
  std::string path;      // Full SD path e.g. "/MUSIC/Jazz/01.mp3"
  std::string filename;  // Display filename without .mp3
  std::string title;     // Parsed ID3 title or filename
  std::string artist;    // Parsed ID3 artist or folder name
  uint32_t fileSize = 0;
};

struct BrowserItem {
  bool isDir = false;
  std::string name;
  std::string fullPath;
  int trackCount = 0;
};

// Playback state (guarded by mp3Mutex when accessed by decoder/HTTP tasks)
static SemaphoreHandle_t mp3Mutex = nullptr;
static Mp3View curView = Mp3View::PLAYER;
static Mp3OutputPref outPref = Mp3OutputPref::AUTO;
static Mp3Repeat repeatMode = Mp3Repeat::ALL;
static bool shuffleMode = false;
static int volumePct = 80;

static std::string activeFolder = "/MUSIC";
static std::string activeFolderLabel = "MUSIC";
static std::vector<Mp3TrackInfo> playlist;
static std::vector<int> playOrder;  // Indices into playlist
static int orderPos = 0;            // Current position in playOrder

static volatile bool playing = false;
static volatile bool paused = false;
static volatile uint32_t trackSeq = 0;       // Increments on every track change
static volatile bool trackChangedLock = false;
static volatile bool pendingNextTrack = false;
static volatile bool pendingPrevTrack = false;
static volatile bool pendingTogglePlay = false;
static volatile bool pendingTrackEnded = false;
static volatile bool pendingWifiSyncPos = false;
static volatile int wifiReportedPosMs = 0;
static volatile int wifiReportedDurSec = 0;

static volatile uint32_t decodedElapsedSec = 0;
static volatile uint32_t estimatedDurSec = 0;
static uint32_t playBasePosMs = 0;
static unsigned long playBaseTickMs = 0;
static unsigned long lastUiTickMs = 0;
static unsigned long lastElapsedShown = 999999;

// Synced LRC lyrics state (loaded from matching .lrc file alongside .mp3)
struct LrcLine {
  uint32_t timeMs = 0;
  std::string text;
};
static std::vector<LrcLine> curLyrics;
static int curLyricIdx = -1;
static unsigned long lastLyricRefreshMs = 0;

// Folder browser state
static std::string browseDir = "/MUSIC";
static std::vector<BrowserItem> browserItems;
static int browserSel = 0;
static bool browserScanned = false;

// SPI2-safe 256 KB PSRAM raw-MP3 ring buffer (main loop reads SD -> Core 0 decodes PSRAM!)
static constexpr size_t MP3_RING_SIZE = 262144;
static uint8_t* mp3Ring = nullptr;
static volatile size_t mp3RingHead = 0;
static volatile size_t mp3RingTail = 0;
static volatile bool mp3Eof = false;
static volatile bool mp3ResetDecoder = false;
static FsFile playFile;
static bool playFileOpen = false;
static TaskHandle_t decTaskHandle = nullptr;
static volatile bool decTaskRunning = false;

// Wi-Fi HTTP Audio Stream Server (port 8082) + SPI2-safe 32 KB SD bridge
static httpd_handle_t mp3Httpd = nullptr;
static constexpr size_t HTTP_CHUNK_SZ = 32768;
static uint8_t* httpChunkBuf = nullptr;
static SemaphoreHandle_t httpReadReqSem = nullptr;
static SemaphoreHandle_t httpReadDoneSem = nullptr;
static volatile bool httpReadPending = false;
static std::string httpReqPath;
static uint32_t httpReqOffset = 0;
static size_t httpReqLen = 0;
static int httpReadResult = 0;
static uint32_t httpFileTotalSize = 0;
static FsFile httpSdFile;
static std::string httpSdOpenPath;

static char mp3ShortBuf[28] = "iPod / SD";

// ===========================================================================
// Helpers: String, UTF-8, ID3 Tag Reader, Shuffle Order
// ===========================================================================

static bool endsWithMp3(const std::string& name) {
  if (name.size() < 5 || name[0] == '.') return false;
  std::string ext = name.substr(name.size() - 4);
  for (char& c : ext) c = (char)tolower((unsigned char)c);
  return ext == ".mp3";
}

static std::string stripMp3Ext(const std::string& name) {
  if (name.size() > 4) return name.substr(0, name.size() - 4);
  return name;
}

static std::string folderBaseName(const std::string& path) {
  if (path.empty() || path == "/") return "MUSIC";
  size_t pos = path.find_last_of('/');
  if (pos == std::string::npos || pos + 1 >= path.size()) return path;
  return path.substr(pos + 1);
}

static int measureUtf8Px(const char* s) {
  if (!s) return 0;
  int px = 0;
  const char* p = s;
  while (*p) {
    uint32_t cp = nextUtf8Codepoint(p);
    px += (cp >= 0x80 && koreanFontLoaded()) ? 16 : 8;
  }
  return px;
}

static void drawCenteredUtf8(GfxRenderer& r, int x, int y, int w, const char* s,
                             bool color, int scale = 1) {
  if (!s || !s[0]) return;
  int px = measureUtf8Px(s) * scale;
  int tx = x + (w - px) / 2;
  if (tx < x + 6) tx = x + 6;
  drawUtf8MonoScaled(r, tx, y, s, w - 12, color, scale);
}

static std::string decodeId3Text(const uint8_t* data, size_t len) {
  if (!data || len < 2) return "";
  uint8_t enc = data[0];
  const uint8_t* p = data + 1;
  size_t n = len - 1;
  std::string out;

  if (enc == 0 || enc == 3) {
    // ISO-8859-1 or UTF-8
    while (n > 0 && p[n - 1] == 0) n--;
    out.assign((const char*)p, n);
  } else if ((enc == 1 || enc == 2) && n >= 2) {
    // UTF-16 (with or without BOM) -> UTF-8
    bool le = (enc == 1);
    size_t off = 0;
    if (enc == 1 && n >= 2) {
      if (p[0] == 0xFF && p[1] == 0xFE) { le = true; off = 2; }
      else if (p[0] == 0xFE && p[1] == 0xFF) { le = false; off = 2; }
    } else if (enc == 2) {
      le = false;
    }
    for (size_t i = off; i + 1 < n; i += 2) {
      uint16_t cp = le ? (uint16_t)(p[i] | (p[i + 1] << 8))
                       : (uint16_t)((p[i] << 8) | p[i + 1]);
      if (cp == 0) break;
      if (cp < 0x80) {
        out.push_back((char)cp);
      } else if (cp < 0x800) {
        out.push_back((char)(0xC0 | (cp >> 6)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
      } else {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
      }
    }
  }
  while (!out.empty() && (out.back() == ' ' || out.back() == '\0')) out.pop_back();
  return out;
}

// Fast ID3v2 header peek (reads only first <= 2048 bytes of file; SPI-safe on main thread)
static void parseQuickId3(FsFile& f, Mp3TrackInfo& info) {
  uint8_t hdr[10];
  f.seekSet(0);
  if (f.read(hdr, 10) != 10) return;
  if (hdr[0] != 'I' || hdr[1] != 'D' || hdr[2] != '3') return;
  uint8_t ver = hdr[3];
  if (ver < 3 || ver > 4) return;
  uint32_t tagSz = ((uint32_t)(hdr[6] & 0x7F) << 21) |
                   ((uint32_t)(hdr[7] & 0x7F) << 14) |
                   ((uint32_t)(hdr[8] & 0x7F) << 7) |
                   (uint32_t)(hdr[9] & 0x7F);
  uint32_t limit = (tagSz > 2048) ? 2048 : tagSz;
  uint8_t buf[2048];
  int got = f.read(buf, limit);
  if (got < 12) return;

  int pos = 0;
  while (pos + 10 < got) {
    if (buf[pos] == 0) break;
    uint32_t fsz = (ver == 4)
                       ? (((uint32_t)(buf[pos + 4] & 0x7F) << 21) |
                          ((uint32_t)(buf[pos + 5] & 0x7F) << 14) |
                          ((uint32_t)(buf[pos + 6] & 0x7F) << 7) |
                          (uint32_t)(buf[pos + 7] & 0x7F))
                       : (((uint32_t)buf[pos + 4] << 24) |
                          ((uint32_t)buf[pos + 5] << 16) |
                          ((uint32_t)buf[pos + 6] << 8) |
                          (uint32_t)buf[pos + 7]);
    if (fsz == 0 || pos + 10 + (int)fsz > got) break;
    if (memcmp(buf + pos, "TIT2", 4) == 0 && info.title.empty()) {
      info.title = decodeId3Text(buf + pos + 10, fsz);
    } else if (memcmp(buf + pos, "TPE1", 4) == 0 && info.artist.empty()) {
      info.artist = decodeId3Text(buf + pos + 10, fsz);
    }
    pos += 10 + (int)fsz;
    if (!info.title.empty() && !info.artist.empty()) break;
  }
}

static void rebuildPlayOrder(int keepPlaylistIdx) {
  playOrder.clear();
  int n = (int)playlist.size();
  if (n == 0) {
    orderPos = 0;
    return;
  }
  playOrder.reserve(n);
  for (int i = 0; i < n; i++) playOrder.push_back(i);

  if (shuffleMode && n > 1) {
    // Fisher-Yates shuffle
    for (int i = n - 1; i > 0; i--) {
      int j = (int)(esp_random() % (uint32_t)(i + 1));
      std::swap(playOrder[i], playOrder[j]);
    }
    // Keep currently playing track at position 0 so toggling shuffle never jumps
    if (keepPlaylistIdx >= 0 && keepPlaylistIdx < n) {
      for (int i = 0; i < n; i++) {
        if (playOrder[i] == keepPlaylistIdx) {
          std::swap(playOrder[0], playOrder[i]);
          break;
        }
      }
      orderPos = 0;
    } else {
      orderPos = 0;
    }
  } else {
    orderPos = (keepPlaylistIdx >= 0 && keepPlaylistIdx < n) ? keepPlaylistIdx : 0;
  }
}

static const Mp3TrackInfo* currentTrackPtr() {
  if (playlist.empty() || playOrder.empty()) return nullptr;
  if (orderPos < 0 || orderPos >= (int)playOrder.size()) orderPos = 0;
  int idx = playOrder[orderPos];
  if (idx < 0 || idx >= (int)playlist.size()) return nullptr;
  return &playlist[idx];
}

// ===========================================================================
// Folder Scanning & Playlist Loading (/MUSIC)
// ===========================================================================

static int countMp3InFolder(const std::string& dirPath) {
  FsFile d;
  if (!SdMan.openFileForRead("MP3", dirPath.c_str(), d)) return 0;
  FsFile e;
  char nb[96];
  int cnt = 0;
  while (e.openNext(&d, O_RDONLY)) {
    if (!e.isDir()) {
      e.getName(nb, sizeof(nb));
      if (endsWithMp3(nb)) cnt++;
    }
    e.close();
  }
  d.close();
  return cnt;
}

static void scanBrowserDir(std::string dirPath) {
  browseDir = dirPath;
  browserItems.clear();
  browserSel = 0;
  browserScanned = true;

  if (!storageIsSdReady()) return;
  if (!SdMan.exists("/MUSIC")) SdMan.mkdir("/MUSIC");

  FsFile d;
  if (!SdMan.openFileForRead("MP3", dirPath.c_str(), d)) return;

  std::vector<BrowserItem> dirs;
  std::vector<BrowserItem> files;
  FsFile e;
  char nb[128];
  while (e.openNext(&d, O_RDONLY)) {
    e.getName(nb, sizeof(nb));
    std::string nm = nb;
    if (!nm.empty() && nm[0] != '.') {
      std::string full = (dirPath == "/") ? ("/" + nm) : (dirPath + "/" + nm);
      if (e.isDir()) {
        BrowserItem bi;
        bi.isDir = true;
        bi.name = nm;
        bi.fullPath = full;
        bi.trackCount = 0;
        dirs.push_back(std::move(bi));
      } else if (endsWithMp3(nm)) {
        BrowserItem bi;
        bi.isDir = false;
        bi.name = stripMp3Ext(nm);
        bi.fullPath = full;
        files.push_back(std::move(bi));
      }
    }
    e.close();
  }
  d.close();

  std::sort(dirs.begin(), dirs.end(), [](const BrowserItem& a, const BrowserItem& b) {
    return a.name < b.name;
  });
  std::sort(files.begin(), files.end(), [](const BrowserItem& a, const BrowserItem& b) {
    return a.name < b.name;
  });

  // Count MP3s per subfolder (quick pass)
  for (auto& di : dirs) {
    di.trackCount = countMp3InFolder(di.fullPath);
  }

  for (auto& di : dirs) browserItems.push_back(std::move(di));
  for (auto& fi : files) browserItems.push_back(std::move(fi));
}

// ===========================================================================
// PSRAM Raw MP3 Ring Buffer & Core-0 Decoder Task (USB DAC Playback)
// ===========================================================================

static inline size_t mp3RingUsed() {
  size_t h = mp3RingHead, t = mp3RingTail;
  return (h >= t) ? (h - t) : (MP3_RING_SIZE - t + h);
}

static inline size_t mp3RingFree() {
  return MP3_RING_SIZE - 1 - mp3RingUsed();
}

static void mp3RingClear() {
  mp3RingTail = mp3RingHead;
  mp3Eof = false;
  mp3ResetDecoder = true;
}

static size_t mp3RingPeek(uint8_t* dst, size_t maxLen) {
  size_t avail = mp3RingUsed();
  size_t n = (avail < maxLen) ? avail : maxLen;
  size_t t = mp3RingTail;
  size_t first = MP3_RING_SIZE - t;
  if (first > n) first = n;
  memcpy(dst, mp3Ring + t, first);
  if (n > first) memcpy(dst + first, mp3Ring, n - first);
  return n;
}

static void mp3RingConsume(size_t n) {
  size_t avail = mp3RingUsed();
  if (n > avail) n = avail;
  mp3RingTail = (mp3RingTail + n) % MP3_RING_SIZE;
}

static void mp3RingPush(const uint8_t* src, size_t len) {
  size_t h = mp3RingHead;
  size_t first = MP3_RING_SIZE - h;
  if (first > len) first = len;
  memcpy(mp3Ring + h, src, first);
  if (len > first) memcpy(mp3Ring, src + first, len - first);
  mp3RingHead = (h + len) % MP3_RING_SIZE;
}

static bool isUsingUsbDac() {
  if (outPref == Mp3OutputPref::USB) return true;
  if (outPref == Mp3OutputPref::WIFI) return false;
  return usbDacIsConnected();
}

static void mp3DecoderTask(void*) {
  // Allocate minimp3 state + decode buffers in PSRAM (zero internal heap bloat!)
  mp3dec_t* dec = (mp3dec_t*)heap_caps_malloc(sizeof(mp3dec_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  int16_t* pcm = (int16_t*)heap_caps_malloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t),
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  static constexpr size_t IN_BUF_SZ = 8192;
  uint8_t* inBuf = (uint8_t*)heap_caps_malloc(IN_BUF_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!dec || !pcm || !inBuf) {
    if (dec) free(dec);
    if (pcm) free(pcm);
    if (inBuf) free(inBuf);
    decTaskRunning = false;
    vTaskDelete(nullptr);
    return;
  }
  mp3dec_init(dec);
  uint64_t totalSamples = 0;
  int lastRate = 44100;

  while (decTaskRunning) {
    if (mp3ResetDecoder) {
      mp3ResetDecoder = false;
      mp3dec_init(dec);
      usbDacFlush();
      totalSamples = 0;
      decodedElapsedSec = 0;
    }

    if (!playing || paused || !usbDacIsConnected() || !isUsingUsbDac()) {
      vTaskDelay(pdMS_TO_TICKS(25));
      continue;
    }

    size_t avail = mp3RingUsed();
    if (avail == 0) {
      if (mp3Eof) {
        // Wait for DAC PCM buffer to drain then advance track
        vTaskDelay(pdMS_TO_TICKS(180));
        if (playing && !paused && mp3Eof && mp3RingUsed() == 0) {
          pendingTrackEnded = true;
          vTaskDelay(pdMS_TO_TICKS(100));
        }
      } else {
        vTaskDelay(pdMS_TO_TICKS(10));
      }
      continue;
    }

    if (avail < 2048 && !mp3Eof) {
      vTaskDelay(pdMS_TO_TICKS(8));
      continue;
    }

    size_t peeked = mp3RingPeek(inBuf, IN_BUF_SZ);
    mp3dec_frame_info_t info = {};
    int samples = mp3dec_decode_frame(dec, inBuf, (int)peeked, pcm, &info);
    if (info.frame_bytes > 0) {
      mp3RingConsume((size_t)info.frame_bytes);
    } else if (peeked > 0) {
      // Skip non-MP3 / ID3 padding bytes
      mp3RingConsume(peeked > 512 ? 512 : peeked);
    }

    if (samples > 0 && info.hz > 0 && info.channels > 0) {
      lastRate = info.hz;
      totalSamples += (uint64_t)samples;
      decodedElapsedSec = (uint32_t)(totalSamples / (uint64_t)lastRate);

      // Estimate duration from frame bitrate + current file size once
      if (estimatedDurSec == 0 && info.bitrate_kbps > 0) {
        xSemaphoreTake(mp3Mutex, portMAX_DELAY);
        const Mp3TrackInfo* tr = currentTrackPtr();
        uint32_t fsz = tr ? tr->fileSize : 0;
        xSemaphoreGive(mp3Mutex);
        if (fsz > 0) {
          estimatedDurSec = (uint32_t)(((uint64_t)fsz * 8ULL) / ((uint64_t)info.bitrate_kbps * 1000ULL));
        }
      }

      // Feed PCM to USB DAC ring buffer (wait smoothly when DAC buffer is full)
      size_t offset = 0;
      while (offset < (size_t)samples && playing && !paused &&
             !mp3ResetDecoder && usbDacIsConnected()) {
        size_t pushed = usbDacWritePcm(pcm + offset * (size_t)info.channels,
                                       (size_t)samples - offset,
                                       info.hz, info.channels, volumePct);
        offset += pushed;
        if (offset < (size_t)samples) {
          vTaskDelay(pdMS_TO_TICKS(4));
        }
      }
    }
  }

  free(dec);
  free(pcm);
  free(inBuf);
  decTaskHandle = nullptr;
  vTaskDelete(nullptr);
}

// ===========================================================================
// Track Switching & SD File Management (Called ONLY on main thread when !spiBusy)
// ===========================================================================

static void closePlayFile() {
  if (playFileOpen) {
    playFile.close();
    playFileOpen = false;
  }
}

static uint32_t getPlaybackPosMs() {
  if (playing && !paused) {
    uint32_t pos = playBasePosMs + (uint32_t)(millis() - playBaseTickMs);
    if (estimatedDurSec > 0) {
      uint32_t cap = (estimatedDurSec + 2u) * 1000u;
      if (pos > cap) pos = cap;
    }
    return pos;
  }
  return playBasePosMs;
}

static void loadLrcForTrack(const std::string& mp3Path) {
  std::vector<LrcLine> parsed;
  int32_t offsetMs = 0;

  if (storageIsSdReady() && mp3Path.size() > 4) {
    std::string base = mp3Path.substr(0, mp3Path.size() - 4);
    std::string lrcPath = base + ".lrc";
    FsFile f;
    bool opened = SdMan.openFileForRead("MP3L", lrcPath.c_str(), f);
    if (!opened) {
      lrcPath = base + ".LRC";
      opened = SdMan.openFileForRead("MP3L", lrcPath.c_str(), f);
    }
    if (opened) {
      uint32_t fsz = (uint32_t)f.fileSize();
      if (fsz > 32768) fsz = 32768;
      char* buf = (char*)heap_caps_malloc(fsz + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (!buf) buf = (char*)malloc(fsz + 1);
      if (buf) {
        int n = f.read((uint8_t*)buf, fsz);
        if (n > 0) {
          buf[n] = '\0';
          const char* p = buf;
          // Strip UTF-8 BOM if present
          if (n >= 3 && (uint8_t)p[0] == 0xEF && (uint8_t)p[1] == 0xBB && (uint8_t)p[2] == 0xBF) {
            p += 3;
          }
          while (*p) {
            const char* eol = p;
            while (*eol && *eol != '\n' && *eol != '\r') eol++;
            std::string line(p, (size_t)(eol - p));
            p = eol;
            while (*p == '\r' || *p == '\n') p++;

            // Parse optional [offset:+/-ms] metadata tag
            if (line.size() > 9 && strncasecmp(line.c_str(), "[offset:", 8) == 0) {
              offsetMs = atoi(line.c_str() + 8);
              continue;
            }

            // Collect one or more [mm:ss.xx] / [mm:ss.xxx] / [mm:ss] timestamps at start of line
            std::vector<uint32_t> stamps;
            size_t pos = 0;
            while (pos < line.size() && line[pos] == '[') {
              size_t close = line.find(']', pos + 1);
              if (close == std::string::npos) break;
              std::string tag = line.substr(pos + 1, close - pos - 1);
              unsigned mm = 0, ss = 0;
              size_t colon = tag.find(':');
              if (colon != std::string::npos && colon >= 1 && colon <= 3 &&
                  tag[0] >= '0' && tag[0] <= '9') {
                mm = (unsigned)atoi(tag.substr(0, colon).c_str());
                std::string secPart = tag.substr(colon + 1);
                size_t dot = secPart.find('.');
                if (dot == std::string::npos) dot = secPart.find(':');
                uint32_t fracMs = 0;
                if (dot != std::string::npos) {
                  ss = (unsigned)atoi(secPart.substr(0, dot).c_str());
                  std::string frac = secPart.substr(dot + 1);
                  if (frac.size() == 1) fracMs = (uint32_t)atoi(frac.c_str()) * 100u;
                  else if (frac.size() == 2) fracMs = (uint32_t)atoi(frac.c_str()) * 10u;
                  else if (frac.size() >= 3) fracMs = (uint32_t)atoi(frac.substr(0, 3).c_str());
                } else {
                  ss = (unsigned)atoi(secPart.c_str());
                }
                stamps.push_back((uint32_t)mm * 60000u + (uint32_t)ss * 1000u + fracMs);
                pos = close + 1;
              } else {
                break;
              }
            }
            if (!stamps.empty()) {
              std::string text = line.substr(pos);
              while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.erase(text.begin());
              while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.pop_back();
              for (uint32_t st : stamps) {
                int32_t adj = (int32_t)st + offsetMs;
                if (adj < 0) adj = 0;
                LrcLine ll;
                ll.timeMs = (uint32_t)adj;
                ll.text = text;
                parsed.push_back(std::move(ll));
              }
            }
          }
        }
        free(buf);
      }
      f.close();
      if (!parsed.empty()) {
        std::stable_sort(parsed.begin(), parsed.end(), [](const LrcLine& a, const LrcLine& b) {
          return a.timeMs < b.timeMs;
        });
        Serial.printf("[MP3] Loaded %u LRC lines from %s\n", (unsigned)parsed.size(), lrcPath.c_str());
      }
    }
  }

  xSemaphoreTake(mp3Mutex, portMAX_DELAY);
  curLyrics = std::move(parsed);
  curLyricIdx = -1;
  xSemaphoreGive(mp3Mutex);
  lastLyricRefreshMs = 0;
}

static void openCurrentTrackForPlayback(bool autoPlay) {
  closePlayFile();
  mp3RingClear();
  decodedElapsedSec = 0;
  estimatedDurSec = 0;
  wifiReportedPosMs = 0;
  wifiReportedDurSec = 0;
  playBasePosMs = 0;
  playBaseTickMs = millis();
  lastElapsedShown = 999999;

  xSemaphoreTake(mp3Mutex, portMAX_DELAY);
  const Mp3TrackInfo* tr = currentTrackPtr();
  std::string path = tr ? tr->path : "";
  uint32_t fsz = tr ? tr->fileSize : 0;
  trackSeq = trackSeq + 1;
  xSemaphoreGive(mp3Mutex);

  if (path.empty()) {
    playing = false;
    paused = false;
    return;
  }

  // Fallback rough duration estimate at 160 kbps until MP3 header / browser reports exact duration
  if (fsz > 0) estimatedDurSec = fsz / 20000;

  if (storageIsSdReady() && SdMan.openFileForRead("MP3", path.c_str(), playFile)) {
    playFileOpen = true;
    mp3Eof = false;
  } else {
    mp3Eof = true;
  }

  // Load matching .lrc synced lyrics file if present alongside the .mp3
  loadLrcForTrack(path);

  playing = autoPlay;
  paused = !autoPlay;
  playBasePosMs = 0;
  playBaseTickMs = millis();
  trackChangedLock = true;
  gScreenDirty = true;
  Serial.printf("[MP3] Track #%u: %s (%s)\n", (unsigned)trackSeq, path.c_str(), autoPlay ? "PLAY" : "PAUSE");
}

static void selectFolderAndTrack(std::string folderPath, std::string chosenFullPath) {
  std::vector<Mp3TrackInfo> loaded;
  if (!storageIsSdReady()) return;

  FsFile d;
  if (!SdMan.openFileForRead("MP3", folderPath.c_str(), d)) return;
  FsFile e;
  char nb[128];
  std::string fLabel = folderBaseName(folderPath);

  while (e.openNext(&d, O_RDONLY)) {
    if (!e.isDir()) {
      e.getName(nb, sizeof(nb));
      std::string nm = nb;
      if (endsWithMp3(nm)) {
        Mp3TrackInfo ti;
        ti.path = (folderPath == "/") ? ("/" + nm) : (folderPath + "/" + nm);
        ti.filename = stripMp3Ext(nm);
        ti.fileSize = (uint32_t)e.fileSize();
        parseQuickId3(e, ti);
        if (ti.title.empty()) ti.title = ti.filename;
        if (ti.artist.empty()) ti.artist = fLabel;
        loaded.push_back(std::move(ti));
      }
    }
    e.close();
  }
  d.close();

  std::sort(loaded.begin(), loaded.end(), [](const Mp3TrackInfo& a, const Mp3TrackInfo& b) {
    return a.filename < b.filename;
  });

  int startIdx = 0;
  for (int i = 0; i < (int)loaded.size(); i++) {
    if (loaded[i].path == chosenFullPath) {
      startIdx = i;
      break;
    }
  }

  xSemaphoreTake(mp3Mutex, portMAX_DELAY);
  activeFolder = folderPath;
  activeFolderLabel = fLabel;
  playlist = std::move(loaded);
  rebuildPlayOrder(startIdx);
  xSemaphoreGive(mp3Mutex);

  curView = Mp3View::PLAYER;
  openCurrentTrackForPlayback(true);
}

static void advanceTrack(int delta, bool fromAutoEnd) {
  if (playlist.empty() || playOrder.empty()) return;
  int n = (int)playOrder.size();

  if (fromAutoEnd && repeatMode == Mp3Repeat::ONE) {
    openCurrentTrackForPlayback(true);
    return;
  }

  int nextPos = orderPos + delta;
  if (nextPos >= n) {
    if (fromAutoEnd && repeatMode == Mp3Repeat::OFF) {
      playing = false;
      paused = false;
      usbDacFlush();
      trackChangedLock = true;
      gScreenDirty = true;
      return;
    }
    nextPos = 0;
    if (shuffleMode && n > 1) {
      xSemaphoreTake(mp3Mutex, portMAX_DELAY);
      rebuildPlayOrder(-1);
      xSemaphoreGive(mp3Mutex);
    }
  } else if (nextPos < 0) {
    nextPos = n - 1;
  }

  orderPos = nextPos;
  openCurrentTrackForPlayback(true);
}

// ===========================================================================
// Wi-Fi HTTP Audio Streamer (Port 8082, SPI2-Safe SD Bridge!)
// ===========================================================================

static const char MP3_WEB_HTML[] = R"HTML(<!DOCTYPE html>
<html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Prodigy Sticky iPod</title>
<style>
body{font-family:-apple-system,sans-serif;background:#111;color:#fff;margin:0;padding:20px;text-align:center}
.card{max-width:400px;margin:0 auto;background:#1c1c1e;border-radius:20px;padding:24px;border:1px solid #333}
.title{font-size:22px;font-weight:700;margin:10px 0 4px;word-break:break-word}
.sub{color:#aaa;font-size:14px;margin-bottom:12px}
.lbox{background:#121214;border:1px solid #2c2c2e;border-radius:12px;padding:12px;margin:10px 0 14px;min-height:46px}
.lyr{font-size:16px;font-weight:700;color:#fff;line-height:1.4}
.nlyr{font-size:13px;color:#8e8e93;margin-top:4px;line-height:1.3}
.row{display:flex;gap:10px;justify-content:center;margin:14px 0}
button{flex:1;padding:14px;font-size:16px;font-weight:600;border-radius:12px;border:none;background:#2c2c2e;color:#fff;cursor:pointer}
button.pri{background:#fff;color:#000}
audio{width:100%;margin-top:12px}
.st{font-size:12px;color:#8e8e93;margin-top:10px}
</style></head><body>
<div class="card">
  <div style="font-size:12px;letter-spacing:2px;color:#8e8e93">PRODIGY STICKY MP3</div>
  <div class="title" id="t">Waiting for track...</div>
  <div class="sub" id="s">Open MP3 Player on Sticky</div>
  <div class="lbox" id="lb" style="display:none">
    <div class="lyr" id="ly"></div>
    <div class="nlyr" id="nly"></div>
  </div>
  <button class="pri" id="en" onclick="enableAudio()" style="width:100%;margin-bottom:10px">Tap Once to Enable Audio</button>
  <audio id="a" controls preload="auto"></audio>
  <div class="row">
    <button onclick="cmd('prev')">|&lt;&lt;</button>
    <button class="pri" onclick="cmd('toggle')">Play/Pause</button>
    <button onclick="cmd('next')">&gt;&gt;|</button>
  </div>
  <div class="st" id="st">Connecting...</div>
</div>
<script>
let curSeq=-1, enabled=false;
const a=document.getElementById('a');
function enableAudio(){
  enabled=true; document.getElementById('en').style.display='none';
  if(curSeq>0 && a.src){ a.play().catch(()=>{}); }
}
async function cmd(c){ try{ await fetch('/cmd?a='+c,{method:'POST'}); poll(); }catch(e){} }
function syncPos(){
  if(enabled && a.duration>0){
    const ms=Math.floor(a.currentTime*1000);
    fetch('/cmd?a=pos&ms='+ms+'&d='+Math.floor(a.duration),{method:'POST'}).catch(()=>{});
  }
}
a.addEventListener('ended',()=>{ cmd('ended'); });
a.addEventListener('seeked', syncPos);
a.addEventListener('playing', syncPos);
setInterval(()=>{ if(!a.paused) syncPos(); }, 1500);
async function poll(){
  try{
    const r=await fetch('/status'); const j=await r.json();
    document.getElementById('t').textContent=j.title||'No Track';
    document.getElementById('s').textContent=(j.artist||j.folder||'')+'  ['+j.idx+'/'+j.total+']';
    const lb=document.getElementById('lb');
    if(j.lrc){
      lb.style.display='block';
      document.getElementById('ly').textContent=j.lyric||'♪';
      document.getElementById('nly').textContent=j.next_lyric||'';
    } else {
      lb.style.display='none';
    }
    document.getElementById('st').textContent=j.state.toUpperCase()+' | SHF:'+(j.shf?'ON':'OFF')+' | REP:'+j.rep+' | VOL:'+j.vol+'%';
    a.volume=Math.max(0,Math.min(1,(j.vol||80)/100));
    if(j.seq!==curSeq && j.seq>0){
      curSeq=j.seq;
      a.src='/track?seq='+curSeq;
      if(enabled && j.state==='play') a.play().catch(()=>{});
    } else if(enabled){
      if(j.state==='play' && a.paused && a.src) a.play().catch(()=>{});
      if(j.state!=='play' && !a.paused) a.pause();
    }
  }catch(e){ document.getElementById('st').textContent='Reconnecting...'; }
}
setInterval(poll, 600); poll();
</script></body></html>)HTML";

static std::string jsonEscape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (char c : s) {
    if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
    else if ((unsigned char)c >= 0x20) out.push_back(c);
  }
  return out;
}

static esp_err_t handleHttpRoot(httpd_req_t* req) {
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  return httpd_resp_send(req, MP3_WEB_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handleHttpStatus(httpd_req_t* req) {
  std::string title, artist, folder, curLyr, nextLyr;
  int idx = 0, total = 0;
  bool hasLrc = false;
  uint32_t seq = 0;
  xSemaphoreTake(mp3Mutex, portMAX_DELAY);
  const Mp3TrackInfo* tr = currentTrackPtr();
  if (tr) {
    title = tr->title;
    artist = tr->artist;
    idx = orderPos + 1;
  }
  total = (int)playlist.size();
  folder = activeFolderLabel;
  seq = trackSeq;
  hasLrc = !curLyrics.empty();
  if (hasLrc) {
    if (curLyricIdx >= 0 && curLyricIdx < (int)curLyrics.size()) {
      curLyr = curLyrics[curLyricIdx].text;
    }
    int ni = curLyricIdx + 1;
    if (ni >= 0 && ni < (int)curLyrics.size()) {
      nextLyr = curLyrics[ni].text;
    }
  }
  xSemaphoreGive(mp3Mutex);

  const char* stStr = playing ? (paused ? "pause" : "play") : "stop";
  const char* repStr = (repeatMode == Mp3Repeat::ONE) ? "ONE"
                       : ((repeatMode == Mp3Repeat::ALL) ? "ALL" : "OFF");

  char buf[768];
  snprintf(buf, sizeof(buf),
           "{\"seq\":%u,\"state\":\"%s\",\"title\":\"%s\",\"artist\":\"%s\","
           "\"folder\":\"%s\",\"idx\":%d,\"total\":%d,\"vol\":%d,\"shf\":%d,\"rep\":\"%s\","
           "\"lrc\":%d,\"lyric\":\"%s\",\"next_lyric\":\"%s\"}",
           (unsigned)seq, stStr, jsonEscape(title).c_str(), jsonEscape(artist).c_str(),
           jsonEscape(folder).c_str(), idx, total, volumePct, shuffleMode ? 1 : 0, repStr,
           hasLrc ? 1 : 0, jsonEscape(curLyr).c_str(), jsonEscape(nextLyr).c_str());
  httpd_resp_set_type(req, "application/json; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handleHttpCmd(httpd_req_t* req) {
  char q[96] = "";
  if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
    char act[24] = "";
    if (httpd_query_key_value(q, "a", act, sizeof(act)) == ESP_OK) {
      if (strcmp(act, "toggle") == 0) pendingTogglePlay = true;
      else if (strcmp(act, "next") == 0) pendingNextTrack = true;
      else if (strcmp(act, "prev") == 0) pendingPrevTrack = true;
      else if (strcmp(act, "ended") == 0) pendingTrackEnded = true;
      else if (strcmp(act, "pos") == 0) {
        char msv[16] = "", pv[16] = "", dv[16] = "";
        if (httpd_query_key_value(q, "ms", msv, sizeof(msv)) == ESP_OK) {
          wifiReportedPosMs = atoi(msv);
        } else if (httpd_query_key_value(q, "p", pv, sizeof(pv)) == ESP_OK) {
          wifiReportedPosMs = atoi(pv) * 1000;
        }
        if (httpd_query_key_value(q, "d", dv, sizeof(dv)) == ESP_OK) wifiReportedDurSec = atoi(dv);
        pendingWifiSyncPos = true;
      }
    }
  }
  httpd_resp_set_type(req, "text/plain");
  return httpd_resp_send(req, "OK", 2);
}

// SPI2-safe HTTP MP3 file streaming via main-loop SD chunk bridge!
static esp_err_t handleHttpTrack(httpd_req_t* req) {
  if (!httpChunkBuf || !httpReadReqSem || !httpReadDoneSem) {
    return httpd_resp_send_500(req);
  }

  std::string path;
  uint32_t fsz = 0;
  xSemaphoreTake(mp3Mutex, portMAX_DELAY);
  const Mp3TrackInfo* tr = currentTrackPtr();
  if (tr) { path = tr->path; fsz = tr->fileSize; }
  xSemaphoreGive(mp3Mutex);

  if (path.empty() || fsz == 0) {
    return httpd_resp_send_404(req);
  }

  // Optional Range header support (required by Safari/iOS <audio>)
  uint32_t startByte = 0;
  uint32_t endByte = fsz - 1;
  bool isRange = false;
  char rangeHdr[64] = "";
  if (httpd_req_get_hdr_value_str(req, "Range", rangeHdr, sizeof(rangeHdr)) == ESP_OK) {
    if (strncmp(rangeHdr, "bytes=", 6) == 0) {
      isRange = true;
      unsigned long s = 0, e = 0;
      int cnt = sscanf(rangeHdr + 6, "%lu-%lu", &s, &e);
      if (cnt >= 1 && s < fsz) startByte = (uint32_t)s;
      if (cnt == 2 && e >= startByte && e < fsz) endByte = (uint32_t)e;
    }
  }

  httpd_resp_set_type(req, "audio/mpeg");
  httpd_resp_set_hdr(req, "Accept-Ranges", "bytes");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  char crBuf[64];
  if (isRange) {
    httpd_resp_set_status(req, "206 Partial Content");
    snprintf(crBuf, sizeof(crBuf), "bytes %lu-%lu/%lu",
             (unsigned long)startByte, (unsigned long)endByte, (unsigned long)fsz);
    httpd_resp_set_hdr(req, "Content-Range", crBuf);
  }
  char clBuf[24];
  uint32_t remain = (endByte >= startByte) ? (endByte - startByte + 1) : 0;
  snprintf(clBuf, sizeof(clBuf), "%lu", (unsigned long)remain);
  httpd_resp_set_hdr(req, "Content-Length", clBuf);

  uint32_t curOff = startByte;
  while (remain > 0 && mp3Httpd != nullptr) {
    size_t want = (remain > HTTP_CHUNK_SZ) ? HTTP_CHUNK_SZ : (size_t)remain;

    // Request main loop (!spiBusy) to read this chunk from microSD safely
    xSemaphoreTake(httpReadReqSem, portMAX_DELAY);
    httpReqPath = path;
    httpReqOffset = curOff;
    httpReqLen = want;
    httpReadResult = -1;
    httpReadPending = true;
    bool gotSem = (xSemaphoreTake(httpReadDoneSem, pdMS_TO_TICKS(5000)) == pdTRUE);
    int nRead = gotSem ? httpReadResult : -1;
    xSemaphoreGive(httpReadReqSem);

    if (nRead <= 0) break;
    if (httpd_resp_send_chunk(req, (const char*)httpChunkBuf, nRead) != ESP_OK) {
      break;
    }
    curOff += (uint32_t)nRead;
    remain -= (uint32_t)nRead;
  }
  httpd_resp_send_chunk(req, nullptr, 0);
  return ESP_OK;
}

static void mp3WifiServerStart() {
  if (mp3Httpd || !wifiMgrIsConnected()) return;
  if (!httpChunkBuf) {
    httpChunkBuf = (uint8_t*)heap_caps_malloc(HTTP_CHUNK_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!httpChunkBuf) return;
  }
  if (!httpReadReqSem) httpReadReqSem = xSemaphoreCreateMutex();
  if (!httpReadDoneSem) httpReadDoneSem = xSemaphoreCreateBinary();

  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.server_port = 8082;
  cfg.ctrl_port = 32770;  // Distinct from OTA server default ctrl_port
  cfg.stack_size = 6144;
  cfg.max_uri_handlers = 6;
  cfg.lru_purge_enable = true;

  if (httpd_start(&mp3Httpd, &cfg) == ESP_OK) {
    httpd_uri_t uRoot = { "/", HTTP_GET, handleHttpRoot, nullptr };
    httpd_uri_t uStat = { "/status", HTTP_GET, handleHttpStatus, nullptr };
    httpd_uri_t uTrk  = { "/track", HTTP_GET, handleHttpTrack, nullptr };
    httpd_uri_t uCmd  = { "/cmd", HTTP_POST, handleHttpCmd, nullptr };
    httpd_register_uri_handler(mp3Httpd, &uRoot);
    httpd_register_uri_handler(mp3Httpd, &uStat);
    httpd_register_uri_handler(mp3Httpd, &uTrk);
    httpd_register_uri_handler(mp3Httpd, &uCmd);
    Serial.printf("[MP3] Wi-Fi Audio Streamer started on http://%s:8082\n",
                  WiFi.localIP().toString().c_str());
  }
}

static void mp3WifiServerStop() {
  if (!mp3Httpd) return;
  httpd_stop(mp3Httpd);
  mp3Httpd = nullptr;
  if (!httpSdOpenPath.empty()) {
    httpSdFile.close();
    httpSdOpenPath.clear();
  }
  Serial.println("[MP3] Wi-Fi Audio Streamer stopped");
}

static std::string mp3WifiUrl() {
  if (!wifiMgrIsConnected()) return "Wi-Fi Offline";
  if (tailscaleIsConnected()) {
    return "http://" + std::string(tailscaleStatusShort()) + ":8082";
  }
  return "http://" + std::string(WiFi.localIP().toString().c_str()) + ":8082";
}

// ===========================================================================
// Public Lifecycle & Status
// ===========================================================================

void mp3Begin() {
  mp3Mutex = xSemaphoreCreateMutex();
  mp3Ring = (uint8_t*)heap_caps_malloc(MP3_RING_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static void ensureDecoderTask() {
  if (decTaskRunning || !mp3Ring) return;
  decTaskRunning = true;
  xTaskCreatePinnedToCoreWithCaps(
      mp3DecoderTask, "mp3_dec", 24576, nullptr, 3, &decTaskHandle, 0,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void mp3OnEnter() {
  // Note: reTerminal Sticky USB-C is wired to a CH343 UART bridge and GPIO 19/20
  // belong to the PDM microphone, so never start USB Host on GPIO 19/20!
  outPref = Mp3OutputPref::WIFI;
  if (wifiMgrIsConnected()) {
    mp3WifiServerStart();
  }
  if (!browserScanned) {
    scanBrowserDir("/MUSIC");
  }
  // If no playlist loaded yet, open folder browser so user can pick a folder/song immediately!
  if (playlist.empty()) {
    curView = Mp3View::BROWSER;
  } else {
    curView = Mp3View::PLAYER;
  }
  gScreenDirty = true;
}

void mp3AdjustVolume(int deltaPct) {
  int nv = volumePct + deltaPct;
  if (nv < 0) nv = 0;
  if (nv > 100) nv = 100;
  if (nv != volumePct) {
    volumePct = nv;
    Serial.printf("[MP3] Volume -> %d%%\n", volumePct);
    if (gScreen == AppScreen::MP3_PLAYER && curView == Mp3View::PLAYER) {
      gScreenDirty = true;
    }
  }
}

bool mp3IsPlaying() {
  return playing && !paused;
}

bool mp3HasActiveTrack() {
  return (playing || paused) && !playlist.empty();
}

bool mp3ConsumeTrackChanged() {
  if (!trackChangedLock) return false;
  trackChangedLock = false;
  return true;
}

void mp3GetNowPlaying(char* titleBuf, size_t titleLen,
                      char* subBuf, size_t subLen,
                      bool& isPlayingOut,
                      char* lyricBuf, size_t lyricLen) {
  isPlayingOut = mp3IsPlaying();
  if (titleBuf && titleLen > 0) titleBuf[0] = '\0';
  if (subBuf && subLen > 0) subBuf[0] = '\0';
  if (lyricBuf && lyricLen > 0) lyricBuf[0] = '\0';
  if (!mp3Mutex) return;
  xSemaphoreTake(mp3Mutex, portMAX_DELAY);
  const Mp3TrackInfo* tr = currentTrackPtr();
  if (tr) {
    if (titleBuf && titleLen > 0) {
      strncpy(titleBuf, tr->title.c_str(), titleLen - 1);
      titleBuf[titleLen - 1] = '\0';
    }
    if (subBuf && subLen > 0) {
      snprintf(subBuf, subLen, "%s  [%d/%d] %s",
               activeFolderLabel.c_str(), orderPos + 1, (int)playlist.size(),
               isUsingUsbDac() ? "USB" : "WiFi");
    }
    if (lyricBuf && lyricLen > 0 && !curLyrics.empty()) {
      const char* ltxt = nullptr;
      if (curLyricIdx >= 0 && curLyricIdx < (int)curLyrics.size() && !curLyrics[curLyricIdx].text.empty()) {
        ltxt = curLyrics[curLyricIdx].text.c_str();
      } else if (!curLyrics.empty() && !curLyrics[0].text.empty()) {
        ltxt = curLyrics[0].text.c_str();
      }
      if (ltxt) {
        strncpy(lyricBuf, ltxt, lyricLen - 1);
        lyricBuf[lyricLen - 1] = '\0';
      }
    }
  }
  xSemaphoreGive(mp3Mutex);
}

const char* mp3StatusShort() {
  if (mp3IsPlaying()) {
    snprintf(mp3ShortBuf, sizeof(mp3ShortBuf), "Playing %d/%d", orderPos + 1, (int)playlist.size());
  } else if (mp3HasActiveTrack()) {
    snprintf(mp3ShortBuf, sizeof(mp3ShortBuf), "Paused %d/%d", orderPos + 1, (int)playlist.size());
  } else {
    snprintf(mp3ShortBuf, sizeof(mp3ShortBuf), "iPod / MUSIC");
  }
  return mp3ShortBuf;
}

void mp3Loop(bool spiBusy) {
  // 1) Process web receiver / decoder control flags
  if (pendingTogglePlay) {
    pendingTogglePlay = false;
    if (!playlist.empty()) {
      if (!playing) {
        openCurrentTrackForPlayback(true);
      } else {
        if (!paused) {
          playBasePosMs = getPlaybackPosMs();
          paused = true;
          usbDacFlush();
        } else {
          playBaseTickMs = millis();
          paused = false;
        }
        trackChangedLock = true;
        gScreenDirty = true;
      }
    }
  }
  if (pendingNextTrack) {
    pendingNextTrack = false;
    advanceTrack(+1, false);
  }
  if (pendingPrevTrack) {
    pendingPrevTrack = false;
    advanceTrack(-1, false);
  }
  if (pendingTrackEnded) {
    pendingTrackEnded = false;
    advanceTrack(+1, true);
  }
  if (pendingWifiSyncPos) {
    pendingWifiSyncPos = false;
    if (!isUsingUsbDac()) {
      uint32_t ms = (uint32_t)(wifiReportedPosMs > 0 ? wifiReportedPosMs : 0);
      playBasePosMs = ms;
      playBaseTickMs = millis();
      decodedElapsedSec = ms / 1000u;
      if (wifiReportedDurSec > 0) estimatedDurSec = (uint32_t)wifiReportedDurSec;
    }
  }

  // 2) Manage Wi-Fi Audio Streamer lifecycle
  if ((gScreen == AppScreen::MP3_PLAYER || mp3HasActiveTrack()) &&
      wifiMgrIsConnected() && outPref != Mp3OutputPref::USB) {
    if (!mp3Httpd) mp3WifiServerStart();
  } else if (mp3Httpd && gScreen != AppScreen::MP3_PLAYER && !mp3HasActiveTrack()) {
    mp3WifiServerStop();
  }

  // 3) SPI2-safe microSD operations (ONLY when E-Ink is NOT refreshing!)
  if (!spiBusy) {
    // 3a) Serve pending HTTP /track SD read chunk
    if (httpReadPending) {
      httpReadPending = false;
      int res = -1;
      if (storageIsSdReady() && !httpReqPath.empty() && httpChunkBuf) {
        if (httpSdOpenPath != httpReqPath) {
          if (!httpSdOpenPath.empty()) httpSdFile.close();
          httpSdOpenPath.clear();
          if (SdMan.openFileForRead("MP3W", httpReqPath.c_str(), httpSdFile)) {
            httpSdOpenPath = httpReqPath;
          }
        }
        if (!httpSdOpenPath.empty()) {
          if (httpSdFile.seekSet(httpReqOffset)) {
            res = httpSdFile.read(httpChunkBuf, httpReqLen);
          }
        }
      }
      httpReadResult = res;
      if (httpReadDoneSem) xSemaphoreGive(httpReadDoneSem);
    }

    // 3b) Refill 256 KB PSRAM MP3 ring buffer for USB DAC decoder
    if (playFileOpen && !mp3Eof && playing && !paused &&
        isUsingUsbDac() && mp3Ring && mp3RingFree() >= 16384) {
      uint8_t tmp[8192];
      int n = playFile.read(tmp, sizeof(tmp));
      if (n > 0) {
        mp3RingPush(tmp, (size_t)n);
      } else {
        mp3Eof = true;
      }
    }
  }

  // 4) Synced LRC lyrics & gentle progress-bar differential partial update (no full flash!)
  if (mp3IsPlaying()) {
    unsigned long now = millis();
    uint32_t posMs = getPlaybackPosMs();
    if (!isUsingUsbDac()) {
      decodedElapsedSec = posMs / 1000u;
    }

    // Check if active LRC lyric line advanced
    bool lyricAdvanced = false;
    if (!curLyrics.empty()) {
      int newIdx = -1;
      for (int i = 0; i < (int)curLyrics.size(); i++) {
        if (curLyrics[i].timeMs <= posMs) newIdx = i;
        else break;
      }
      if (newIdx != curLyricIdx) {
        xSemaphoreTake(mp3Mutex, portMAX_DELAY);
        curLyricIdx = newIdx;
        xSemaphoreGive(mp3Mutex);
        lyricAdvanced = true;
      }
    }

    if (lyricAdvanced && (lastLyricRefreshMs == 0 || now - lastLyricRefreshMs >= 900)) {
      lastLyricRefreshMs = now;
      lastUiTickMs = now;
      lastElapsedShown = decodedElapsedSec;
      trackChangedLock = true;  // Updates ONLY lyric area on Lock Screen via FAST_REFRESH
      if (gScreen == AppScreen::MP3_PLAYER && curView == Mp3View::PLAYER) {
        gScreenDirty = true;    // Updates ONLY lyric area on iPod LCD via FAST_REFRESH
      }
    } else if (gScreen == AppScreen::MP3_PLAYER && curView == Mp3View::PLAYER) {
      unsigned long tickInt = curLyrics.empty() ? 5000UL : 10000UL;
      if (now - lastUiTickMs >= tickInt && decodedElapsedSec != lastElapsedShown) {
        lastUiTickMs = now;
        lastElapsedShown = decodedElapsedSec;
        gScreenDirty = true;
      }
    }
  }
}

// ===========================================================================
// Classic iPod-Style UI Rendering (Portrait 480x800 & Landscape 800x480)
// ===========================================================================

static void formatMmSs(uint32_t sec, char* out, size_t len) {
  snprintf(out, len, "%02u:%02u", (unsigned)(sec / 60), (unsigned)(sec % 60));
}

static void drawCircleOutline(GfxRenderer& r, int cx, int cy, int rad, bool color, int thickness = 2) {
  for (int t = 0; t < thickness; t++) {
    int rr = rad - t;
    if (rr <= 0) break;
    int x = rr, y = 0;
    int err = 1 - x;
    while (x >= y) {
      r.drawPixel(cx + x, cy + y, color);
      r.drawPixel(cx + y, cy + x, color);
      r.drawPixel(cx - y, cy + x, color);
      r.drawPixel(cx - x, cy + y, color);
      r.drawPixel(cx - x, cy - y, color);
      r.drawPixel(cx - y, cy - x, color);
      r.drawPixel(cx + y, cy - x, color);
      r.drawPixel(cx + x, cy - y, color);
      y++;
      if (err < 0) err += 2 * y + 1;
      else { x--; err += 2 * (y - x + 1); }
    }
  }
}

static void drawFilledCircle(GfxRenderer& r, int cx, int cy, int rad, bool color) {
  for (int dy = -rad; dy <= rad; dy++) {
    int dx = (int)sqrtf((float)(rad * rad - dy * dy));
    uiLine(r, cx - dx, cy + dy, cx + dx, cy + dy, color);
  }
}

// Shared Click Wheel geometry for draw() and handleTap()
struct WheelGeom {
  int cx, cy, outerR, innerR;
  int lcdX, lcdY, lcdW, lcdH;
  int chipY, chipH;
};

static WheelGeom computePlayerGeom(int sw, int sh) {
  WheelGeom g = {};
  if (sw < sh) {
    // Portrait 480x800: Classic tall iPod layout!
    g.lcdX = 16;
    g.lcdY = STATUS_BAR_H + 12;
    g.lcdW = sw - 32;
    g.lcdH = 264;

    g.chipH = 38;
    g.chipY = g.lcdY + g.lcdH + 14;

    int wheelTop = g.chipY + g.chipH + 12;
    int wheelBot = sh - BOTTOM_BAR_H - 12;
    int wheelAvail = wheelBot - wheelTop;
    g.outerR = (wheelAvail / 2) - 6;
    if (g.outerR > 168) g.outerR = 168;
    g.innerR = g.outerR * 36 / 100;
    g.cx = sw / 2;
    g.cy = wheelTop + wheelAvail / 2;
  } else {
    // Landscape 800x480: Left iPod LCD + Right Click Wheel!
    g.lcdX = 16;
    g.lcdY = STATUS_BAR_H + 12;
    g.lcdW = (sw * 54) / 100 - 20;
    g.lcdH = sh - STATUS_BAR_H - BOTTOM_BAR_H - 68;

    g.chipH = 36;
    g.chipY = g.lcdY + g.lcdH + 10;

    int rightX = g.lcdX + g.lcdW + 16;
    int rightW = sw - rightX - 16;
    int rightH = sh - STATUS_BAR_H - BOTTOM_BAR_H - 20;
    g.outerR = (std::min(rightW, rightH) / 2) - 6;
    if (g.outerR > 158) g.outerR = 158;
    g.innerR = g.outerR * 36 / 100;
    g.cx = rightX + rightW / 2;
    g.cy = STATUS_BAR_H + 10 + rightH / 2;
  }
  return g;
}

static void drawWifiQrView(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);
  uiDrawStatusBar(r, gpio, "MP3 Wi-Fi Stream");

  std::string url = mp3WifiUrl();
  int y = STATUS_BAR_H + 14;
  drawCenteredUtf8(r, 10, y, sw - 20,
                   koreanFontLoaded() ? "스마트폰/PC 브라우저로 QR 스캔" : "Scan QR on Phone / PC",
                   tc, 1);
  y += 24;
  drawCenteredUtf8(r, 10, y, sw - 20, url.c_str(), tc, 1);
  y += 26;

  if (wifiMgrIsConnected()) {
    int qrMax = std::min(sw - 80, sh - y - BOTTOM_BAR_H - 80);
    if (qrMax > 250) qrMax = 250;
    if (qrMax >= 100) {
      uiDrawQrCode(r, url.c_str(), sw / 2, y, qrMax);
      y += qrMax + 10;
    }
    if (tailscaleIsConnected()) {
      char lanBuf[64];
      snprintf(lanBuf, sizeof(lanBuf), "LAN: http://%s:8082", WiFi.localIP().toString().c_str());
      drawCenteredUtf8(r, 10, y, sw - 20, lanBuf, tc, 1);
      y += 22;
    }
    drawCenteredUtf8(r, 10, y, sw - 20,
                     koreanFontLoaded() ? "폰에 연결된 블루투스 이어폰으로도 재생 가능!"
                                        : "Play via Phone/PC & paired Bluetooth earbuds",
                     tc, 1);
  } else {
    drawCenteredUtf8(r, 10, y + 30, sw - 20, "Wi-Fi is not connected.", tc, 1);
  }

  uiDrawBottomBar(r, "Back", "Play/Pause", "Next", "Home");
}

static void drawBrowserView(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);

  char hdr[48];
  snprintf(hdr, sizeof(hdr), "MP3 %s", browseDir.c_str());
  uiDrawStatusBar(r, gpio, hdr);

  const int infoY = STATUS_BAR_H + 6;
  if (otaServerIsRunning()) {
    char upMsg[96];
    snprintf(upMsg, sizeof(upMsg), "Upload ON: http://%s", otaServerUrlShort().c_str());
    uiText(r, FONT_SMALL, 12, infoY, upMsg, sw - 24, tc, EpdFontFamily::BOLD);
  } else {
    drawUtf8Mono(r, 12, infoY,
                 koreanFontLoaded() ? "폴더 내 음원 선택 시 폴더 전체 자동 재생목록 등록"
                                    : "Pick a track to queue all MP3s in folder",
                 sw - 24, tc);
  }
  uiLine(r, 6, infoY + 22, sw - 6, infoY + 22, tc);

  const int listTop = infoY + 28;
  const int rowH = 44;
  int maxVis = (sh - listTop - BOTTOM_BAR_H - 4) / rowH;
  if (maxVis < 1) maxVis = 1;

  bool hasParent = (browseDir != "/MUSIC" && browseDir.size() > 6);
  int totalRows = (hasParent ? 1 : 0) + (int)browserItems.size();

  if (totalRows == 0) {
    drawCenteredUtf8(r, 12, listTop + 26, sw - 24,
                     koreanFontLoaded() ? "/MUSIC 폴더에 MP3 파일이 없습니다" : "No MP3 files in /MUSIC",
                     tc, 1);
    drawCenteredUtf8(r, 12, listTop + 56, sw - 24,
                     koreanFontLoaded() ? "하단 Upload 버튼으로 PC/폰에서 Wi-Fi 업로드 가능"
                                        : "Tap Upload below to upload MP3s via Wi-Fi",
                     tc, 1);
    if (otaServerIsRunning()) {
      char urlHint[96];
      if (wifiMgrIsConnected()) {
        snprintf(urlHint, sizeof(urlHint), "LAN: http://%s:%u",
                 WiFi.localIP().toString().c_str(), OTA_HTTP_PORT);
        drawCenteredUtf8(r, 12, listTop + 88, sw - 24, urlHint, tc, 1);
      }
      if (tailscaleIsConnected()) {
        snprintf(urlHint, sizeof(urlHint), "TS: http://%s:%u",
                 tailscaleStatusShort(), OTA_HTTP_PORT);
        drawCenteredUtf8(r, 12, listTop + 114, sw - 24, urlHint, tc, 1);
      }
    }
  } else {
    if (browserSel >= totalRows) browserSel = totalRows - 1;
    if (browserSel < 0) browserSel = 0;
    int startIdx = (browserSel >= maxVis) ? (browserSel - maxVis + 1) : 0;

    for (int i = 0; i < maxVis && (startIdx + i) < totalRows; i++) {
      int idx = startIdx + i;
      int y = listTop + i * rowH;
      bool sel = (idx == browserSel);
      if (sel) uiFillRect(r, 8, y, sw - 16, rowH - 4, tc);
      else r.drawRect(8, y, sw - 16, rowH - 4, tc);

      bool fg = sel ? !tc : tc;
      if (hasParent && idx == 0) {
        drawUtf8Mono(r, 16, y + 12, "..  (Parent Folder)", sw - 32, fg);
      } else {
        const auto& item = browserItems[idx - (hasParent ? 1 : 0)];
        std::string label = item.isDir ? ("[DIR] " + item.name) : ("♪ " + item.name);
        drawUtf8Mono(r, 16, y + 12, label.c_str(), sw - 104, fg);
        if (item.isDir) {
          char cntBuf[20];
          snprintf(cntBuf, sizeof(cntBuf), "%d MP3", item.trackCount);
          uiRightText(r, FONT_SMALL, sw - 16, uiCenterY(r, FONT_SMALL, y, rowH - 4),
                      cntBuf, fg, EpdFontFamily::REGULAR, 76);
        }
      }
    }
  }

  const char* b2 = hasParent ? "Up" : (otaServerIsRunning() ? "Srv OFF" : "Upload");
  uiDrawBottomBar(r, "Rescan", "Player", b2, "Home");
}

static void drawPlayerView(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);
  uiDrawStatusBar(r, gpio, "iPod MP3 Player");

  const WheelGeom G = computePlayerGeom(sw, sh);

  // ---- 1. Classic iPod LCD Screen Box ----
  r.drawRect(G.lcdX, G.lcdY, G.lcdW, G.lcdH, tc);
  r.drawRect(G.lcdX + 1, G.lcdY + 1, G.lcdW - 2, G.lcdH - 2, tc);
  r.drawRect(G.lcdX + 3, G.lcdY + 3, G.lcdW - 6, G.lcdH - 6, tc);

  // LCD Top Title Header Strip (inverted black bar!)
  const int barH = 30;
  uiFillRect(r, G.lcdX + 3, G.lcdY + 3, G.lcdW - 6, barH, tc);

  std::string titleSnap, artistSnap, folderSnap, curLyrSnap, nextLyrSnap;
  int idx = 0, total = 0;
  bool hasLrc = false;
  xSemaphoreTake(mp3Mutex, portMAX_DELAY);
  const Mp3TrackInfo* tr = currentTrackPtr();
  if (tr) {
    titleSnap = tr->title;
    artistSnap = tr->artist;
    idx = orderPos + 1;
  }
  total = (int)playlist.size();
  folderSnap = activeFolderLabel;
  hasLrc = !curLyrics.empty();
  if (hasLrc) {
    if (curLyricIdx >= 0 && curLyricIdx < (int)curLyrics.size()) {
      curLyrSnap = curLyrics[curLyricIdx].text;
    }
    int ni = curLyricIdx + 1;
    if (ni >= 0 && ni < (int)curLyrics.size()) {
      nextLyrSnap = curLyrics[ni].text;
    }
  }
  xSemaphoreGive(mp3Mutex);

  const char* stateTag = playing ? (paused ? "|| PAUSE" : "> PLAY") : "[] STOP";
  const char* outTag = isUsingUsbDac()
                           ? (hasLrc ? "LRC | USB" : "USB DAC")
                           : ((outPref == Mp3OutputPref::USB)
                                  ? "USB Wait"
                                  : (wifiMgrIsConnected() ? (hasLrc ? "LRC | Wi-Fi" : "Wi-Fi") : "No Out"));
  char leftHdr[36];
  snprintf(leftHdr, sizeof(leftHdr), "%s  %d/%d", stateTag, idx, total);
  uiText(r, FONT_SMALL, G.lcdX + 10, G.lcdY + 10, leftHdr, G.lcdW / 2, !tc, EpdFontFamily::BOLD);
  uiRightText(r, FONT_SMALL, G.lcdX + G.lcdW - 10, G.lcdY + 10, outTag, !tc, EpdFontFamily::BOLD, G.lcdW / 2 - 12);

  // LCD Body: Track Title + Artist/Folder (+ Synced LRC Lyrics Area!)
  const int bodyTop = G.lcdY + 3 + barH + 10;
  const int badgeY = G.lcdY + G.lcdH - 76;
  if (titleSnap.empty()) {
    drawCenteredUtf8(r, G.lcdX + 8, bodyTop + 26, G.lcdW - 16,
                     koreanFontLoaded() ? "MENU를 눌러 폴더/음원 선택" : "Tap MENU to pick MP3s",
                     tc, 1);
    drawCenteredUtf8(r, G.lcdX + 8, bodyTop + 56, G.lcdW - 16,
                     usbDacIsConnected() ? usbDacStatusText() : mp3WifiUrl().c_str(),
                     tc, 1);
  } else if (hasLrc) {
    // Compact title + artist header so synced lyrics get a dedicated flicker-free region!
    drawCenteredUtf8(r, G.lcdX + 10, bodyTop, G.lcdW - 20, titleSnap.c_str(), tc, 1);
    std::string subLine = artistSnap;
    if (!folderSnap.empty() && folderSnap != artistSnap) {
      subLine += " (" + folderSnap + ")";
    }
    drawCenteredUtf8(r, G.lcdX + 10, bodyTop + 20, G.lcdW - 20, subLine.c_str(), tc, 1);
    uiLine(r, G.lcdX + 12, bodyTop + 42, G.lcdX + G.lcdW - 12, bodyTop + 42, tc);

    // Synced Lyrics Zone (only these pixels change on E-Ink differential FAST_REFRESH!)
    const int lyrTop = bodyTop + 48;
    const int pillH = 28;
    uiFillRect(r, G.lcdX + 12, lyrTop, G.lcdW - 24, pillH, tc);
    const char* activeLine = curLyrSnap.empty()
                                 ? (koreanFontLoaded() ? "♪ 간주 중..." : "~ Intro ~")
                                 : curLyrSnap.c_str();
    drawCenteredUtf8(r, G.lcdX + 16, lyrTop + 6, G.lcdW - 32, activeLine, !tc, 1);

    // Upcoming next lyric line cleanly below the active highlight bar
    if (!nextLyrSnap.empty() && (lyrTop + pillH + 22 < badgeY)) {
      drawCenteredUtf8(r, G.lcdX + 14, lyrTop + pillH + 8, G.lcdW - 28, nextLyrSnap.c_str(), tc, 1);
    }
  } else {
    int titleScale = (measureUtf8Px(titleSnap.c_str()) * 2 <= G.lcdW - 24 && G.lcdH >= 220) ? 2 : 1;
    int titleH = 16 * titleScale;
    drawCenteredUtf8(r, G.lcdX + 8, bodyTop + 12, G.lcdW - 16, titleSnap.c_str(), tc, titleScale);

    std::string subLine = artistSnap;
    if (!folderSnap.empty() && folderSnap != artistSnap) {
      subLine += "  (" + folderSnap + ")";
    }
    drawCenteredUtf8(r, G.lcdX + 8, bodyTop + 20 + titleH, G.lcdW - 16, subLine.c_str(), tc, 1);
  }

  // Mode Badges inside LCD (Shuffle / Repeat / Volume)
  const char* repStr = (repeatMode == Mp3Repeat::ONE) ? "REP:1"
                       : ((repeatMode == Mp3Repeat::ALL) ? "REP:ALL" : "REP:OFF");
  char badgeLine[80];
  snprintf(badgeLine, sizeof(badgeLine), "SHF:%s   %s   VOL:%d%%",
           shuffleMode ? "ON" : "OFF", repStr, volumePct);
  int bw = r.getTextWidth(FONT_SMALL, badgeLine, EpdFontFamily::BOLD);
  uiText(r, FONT_SMALL, G.lcdX + (G.lcdW - bw) / 2, badgeY, badgeLine, G.lcdW - 16, tc, EpdFontFamily::BOLD);

  // Classic iPod Progress Bar
  const int pbX = G.lcdX + 16;
  const int pbW = G.lcdW - 32;
  const int pbY = G.lcdY + G.lcdH - 52;
  const int pbH = 14;
  r.drawRect(pbX, pbY, pbW, pbH, tc);
  uint32_t elap = decodedElapsedSec;
  uint32_t dur = estimatedDurSec;
  if (dur > 0) {
    uint32_t clamped = (elap > dur) ? dur : elap;
    int fillW = (int)((uint64_t)(pbW - 4) * clamped / dur);
    if (fillW > 0) uiFillRect(r, pbX + 2, pbY + 2, fillW, pbH - 4, tc);
  }
  char tL[12], tR[12];
  formatMmSs(elap, tL, sizeof(tL));
  formatMmSs(dur, tR, sizeof(tR));
  uiText(r, FONT_SMALL, pbX, pbY + pbH + 5, tL, 60, tc);
  uiRightText(r, FONT_SMALL, pbX + pbW, pbY + pbH + 5, tR, tc, EpdFontFamily::REGULAR, 60);

  // Subtle Output Status / Wi-Fi URL centered between timestamps
  std::string midInfoStr = isUsingUsbDac()
                               ? std::string(usbDacStatusText())
                               : (wifiMgrIsConnected() ? mp3WifiUrl() : std::string(usbDacStatusText()));
  const char* midInfo = midInfoStr.c_str();
  int mw = r.getTextWidth(FONT_SMALL, midInfo);
  if (mw < pbW - 110) {
    uiText(r, FONT_SMALL, pbX + (pbW - mw) / 2, pbY + pbH + 5, midInfo, pbW - 110, tc);
  }

  // ---- 2. Quick Control Chips Strip (SHF / REP / V- / V+ / QR / LOCK) ----
  const char* chipLabels[6] = {
    shuffleMode ? "SHF*" : "SHF",
    (repeatMode == Mp3Repeat::ONE) ? "REP1" : ((repeatMode == Mp3Repeat::ALL) ? "REPA" : "REP"),
    "V-",
    "V+",
    "QR",
    "LOCK"
  };
  bool chipInv[6] = {
    shuffleMode,
    repeatMode != Mp3Repeat::OFF,
    false,
    false,
    false,
    false
  };
  int chipW = G.lcdW / 6;
  for (int i = 0; i < 6; i++) {
    int cx0 = G.lcdX + i * chipW;
    uiButton(r, cx0 + 2, G.chipY, chipW - 4, G.chipH, chipLabels[i], chipInv[i]);
  }

  // ---- 3. Classic iPod Click Wheel ----
  drawCircleOutline(r, G.cx, G.cy, G.outerR, tc, 3);
  drawCircleOutline(r, G.cx, G.cy, G.innerR, tc, 2);
  if (mp3IsPlaying()) {
    drawFilledCircle(r, G.cx, G.cy, G.innerR - 3, tc);
  }

  int ringMid = (G.outerR + G.innerR) / 2;
  // Top: MENU
  {
    const char* lbl = "MENU";
    int tw = r.getTextWidth(FONT_UI, lbl, EpdFontFamily::BOLD);
    uiText(r, FONT_UI, G.cx - tw / 2, G.cy - ringMid - 9, lbl, 80, tc, EpdFontFamily::BOLD);
  }
  // Bottom: > ||
  {
    const char* lbl = "> ||";
    int tw = r.getTextWidth(FONT_UI, lbl, EpdFontFamily::BOLD);
    uiText(r, FONT_UI, G.cx - tw / 2, G.cy + ringMid - 9, lbl, 80, tc, EpdFontFamily::BOLD);
  }
  // Left: |<<
  {
    const char* lbl = "|<<";
    int tw = r.getTextWidth(FONT_UI, lbl, EpdFontFamily::BOLD);
    uiText(r, FONT_UI, G.cx - ringMid - tw / 2, G.cy - 9, lbl, 60, tc, EpdFontFamily::BOLD);
  }
  // Right: >>|
  {
    const char* lbl = ">>|";
    int tw = r.getTextWidth(FONT_UI, lbl, EpdFontFamily::BOLD);
    uiText(r, FONT_UI, G.cx + ringMid - tw / 2, G.cy - 9, lbl, 60, tc, EpdFontFamily::BOLD);
  }
  // Center disc label: PLAY / PAUSE
  {
    const char* lbl = mp3IsPlaying() ? "PAUSE" : "PLAY";
    int tw = r.getTextWidth(FONT_UI, lbl, EpdFontFamily::BOLD);
    uiText(r, FONT_UI, G.cx - tw / 2, G.cy - 9, lbl, G.innerR * 2 - 8,
           mp3IsPlaying() ? !tc : tc, EpdFontFamily::BOLD);
  }

  uiDrawBottomBar(r, "Folders", "Wi-Fi QR", "Lock", "Back");
}

void drawMp3Screen(GfxRenderer& r, HalGPIO& gpio) {
  if (curView == Mp3View::BROWSER) { drawBrowserView(r, gpio); return; }
  if (curView == Mp3View::WIFI_QR) { drawWifiQrView(r, gpio); return; }
  drawPlayerView(r, gpio);
}

// ===========================================================================
// Input Handling (Touch, Physical Buttons, BLE Keyboard, Swipes)
// ===========================================================================

static void togglePlayPause() {
  if (playlist.empty()) {
    scanBrowserDir(browseDir);
    curView = Mp3View::BROWSER;
    gScreenDirty = true;
    return;
  }
  if (!playing) {
    openCurrentTrackForPlayback(true);
  } else {
    if (!paused) {
      playBasePosMs = getPlaybackPosMs();
      paused = true;
      usbDacFlush();
    } else {
      playBaseTickMs = millis();
      paused = false;
    }
    trackChangedLock = true;
    gScreenDirty = true;
  }
}

static void cycleOutputPref() {
  outPref = (Mp3OutputPref)(((int)outPref + 1) % 3);
  if (outPref == Mp3OutputPref::USB) {
    mp3WifiServerStop();
    usbDacStart(true);
  } else if (outPref == Mp3OutputPref::WIFI) {
    usbDacStop();
    mp3WifiServerStart();
  } else {
    usbDacStart(false);
    if (wifiMgrIsConnected()) mp3WifiServerStart();
  }
  gScreenDirty = true;
}

static void toggleShuffle() {
  shuffleMode = !shuffleMode;
  xSemaphoreTake(mp3Mutex, portMAX_DELAY);
  int curIdx = (!playOrder.empty() && orderPos >= 0 && orderPos < (int)playOrder.size())
                   ? playOrder[orderPos]
                   : -1;
  rebuildPlayOrder(curIdx);
  xSemaphoreGive(mp3Mutex);
  gScreenDirty = true;
}

static void cycleRepeat() {
  repeatMode = (Mp3Repeat)(((int)repeatMode + 1) % 3);
  gScreenDirty = true;
}

void handleMp3Swipe(bool up) {
  if (curView == Mp3View::BROWSER) {
    bool hasParent = (browseDir != "/MUSIC" && browseDir.size() > 6);
    int total = (hasParent ? 1 : 0) + (int)browserItems.size();
    if (total > 0) {
      if (up) browserSel = std::min(total - 1, browserSel + 4);
      else browserSel = std::max(0, browserSel - 4);
      gScreenDirty = true;
    }
  } else if (curView == Mp3View::PLAYER) {
    volumePct = up ? std::min(100, volumePct + 10) : std::max(0, volumePct - 10);
    gScreenDirty = true;
  }
}

void handleMp3Tap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);

  if (curView == Mp3View::WIFI_QR) {
    if (bar >= 0) {
      if (bar == 0) { curView = Mp3View::PLAYER; gScreenDirty = true; }
      else if (bar == 1) togglePlayPause();
      else if (bar == 2) advanceTrack(+1, false);
      else if (bar == 3) { gScreen = AppScreen::HOME; gScreenDirty = true; }
    } else {
      curView = Mp3View::PLAYER;
      gScreenDirty = true;
    }
    return;
  }

  if (curView == Mp3View::BROWSER) {
    bool hasParent = (browseDir != "/MUSIC" && browseDir.size() > 6);
    if (bar >= 0) {
      if (bar == 0) { scanBrowserDir(browseDir); gScreenDirty = true; }
      else if (bar == 1) { curView = Mp3View::PLAYER; gScreenDirty = true; }
      else if (bar == 2) {
        if (hasParent) {
          size_t sl = browseDir.find_last_of('/');
          std::string par = (sl > 0) ? browseDir.substr(0, sl) : "/MUSIC";
          if (par.rfind("/MUSIC", 0) != 0) par = "/MUSIC";
          scanBrowserDir(par);
        } else {
          otaServerToggle();
        }
        gScreenDirty = true;
      } else if (bar == 3) {
        gScreen = AppScreen::HOME;
        gScreenDirty = true;
      }
      return;
    }

    const int listTop = STATUS_BAR_H + 34;
    const int rowH = 44;
    int maxVis = (r.getScreenHeight() - listTop - BOTTOM_BAR_H - 4) / rowH;
    if (maxVis < 1) maxVis = 1;
    int totalRows = (hasParent ? 1 : 0) + (int)browserItems.size();
    int startIdx = (browserSel >= maxVis) ? (browserSel - maxVis + 1) : 0;

    if (y >= listTop && y < r.getScreenHeight() - BOTTOM_BAR_H) {
      int row = (y - listTop) / rowH;
      if (row >= 0 && row < maxVis) {
        int idx = startIdx + row;
        if (idx >= 0 && idx < totalRows) {
          browserSel = idx;
          if (hasParent && idx == 0) {
            size_t sl = browseDir.find_last_of('/');
            std::string par = (sl > 0) ? browseDir.substr(0, sl) : "/MUSIC";
            if (par.rfind("/MUSIC", 0) != 0) par = "/MUSIC";
            scanBrowserDir(par);
            gScreenDirty = true;
          } else {
            const auto& item = browserItems[idx - (hasParent ? 1 : 0)];
            if (item.isDir) {
              scanBrowserDir(item.fullPath);
              gScreenDirty = true;
            } else {
              selectFolderAndTrack(browseDir, item.fullPath);
            }
          }
        }
      }
    }
    return;
  }

  // ---- Player View ----
  if (bar >= 0) {
    if (bar == 0) {
      scanBrowserDir(browseDir);
      curView = Mp3View::BROWSER;
      gScreenDirty = true;
    } else if (bar == 1) {
      if (wifiMgrIsConnected() && !mp3Httpd) mp3WifiServerStart();
      curView = Mp3View::WIFI_QR;
      gScreenDirty = true;
    } else if (bar == 2) {
      // Manual Lock Screen: keeps MP3 playing & updates track title via partial refresh!
      screensaverEnter();
    } else if (bar == 3) {
      gScreen = AppScreen::SD_APPS;
      gScreenDirty = true;
    }
    return;
  }

  const WheelGeom G = computePlayerGeom(r.getScreenWidth(), r.getScreenHeight());

  // Quick chip strip hit test
  if (x >= G.lcdX && x < G.lcdX + G.lcdW && y >= G.chipY && y <= G.chipY + G.chipH) {
    int chipW = G.lcdW / 6;
    int ci = (x - G.lcdX) / chipW;
    if (ci == 0) toggleShuffle();
    else if (ci == 1) cycleRepeat();
    else if (ci == 2) mp3AdjustVolume(-10);
    else if (ci == 3) mp3AdjustVolume(+10);
    else if (ci == 4) {
      if (wifiMgrIsConnected() && !mp3Httpd) mp3WifiServerStart();
      curView = Mp3View::WIFI_QR;
      gScreenDirty = true;
    }
    else if (ci == 5) screensaverEnter();
    return;
  }

  // Click Wheel polar hit test
  int dx = x - G.cx;
  int dy = y - G.cy;
  int dist2 = dx * dx + dy * dy;
  if (dist2 <= (G.outerR + 14) * (G.outerR + 14)) {
    if (dist2 <= G.innerR * G.innerR) {
      togglePlayPause();
    } else {
      int adx = dx < 0 ? -dx : dx;
      int ady = dy < 0 ? -dy : dy;
      if (ady >= adx) {
        if (dy < 0) {
          // Top: MENU
          scanBrowserDir(browseDir);
          curView = Mp3View::BROWSER;
          gScreenDirty = true;
        } else {
          // Bottom: > ||
          togglePlayPause();
        }
      } else {
        if (dx < 0) {
          // Left: |<<
          if (decodedElapsedSec > 3 && mp3IsPlaying()) openCurrentTrackForPlayback(true);
          else advanceTrack(-1, false);
        } else {
          // Right: >>|
          advanceTrack(+1, false);
        }
      }
    }
    return;
  }

  // Tapping LCD opens folder browser if empty, else Wi-Fi QR
  if (x >= G.lcdX && x <= G.lcdX + G.lcdW && y >= G.lcdY && y <= G.lcdY + G.lcdH) {
    if (playlist.empty()) {
      scanBrowserDir(browseDir);
      curView = Mp3View::BROWSER;
    } else if (!isUsingUsbDac() && wifiMgrIsConnected()) {
      curView = Mp3View::WIFI_QR;
    }
    gScreenDirty = true;
  }
}

void handleMp3Key(const KeyEvent& ev) {
  if (!ev.pressed) return;

  if (curView == Mp3View::WIFI_QR) {
    if (ev.hidCode == HID_KEY_ESCAPE || ev.hidCode == HID_KEY_ENTER) {
      curView = Mp3View::PLAYER;
      gScreenDirty = true;
    }
    return;
  }

  if (curView == Mp3View::BROWSER) {
    bool hasParent = (browseDir != "/MUSIC" && browseDir.size() > 6);
    int total = (hasParent ? 1 : 0) + (int)browserItems.size();
    if (ev.hidCode == HID_KEY_ESCAPE) { curView = Mp3View::PLAYER; gScreenDirty = true; return; }
    if (total == 0) return;
    if (ev.hidCode == HID_KEY_UP) { browserSel = (browserSel + total - 1) % total; gScreenDirty = true; }
    else if (ev.hidCode == HID_KEY_DOWN) { browserSel = (browserSel + 1) % total; gScreenDirty = true; }
    else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
      if (hasParent && browserSel == 0) {
        size_t sl = browseDir.find_last_of('/');
        std::string par = (sl > 0) ? browseDir.substr(0, sl) : "/MUSIC";
        if (par.rfind("/MUSIC", 0) != 0) par = "/MUSIC";
        scanBrowserDir(par);
        gScreenDirty = true;
      } else {
        const auto& item = browserItems[browserSel - (hasParent ? 1 : 0)];
        if (item.isDir) { scanBrowserDir(item.fullPath); gScreenDirty = true; }
        else selectFolderAndTrack(browseDir, item.fullPath);
      }
    }
    return;
  }

  // Player View physical / keyboard shortcuts
  if (ev.hidCode == HID_KEY_ESCAPE) { gScreen = AppScreen::SD_APPS; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == ' ') togglePlayPause();
  else if (ev.hidCode == HID_KEY_UP || ev.hidCode == HID_KEY_LEFT) advanceTrack(-1, false);
  else if (ev.hidCode == HID_KEY_DOWN || ev.hidCode == HID_KEY_RIGHT) advanceTrack(+1, false);
  else if (ev.ascii == 's' || ev.ascii == 'S') toggleShuffle();
  else if (ev.ascii == 'r' || ev.ascii == 'R') cycleRepeat();
  else if (ev.ascii == 'l' || ev.ascii == 'L') screensaverEnter();
  else if (ev.ascii == 'm' || ev.ascii == 'M') {
    scanBrowserDir(browseDir);
    curView = Mp3View::BROWSER;
    gScreenDirty = true;
  }
}
