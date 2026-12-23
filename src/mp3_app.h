#pragma once

#include "app_config.h"
#include <GfxRenderer.h>
#include <HalGPIO.h>
#include <cstddef>

void mp3Begin();
void mp3OnEnter();
void mp3Loop(bool spiBusy);

// Playback status queried by main.cpp & screensaver.cpp
bool mp3IsPlaying();
bool mp3HasActiveTrack();
bool mp3ConsumeTrackChanged();
void mp3AdjustVolume(int deltaPct);
void mp3GetNowPlaying(char* titleBuf, size_t titleLen,
                      char* subBuf, size_t subLen,
                      bool& isPlayingOut,
                      char* lyricBuf = nullptr, size_t lyricLen = 0);
const char* mp3StatusShort();

// Screen UI (iPod style + Folder Browser + Wi-Fi QR)
void drawMp3Screen(GfxRenderer& r, HalGPIO& gpio);
void handleMp3Tap(GfxRenderer& r, int x, int y);
void handleMp3Key(const KeyEvent& ev);
void handleMp3Swipe(bool up);
