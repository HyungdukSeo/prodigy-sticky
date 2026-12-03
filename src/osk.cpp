#include "osk.h"
#include "ui_core.h"
#include "korean_font.h"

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

void TextInputModal::open(const char* title, const std::string& initialValue,
                          bool passwordMask, SubmitCallback onSubmit,
                          CancelCallback onCancel) {
  titleStr = title ? title : "Input";
  value = initialValue;
  mask = passwordMask;
  shift = false;
  symbols = false;
  korean = false;
  ime.reset();
  submitCb = onSubmit;
  cancelCb = onCancel;
  active = true;
  gScreenDirty = true;
}

void TextInputModal::close() {
  ime.reset();
  active = false;
  gScreenDirty = true;
}

static int kbHeight(int sh) {
  return (sh >= 600) ? 284 : 228;
}

void TextInputModal::draw(GfxRenderer& r) {
  if (!active) return;
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  const int kbh = kbHeight(sh);
  const int topY = sh - kbh - 120;
  const int modalTop = topY < 36 ? 36 : topY;

  // Modal background
  uiFillRect(r, 0, modalTop, sw, sh - modalTop, !tc);
  uiLine(r, 0, modalTop, sw - 1, modalTop, tc);
  uiLine(r, 0, modalTop + 1, sw - 1, modalTop + 1, tc);

  // Title + Clear / Cancel buttons (never overlap)
  char hdr[64];
  snprintf(hdr, sizeof(hdr), "%s%s", titleStr.c_str(), (korean && !symbols && !mask) ? " [KR]" : "");
  uiText(r, FONT_UI, 12, modalTop + 8, hdr, sw - 166, tc, EpdFontFamily::BOLD);
  uiButton(r, sw - 146, modalTop + 4, 66, 28, "Clear", false);
  uiButton(r, sw - 74, modalTop + 4, 66, 28, "Cancel", false);

  // Text box (uses drawUtf8Mono so Korean glyphs render live!)
  const int boxY = modalTop + 38;
  const int boxH = 42;
  r.drawRect(10, boxY, sw - 20, boxH, tc);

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
    // Walk backwards from end to fit maxPx - 32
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
  drawUtf8Mono(r, 18, boxY + (boxH - 16) / 2, withCursor.c_str(), maxPx, tc);

  // Hint
  uiText(r, FONT_SMALL, 12, boxY + boxH + 4,
         "BLE KB: Ctrl+Space=KR/EN, Enter=OK, Esc=Cancel", sw - 24, tc);

  // Keyboard area
  const int kbTop = sh - kbh;
  const int rowH = kbh / 4;
  const bool krLayout = korean && !symbols && !mask;
  const char* r0 = symbols ? (shift ? ROW0_SYM2 : ROW0_SYM) : (shift ? ROW0_HI : ROW0_LO);
  const char* r1 = symbols ? (shift ? ROW1_SYM2 : ROW1_SYM) : (shift ? ROW1_HI : ROW1_LO);
  const char* r2 = symbols ? (shift ? ROW2_SYM2 : ROW2_SYM) : (shift ? ROW2_HI : ROW2_LO);

  auto drawAsciiRow = [&](int rowIdx, const char* keys, int leftPad, int rightPad) {
    int n = (int)strlen(keys);
    int availW = sw - leftPad - rightPad;
    int keyW = availW / n;
    int y = kbTop + rowIdx * rowH;
    for (int i = 0; i < n; i++) {
      int x = leftPad + i * keyW;
      char s[2] = { keys[i], 0 };
      r.drawRect(x + 2, y + 2, keyW - 4, rowH - 4, tc);
      int tw = r.getTextWidth(FONT_BODY, s, EpdFontFamily::BOLD);
      uiText(r, FONT_BODY, x + (keyW - tw) / 2, uiCenterY(r, FONT_BODY, y + 2, rowH - 4),
             s, keyW - 4, tc, EpdFontFamily::BOLD);
    }
  };

  auto drawKoreanRow = [&](int rowIdx, const char** labels, int n, int leftPad, int rightPad) {
    int availW = sw - leftPad - rightPad;
    int keyW = availW / n;
    int y = kbTop + rowIdx * rowH;
    // 2x scaled (32x32 px) Hangul Jamo for high readability on E-Ink!
    int scale = (keyW >= 38 && rowH >= 42) ? 2 : 1;
    int gw = (koreanFontLoaded() ? 16 : 8) * scale;
    int gh = 16 * scale;
    for (int i = 0; i < n; i++) {
      int x = leftPad + i * keyW;
      r.drawRect(x + 2, y + 2, keyW - 4, rowH - 4, tc);
      drawUtf8MonoScaled(r, x + (keyW - gw) / 2, y + (rowH - gh) / 2,
                         labels[i], keyW - 4, tc, scale);
    }
  };

  if (krLayout) {
    drawKoreanRow(0, shift ? KR_ROW0_HI : KR_ROW0_LO, 10, 2, 2);
    drawKoreanRow(1, KR_ROW1, 9, 14, 14);
  } else {
    drawAsciiRow(0, r0, 2, 2);
    drawAsciiRow(1, r1, 14, 14);
  }

  // Row 2: [SHIFT/SYM2] [7 keys] [BKSP]
  {
    int y = kbTop + 2 * rowH;
    int sideW = sw / 6;
    uiButton(r, 2, y + 2, sideW - 4, rowH - 4,
             symbols ? (shift ? "123" : "#+=") : (shift ? "SHF*" : "SHF"), shift);
    if (krLayout) drawKoreanRow(2, KR_ROW2, 7, sideW, sideW);
    else drawAsciiRow(2, r2, sideW, sideW);
    uiButton(r, sw - sideW + 2, y + 2, sideW - 4, rowH - 4, "BS", false);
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
    uiButton(r, x + 2, y + 2, wSym - 4, rowH - 4, symbols ? "abc" : "123", symbols); x += wSym;
    if (wKr > 0) {
      uiButton(r, x + 2, y + 2, wKr - 4, rowH - 4, korean ? "EN" : "KR", korean && !symbols);
      x += wKr;
    }
    uiButton(r, x + 2, y + 2, wSp - 4, rowH - 4, "SPACE", false); x += wSp;
    uiButton(r, x + 2, y + 2, wDot - 4, rowH - 4, symbols ? ":" : ".", false); x += wDot;
    uiButton(r, x + 2, y + 2, wOk - 4, rowH - 4, "OK", true);
  }
}

bool TextInputModal::handleTap(GfxRenderer& r, int x, int y) {
  if (!active) return false;
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const int kbh = kbHeight(sh);
  const int topY = sh - kbh - 120;
  const int modalTop = topY < 36 ? 36 : topY;

  // Top action buttons
  if (y >= modalTop && y <= modalTop + 36) {
    if (x >= sw - 74) {
      auto cb = cancelCb;
      close();
      if (cb) cb();
      return true;
    }
    if (x >= sw - 146 && x < sw - 78) {
      ime.reset();
      value.clear();
      gScreenDirty = true;
      return true;
    }
    return true;
  }

  const int kbTop = sh - kbh;
  if (y < kbTop) return true;  // swallow tap inside modal

  const int rowH = kbh / 4;
  int row = (y - kbTop) / rowH;
  if (row < 0) row = 0;
  if (row > 3) row = 3;

  const bool krLayout = korean && !symbols && !mask;
  const char* r0 = symbols ? (shift ? ROW0_SYM2 : ROW0_SYM) : (shift ? ROW0_HI : ROW0_LO);
  const char* r1 = symbols ? (shift ? ROW1_SYM2 : ROW1_SYM) : (shift ? ROW1_HI : ROW1_LO);
  const char* r2 = symbols ? (shift ? ROW2_SYM2 : ROW2_SYM) : (shift ? ROW2_HI : ROW2_LO);

  auto feedChar = [&](char ch) {
    if (krLayout) {
      if (!ime.feedAscii(ch, value)) value.push_back(ch);
    } else {
      ime.commit(value);
      value.push_back(ch);
    }
    if (shift) shift = false;
    gScreenDirty = true;
  };

  if (row == 0) {
    int n = (int)strlen(r0);
    int idx = (x - 2) * n / (sw - 4);
    if (idx >= 0 && idx < n) feedChar(r0[idx]);
    return true;
  }
  if (row == 1) {
    int n = (int)strlen(r1);
    int idx = (x - 14) * n / (sw - 28);
    if (idx >= 0 && idx < n) feedChar(r1[idx]);
    return true;
  }
  if (row == 2) {
    int sideW = sw / 6;
    if (x < sideW) {
      shift = !shift;
      gScreenDirty = true;
    } else if (x >= sw - sideW) {
      ime.backspace(value);
      gScreenDirty = true;
    } else {
      int n = (int)strlen(r2);
      int idx = (x - sideW) * n / (sw - sideW * 2);
      if (idx >= 0 && idx < n) feedChar(r2[idx]);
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
    gScreenDirty = true;
  } else if (wKr > 0 && x < wSym + wKr) {
    ime.commit(value);
    korean = !korean;
    symbols = false;
    gScreenDirty = true;
  } else if (x < wSym + wKr + wSp) {
    ime.commit(value);
    value.push_back(' ');
    gScreenDirty = true;
  } else if (x < wSym + wKr + wSp + wDot) {
    ime.commit(value);
    value.push_back(symbols ? ':' : '.');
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
    auto cb = cancelCb;
    close();
    if (cb) cb();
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
