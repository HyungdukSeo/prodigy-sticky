#pragma once

#include "app_config.h"
#include <GfxRenderer.h>
#include <HalGPIO.h>

void bleKbdBegin();
void bleKbdLoop();
bool bleIsConnected();
void bleKbdStartScan();
bool bleKbdPopEvent(KeyEvent& out);

void drawBluetoothScreen(GfxRenderer& r, HalGPIO& gpio);
void handleBluetoothTap(GfxRenderer& r, int x, int y);
void handleBluetoothKey(const KeyEvent& ev);
