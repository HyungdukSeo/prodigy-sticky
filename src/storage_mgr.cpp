#include "storage_mgr.h"

#include <Arduino.h>
#include <LittleFS.h>
#include <SDCardManager.h>
#include <cJSON.h>
#include <cstring>

static bool sdReady = false;
static bool lfsReady = false;

static void ensureDirs() {
  if (sdReady) {
    if (!SdMan.exists("/prodigy")) SdMan.mkdir("/prodigy");
    if (!SdMan.exists("/prodigy/fonts")) SdMan.mkdir("/prodigy/fonts");
    if (!SdMan.exists("/prodigy/logs")) SdMan.mkdir("/prodigy/logs");
    if (!SdMan.exists("/prodigy/photos")) SdMan.mkdir("/prodigy/photos");
    if (!SdMan.exists("/prodigy/updates")) SdMan.mkdir("/prodigy/updates");
    if (!SdMan.exists("/prodigy/transit")) SdMan.mkdir("/prodigy/transit");
    if (!SdMan.exists("/MUSIC")) SdMan.mkdir("/MUSIC");
    if (!SdMan.exists("/apps")) SdMan.mkdir("/apps");
  }
  if (lfsReady) {
    if (!LittleFS.exists("/prodigy")) LittleFS.mkdir("/prodigy");
    if (!LittleFS.exists("/prodigy/transit")) LittleFS.mkdir("/prodigy/transit");
  }
}

bool storageBegin() {
  lfsReady = LittleFS.begin(true, "/littlefs", 8, "spiffs");
  sdReady = SdMan.begin();
  ensureDirs();
  Serial.printf("[STORAGE] SD=%d LittleFS=%d\n", sdReady ? 1 : 0, lfsReady ? 1 : 0);
  return sdReady || lfsReady;
}

bool storageRemountSd() {
  sdReady = SdMan.retryBegin();
  if (sdReady) ensureDirs();
  Serial.printf("[STORAGE] SD remount=%d\n", sdReady ? 1 : 0);
  return sdReady;
}

bool storageFormatSdFat32() {
  sdReady = SdMan.formatFat32();
  if (sdReady) {
    ensureDirs();
    storageSaveConfig(gConfig);
    storageSaveTerminals(gConfig);
    storageSaveBookmarks(gConfig);
  }
  return sdReady;
}

bool storageIsSdReady() { return sdReady; }
bool storageIsLittleFsReady() { return lfsReady; }

bool storageReadFile(const char* path, std::string& out) {
  out.clear();
  if (sdReady && SdMan.exists(path)) {
    FsFile f;
    if (SdMan.openFileForRead("STG", path, f)) {
      size_t sz = f.fileSize();
      if (sz > 0 && sz < 262144) {
        out.resize(sz);
        int n = f.read(&out[0], sz);
        f.close();
        if (n > 0) {
          out.resize((size_t)n);
          return true;
        }
      } else {
        f.close();
      }
    }
  }
  if (lfsReady && LittleFS.exists(path)) {
    File f = LittleFS.open(path, "r");
    if (f) {
      size_t sz = f.size();
      if (sz > 0 && sz < 262144) {
        out.resize(sz);
        size_t n = f.readBytes(&out[0], sz);
        f.close();
        out.resize(n);
        return n > 0;
      }
      f.close();
    }
  }
  return false;
}

bool storageWriteFile(const char* path, const char* data, size_t len) {
  bool ok = false;
  if (sdReady) {
    SdMan.remove(path);
    FsFile f;
    if (SdMan.openFileForWrite("STG", path, f)) {
      size_t written = f.write((const uint8_t*)data, len);
      f.sync();
      f.close();
      ok = (written == len);
    }
  }
  if (lfsReady) {
    File f = LittleFS.open(path, "w");
    if (f) {
      size_t written = f.write((const uint8_t*)data, len);
      f.close();
      if (written == len) ok = true;
    }
  }
  return ok;
}

bool storageCacheExists(const char* path) {
  if (!path || !path[0]) return false;
  if (sdReady) return SdMan.exists(path);
  if (lfsReady) return LittleFS.exists(path);
  return false;
}

bool storageReadCacheFile(const char* path, std::string& out) {
  return storageReadFile(path, out);
}

bool storageWriteCacheFile(const char* path, const char* data, size_t len) {
  if (!path || !data || len == 0) return false;
  if (sdReady) {
    SdMan.remove(path);
    FsFile f;
    if (SdMan.openFileForWrite("TCH", path, f)) {
      size_t written = f.write((const uint8_t*)data, len);
      f.sync();
      f.close();
      return written == len;
    }
    return false;
  }
  if (lfsReady) {
    File f = LittleFS.open(path, "w");
    if (f) {
      size_t written = f.write((const uint8_t*)data, len);
      f.close();
      return written == len;
    }
  }
  return false;
}

void storageAppendLog(const char* filename, const char* text) {
  if (!sdReady || !filename || !text) return;
  char path[96];
  snprintf(path, sizeof(path), "/prodigy/logs/%s", filename);
  FsFile f;
  if (SdMan.openFileForAppend("LOG", path, f)) {
    f.write((const uint8_t*)text, strlen(text));
    f.close();
  }
}

static void copyStr(char* dst, size_t dstSize, const cJSON* obj, const char* key, const char* defVal = nullptr) {
  const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
  if (cJSON_IsString(item) && item->valuestring) {
    strncpy(dst, item->valuestring, dstSize - 1);
    dst[dstSize - 1] = '\0';
  } else if (defVal) {
    strncpy(dst, defVal, dstSize - 1);
    dst[dstSize - 1] = '\0';
  }
}

bool storageLoadConfig(ProdigyConfig& cfg) {
  std::string raw;
  if (!storageReadFile("/prodigy/config.json", raw)) {
    // Seed default bookmarks
    if (cfg.bookmarks.empty()) {
      BookmarkItem b1;
      strncpy(b1.title, "AI Web Chat", sizeof(b1.title) - 1);
      strncpy(b1.url, cfg.browserHomeUrl, sizeof(b1.url) - 1);
      cfg.bookmarks.push_back(b1);

      BookmarkItem b2;
      strncpy(b2.title, "Tailscale Admin", sizeof(b2.title) - 1);
      strncpy(b2.url, "https://login.tailscale.com/admin/machines", sizeof(b2.url) - 1);
      cfg.bookmarks.push_back(b2);

      BookmarkItem b3;
      strncpy(b3.title, "DuckDuckGo Lite", sizeof(b3.title) - 1);
      strncpy(b3.url, "https://lite.duckduckgo.com/lite/", sizeof(b3.url) - 1);
      cfg.bookmarks.push_back(b3);
    }
    return false;
  }

  cJSON* root = cJSON_Parse(raw.c_str());
  if (!root) return false;

  const cJSON* orient = cJSON_GetObjectItemCaseSensitive(root, "orientation");
  if (cJSON_IsNumber(orient) && orient->valueint >= 0 && orient->valueint <= 3) {
    cfg.orientation = (Orientation)orient->valueint;
  }
  const cJSON* gyro = cJSON_GetObjectItemCaseSensitive(root, "gyroAuto");
  if (cJSON_IsBool(gyro)) cfg.gyroAuto = cJSON_IsTrue(gyro);

  const cJSON* dark = cJSON_GetObjectItemCaseSensitive(root, "darkMode");
  if (cJSON_IsBool(dark)) cfg.darkMode = cJSON_IsTrue(dark);

  const cJSON* ssMin = cJSON_GetObjectItemCaseSensitive(root, "screensaverMin");
  if (cJSON_IsNumber(ssMin) && ssMin->valueint >= 0 && ssMin->valueint <= 120) {
    cfg.screensaverMin = (uint16_t)ssMin->valueint;
  }
  const cJSON* ssStyle = cJSON_GetObjectItemCaseSensitive(root, "screensaverStyle");
  if (cJSON_IsNumber(ssStyle) && ssStyle->valueint >= 0 && ssStyle->valueint <= 2) {
    cfg.screensaverStyle = (uint8_t)ssStyle->valueint;
  }
  const cJSON* batSleep = cJSON_GetObjectItemCaseSensitive(root, "batteryAutoSleep");
  if (cJSON_IsBool(batSleep)) cfg.batteryAutoSleep = cJSON_IsTrue(batSleep);

  const cJSON* wfEn = cJSON_GetObjectItemCaseSensitive(root, "wifiEnabled");
  if (cJSON_IsBool(wfEn)) cfg.wifiEnabled = cJSON_IsTrue(wfEn);
  const cJSON* btEn = cJSON_GetObjectItemCaseSensitive(root, "bleEnabled");
  if (cJSON_IsBool(btEn)) cfg.bleEnabled = cJSON_IsTrue(btEn);

  copyStr(cfg.lastWifiSsid, sizeof(cfg.lastWifiSsid), root, "lastWifiSsid");
  copyStr(cfg.tailscaleAuthKey, sizeof(cfg.tailscaleAuthKey), root, "tailscaleAuthKey");
  copyStr(cfg.tailscaleHostname, sizeof(cfg.tailscaleHostname), root, "tailscaleHostname", "prodigy-sticky");
  copyStr(cfg.tailscaleExitNode, sizeof(cfg.tailscaleExitNode), root, "tailscaleExitNode");
  const cJSON* tsAuto = cJSON_GetObjectItemCaseSensitive(root, "tailscaleAutoConnect");
  if (cJSON_IsBool(tsAuto)) cfg.tailscaleAutoConnect = cJSON_IsTrue(tsAuto);

  copyStr(cfg.companionUrl, sizeof(cfg.companionUrl), root, "companionUrl", "http://100.64.0.1:8765");
  copyStr(cfg.browserHomeUrl, sizeof(cfg.browserHomeUrl), root, "browserHomeUrl", "http://100.64.0.1:3000");
  const cJSON* rem = cJSON_GetObjectItemCaseSensitive(root, "browserRemoteMode");
  if (cJSON_IsBool(rem)) cfg.browserRemoteMode = cJSON_IsTrue(rem);
  copyStr(cfg.pepeUrl, sizeof(cfg.pepeUrl), root, "pepeUrl", "http://100.64.0.1:17810/?k=");
  copyStr(cfg.busApiKey, sizeof(cfg.busApiKey), root, "busApiKey");
  copyStr(cfg.busArsId, sizeof(cfg.busArsId), root, "busArsId");
  copyStr(cfg.busStopName, sizeof(cfg.busStopName), root, "busStopName");
  const cJSON* blat = cJSON_GetObjectItemCaseSensitive(root, "busLat");
  if (cJSON_IsNumber(blat)) cfg.busLat = blat->valuedouble;
  const cJSON* blon = cJSON_GetObjectItemCaseSensitive(root, "busLon");
  if (cJSON_IsNumber(blon)) cfg.busLon = blon->valuedouble;

  copyStr(cfg.sttProvider, sizeof(cfg.sttProvider), root, "sttProvider", "groq");
  copyStr(cfg.sttApiKey, sizeof(cfg.sttApiKey), root, "sttApiKey");
  copyStr(cfg.sttUrl, sizeof(cfg.sttUrl), root, "sttUrl");
  copyStr(cfg.sttModel, sizeof(cfg.sttModel), root, "sttModel");
  copyStr(cfg.aiProvider, sizeof(cfg.aiProvider), root, "aiProvider", "claude");

  cfg.wifiList.clear();
  const cJSON* wifiArr = cJSON_GetObjectItemCaseSensitive(root, "wifi");
  if (cJSON_IsArray(wifiArr)) {
    const cJSON* el = nullptr;
    cJSON_ArrayForEach(el, wifiArr) {
      if ((int)cfg.wifiList.size() >= MAX_WIFI_PROFILES) break;
      WifiProfile wp;
      copyStr(wp.ssid, sizeof(wp.ssid), el, "ssid");
      copyStr(wp.pass, sizeof(wp.pass), el, "pass");
      if (wp.ssid[0]) cfg.wifiList.push_back(wp);
    }
  }

  cfg.busStops.clear();
  const cJSON* busArr = cJSON_GetObjectItemCaseSensitive(root, "busStops");
  if (cJSON_IsArray(busArr)) {
    const cJSON* el = nullptr;
    cJSON_ArrayForEach(el, busArr) {
      if ((int)cfg.busStops.size() >= MAX_BUS_STOPS) break;
      SavedBusStop bs;
      char typeStr[12] = "";
      copyStr(typeStr, sizeof(typeStr), el, "type", "bus");
      bs.type = (strcmp(typeStr, "subway") == 0) ? TransitType::SUBWAY : TransitType::BUS;
      copyStr(bs.arsId, sizeof(bs.arsId), el, "arsId");
      copyStr(bs.name, sizeof(bs.name), el, "name");
      copyStr(bs.lineName, sizeof(bs.lineName), el, "lineName");
      copyStr(bs.upDown, sizeof(bs.upDown), el, "upDown");
      copyStr(bs.dirName, sizeof(bs.dirName), el, "dirName");
      if (bs.arsId[0]) cfg.busStops.push_back(bs);
    }
  }
  // Auto-migrate legacy single busArsId into registered stops slot #1
  if (cfg.busStops.empty() && cfg.busArsId[0]) {
    SavedBusStop bs;
    strncpy(bs.arsId, cfg.busArsId, sizeof(bs.arsId) - 1);
    bs.arsId[sizeof(bs.arsId) - 1] = '\0';
    strncpy(bs.name, cfg.busStopName, sizeof(bs.name) - 1);
    bs.name[sizeof(bs.name) - 1] = '\0';
    cfg.busStops.push_back(bs);
  }

  cJSON_Delete(root);
  return true;
}

bool storageSaveConfig(const ProdigyConfig& cfg) {
  cJSON* root = cJSON_CreateObject();
  if (!root) return false;

  cJSON_AddNumberToObject(root, "orientation", (int)cfg.orientation);
  cJSON_AddBoolToObject(root, "gyroAuto", cfg.gyroAuto);
  cJSON_AddBoolToObject(root, "darkMode", cfg.darkMode);
  cJSON_AddNumberToObject(root, "screensaverMin", cfg.screensaverMin);
  cJSON_AddNumberToObject(root, "screensaverStyle", cfg.screensaverStyle);
  cJSON_AddBoolToObject(root, "batteryAutoSleep", cfg.batteryAutoSleep);
  cJSON_AddBoolToObject(root, "wifiEnabled", cfg.wifiEnabled);
  cJSON_AddBoolToObject(root, "bleEnabled", cfg.bleEnabled);
  cJSON_AddStringToObject(root, "lastWifiSsid", cfg.lastWifiSsid);
  cJSON_AddStringToObject(root, "tailscaleAuthKey", cfg.tailscaleAuthKey);
  cJSON_AddStringToObject(root, "tailscaleHostname", cfg.tailscaleHostname);
  cJSON_AddStringToObject(root, "tailscaleExitNode", cfg.tailscaleExitNode);
  cJSON_AddBoolToObject(root, "tailscaleAutoConnect", cfg.tailscaleAutoConnect);
  cJSON_AddStringToObject(root, "companionUrl", cfg.companionUrl);
  cJSON_AddStringToObject(root, "browserHomeUrl", cfg.browserHomeUrl);
  cJSON_AddBoolToObject(root, "browserRemoteMode", cfg.browserRemoteMode);
  cJSON_AddStringToObject(root, "pepeUrl", cfg.pepeUrl);
  cJSON_AddStringToObject(root, "busApiKey", cfg.busApiKey);
  cJSON_AddStringToObject(root, "busArsId", cfg.busArsId);
  cJSON_AddStringToObject(root, "busStopName", cfg.busStopName);
  cJSON_AddNumberToObject(root, "busLat", cfg.busLat);
  cJSON_AddNumberToObject(root, "busLon", cfg.busLon);
  cJSON* busArr = cJSON_CreateArray();
  for (const auto& bs : cfg.busStops) {
    if (!bs.arsId[0]) continue;
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", bs.type == TransitType::SUBWAY ? "subway" : "bus");
    cJSON_AddStringToObject(o, "arsId", bs.arsId);
    cJSON_AddStringToObject(o, "name", bs.name);
    if (bs.lineName[0]) cJSON_AddStringToObject(o, "lineName", bs.lineName);
    if (bs.upDown[0]) cJSON_AddStringToObject(o, "upDown", bs.upDown);
    if (bs.dirName[0]) cJSON_AddStringToObject(o, "dirName", bs.dirName);
    cJSON_AddItemToArray(busArr, o);
  }
  cJSON_AddItemToObject(root, "busStops", busArr);

  cJSON_AddStringToObject(root, "sttProvider", cfg.sttProvider);
  cJSON_AddStringToObject(root, "sttApiKey", cfg.sttApiKey);
  cJSON_AddStringToObject(root, "sttUrl", cfg.sttUrl);
  cJSON_AddStringToObject(root, "sttModel", cfg.sttModel);
  cJSON_AddStringToObject(root, "aiProvider", cfg.aiProvider);

  cJSON* wifiArr = cJSON_CreateArray();
  for (const auto& wp : cfg.wifiList) {
    cJSON* item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "ssid", wp.ssid);
    cJSON_AddStringToObject(item, "pass", wp.pass);
    cJSON_AddItemToArray(wifiArr, item);
  }
  cJSON_AddItemToObject(root, "wifi", wifiArr);

  char* printed = cJSON_Print(root);
  cJSON_Delete(root);
  if (!printed) return false;
  bool ok = storageWriteFile("/prodigy/config.json", printed, strlen(printed));
  free(printed);
  return ok;
}

bool storageLoadTerminals(ProdigyConfig& cfg) {
  for (int i = 0; i < MAX_TERMINAL_PROFILES; i++) {
    cfg.terminals[i] = TerminalProfile{};
  }
  std::string raw;
  if (!storageReadFile("/prodigy/terminals.json", raw)) {
    // Seed 1 example template slot so user can see the structure immediately
    cfg.terminals[0].used = true;
    strncpy(cfg.terminals[0].name, "Home Server (Edit Me)", sizeof(cfg.terminals[0].name) - 1);
    cfg.terminals[0].proto = TermProto::SSH;
    strncpy(cfg.terminals[0].host, "100.64.0.1", sizeof(cfg.terminals[0].host) - 1);
    cfg.terminals[0].port = 22;
    strncpy(cfg.terminals[0].user, "ubuntu", sizeof(cfg.terminals[0].user) - 1);
    strncpy(cfg.terminals[0].pass, "", sizeof(cfg.terminals[0].pass) - 1);
    return false;
  }

  cJSON* root = cJSON_Parse(raw.c_str());
  if (!root || !cJSON_IsArray(root)) {
    if (root) cJSON_Delete(root);
    return false;
  }

  int idx = 0;
  const cJSON* el = nullptr;
  cJSON_ArrayForEach(el, root) {
    if (idx >= MAX_TERMINAL_PROFILES) break;
    TerminalProfile& t = cfg.terminals[idx];
    t.used = true;
    copyStr(t.name, sizeof(t.name), el, "name", "Server");
    char protoStr[16] = "ssh";
    copyStr(protoStr, sizeof(protoStr), el, "proto", "ssh");
    t.proto = (strcasecmp(protoStr, "telnet") == 0) ? TermProto::TELNET : TermProto::SSH;
    copyStr(t.host, sizeof(t.host), el, "host");
    const cJSON* port = cJSON_GetObjectItemCaseSensitive(el, "port");
    t.port = (cJSON_IsNumber(port) && port->valueint > 0 && port->valueint <= 65535)
                 ? (uint16_t)port->valueint
                 : (t.proto == TermProto::SSH ? 22 : 23);
    copyStr(t.user, sizeof(t.user), el, "user");
    copyStr(t.pass, sizeof(t.pass), el, "pass");
    if (t.host[0]) idx++;
    else t.used = false;
  }

  cJSON_Delete(root);
  return true;
}

bool storageSaveTerminals(const ProdigyConfig& cfg) {
  cJSON* arr = cJSON_CreateArray();
  if (!arr) return false;
  for (int i = 0; i < MAX_TERMINAL_PROFILES; i++) {
    const TerminalProfile& t = cfg.terminals[i];
    if (!t.used || !t.host[0]) continue;
    cJSON* item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "name", t.name[0] ? t.name : t.host);
    cJSON_AddStringToObject(item, "proto", t.proto == TermProto::TELNET ? "telnet" : "ssh");
    cJSON_AddStringToObject(item, "host", t.host);
    cJSON_AddNumberToObject(item, "port", t.port);
    cJSON_AddStringToObject(item, "user", t.user);
    cJSON_AddStringToObject(item, "pass", t.pass);
    cJSON_AddItemToArray(arr, item);
  }
  char* printed = cJSON_Print(arr);
  cJSON_Delete(arr);
  if (!printed) return false;
  bool ok = storageWriteFile("/prodigy/terminals.json", printed, strlen(printed));
  free(printed);
  return ok;
}

bool storageLoadBookmarks(ProdigyConfig& cfg) {
  std::string raw;
  if (!storageReadFile("/prodigy/bookmarks.json", raw)) return false;
  cJSON* root = cJSON_Parse(raw.c_str());
  if (!root || !cJSON_IsArray(root)) {
    if (root) cJSON_Delete(root);
    return false;
  }
  cfg.bookmarks.clear();
  const cJSON* el = nullptr;
  cJSON_ArrayForEach(el, root) {
    if ((int)cfg.bookmarks.size() >= MAX_BOOKMARKS) break;
    BookmarkItem b;
    copyStr(b.title, sizeof(b.title), el, "title");
    copyStr(b.url, sizeof(b.url), el, "url");
    if (b.url[0]) cfg.bookmarks.push_back(b);
  }
  cJSON_Delete(root);
  return true;
}

bool storageSaveBookmarks(const ProdigyConfig& cfg) {
  cJSON* arr = cJSON_CreateArray();
  if (!arr) return false;
  for (const auto& b : cfg.bookmarks) {
    cJSON* item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "title", b.title);
    cJSON_AddStringToObject(item, "url", b.url);
    cJSON_AddItemToArray(arr, item);
  }
  char* printed = cJSON_Print(arr);
  cJSON_Delete(arr);
  if (!printed) return false;
  bool ok = storageWriteFile("/prodigy/bookmarks.json", printed, strlen(printed));
  free(printed);
  return ok;
}
