#pragma once

#include "app_config.h"
#include <GfxRenderer.h>
#include <HalGPIO.h>

void terminalBegin();
void terminalLoop();
bool terminalIsConnected();
void terminalDisconnect();

// Open editor pre-filled for a Tailscale peer or quick host
void terminalQuickConnect(const char* host, const char* label);

// USB serial / HTTP diagnostics
void terminalDumpDebug();
void terminalTestConnectSlot(int slotOneBased);
void terminalGetDebugSnapshot(std::string& outStatus, std::vector<std::string>& outLines);

void drawTerminalListScreen(GfxRenderer& r, HalGPIO& gpio);
void handleTerminalListTap(GfxRenderer& r, int x, int y);
void handleTerminalListKey(const KeyEvent& ev);

void drawTerminalEditScreen(GfxRenderer& r, HalGPIO& gpio);
void handleTerminalEditTap(GfxRenderer& r, int x, int y);
void handleTerminalEditKey(const KeyEvent& ev);

void drawTerminalSessionScreen(GfxRenderer& r, HalGPIO& gpio);
void handleTerminalSessionTap(GfxRenderer& r, int x, int y);
void handleTerminalSessionKey(const KeyEvent& ev);
