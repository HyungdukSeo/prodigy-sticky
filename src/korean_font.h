#pragma once

#include <GfxRenderer.h>
#include <cstdint>

// Load /prodigy/fonts/hangul_16.bin from microSD into PSRAM (if present).
bool koreanFontBegin();
bool koreanFontLoaded();

// Draw a single 8x16 monospace ASCII character (or 16x16 Hangul syllable/jamo)
// Returns horizontal pixel advance (8 for ASCII, 16 for CJK/Hangul).
int drawMonoCodepoint(GfxRenderer& r, int x, int y, uint32_t cp, bool black = true);
int drawMonoCodepointScaled(GfxRenderer& r, int x, int y, uint32_t cp, bool black = true, int scale = 1);

// Draw a UTF-8 string in crisp monospace (8px ASCII / 16px Hangul, 16px height).
// Stops cleanly at x + maxW. Returns total pixel width drawn.
int drawUtf8Mono(GfxRenderer& r, int x, int y, const char* utf8, int maxW, bool black = true);
int drawUtf8MonoScaled(GfxRenderer& r, int x, int y, const char* utf8, int maxW, bool black = true, int scale = 1);

// Decode next UTF-8 codepoint from *ptr, advancing *ptr.
uint32_t nextUtf8Codepoint(const char*& ptr);
