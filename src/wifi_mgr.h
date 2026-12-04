#pragma once

#include "app_config.h"
#include <GfxRenderer.h>
#include <HalGPIO.h>

void wifiMgrBegin();
void wifiMgrLoop();
bool wifiMgrIsEnabled();
void wifiMgrSetEnabled(bool en);
bool wifiMgrIsConnected();
void wifiMgrStartScan();
void wifiMgrOnEnterScreen();

void drawWifiScreen(GfxRenderer& r, HalGPIO& gpio);
void handleWifiTap(GfxRenderer& r, int x, int y);
void handleWifiKey(const KeyEvent& ev);
