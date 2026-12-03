#pragma once

#include "app_config.h"
#include <GfxRenderer.h>
#include <HalGPIO.h>

void notesBegin();
void notesRefreshList();
int notesCount();

// List screen
void drawNotesListScreen(GfxRenderer& r, HalGPIO& gpio);
void handleNotesListTap(GfxRenderer& r, int x, int y);
void handleNotesListKey(const KeyEvent& ev);
void handleNotesListSwipe(bool up);

// Editor / Reader screen
void drawNotesEditScreen(GfxRenderer& r, HalGPIO& gpio);
void handleNotesEditTap(GfxRenderer& r, int x, int y);
void handleNotesEditKey(const KeyEvent& ev);
void handleNotesEditSwipe(bool up);
void notesSaveAndClose();
