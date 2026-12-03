#include "sudoku_app.h"
#include "ui_core.h"
#include "storage_mgr.h"

#include <Arduino.h>
#include <cJSON.h>
#include <esp_random.h>
#include <cstring>
#include <string>

static uint8_t solution[81] = {};
static uint8_t puzzle[81] = {};   // non-zero = fixed clue
static uint8_t board[81] = {};    // current player board (includes clues)
static uint16_t notes[81] = {};   // pencil mark bitmask (bits 1..9)

static int selR = 4;
static int selC = 4;
static int difficulty = 0;        // 0=Easy, 1=Medium, 2=Hard
static bool pencilMode = false;
static bool gameInitialized = false;
static bool solvedState = false;
static uint32_t elapsedSec = 0;
static unsigned long lastTickMs = 0;
static std::string sudokuMsg;
static unsigned long sudokuMsgUntil = 0;

static const char* DIFF_NAMES[3] = { "Easy", "Medium", "Hard" };
static const int DIFF_HOLES[3] = { 36, 46, 54 };
static const char* SUDOKU_SAVE_PATH = "/prodigy/sudoku.json";

static uint32_t rngNext(uint32_t bound) {
  return bound ? (esp_random() % bound) : 0;
}

static void showSudokuToast(const std::string& msg) {
  sudokuMsg = msg;
  sudokuMsgUntil = millis() + 2500;
  gScreenDirty = true;
}

// ===========================================================================
// 9x9 Sudoku Generator & Uniqueness Verifier
// ===========================================================================

// Fast MRV backtracking solver counting up to `limit` solutions
static void countSolutionsRec(uint8_t g[81], int& count, int limit) {
  if (count >= limit) return;
  int bestIdx = -1;
  uint16_t bestMask = 0;
  int bestCnt = 10;

  for (int idx = 0; idx < 81; idx++) {
    if (g[idx] != 0) continue;
    int r = idx / 9;
    int c = idx % 9;
    uint16_t used = 0;
    for (int i = 0; i < 9; i++) {
      uint8_t a = g[r * 9 + i];
      uint8_t b = g[i * 9 + c];
      if (a) used |= (1u << a);
      if (b) used |= (1u << b);
    }
    int br = (r / 3) * 3, bc = (c / 3) * 3;
    for (int dr = 0; dr < 3; dr++) {
      for (int dc = 0; dc < 3; dc++) {
        uint8_t v = g[(br + dr) * 9 + (bc + dc)];
        if (v) used |= (1u << v);
      }
    }
    uint16_t avail = (~used) & 0x03FEu;  // bits 1..9
    int cnt = __builtin_popcount(avail);
    if (cnt == 0) return;  // dead end
    if (cnt < bestCnt) {
      bestCnt = cnt;
      bestIdx = idx;
      bestMask = avail;
      if (cnt == 1) break;
    }
  }

  if (bestIdx < 0) {
    count++;
    return;
  }
  for (uint8_t d = 1; d <= 9; d++) {
    if (bestMask & (1u << d)) {
      g[bestIdx] = d;
      countSolutionsRec(g, count, limit);
      g[bestIdx] = 0;
      if (count >= limit) return;
    }
  }
}

static void generateNewPuzzle(int diff) {
  difficulty = (diff >= 0 && diff < 3) ? diff : 0;

  // 1. Canonical valid 9x9 Latin/Sudoku base
  uint8_t base[81];
  for (int r = 0; r < 9; r++) {
    for (int c = 0; c < 9; c++) {
      base[r * 9 + c] = (uint8_t)(((r * 3 + r / 3 + c) % 9) + 1);
    }
  }

  // 2. Random digit permutation 1..9
  uint8_t digitMap[10] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
  for (int i = 9; i > 1; i--) {
    int j = 1 + (int)rngNext((uint32_t)i);
    uint8_t tmp = digitMap[i];
    digitMap[i] = digitMap[j];
    digitMap[j] = tmp;
  }

  // 3. Random row/col order preserving 3x3 bands/stacks
  int rowOrder[9], colOrder[9];
  int bandOrder[3] = {0, 1, 2}, stackOrder[3] = {0, 1, 2};
  for (int i = 2; i > 0; i--) {
    int j = (int)rngNext((uint32_t)(i + 1));
    int t = bandOrder[i]; bandOrder[i] = bandOrder[j]; bandOrder[j] = t;
    j = (int)rngNext((uint32_t)(i + 1));
    t = stackOrder[i]; stackOrder[i] = stackOrder[j]; stackOrder[j] = t;
  }
  for (int b = 0; b < 3; b++) {
    int sub[3] = {0, 1, 2};
    for (int i = 2; i > 0; i--) {
      int j = (int)rngNext((uint32_t)(i + 1));
      int t = sub[i]; sub[i] = sub[j]; sub[j] = t;
    }
    for (int k = 0; k < 3; k++) rowOrder[b * 3 + k] = bandOrder[b] * 3 + sub[k];

    int subC[3] = {0, 1, 2};
    for (int i = 2; i > 0; i--) {
      int j = (int)rngNext((uint32_t)(i + 1));
      int t = subC[i]; subC[i] = subC[j]; subC[j] = t;
    }
    for (int k = 0; k < 3; k++) colOrder[b * 3 + k] = stackOrder[b] * 3 + subC[k];
  }

  bool transpose = (rngNext(2) == 1);
  for (int r = 0; r < 9; r++) {
    for (int c = 0; c < 9; c++) {
      int sr = rowOrder[transpose ? c : r];
      int sc = colOrder[transpose ? r : c];
      solution[r * 9 + c] = digitMap[base[sr * 9 + sc]];
    }
  }

  // 4. Dig holes while maintaining a guaranteed unique solution
  memcpy(puzzle, solution, 81);
  int order[81];
  for (int i = 0; i < 81; i++) order[i] = i;
  for (int i = 80; i > 0; i--) {
    int j = (int)rngNext((uint32_t)(i + 1));
    int t = order[i]; order[i] = order[j]; order[j] = t;
  }

  int targetHoles = DIFF_HOLES[difficulty];
  int holes = 0;
  uint8_t work[81];
  for (int k = 0; k < 81 && holes < targetHoles; k++) {
    int idx = order[k];
    uint8_t saved = puzzle[idx];
    puzzle[idx] = 0;
    memcpy(work, puzzle, 81);
    int sols = 0;
    countSolutionsRec(work, sols, 2);
    if (sols == 1) {
      holes++;
    } else {
      puzzle[idx] = saved;
    }
  }

  memcpy(board, puzzle, 81);
  memset(notes, 0, sizeof(notes));
  selR = 4;
  selC = 4;
  // Select first empty cell if center is a clue
  if (puzzle[selR * 9 + selC] != 0) {
    for (int i = 0; i < 81; i++) {
      if (puzzle[i] == 0) { selR = i / 9; selC = i % 9; break; }
    }
  }
  pencilMode = false;
  solvedState = false;
  elapsedSec = 0;
  lastTickMs = millis();
  gameInitialized = true;
  sudokuSave();
  showSudokuToast(std::string("New ") + DIFF_NAMES[difficulty] + " puzzle!");
}

// ===========================================================================
// Persistence (/prodigy/sudoku.json)
// ===========================================================================

void sudokuSave() {
  if (!gameInitialized) return;
  cJSON* root = cJSON_CreateObject();
  if (!root) return;

  char solStr[82], puzStr[82], brdStr[82];
  for (int i = 0; i < 81; i++) {
    solStr[i] = (char)('0' + solution[i]);
    puzStr[i] = (char)('0' + puzzle[i]);
    brdStr[i] = (char)('0' + board[i]);
  }
  solStr[81] = puzStr[81] = brdStr[81] = '\0';

  cJSON_AddNumberToObject(root, "diff", difficulty);
  cJSON_AddNumberToObject(root, "elapsed", (double)elapsedSec);
  cJSON_AddStringToObject(root, "sol", solStr);
  cJSON_AddStringToObject(root, "puz", puzStr);
  cJSON_AddStringToObject(root, "brd", brdStr);

  char* printed = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (printed) {
    storageWriteFile(SUDOKU_SAVE_PATH, printed, strlen(printed));
    free(printed);
  }
}

static bool sudokuLoad() {
  std::string raw;
  if (!storageReadFile(SUDOKU_SAVE_PATH, raw)) return false;
  cJSON* root = cJSON_Parse(raw.c_str());
  if (!root) return false;

  const cJSON* sol = cJSON_GetObjectItemCaseSensitive(root, "sol");
  const cJSON* puz = cJSON_GetObjectItemCaseSensitive(root, "puz");
  const cJSON* brd = cJSON_GetObjectItemCaseSensitive(root, "brd");
  const cJSON* dif = cJSON_GetObjectItemCaseSensitive(root, "diff");
  const cJSON* elp = cJSON_GetObjectItemCaseSensitive(root, "elapsed");

  bool ok = false;
  if (cJSON_IsString(sol) && cJSON_IsString(puz) && cJSON_IsString(brd) &&
      strlen(sol->valuestring) == 81 && strlen(puz->valuestring) == 81 && strlen(brd->valuestring) == 81) {
    bool validChars = true;
    for (int i = 0; i < 81; i++) {
      char cs = sol->valuestring[i];
      char cp = puz->valuestring[i];
      char cb = brd->valuestring[i];
      if (cs < '1' || cs > '9' || cp < '0' || cp > '9' || cb < '0' || cb > '9') {
        validChars = false;
        break;
      }
      solution[i] = (uint8_t)(cs - '0');
      puzzle[i] = (uint8_t)(cp - '0');
      board[i] = (uint8_t)(cb - '0');
    }
    if (validChars) {
      if (cJSON_IsNumber(dif) && dif->valueint >= 0 && dif->valueint < 3) difficulty = dif->valueint;
      if (cJSON_IsNumber(elp) && elp->valueint >= 0) elapsedSec = (uint32_t)elp->valueint;
      memset(notes, 0, sizeof(notes));
      ok = true;
    }
  }
  cJSON_Delete(root);
  return ok;
}

static bool checkCellConflict(int r, int c) {
  uint8_t d = board[r * 9 + c];
  if (d == 0) return false;
  for (int i = 0; i < 9; i++) {
    if (i != c && board[r * 9 + i] == d) return true;
    if (i != r && board[i * 9 + c] == d) return true;
  }
  int br = (r / 3) * 3, bc = (c / 3) * 3;
  for (int dr = 0; dr < 3; dr++) {
    for (int dc = 0; dc < 3; dc++) {
      int rr = br + dr, cc = bc + dc;
      if ((rr != r || cc != c) && board[rr * 9 + cc] == d) return true;
    }
  }
  return false;
}

static int countEmptyCells() {
  int empty = 0;
  for (int i = 0; i < 81; i++) if (board[i] == 0) empty++;
  return empty;
}

static void checkSolved() {
  for (int i = 0; i < 81; i++) {
    if (board[i] == 0 || checkCellConflict(i / 9, i % 9)) {
      solvedState = false;
      return;
    }
  }
  solvedState = true;
  showSudokuToast("CONGRATULATIONS! SOLVED!");
}

static void placeDigit(uint8_t d) {
  if (!gameInitialized || solvedState) return;
  int idx = selR * 9 + selC;
  if (puzzle[idx] != 0) {
    showSudokuToast("Clue cell (locked)");
    return;
  }
  if (d == 0) {
    board[idx] = 0;
    notes[idx] = 0;
  } else if (pencilMode) {
    if (board[idx] != 0) board[idx] = 0;
    notes[idx] ^= (1u << d);
  } else {
    board[idx] = (board[idx] == d) ? 0 : d;
    notes[idx] = 0;
    // Clear same pencil mark in peers
    if (board[idx] == d) {
      for (int i = 0; i < 9; i++) {
        notes[selR * 9 + i] &= ~(1u << d);
        notes[i * 9 + selC] &= ~(1u << d);
      }
      int br = (selR / 3) * 3, bc = (selC / 3) * 3;
      for (int dr = 0; dr < 3; dr++) {
        for (int dc = 0; dc < 3; dc++) {
          notes[(br + dr) * 9 + (bc + dc)] &= ~(1u << d);
        }
      }
    }
    checkSolved();
  }
  sudokuSave();
  gScreenDirty = true;
}

static void applyHint() {
  if (!gameInitialized || solvedState) return;
  int idx = selR * 9 + selC;
  if (board[idx] == solution[idx]) {
    // Pick first empty or wrong cell
    idx = -1;
    for (int i = 0; i < 81; i++) {
      if (board[i] != solution[i]) { idx = i; break; }
    }
    if (idx < 0) { checkSolved(); return; }
    selR = idx / 9;
    selC = idx % 9;
  }
  board[idx] = solution[idx];
  notes[idx] = 0;
  checkSolved();
  sudokuSave();
  showSudokuToast("Hint filled!");
}

void sudokuBegin() {
  // Lazy-load on first enter to keep boot instant
}

void sudokuOnEnter() {
  if (!gameInitialized) {
    if (sudokuLoad()) {
      gameInitialized = true;
      checkSolved();
    } else {
      generateNewPuzzle(0);
    }
  }
  lastTickMs = millis();
}

// ===========================================================================
// Layout Helpers (Portrait 480x800 & Landscape 800x480)
// ===========================================================================

struct SudokuLayout {
  bool landscape;
  int gridX, gridY, cellSz, gridPx;
  int padX, padY, padCols, padRows, padBtnW, padBtnH;
  int infoX, infoY, infoW;
};

static SudokuLayout computeLayout(GfxRenderer& r) {
  SudokuLayout L = {};
  int sw = r.getScreenWidth();
  int sh = r.getScreenHeight();
  L.landscape = (sw > sh);
  if (!L.landscape) {
    // Portrait 480x800
    L.infoX = 12;
    L.infoY = STATUS_BAR_H + 6;
    L.infoW = sw - 24;
    L.cellSz = 48;
    L.gridPx = L.cellSz * 9;  // 432
    L.gridX = (sw - L.gridPx) / 2;
    L.gridY = STATUS_BAR_H + 34;

    L.padCols = 5;
    L.padRows = 2;
    L.padX = 14;
    L.padY = L.gridY + L.gridPx + 14;
    int availW = sw - 28;
    int availH = (sh - BOTTOM_BAR_H - 10) - L.padY;
    L.padBtnW = availW / L.padCols;
    L.padBtnH = availH / L.padRows;
  } else {
    // Landscape 800x480
    L.cellSz = 42;
    L.gridPx = L.cellSz * 9;  // 378
    L.gridX = 16;
    L.gridY = STATUS_BAR_H + 8;

    L.infoX = L.gridX + L.gridPx + 18;
    L.infoY = STATUS_BAR_H + 10;
    L.infoW = sw - L.infoX - 14;

    L.padCols = 3;
    L.padRows = 4;
    L.padX = L.infoX;
    L.padY = STATUS_BAR_H + 66;
    int availW = sw - L.padX - 14;
    int availH = (sh - BOTTOM_BAR_H - 8) - L.padY;
    L.padBtnW = availW / L.padCols;
    L.padBtnH = availH / L.padRows;
  }
  return L;
}

void drawSudokuScreen(GfxRenderer& r, HalGPIO& gpio) {
  if (!gameInitialized) sudokuOnEnter();
  if (!solvedState && lastTickMs > 0) {
    unsigned long now = millis();
    if (now > lastTickMs) {
      elapsedSec += (uint32_t)((now - lastTickMs) / 1000);
      lastTickMs = now;
    }
  }

  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);

  uiDrawStatusBar(r, gpio, "Sudoku 9x9");

  SudokuLayout L = computeLayout(r);

  // Info strip
  int emptyCnt = countEmptyCells();
  char infoBuf[80];
  if (sudokuMsgUntil > millis() && !sudokuMsg.empty()) {
    snprintf(infoBuf, sizeof(infoBuf), "%s", sudokuMsg.c_str());
  } else if (solvedState) {
    snprintf(infoBuf, sizeof(infoBuf), "SOLVED! (%s %02lu:%02lu)",
             DIFF_NAMES[difficulty], (unsigned long)(elapsedSec / 60), (unsigned long)(elapsedSec % 60));
  } else {
    snprintf(infoBuf, sizeof(infoBuf), "%s | Left:%d | %02lu:%02lu",
             DIFF_NAMES[difficulty], emptyCnt,
             (unsigned long)(elapsedSec / 60), (unsigned long)(elapsedSec % 60));
  }
  uiText(r, FONT_SMALL, L.infoX, L.infoY, infoBuf, L.landscape ? L.infoW : (L.infoW - 104), tc, EpdFontFamily::BOLD);
  if (L.landscape) {
    uiText(r, FONT_SMALL, L.infoX, L.infoY + 22,
           pencilMode ? "Mode: PENCIL (notes)" : "Mode: NORMAL (digit)", L.infoW, tc);
  } else {
    uiRightText(r, FONT_SMALL, sw - 12, L.infoY,
                pencilMode ? "[PENCIL]" : "[DIGIT]", tc, EpdFontFamily::BOLD, 96);
  }

  // Draw 9x9 Grid Cells
  for (int row = 0; row < 9; row++) {
    for (int col = 0; col < 9; col++) {
      int idx = row * 9 + col;
      int cx = L.gridX + col * L.cellSz;
      int cy = L.gridY + row * L.cellSz;
      bool isSel = (row == selR && col == selC);
      bool isClue = (puzzle[idx] != 0);
      uint8_t val = board[idx];
      bool conflict = (!isClue && val != 0 && checkCellConflict(row, col));

      if (isSel) {
        uiFillRect(r, cx + 1, cy + 1, L.cellSz - 2, L.cellSz - 2, tc);
      }

      if (val != 0) {
        char ds[2] = { (char)('0' + val), 0 };
        EpdFontFamily::Style st = isClue ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;
        int fontId = isClue ? FONT_LARGE : FONT_BODY;
        int tw = r.getTextWidth(fontId, ds, st);
        int tx = cx + (L.cellSz - tw) / 2;
        int ty = uiCenterY(r, fontId, cy, L.cellSz);
        r.drawText(fontId, tx, ty, ds, isSel ? !tc : tc, st);

        // Subtle underline for user-entered numbers; double bar + corner dot for conflicts
        if (!isClue) {
          if (conflict) {
            uiFillRect(r, cx + L.cellSz - 9, cy + 3, 6, 6, isSel ? !tc : tc);
            uiLine(r, cx + 6, cy + L.cellSz - 5, cx + L.cellSz - 6, cy + L.cellSz - 5, isSel ? !tc : tc);
          } else {
            uiLine(r, cx + 12, cy + L.cellSz - 5, cx + L.cellSz - 12, cy + L.cellSz - 5, isSel ? !tc : tc);
          }
        }
      } else if (notes[idx] != 0) {
        // Draw tiny 3x3 pencil dots/numbers inside empty cell
        int subW = (L.cellSz - 6) / 3;
        int subH = (L.cellSz - 6) / 3;
        for (int d = 1; d <= 9; d++) {
          if (notes[idx] & (1u << d)) {
            int mr = (d - 1) / 3;
            int mc = (d - 1) % 3;
            char ds[2] = { (char)('0' + d), 0 };
            int nx = cx + 3 + mc * subW + 2;
            int ny = cy + 2 + mr * subH;
            r.drawText(FONT_SMALL, nx, ny, ds, isSel ? !tc : tc);
          }
        }
      }
    }
  }

  // Draw Grid Lines (thin 1px cell borders, thick 3px 3x3 box & outer borders)
  for (int i = 0; i <= 9; i++) {
    int px = L.gridX + i * L.cellSz;
    int py = L.gridY + i * L.cellSz;
    bool thick = (i % 3 == 0);
    uiLine(r, px, L.gridY, px, L.gridY + L.gridPx, tc);
    uiLine(r, L.gridX, py, L.gridX + L.gridPx, py, tc);
    if (thick) {
      uiLine(r, px + 1, L.gridY, px + 1, L.gridY + L.gridPx, tc);
      uiLine(r, L.gridX, py + 1, L.gridX + L.gridPx, py + 1, tc);
      if (i > 0 && i < 9) {
        uiLine(r, px - 1, L.gridY, px - 1, L.gridY + L.gridPx, tc);
        uiLine(r, L.gridX, py - 1, L.gridX + L.gridPx, py - 1, tc);
      }
    }
  }

  // Count how many of each digit 1..9 are currently placed
  int digitCnt[10] = {};
  for (int i = 0; i < 81; i++) if (board[i] >= 1 && board[i] <= 9) digitCnt[board[i]]++;

  // Draw Number Pad
  int totalBtns = L.landscape ? 12 : 10;
  for (int b = 0; b < totalBtns; b++) {
    int br = b / L.padCols;
    int bc = b % L.padCols;
    int bx = L.padX + bc * L.padBtnW + 3;
    int by = L.padY + br * L.padBtnH + 3;
    int bw = L.padBtnW - 6;
    int bh = L.padBtnH - 6;

    if (b < 9) {
      int d = b + 1;
      bool done = (digitCnt[d] >= 9);
      r.drawRect(bx, by, bw, bh, tc);
      if (!done) r.drawRect(bx + 1, by + 1, bw - 2, bh - 2, tc);
      char ds[2] = { (char)('0' + d), 0 };
      int tw = r.getTextWidth(FONT_LARGE, ds, EpdFontFamily::BOLD);
      r.drawText(FONT_LARGE, bx + (bw - tw) / 2, by + (bh - r.getTextHeight(FONT_LARGE)) / 2 - 4,
                 ds, tc, EpdFontFamily::BOLD);
      char rem[8];
      snprintf(rem, sizeof(rem), "%d", 9 - digitCnt[d]);
      if (!done) {
        int rtw = r.getTextWidth(FONT_SMALL, rem);
        r.drawText(FONT_SMALL, bx + (bw - rtw) / 2, by + bh - 18, rem, tc);
      }
    } else if (b == 9) {
      uiButton(r, bx, by, bw, bh, "Erase", false);
    } else if (b == 10) {
      uiButton(r, bx, by, bw, bh, pencilMode ? "Note:ON" : "Note", pencilMode);
    } else {
      uiButton(r, bx, by, bw, bh, "Hint", false);
    }
  }

  uiDrawBottomBar(r, "New", DIFF_NAMES[(difficulty + 1) % 3], pencilMode ? "Note:ON" : "Note", "Back");
}

void handleSudokuTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) {
      generateNewPuzzle(difficulty);
    } else if (bar == 1) {
      generateNewPuzzle((difficulty + 1) % 3);
    } else if (bar == 2) {
      pencilMode = !pencilMode;
      gScreenDirty = true;
    } else if (bar == 3) {
      sudokuSave();
      gScreen = AppScreen::SD_APPS;
      gScreenDirty = true;
    }
    return;
  }

  SudokuLayout L = computeLayout(r);

  // Tap inside 9x9 grid -> select cell
  if (x >= L.gridX && x < L.gridX + L.gridPx && y >= L.gridY && y < L.gridY + L.gridPx) {
    int col = (x - L.gridX) / L.cellSz;
    int row = (y - L.gridY) / L.cellSz;
    if (row >= 0 && row < 9 && col >= 0 && col < 9) {
      selR = row;
      selC = col;
      gScreenDirty = true;
    }
    return;
  }

  // Tap inside number pad
  int padW = L.padCols * L.padBtnW;
  int padH = L.padRows * L.padBtnH;
  if (x >= L.padX && x < L.padX + padW && y >= L.padY && y < L.padY + padH) {
    int bc = (x - L.padX) / L.padBtnW;
    int br = (y - L.padY) / L.padBtnH;
    int b = br * L.padCols + bc;
    if (b >= 0 && b < 9) {
      placeDigit((uint8_t)(b + 1));
    } else if (b == 9) {
      placeDigit(0);
    } else if (b == 10 && L.landscape) {
      pencilMode = !pencilMode;
      gScreenDirty = true;
    } else if (b == 11 && L.landscape) {
      applyHint();
    }
    return;
  }

  // Portrait: tap info bar right side toggles Pencil, left side triggers Hint
  if (!L.landscape && y >= L.infoY - 4 && y < L.gridY) {
    if (x > r.getScreenWidth() - 120) {
      pencilMode = !pencilMode;
      gScreenDirty = true;
    } else {
      applyHint();
    }
  }
}

void handleSudokuKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  if (ev.hidCode == HID_KEY_ESCAPE) {
    sudokuSave();
    gScreen = AppScreen::SD_APPS;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_UP) {
    selR = (selR + 8) % 9;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_DOWN) {
    selR = (selR + 1) % 9;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_LEFT) {
    selC = (selC + 8) % 9;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_RIGHT) {
    selC = (selC + 1) % 9;
    gScreenDirty = true;
  } else if (ev.ascii >= '1' && ev.ascii <= '9') {
    placeDigit((uint8_t)(ev.ascii - '0'));
  } else if (ev.ascii == '0' || ev.hidCode == HID_KEY_BACKSPACE || ev.hidCode == HID_KEY_DELETE) {
    placeDigit(0);
  } else if (ev.ascii == 'p' || ev.ascii == 'P') {
    pencilMode = !pencilMode;
    gScreenDirty = true;
  } else if (ev.ascii == 'h' || ev.ascii == 'H') {
    applyHint();
  } else if (ev.ascii == 'n' || ev.ascii == 'N') {
    generateNewPuzzle(difficulty);
  }
}
