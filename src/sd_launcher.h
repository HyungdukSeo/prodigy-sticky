#pragma once

#include "app_config.h"
#include <GfxRenderer.h>
#include <HalGPIO.h>

// Call at very start of boot: holding UP+DOWN reverts boot partition to ota_0 (Prodigy OS)
void sdLauncherCheckRecoveryBoot();

void sdLauncherRefreshList();
void drawSdAppsScreen(GfxRenderer& r, HalGPIO& gpio);
void handleSdAppsTap(GfxRenderer& r, int x, int y);
void handleSdAppsKey(const KeyEvent& ev);
