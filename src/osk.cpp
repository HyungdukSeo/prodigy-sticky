#include "osk.h"
#include "ui_core.h"
#include "korean_font.h"

#include <Arduino.h>
#include <cstring>

TextInputModal gTextInput;

static const char* ROW0_LO = "qwertyuiop";
static const char* ROW1_LO = "asdfghjkl";
static const char* ROW2_LO = "zxcvbnm";

static const char* ROW0_HI = "QWERTYUIOP";
static const char* ROW1_HI = "ASDFGHJKL";
static const char* ROW2_HI = "ZXCVBNM";

static const char* ROW0_SYM = "1234567890";
static const char* ROW1_SYM = "-/:;()$&@";
static const char* ROW2_SYM = "._?!'#=";

static const char* ROW0_SYM2 = "[]{}#%^*+=";
static const char* ROW1_SYM2 = "_\\|~<>\"'`";
static const char* ROW2_SYM2 = ",.;:!?/";

// 2-beolsik display labels matching ROW0_LO / ROW1_LO / ROW2_LO
static const char* KR_ROW0_LO[10] = {"ㅂ","ㅈ","ㄷ","ㄱ","ㅅ","ㅛ","ㅕ","ㅑ","ㅐ","ㅔ"};
static const char* KR_ROW0_HI[10] = {"ㅃ","ㅉ","ㄸ","ㄲ","ㅆ","ㅛ","ㅕ","ㅑ","ㅒ","ㅖ"};
static const char* KR_ROW1[9]     = {"ㅁ","ㄴ","ㅇ","ㄹ","ㅎ","ㅗ","ㅓ","ㅏ","ㅣ"};
static const char* KR_ROW2[7]     = {"ㅋ","ㅌ","ㅊ","ㅍ","ㅠ","ㅜ","ㅡ"};

// Unique IDs for pressed-key visual inversion feedback
static constexpr int KEY_NONE   = -1;
static constexpr int KEY_CLEAR  = 10;
static constexpr int KEY_CANCEL = 11;
static constexpr int KEY_SHIFT  = 20;
static constexpr int KEY_BS     = 21;
static constexpr int KEY_SYM    = 30;
static constexpr int KEY_KR     = 31;
static constexpr int KEY_SPACE  = 32;
static constexpr int KEY_DOT    = 33;
static constexpr int KEY_OK     = 34;
static constexpr int KEY_ROW0   = 100;  // 100..109
static constexpr int KEY_ROW1   = 200;  // 200..208
static constexpr int KEY_ROW2   = 300;  // 300..306

struct OskLayout {
  int kbh;
  int kbTop;
  int modalTop;
  int rowH;
  int btnY;
  int clearX, clearW, clearH;
  int cancelX, cancelW, cancelH;
  int boxY, boxH;
  int hintY;
};

static OskLayout computeOskLayout(int sw, int sh) {
  OskLayout L = {};
  const bool portrait = (sh >= 600);
  L.kbh = portrait ? 316 : 236;
  L.kbTop = sh - L.kbh;
  int headerH = portrait ? 132 : 122;
  int topY = L.kbTop - headerH;
  L.modalTop = topY < 36 ? 36 : topY;
  L.rowH = L.kbh / 4;

  // Enlarged Clear / Cancel action buttons
  const int marginR = portrait ? 8 : 10;
  const int gap = portrait ? 8 : 10;
  L.clearW  = portrait ? 96 : 108;
  L.cancelW = portrait ? 96 : 108;
  L.clearH  = portrait ? 40 : 38;
  L.cancelH = L.clearH;
  L.btnY    = L.modalTop + 6;
  L.cancelX = sw - marginR - L.cancelW;
  L.clearX  = L.cancelX - gap - L.clearW;

  L.boxY  = L.btnY + L.clearH + 8;
  L.boxH  = portrait ? 44 : 42;
  L.hintY = L.boxY + L.boxH + (portrait ? 6 : 5);
  return L;
}

static inline int keyEdge(int leftPad, int availW, int i, int n) {
  return leftPad + (i * availW) / n;
}

static int hitKeyInRow(int x, int leftPad, int availW, int n) {
  if (n <= 0) return -1;
  if (x <= leftPad) return 0;
  if (x >= leftPad + availW) return n - 1;
  for (int i = 0; i < n; i++) {
    if (x < keyEdge(leftPad, availW, i + 1, n)) return i;
  }
  return n - 1;
}

static void drawActionBtn(GfxRenderer& r, int x, int y, int w, int h,
                          const char* label, bool inverted, bool tc) {
  if (inverted) {
    uiFillRect(r, x, y, w, h, tc);
  } else {
    uiFillRect(r, x, y, w, h, !tc);
    r.drawRect(x, y, w, h, tc);
    r.drawRect(x + 1, y + 1, w - 2, h - 2, tc);
  }
  int tw = r.getTextWidth(FONT_UI, label, EpdFontFamily::BOLD);
  int tx = x + (w - tw) / 2;
  if (tx < x + 4) tx = x + 4;
  uiText(r, FONT_UI, tx, uiCenterY(r, FONT_UI, y, h), label, w - 8,
         inverted ? !tc : tc, EpdFontFamily::BOLD);
}

static void drawKbButton(GfxRenderer& r, int x, int y, int w, int h,
                         const char* label, bool inverted, bool pressedRing, bool tc) {
  if (inverted) {
    uiFillRect(r, x, y, w, h, tc);
  } else {
    uiFillRect(r, x, y, w, h, !tc);
    r.drawRect(x, y, w, h, tc);
    if (pressedRing) {
      r.drawRect(x + 1, y + 1, w - 2, h - 2, tc);
      r.drawRect(x + 2, y + 2, w - 4, h - 4, tc);
    }
  }
  int tw = r.getTextWidth(FONT_SMALL, label, EpdFontFamily::BOLD);
  int tx = x + (w - tw) / 2;
  if (tx < x + 3) tx = x + 3;
  uiText(r, FONT_SMALL, tx, uiCenterY(r, FONT_SMALL, y, h), label, w - 6,
         inverted ? !tc : tc, EpdFontFamily::BOLD);
}

void TextInputModal::markPressed(int keyId) {
  pressedKeyId = keyId;
  pressedDrawn = false;
  pressedClearAtMs = 0;
}

int TextInputModal::getModalTop(int sh) const {
  return computeOskLayout(sh >= 600 ? 480 : 800, sh).modalTop;
}

int TextInputModal::getKbTop(int sh) const {
  return computeOskLayout(sh >= 600 ? 480 : 800, sh).kbTop;
}

void TextInputModal::open(const char* title, const std::string& initialValue,
                          bool passwordMask, SubmitCallback onSubmit,
                          CancelCallback onCancel) {
  titleStr = title ? title : "Input";
  value = initialValue;
  mask = passwordMask;
  shift = false;
  symbols = false;
  korean = false;
  pressedKeyId = KEY_NONE;
  pressedDrawn = false;
  pressedClearAtMs = 0;
  ime.reset();
  submitCb = onSubmit;
  cancelCb = onCancel;
  active = true;
  gScreenDirty = true;
}

void TextInputModal::close() {
  ime.reset();
  pressedKeyId = KEY_NONE;
  pressedDrawn = false;
  pressedClearAtMs = 0;
  active = false;
  gScreenDirty = true;
}

void TextInputModal::cancelAndClose() {
  auto cb = cancelCb;
  close();
  if (cb) cb();
}

void TextInputModal::loop(bool isRefreshing) {
  if (!active || pressedKeyId == KEY_NONE) return;
  if (!pressedDrawn || isRefreshing) return;

  const unsigned long now = millis();
  if (pressedClearAtMs == 0) {
    // Keep the inverted key visible on glass briefly after E-Ink refresh finishes
    pressedClearAtMs = now + 260;
    return;
  }
  if ((long)(now - pressedClearAtMs) >= 0) {
    pressedKeyId = KEY_NONE;
    pressedDrawn = false;
    pressedClearAtMs = 0;
    gScreenDirty = true;
  }
}

void TextInputModal::draw(GfxRenderer& r) {
  if (!active) return;
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;
  const OskLayout L = computeOskLayout(sw, sh);

  if (pressedKeyId != KEY_NONE) {
    pressedDrawn = true;
    pressedClearAtMs = 0;
  }

  // Modal background
  uiFillRect(r, 0, L.modalTop, sw, sh - L.modalTop, !tc);
  uiLine(r, 0, L.modalTop, sw - 1, L.modalTop, tc);
  uiLine(r, 0, L.modalTop + 1, sw - 1, L.modalTop + 1, tc);

  // Title + Enlarged Clear / Cancel buttons (never overlap)
  char hdr[64];
  snprintf(hdr, sizeof(hdr), "%s%s", titleStr.c_str(), (korean && !symbols && !mask) ? " [KR]" : "");
  int titleMaxW = L.clearX - 18;
  if (titleMaxW < 60) titleMaxW = 60;
  uiText(r, FONT_UI, 12, uiCenterY(r, FONT_UI, L.btnY, L.clearH),
         hdr, titleMaxW, tc, EpdFontFamily::BOLD);
  drawActionBtn(r, L.clearX, L.btnY, L.clearW, L.clearH, "Clear",
                pressedKeyId == KEY_CLEAR, tc);
  drawActionBtn(r, L.cancelX, L.btnY, L.cancelW, L.cancelH, "Cancel",
                pressedKeyId == KEY_CANCEL, tc);

  // Text box (uses drawUtf8Mono so Korean glyphs render live!)
  r.drawRect(10, L.boxY, sw - 20, L.boxH, tc);
  r.drawRect(11, L.boxY + 1, sw - 22, L.boxH - 2, tc);

  std::string shown;
  if (mask) {
    shown.assign(value.size(), '*');
  } else {
    shown = value + ime.composingUtf8();
  }
  // Keep tail within box width (UTF-8 safe truncation)
  int maxPx = sw - 40;
  int totalPx = 0;
  std::vector<size_t> charStarts;
  for (size_t i = 0; i < shown.size(); ) {
    charStarts.push_back(i);
    unsigned char b = (unsigned char)shown[i];
    size_t cl = (b < 0x80) ? 1 : ((b & 0xE0) == 0xC0 ? 2 : ((b & 0xF0) == 0xE0 ? 3 : 4));
    if (i + cl > shown.size()) cl = shown.size() - i;
    totalPx += (cl == 1) ? 8 : 16;
    i += cl;
  }
  if (totalPx > maxPx - 16 && !charStarts.empty()) {
    int px = 0;
    size_t cutIdx = shown.size();
    for (int k = (int)charStarts.size() - 1; k >= 0; k--) {
      size_t st = charStarts[k];
      int w = ((unsigned char)shown[st] < 0x80) ? 8 : 16;
      if (px + w > maxPx - 32) break;
      px += w;
      cutIdx = st;
    }
    shown = ".." + shown.substr(cutIdx);
  }
  std::string withCursor = shown + "_";
  drawUtf8Mono(r, 18, L.boxY + (L.boxH - 16) / 2, withCursor.c_str(), maxPx, tc);

  // Hint
  uiText(r, FONT_SMALL, 12, L.hintY,
         "BLE KB: Ctrl+Space=KR/EN, Enter=OK, Esc=Cancel", sw - 24, tc);

  // Keyboard area
  const int kbTop = L.kbTop;
  const int rowH = L.rowH;
  const bool krLayout = korean && !symbols && !mask;
  const char* r0 = symbols ? (shift ? ROW0_SYM2 : ROW0_SYM) : (shift ? ROW0_HI : ROW0_LO);
  const char* r1 = symbols ? (shift ? ROW1_SYM2 : ROW1_SYM) : (shift ? ROW1_HI : ROW1_LO);
  const char* r2 = symbols ? (shift ? ROW2_SYM2 : ROW2_SYM) : (shift ? ROW2_HI : ROW2_LO);

  auto drawAsciiRow = [&](int rowIdx, int baseId, const char* keys, int leftPad, int rightPad) {
    int n = (int)strlen(keys);
    int availW = sw - leftPad - rightPad;
    int y = kbTop + rowIdx * rowH;
    for (int i = 0; i < n; i++) {
      int x0 = keyEdge(leftPad, availW, i, n);
      int x1 = keyEdge(leftPad, availW, i + 1, n);
      int kw = x1 - x0;
      bool inv = (pressedKeyId == baseId + i);
      char s[2] = { keys[i], 0 };
      if (inv) {
        uiFillRect(r, x0 + 2, y + 2, kw - 4, rowH - 4, tc);
      } else {
        r.drawRect(x0 + 2, y + 2, kw - 4, rowH - 4, tc);
      }
      int tw = r.getTextWidth(FONT_BODY, s, EpdFontFamily::BOLD);
      uiText(r, FONT_BODY, x0 + (kw - tw) / 2, uiCenterY(r, FONT_BODY, y + 2, rowH - 4),
             s, kw - 4, inv ? !tc : tc, EpdFontFamily::BOLD);
    }
  };

  auto drawKoreanRow = [&](int rowIdx, int baseId, const char** labels, int n, int leftPad, int rightPad) {
    int availW = sw - leftPad - rightPad;
    int y = kbTop + rowIdx * rowH;
    int avgW = availW / n;
    // 2x scaled (32x32 px) Hangul Jamo for high readability on E-Ink!
    int scale = (avgW >= 38 && rowH >= 42) ? 2 : 1;
    int gw = (koreanFontLoaded() ? 16 : 8) * scale;
    int gh = 16 * scale;
    for (int i = 0; i < n; i++) {
      int x0 = keyEdge(leftPad, availW, i, n);
      int x1 = keyEdge(leftPad, availW, i + 1, n);
      int kw = x1 - x0;
      bool inv = (pressedKeyId == baseId + i);
      if (inv) {
        uiFillRect(r, x0 + 2, y + 2, kw - 4, rowH - 4, tc);
      } else {
        r.drawRect(x0 + 2, y + 2, kw - 4, rowH - 4, tc);
      }
      drawUtf8MonoScaled(r, x0 + (kw - gw) / 2, y + (rowH - gh) / 2,
                         labels[i], kw - 4, inv ? !tc : tc, scale);
    }
  };

  if (krLayout) {
    drawKoreanRow(0, KEY_ROW0, shift ? KR_ROW0_HI : KR_ROW0_LO, 10, 2, 2);
    drawKoreanRow(1, KEY_ROW1, KR_ROW1, 9, 14, 14);
  } else {
    drawAsciiRow(0, KEY_ROW0, r0, 2, 2);
    drawAsciiRow(1, KEY_ROW1, r1, 14, 14);
  }

  // Row 2: [SHIFT/SYM2] [7 keys] [BKSP]
  {
    int y = kbTop + 2 * rowH;
    int sideW = sw / 6;
    drawKbButton(r, 2, y + 2, sideW - 4, rowH - 4,
                 symbols ? (shift ? "123" : "#+=") : (shift ? "SHF*" : "SHF"),
                 shift, pressedKeyId == KEY_SHIFT, tc);
    if (krLayout) drawKoreanRow(2, KEY_ROW2, KR_ROW2, 7, sideW, sideW);
    else drawAsciiRow(2, KEY_ROW2, r2, sideW, sideW);
    drawKbButton(r, sw - sideW + 2, y + 2, sideW - 4, rowH - 4, "BS",
                 pressedKeyId == KEY_BS, false, tc);
  }

  // Row 3: [123/abc] [KR/EN] [SPACE] [.] [OK]
  {
    int y = kbTop + 3 * rowH;
    int wSym = sw / 7;
    int wKr  = mask ? 0 : (sw / 7);
    int wDot = sw / 10;
    int wOk  = sw / 5;
    int wSp  = sw - wSym - wKr - wDot - wOk;
    int x = 0;
    drawKbButton(r, x + 2, y + 2, wSym - 4, rowH - 4,
                 symbols ? "abc" : "123", symbols, pressedKeyId == KEY_SYM, tc);
    x += wSym;
    if (wKr > 0) {
      drawKbButton(r, x + 2, y + 2, wKr - 4, rowH - 4,
                   korean ? "EN" : "KR", korean && !symbols, pressedKeyId == KEY_KR, tc);
      x += wKr;
    }
    drawKbButton(r, x + 2, y + 2, wSp - 4, rowH - 4, "SPACE",
                 pressedKeyId == KEY_SPACE, false, tc);
    x += wSp;
    drawKbButton(r, x + 2, y + 2, wDot - 4, rowH - 4,
                 symbols ? ":" : ".", pressedKeyId == KEY_DOT, false, tc);
    x += wDot;
    drawKbButton(r, x + 2, y + 2, wOk - 4, rowH - 4, "OK",
                 pressedKeyId != KEY_OK, false, tc);
  }
}

bool TextInputModal::handleTap(GfxRenderer& r, int x, int y) {
  if (!active) return false;
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const OskLayout L = computeOskLayout(sw, sh);

  // Top action buttons (generous full header-row vertical hit zone)
  if (y >= L.modalTop && y < L.boxY) {
    if (x >= L.cancelX - 4) {
      cancelAndClose();
      return true;
    }
    if (x >= L.clearX - 6 && x < L.cancelX - 4) {
      ime.reset();
      value.clear();
      markPressed(KEY_CLEAR);
      gScreenDirty = true;
      return true;
    }
    return true;
  }

  const int kbTop = L.kbTop;
  if (y < kbTop) return true;  // swallow tap inside modal text area

  const int rowH = L.rowH;
  int row = (y - kbTop) / rowH;
  if (row < 0) row = 0;
  if (row > 3) row = 3;

  const bool krLayout = korean && !symbols && !mask;
  const char* r0 = symbols ? (shift ? ROW0_SYM2 : ROW0_SYM) : (shift ? ROW0_HI : ROW0_LO);
  const char* r1 = symbols ? (shift ? ROW1_SYM2 : ROW1_SYM) : (shift ? ROW1_HI : ROW1_LO);
  const char* r2 = symbols ? (shift ? ROW2_SYM2 : ROW2_SYM) : (shift ? ROW2_HI : ROW2_LO);

  auto feedChar = [&](char ch, int keyId) {
    if (krLayout) {
      if (!ime.feedAscii(ch, value)) value.push_back(ch);
    } else {
      ime.commit(value);
      value.push_back(ch);
    }
    if (shift) shift = false;
    markPressed(keyId);
    gScreenDirty = true;
  };

  if (row == 0) {
    int n = (int)strlen(r0);
    int idx = hitKeyInRow(x, 2, sw - 4, n);
    if (idx >= 0 && idx < n) feedChar(r0[idx], KEY_ROW0 + idx);
    return true;
  }
  if (row == 1) {
    int n = (int)strlen(r1);
    int idx = hitKeyInRow(x, 14, sw - 28, n);
    if (idx >= 0 && idx < n) feedChar(r1[idx], KEY_ROW1 + idx);
    return true;
  }
  if (row == 2) {
    int sideW = sw / 6;
    if (x < sideW) {
      shift = !shift;
      markPressed(KEY_SHIFT);
      gScreenDirty = true;
    } else if (x >= sw - sideW) {
      ime.backspace(value);
      markPressed(KEY_BS);
      gScreenDirty = true;
    } else {
      int n = (int)strlen(r2);
      int idx = hitKeyInRow(x, sideW, sw - sideW * 2, n);
      if (idx >= 0 && idx < n) feedChar(r2[idx], KEY_ROW2 + idx);
    }
    return true;
  }

  // Row 3
  int wSym = sw / 7;
  int wKr  = mask ? 0 : (sw / 7);
  int wDot = sw / 10;
  int wOk  = sw / 5;
  int wSp  = sw - wSym - wKr - wDot - wOk;

  if (x < wSym) {
    ime.commit(value);
    symbols = !symbols;
    markPressed(KEY_SYM);
    gScreenDirty = true;
  } else if (wKr > 0 && x < wSym + wKr) {
    ime.commit(value);
    korean = !korean;
    symbols = false;
    markPressed(KEY_KR);
    gScreenDirty = true;
  } else if (x < wSym + wKr + wSp) {
    ime.commit(value);
    value.push_back(' ');
    markPressed(KEY_SPACE);
    gScreenDirty = true;
  } else if (x < wSym + wKr + wSp + wDot) {
    ime.commit(value);
    value.push_back(symbols ? ':' : '.');
    markPressed(KEY_DOT);
    gScreenDirty = true;
  } else {
    ime.commit(value);
    auto cb = submitCb;
    std::string out = value;
    close();
    if (cb) cb(out);
  }
  return true;
}

bool TextInputModal::handleKey(const KeyEvent& ev) {
  if (!active || !ev.pressed) return false;
  bool ctrl = (ev.modifiers & 0x11) != 0;
  bool shft = (ev.modifiers & 0x22) != 0;

  if (!mask && (ctrl || shft) && ev.hidCode == HID_KEY_SPACE) {
    ime.commit(value);
    korean = !korean;
    symbols = false;
    gScreenDirty = true;
    return true;
  }
  if (ev.hidCode == HID_KEY_ESCAPE) {
    cancelAndClose();
    return true;
  }
  if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
    ime.commit(value);
    auto cb = submitCb;
    std::string out = value;
    close();
    if (cb) cb(out);
    return true;
  }
  if (ev.hidCode == HID_KEY_BACKSPACE || ev.ascii == '\b' || ev.ascii == 0x7F) {
    ime.backspace(value);
    gScreenDirty = true;
    return true;
  }
  if (ev.ascii >= 0x20 && ev.ascii <= 0x7E) {
    if (korean && !mask) {
      if (!ime.feedAscii(ev.ascii, value)) value.push_back(ev.ascii);
    } else {
      ime.commit(value);
      value.push_back(ev.ascii);
    }
    gScreenDirty = true;
    return true;
  }
  return true;
}
