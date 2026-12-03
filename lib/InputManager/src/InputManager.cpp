#include "InputManager.h"

#include <Wire.h>
#include "board_pins.h"
#include "Gt911Touch.h"

const char* InputManager::BUTTON_NAMES[] = {"Back", "Confirm", "Left", "Right", "Up", "Down", "Power"};


InputManager::InputManager()
    : currentState(0),
      lastState(0),
      pressedEvents(0),
      releasedEvents(0),
      lastDebounceTime(0),
      buttonPressStart(0),
      buttonPressFinish(0) {}

static Gt911Touch touch;
static bool touchReady = false;
static bool touchDownLast = false;
static uint16_t touchDownX = 0;
static uint16_t touchDownY = 0;
static uint16_t touchLastX = 0;
static uint16_t touchLastY = 0;
static unsigned long touchDownMs = 0;
static uint8_t touchUiOrient = 0;
static bool pendingTap = false;
static int pendingTapX = 0;
static int pendingTapY = 0;
static InputManager::TouchGesture pendingGesture = InputManager::TouchGesture::NONE;
static int pendingGStartX = 0;
static int pendingGStartY = 0;
static int pendingGEndX = 0;
static int pendingGEndY = 0;

static void panelToLogical(uint16_t px, uint16_t py, int& lx, int& ly) {
  const int W = 800;
  const int H = 480;
  switch (touchUiOrient) {
    case 0:
      lx = H - 1 - (int)py;
      ly = (int)px;
      break;
    case 1:
      lx = W - 1 - (int)px;
      ly = H - 1 - (int)py;
      break;
    case 2:
      lx = (int)py;
      ly = W - 1 - (int)px;
      break;
    default:
      lx = (int)px;
      ly = (int)py;
      break;
  }
}

void InputManager::begin() {
  pinMode(BTN_PIN_POWER, INPUT_PULLUP);
  pinMode(BTN_PIN_UP, INPUT_PULLUP);
  pinMode(BTN_PIN_DOWN, INPUT_PULLUP);
  touchReady = touch.begin(Wire, TOUCH_SDA, TOUCH_SCL, TOUCH_RST, TOUCH_INT, TOUCH_EN, TOUCH_I2C_ADDR);
}


uint8_t InputManager::getState() {
  uint8_t state = 0;

  if (digitalRead(BTN_PIN_POWER) == LOW) {
    state |= (1 << BTN_POWER);
    // Shared OK/PWR key: while held it also counts as Confirm so menus work
    // with only three buttons. Short-press-as-home is handled in main.cpp.
    state |= (1 << BTN_CONFIRM);
  }
  if (digitalRead(BTN_PIN_UP) == LOW) {
    state |= (1 << BTN_UP);
  }
  if (digitalRead(BTN_PIN_DOWN) == LOW) {
    state |= (1 << BTN_DOWN);
  }

  // Latch a synthesized button for 40 ms so debounce in update() can see it.
  static uint8_t touchLatch = 0;
  static unsigned long touchLatchMs = 0;
  if (touchLatch && (millis() - touchLatchMs) > 40) touchLatch = 0;

  if (touchReady) {
    const auto tp = touch.poll();
    if (tp.down && !touchDownLast) {
      touchDownLast = true;
      touchDownX = touchLastX = tp.x;
      touchDownY = touchLastY = tp.y;
      touchDownMs = millis();
    } else if (!tp.down && touchDownLast) {
      touchDownLast = false;
      int x0, y0, x1, y1;
      panelToLogical(touchDownX, touchDownY, x0, y0);
      panelToLogical(touchLastX, touchLastY, x1, y1);
      const int logicalH = (touchUiOrient == 0 || touchUiOrient == 2) ? 800 : 480;
      const int dx = x1 - x0;
      const int dy = y1 - y0;
      const int adx = dx < 0 ? -dx : dx;
      const int ady = dy < 0 ? -dy : dy;

      pendingGStartX = x0;
      pendingGStartY = y0;
      pendingGEndX = x1;
      pendingGEndY = y1;

      if (ady >= 70 && ady * 2 >= adx * 3) {
        if (dy > 0 && y0 < 56) {
          pendingGesture = TouchGesture::SWIPE_DOWN_TOP_EDGE;
        } else if (dy < 0 && y0 > (logicalH - 64)) {
          pendingGesture = TouchGesture::SWIPE_UP_BOTTOM_EDGE;
        } else {
          pendingGesture = (dy < 0) ? TouchGesture::SWIPE_UP : TouchGesture::SWIPE_DOWN;
        }
      } else if (adx >= 80 && adx * 2 >= ady * 3) {
        pendingGesture = (dx < 0) ? TouchGesture::SWIPE_LEFT : TouchGesture::SWIPE_RIGHT;
      } else {
        pendingGesture = TouchGesture::TAP;
        pendingTap = true;
        pendingTapX = x1;
        pendingTapY = y1;
      }
    } else if (tp.down) {
      touchDownLast = true;
      touchLastX = tp.x;
      touchLastY = tp.y;
    }
  }
  state |= touchLatch;

  return state;
}

void InputManager::update() {
  const unsigned long currentTime = millis();
  const uint8_t state = getState();

  pressedEvents = 0;
  releasedEvents = 0;

  if (state != lastState) {
    lastDebounceTime = currentTime;
    lastState = state;
  }

  if ((currentTime - lastDebounceTime) > DEBOUNCE_DELAY) {
    if (state != currentState) {
      pressedEvents = state & ~currentState;
      releasedEvents = currentState & ~state;

      if (pressedEvents > 0 && currentState == 0) {
        buttonPressStart = currentTime;
      }

      if (releasedEvents > 0 && state == 0) {
        buttonPressFinish = currentTime;
      }

      currentState = state;
    }
  }
}

bool InputManager::isPressed(const uint8_t buttonIndex) const {
  return currentState & (1 << buttonIndex);
}

bool InputManager::wasPressed(const uint8_t buttonIndex) const {
  return pressedEvents & (1 << buttonIndex);
}

bool InputManager::wasAnyPressed() const {
  return pressedEvents > 0;
}

bool InputManager::wasReleased(const uint8_t buttonIndex) const {
  return releasedEvents & (1 << buttonIndex);
}

bool InputManager::wasAnyReleased() const {
  return releasedEvents > 0;
}

unsigned long InputManager::getHeldTime() const {
  if (currentState > 0) {
    return millis() - buttonPressStart;
  }
  return buttonPressFinish - buttonPressStart;
}

const char* InputManager::getButtonName(const uint8_t buttonIndex) {
  if (buttonIndex <= BTN_POWER) {
    return BUTTON_NAMES[buttonIndex];
  }
  return "Unknown";
}

bool InputManager::isPowerButtonPressed() const {
  return isPressed(BTN_POWER);
}

void InputManager::setUiOrientation(uint8_t orientation) { touchUiOrient = orientation; }

bool InputManager::consumeTap(int& x, int& y) {
  if (!pendingTap) return false;
  pendingTap = false;
  if (pendingGesture == TouchGesture::TAP) pendingGesture = TouchGesture::NONE;
  x = pendingTapX;
  y = pendingTapY;
  return true;
}

bool InputManager::consumeGesture(TouchGesture& gesture, int& x0, int& y0, int& x1, int& y1) {
  if (pendingGesture == TouchGesture::NONE) return false;
  gesture = pendingGesture;
  pendingGesture = TouchGesture::NONE;
  pendingTap = false;
  x0 = pendingGStartX;
  y0 = pendingGStartY;
  x1 = pendingGEndX;
  y1 = pendingGEndY;
  return true;
}
