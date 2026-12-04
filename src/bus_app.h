#pragma once

#include "app_config.h"
#include <GfxRenderer.h>
#include <HalGPIO.h>

void busBegin();
void busLoop(bool spiBusy = false);
void busOnEnter();
const char* busStatusShort();

// Arrivals screen
void drawBusArrivalScreen(GfxRenderer& r, HalGPIO& gpio);
void handleBusArrivalTap(GfxRenderer& r, int x, int y);
void handleBusArrivalKey(const KeyEvent& ev);
void handleBusArrivalSwipe(bool up);

// Nearby / Search stops screen
void drawBusStopsScreen(GfxRenderer& r, HalGPIO& gpio);
void handleBusStopsTap(GfxRenderer& r, int x, int y);
void handleBusStopsKey(const KeyEvent& ev);
void handleBusStopsSwipe(bool up);

// USB serial commands / diagnostics
void busSetApiKey(const char* key);
void busDumpDebug();
void busTestSubwaySearch(const char* kw);
