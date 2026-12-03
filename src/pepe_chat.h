#pragma once

#include "app_config.h"
#include <GfxRenderer.h>
#include <HalGPIO.h>

void pepeChatBegin();
void pepeChatLoop();
void pepeChatEnsureConnected();
void pepeChatDisconnect();
bool pepeChatIsConnected();
const char* pepeChatStatusShort();

// Save a pairing URL (e.g. http://host:port/?k=KEY), switch to PEPE_CHAT, and connect
void pepeChatOpenWithUrl(const char* url);

// Paste transcribed voice text directly into PePe Chat draft box (or show status toast)
void pepeChatAppendDraft(const std::string& text);
void pepeChatShowToast(const std::string& msg);

// Screens
void drawPepeChatScreen(GfxRenderer& r, HalGPIO& gpio);
void handlePepeChatTap(GfxRenderer& r, int x, int y);
void handlePepeChatKey(const KeyEvent& ev);
void handlePepeChatSwipe(bool up);

void drawPepeRoomsScreen(GfxRenderer& r, HalGPIO& gpio);
void handlePepeRoomsTap(GfxRenderer& r, int x, int y);
void handlePepeRoomsKey(const KeyEvent& ev);
void handlePepeRoomsSwipe(bool up);

// USB serial diagnostics
void pepeChatDumpDebug();
void pepeChatSelectRoomIndex(int idx);
