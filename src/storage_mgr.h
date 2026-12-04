#pragma once

#include "app_config.h"
#include <cstddef>
#include <cstdint>
#include <string>

bool storageBegin();
bool storageRemountSd();
bool storageFormatSdFat32();
bool storageIsSdReady();
bool storageIsLittleFsReady();

// High-level config / profiles persistence (writes to SD if present, plus LittleFS fallback)
bool storageLoadConfig(ProdigyConfig& cfg);
bool storageSaveConfig(const ProdigyConfig& cfg);
bool storageLoadTerminals(ProdigyConfig& cfg);
bool storageSaveTerminals(const ProdigyConfig& cfg);
bool storageLoadBookmarks(ProdigyConfig& cfg);
bool storageSaveBookmarks(const ProdigyConfig& cfg);

// Raw file helpers (checks SD first, then LittleFS)
bool storageReadFile(const char* path, std::string& out);
bool storageWriteFile(const char* path, const char* data, size_t len);
// Cache helpers: writes ONLY to microSD when mounted (LittleFS fallback only if no SD)
bool storageCacheExists(const char* path);
bool storageReadCacheFile(const char* path, std::string& out);
bool storageWriteCacheFile(const char* path, const char* data, size_t len);
void storageAppendLog(const char* filename, const char* text);
