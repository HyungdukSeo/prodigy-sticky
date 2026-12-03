#include "osk.h"
#include "ui_core.h"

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

void TextInputModal::open(const char* title, const std::string& initialValue,
                          bool passwordMask, SubmitCallback onSubmit,
                          CancelCallback onCancel) {
  titleStr = title ? title : "Input";
  value = initialValue;
  mask = passwordMask;
  shift = false;
  symbols = false;
  submitCb = onSubmit;
  cancelCb = onCancel;
  active = true;
  gScreenDirty = true;
}

void TextInputModal::close() {
  active = false;
  gScreenDirty = true;
}

static int kbHeight(int sh) {
  return (sh >= 600) ? 260 : 210;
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

  // Title + Cancel / Clear buttons
  uiText(r, FONT_UI, 12, modalTop + 8, titleStr.c_str(), sw - 160, tc, EpdFontFamily::BOLD);
  uiButton(r, sw - 146, modalTop + 4, 66, 28, "Clear", false);
  uiButton(r, sw - 74, modalTop + 4, 66, 28, "Cancel", false);

  // Text box
  const int boxY = modalTop + 38;
  const int boxH = 38;
  r.drawRect(10, boxY, sw - 20, boxH, tc);

  std::string shown;
  if (mask) {
    shown.assign(value.size(), '*');
  } else {
    shown = value;
  }
  // Show tail if long
  if (shown.size() > 46) {
    shown = "..." + shown.substr(shown.size() - 43);
  }
  std::string withCursor = shown + "_";
  uiText(r, FONT_UI, 18, uiCenterY(r, FONT_UI, boxY, boxH), withCursor.c_str(), sw - 36, tc);

  // Hint
  uiText(r, FONT_SMALL, 12, boxY + boxH + 4, "Touch keys or type on BLE keyboard (Enter=OK, Esc=Cancel)", sw - 24, tc);

  // Keyboard area
  const int kbTop = sh - kbh;
  const int rowH = kbh / 4;
  const char* r0 = symbols ? (shift ? ROW0_SYM2 : ROW0_SYM) : (shift ? ROW0_HI : ROW0_LO);
  const char* r1 = symbols ? (shift ? ROW1_SYM2 : ROW1_SYM) : (shift ? ROW1_HI : ROW1_LO);
  const char* r2 = symbols ? (shift ? ROW2_SYM2 : ROW2_SYM) : (shift ? ROW2_HI : ROW2_LO);

  auto drawRow = [&](int rowIdx, const char* keys, int leftPad, int rightPad) {
    int n = (int)strlen(keys);
    int availW = sw - leftPad - rightPad;
    int keyW = availW / n;
    int y = kbTop + rowIdx * rowH;
    for (int i = 0; i < n; i++) {
      int x = leftPad + i * keyW;
      char s[2] = { keys[i], 0 };
      r.drawRect(x + 2, y + 2, keyW - 4, rowH - 4, tc);
      int tw = r.getTextWidth(FONT_UI, s);
      uiText(r, FONT_UI, x + (keyW - tw) / 2, uiCenterY(r, FONT_UI, y + 2, rowH - 4), s, keyW - 4, tc);
    }
  };

  drawRow(0, r0, 2, 2);
  drawRow(1, r1, 14, 14);

  // Row 2: [SHIFT/SYM2] [7 keys] [BKSP]
  {
    int y = kbTop + 2 * rowH;
    int sideW = sw / 6;
    uiButton(r, 2, y + 2, sideW - 4, rowH - 4, symbols ? (shift ? "123" : "#+=") : (shift ? "SHF*" : "SHF"), shift);
    drawRow(2, r2, sideW, sideW);
    uiButton(r, sw - sideW + 2, y + 2, sideW - 4, rowH - 4, "BS", false);
  }

  // Row 3: [123/abc] [:] [.] [SPACE] [/] [OK]
  {
    int y = kbTop + 3 * rowH;
    int w1 = sw / 6;
    int wDot = sw / 10;
    int wOk = sw / 5;
    int wSp = sw - w1 - wDot * 2 - wOk;
    int x = 0;
    uiButton(r, x + 2, y + 2, w1 - 4, rowH - 4, symbols ? "abc" : "123", symbols); x += w1;
    uiButton(r, x + 2, y + 2, wDot - 4, rowH - 4, ".", false); x += wDot;
    uiButton(r, x + 2, y + 2, wSp - 4, rowH - 4, "SPACE", false); x += wSp;
    uiButton(r, x + 2, y + 2, wDot - 4, rowH - 4, ":", false); x += wDot;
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

  const char* r0 = symbols ? (shift ? ROW0_SYM2 : ROW0_SYM) : (shift ? ROW0_HI : ROW0_LO);
  const char* r1 = symbols ? (shift ? ROW1_SYM2 : ROW1_SYM) : (shift ? ROW1_HI : ROW1_LO);
  const char* r2 = symbols ? (shift ? ROW2_SYM2 : ROW2_SYM) : (shift ? ROW2_HI : ROW2_LO);

  if (row == 0) {
    int n = (int)strlen(r0);
    int idx = (x - 2) * n / (sw - 4);
    if (idx >= 0 && idx < n) {
      value.push_back(r0[idx]);
      if (shift) shift = false;
      gScreenDirty = true;
    }
    return true;
  }
  if (row == 1) {
    int n = (int)strlen(r1);
    int idx = (x - 14) * n / (sw - 28);
    if (idx >= 0 && idx < n) {
      value.push_back(r1[idx]);
      if (shift) shift = false;
      gScreenDirty = true;
    }
    return true;
  }
  if (row == 2) {
    int sideW = sw / 6;
    if (x < sideW) {
      shift = !shift;
      gScreenDirty = true;
    } else if (x >= sw - sideW) {
      if (!value.empty()) value.pop_back();
      gScreenDirty = true;
    } else {
      int n = (int)strlen(r2);
      int idx = (x - sideW) * n / (sw - sideW * 2);
      if (idx >= 0 && idx < n) {
        value.push_back(r2[idx]);
        if (shift) shift = false;
        gScreenDirty = true;
      }
    }
    return true;
  }

  // Row 3
  int w1 = sw / 6;
  int wDot = sw / 10;
  int wOk = sw / 5;
  int wSp = sw - w1 - wDot * 2 - wOk;
  if (x < w1) {
    symbols = !symbols;
    gScreenDirty = true;
  } else if (x < w1 + wDot) {
    value.push_back('.');
    gScreenDirty = true;
  } else if (x < w1 + wDot + wSp) {
    value.push_back(' ');
    gScreenDirty = true;
  } else if (x < w1 + wDot * 2 + wSp) {
    value.push_back(':');
    gScreenDirty = true;
  } else {
    auto cb = submitCb;
    std::string out = value;
    close();
    if (cb) cb(out);
  }
  return true;
}

bool TextInputModal::handleKey(const KeyEvent& ev) {
  if (!active || !ev.pressed) return false;
  if (ev.hidCode == HID_KEY_ESCAPE) {
    auto cb = cancelCb;
    close();
    if (cb) cb();
    return true;
  }
  if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
    auto cb = submitCb;
    std::string out = value;
    close();
    if (cb) cb(out);
    return true;
  }
  if (ev.hidCode == HID_KEY_BACKSPACE || ev.ascii == '\b' || ev.ascii == 0x7F) {
    if (!value.empty()) value.pop_back();
    gScreenDirty = true;
    return true;
  }
  if (ev.ascii >= 0x20 && ev.ascii <= 0x7E) {
    value.push_back(ev.ascii);
    gScreenDirty = true;
    return true;
  }
  return true;
}
