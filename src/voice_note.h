#pragma once

#include "app_config.h"
#include <GfxRenderer.h>
#include <HalGPIO.h>
#include <string>

void voiceNoteBegin();
void voiceNoteLoop();

bool voiceNoteIsRecording();
bool voiceNoteIsBusy();

// Triggered by AI Button hold (pushToTalk=true) or UI Start button (pushToTalk=false)
void voiceNoteStartRecording(bool pushToTalk);
void voiceNoteStopAndTranscribe();
void voiceNoteCancel();
void voiceNoteRetryTranscribe();

// Helper for Settings / Web UI
const char* voiceSttProviderLabel(const char* prov);
void voiceSttCycleProvider();

// Screen UI
void drawVoiceNoteScreen(GfxRenderer& r, HalGPIO& gpio);
void handleVoiceNoteTap(GfxRenderer& r, int x, int y);
void handleVoiceNoteKey(const KeyEvent& ev);
