#pragma once

#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>

// --- Version ---
#define PRODIGY_VERSION "1.0.0"

// --- App Screens ---
enum class AppScreen : uint8_t {
  HOME = 0,
  TERMINAL_LIST,
  TERMINAL_EDIT,
  TERMINAL_SESSION,
  TAILSCALE,
  WIFI,
  BLUETOOTH,
  SD_APPS,
  SETTINGS,
  PEPE_CHAT,
  PEPE_ROOMS,
  NOTES_LIST,
  NOTES_EDIT,
  BUS_ARRIVAL,
  BUS_STOPS,
  SUDOKU,
  MP3_PLAYER,
  OTA_UPDATE,
  SCREENSAVER,
  VOICE_NOTE
};

// --- Display Orientation (maps to GfxRenderer::Orientation) ---
enum class Orientation : uint8_t {
  PORTRAIT = 0,
  LANDSCAPE_CW = 1,
  PORTRAIT_INV = 2,
  LANDSCAPE_CCW = 3
};

// --- Terminal Protocol ---
enum class TermProto : uint8_t {
  SSH = 0,
  TELNET = 1
};

static constexpr int MAX_TERMINAL_PROFILES = 10;
static constexpr int MAX_WIFI_PROFILES = 8;
static constexpr int MAX_BOOKMARKS = 12;
static constexpr int MAX_BUS_STOPS = 10;

enum class TransitType : uint8_t {
  BUS = 0,
  SUBWAY = 1
};

struct SavedBusStop {
  TransitType type = TransitType::BUS;
  char arsId[24] = "";       // Bus: 5-digit ARS-ID | Subway: TAGO subwayStationId
  char name[48] = "";        // Stop/station display name
  char lineName[32] = "";    // Subway: route/line name (e.g. "서울 2호선")
  char upDown[4] = "";       // Subway: "U" (상행/내선) or "D" (하행/외선)
  char dirName[40] = "";     // Subway: direction label (e.g. "성수 방면")
};

struct TerminalProfile {
  bool used = false;
  char name[32] = "";
  TermProto proto = TermProto::SSH;
  char host[64] = "";
  uint16_t port = 22;
  char user[32] = "";
  char pass[64] = "";
};

struct WifiProfile {
  char ssid[33] = "";
  char pass[65] = "";
};

struct BookmarkItem {
  char title[32] = "";
  char url[192] = "";
};

struct ProdigyConfig {
  // UI prefs
  Orientation orientation = Orientation::PORTRAIT;
  bool gyroAuto = true;
  bool darkMode = false;

  // Smart Hybrid Screensaver / Power Policy
  uint16_t screensaverMin = 5;     // 0=OFF, 1, 3, 5, 10, 15, 30 min
  uint8_t screensaverStyle = 0;    // 0=Clock+Info, 1=SD Photos, 2=Minimal Clock
  bool batteryAutoSleep = true;    // true: USB=Desk Clock, Battery=Deep Sleep Cover

  // Radio power toggles
  bool wifiEnabled = true;
  bool bleEnabled = true;

  // Wi-Fi
  std::vector<WifiProfile> wifiList;
  char lastWifiSsid[33] = "";

  // Tailscale (MicroLink)
  char tailscaleAuthKey[128] = "";
  char tailscaleHostname[32] = "prodigy-sticky";
  char tailscaleExitNode[24] = "";  // Selected exit node VPN IP (e.g. "100.x.y.z", empty = off)
  bool tailscaleAutoConnect = true;

  // Browser & Companion Bridge (for Web AI Chat / JS SPA)
  char companionUrl[160] = "http://100.64.0.1:8765";
  char browserHomeUrl[192] = "http://100.64.0.1:3000";
  bool browserRemoteMode = true;  // true = Remote Chromium Companion, false = Lite HTML
  std::vector<BookmarkItem> bookmarks;

  // Native PePe AI Chat (SSE + /api/cmd mobile protocol)
  char pepeUrl[256] = "http://100.64.0.1:17810/?k=";

  // Real-Time Bus Arrivals (Seoul OpenAPI / m.bus.go.kr — up to 10 registered stops)
  char busApiKey[128] = "";
  char busArsId[16] = "";
  char busStopName[64] = "";
  double busLat = 0.0;
  double busLon = 0.0;
  std::vector<SavedBusStop> busStops;

  // Terminal profiles (up to 10)
  TerminalProfile terminals[MAX_TERMINAL_PROFILES];

  // AI Voice-to-Note STT (Korean + English via Groq/OpenAI/Gemini/Custom Whisper)
  char sttProvider[16] = "groq";   // "groq" | "openai" | "gemini" | "custom"
  char sttApiKey[160] = "";
  char sttUrl[192] = "";
  char sttModel[48] = "";

  // Reserved AI provider label
  char aiProvider[16] = "claude";  // "claude" | "gemini"
};

// --- Unified Key Event (BLE Keyboard + OSK + Physical Buttons) ---
struct KeyEvent {
  uint8_t hidCode = 0;    // USB HID usage code (0 if ASCII-only from OSK)
  uint8_t modifiers = 0;  // HID modifier bitmap
  char ascii = 0;         // Resolved printable ASCII or control char (0 if special key)
  bool pressed = true;
};

// --- Font IDs ---
#define FONT_LARGE   (-1422711852)  // notosans 16
#define FONT_BODY    (-1014561631)  // notosans 14
#define FONT_UI      (-1559651934)  // notosans 12
#define FONT_SMALL   (-1246724383)  // ubuntu 10

// --- HID Keycodes ---
static constexpr uint8_t HID_KEY_A          = 0x04;
static constexpr uint8_t HID_KEY_Z          = 0x1D;
static constexpr uint8_t HID_KEY_1          = 0x1E;
static constexpr uint8_t HID_KEY_0          = 0x27;
static constexpr uint8_t HID_KEY_ENTER      = 0x28;
static constexpr uint8_t HID_KEY_ESCAPE     = 0x29;
static constexpr uint8_t HID_KEY_BACKSPACE  = 0x2A;
static constexpr uint8_t HID_KEY_TAB        = 0x2B;
static constexpr uint8_t HID_KEY_SPACE      = 0x2C;
static constexpr uint8_t HID_KEY_DELETE     = 0x4C;
static constexpr uint8_t HID_KEY_HOME       = 0x4A;
static constexpr uint8_t HID_KEY_PGUP       = 0x4B;
static constexpr uint8_t HID_KEY_END        = 0x4D;
static constexpr uint8_t HID_KEY_PGDN       = 0x4E;
static constexpr uint8_t HID_KEY_RIGHT      = 0x4F;
static constexpr uint8_t HID_KEY_LEFT       = 0x50;
static constexpr uint8_t HID_KEY_DOWN       = 0x51;
static constexpr uint8_t HID_KEY_UP         = 0x52;

// --- HID Modifier Masks ---
static constexpr uint8_t MOD_CTRL_LEFT   = 0x01;
static constexpr uint8_t MOD_SHIFT_LEFT  = 0x02;
static constexpr uint8_t MOD_ALT_LEFT    = 0x04;
static constexpr uint8_t MOD_GUI_LEFT    = 0x08;
static constexpr uint8_t MOD_CTRL_RIGHT  = 0x10;
static constexpr uint8_t MOD_SHIFT_RIGHT = 0x20;
static constexpr uint8_t MOD_ALT_RIGHT   = 0x40;
static constexpr uint8_t MOD_GUI_RIGHT   = 0x80;

inline bool isCtrl(uint8_t mod)  { return (mod & MOD_CTRL_LEFT)  || (mod & MOD_CTRL_RIGHT); }
inline bool isShift(uint8_t mod) { return (mod & MOD_SHIFT_LEFT) || (mod & MOD_SHIFT_RIGHT); }
inline bool isAlt(uint8_t mod)   { return (mod & MOD_ALT_LEFT)   || (mod & MOD_ALT_RIGHT); }

// --- Global shared state ---
extern ProdigyConfig gConfig;
extern AppScreen gScreen;
extern bool gScreenDirty;
extern bool gForceFullRefresh;
