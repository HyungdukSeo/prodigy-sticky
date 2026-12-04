#pragma once

#include "app_config.h"
#include "hangul_ime.h"
#include <GfxRenderer.h>
#include <functional>
#include <string>

// Full-featured On-Screen Touch Keyboard + Text Input Modal.
// Accepts BOTH GT911 touch taps AND BLE keyboard events simultaneously!
// Supports English, Symbols (2 pages), and Korean 2-beolsik (두벌식) IME.
class TextInputModal {
 public:
  using SubmitCallback = std::function<void(const std::string&)>;
  using CancelCallback = std::function<void()>;

  void open(const char* title, const std::string& initialValue,
            bool passwordMask, SubmitCallback onSubmit,
            CancelCallback onCancel = nullptr);
  void close();
  void cancelAndClose();
  bool isOpen() const { return active; }

  void loop(bool isRefreshing);
  void draw(GfxRenderer& r);
  bool handleTap(GfxRenderer& r, int x, int y);
  bool handleKey(const KeyEvent& ev);

  int getModalTop(int sh) const;
  int getKbTop(int sh) const;

 private:
  void markPressed(int keyId);

  bool active = false;
  bool mask = false;
  bool shift = false;
  bool symbols = false;
  bool korean = false;
  int pressedKeyId = -1;
  bool pressedDrawn = false;
  unsigned long pressedClearAtMs = 0;
  HangulIme ime;
  std::string titleStr;
  std::string value;
  SubmitCallback submitCb;
  CancelCallback cancelCb;
};

extern TextInputModal gTextInput;
