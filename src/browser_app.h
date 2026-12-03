#pragma once

#include "app_config.h"
#include <GfxRenderer.h>
#include <HalGPIO.h>

void browserBegin();
void browserLoop();
void browserOpenUrl(const char* url);

void drawBrowserScreen(GfxRenderer& r, HalGPIO& gpio);
void handleBrowserTap(GfxRenderer& r, int x, int y);
void handleBrowserKey(const KeyEvent& ev);
