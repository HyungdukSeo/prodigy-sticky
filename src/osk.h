#pragma once

#include "app_config.h"
#include <GfxRenderer.h>
#include <functional>
#include <string>

// Full-featured On-Screen Touch Keyboard + Text Input Modal.
// Accepts BOTH GT911 touch taps AND BLE keyboard events simultaneously!
class TextInputModal {
 public:
  using SubmitCallback = std::function<void(const std::string&)>;
  using CancelCallback = std::function<void()>;

  void open(const char* title, const std::string& initialValue,
            bool passwordMask, SubmitCallback onSubmit,
            CancelCallback onCancel = nullptr);
  void close();
  bool isOpen() const { return active; }

  void draw(GfxRenderer& r);
  bool handleTap(GfxRenderer& r, int x, int y);
  bool handleKey(const KeyEvent& ev);

 private:
  bool active = false;
  bool mask = false;
  bool shift = false;
  bool symbols = false;
  std::string titleStr;
  std::string value;
  SubmitCallback submitCb;
  CancelCallback cancelCb;
};

extern TextInputModal gTextInput;
