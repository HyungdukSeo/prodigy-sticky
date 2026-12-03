#pragma once

#include "app_config.h"
#include <GfxRenderer.h>
#include <HalGPIO.h>

void sudokuBegin();
void sudokuOnEnter();
void sudokuSave();

void drawSudokuScreen(GfxRenderer& r, HalGPIO& gpio);
void handleSudokuTap(GfxRenderer& r, int x, int y);
void handleSudokuKey(const KeyEvent& ev);
