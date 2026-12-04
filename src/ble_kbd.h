#pragma once

#include "app_config.h"
#include <GfxRenderer.h>
#include <HalGPIO.h>

void bleKbdBegin();
void bleKbdLoop();
bool bleIsEnabled();
void bleSetEnabled(bool en);
bool bleIsConnected();
bool bleIsAutoRetrying();
void bleKbdStartScan(bool forceRestart = false);
void bleKbdDisconnect();
bool bleKbdPopEvent(KeyEvent& out);

void drawBluetoothScreen(GfxRenderer& r, HalGPIO& gpio);
void handleBluetoothTap(GfxRenderer& r, int x, int y);
void handleBluetoothKey(const KeyEvent& ev);
