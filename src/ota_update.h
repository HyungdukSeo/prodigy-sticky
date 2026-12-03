#pragma once

#include "app_config.h"
#include <GfxRenderer.h>
#include <HalGPIO.h>
#include <string>

static constexpr uint16_t OTA_HTTP_PORT = 8080;

void otaUpdateBegin();
void otaUpdateLoop();

bool otaServerIsRunning();
bool otaServerIsReceiving();
void otaServerStart();
void otaServerStop();
void otaServerToggle();
std::string otaServerUrlShort();

void otaUpdateRefreshList();
int otaUpdateFileCount();

void drawOtaUpdateScreen(GfxRenderer& r, HalGPIO& gpio);
void handleOtaUpdateTap(GfxRenderer& r, int x, int y);
void handleOtaUpdateKey(const KeyEvent& ev);
