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
static unsigned long touchLastActiveMs = 0;
static unsigned long lastTapEmitMs = 0;
static int lastTapEmitX = -1000;
static int lastTapEmitY = -1000;
static uint8_t touchUiOrient = 0;

struct QueuedGesture {
  InputManager::TouchGesture gesture;
  int x0;
  int y0;
  int x1;
  int y1;
};
static constexpr int GESTURE_Q_CAP = 8;
static QueuedGesture gestureQ[GESTURE_Q_CAP];
static int gestureQHead = 0;
static int gestureQTail = 0;

static void pushGesture(InputManager::TouchGesture g, int x0, int y0, int x1, int y1) {
  int nextTail = (gestureQTail + 1) % GESTURE_Q_CAP;
  if (nextTail == gestureQHead) {
    // Queue full: drop oldest event so recent taps are preserved
    gestureQHead = (gestureQHead + 1) % GESTURE_Q_CAP;
  }
  gestureQ[gestureQTail] = {g, x0, y0, x1, y1};
  gestureQTail = nextTail;
}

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
    const unsigned long now = millis();
    const auto tp = touch.poll();
    if (tp.ready && tp.down) {
      if (!touchDownLast) {
        touchDownLast = true;
        touchDownX = touchLastX = tp.x;
        touchDownY = touchLastY = tp.y;
        touchDownMs = now;
      } else {
        touchLastX = tp.x;
        touchLastY = tp.y;
      }
      touchLastActiveMs = now;
    } else if (touchDownLast && ((tp.ready && !tp.down) || (!tp.ready && (now - touchLastActiveMs) >= 110))) {
      touchDownLast = false;
      int x0, y0, x1, y1;
      panelToLogical(touchDownX, touchDownY, x0, y0);
      panelToLogical(touchLastX, touchLastY, x1, y1);
      const int logicalH = (touchUiOrient == 0 || touchUiOrient == 2) ? 800 : 480;
      const int dx = x1 - x0;
      const int dy = y1 - y0;
      const int adx = dx < 0 ? -dx : dx;
      const int ady = dy < 0 ? -dy : dy;

      TouchGesture g = TouchGesture::TAP;
      if (ady >= 70 && ady * 2 >= adx * 3) {
        if (dy > 0 && y0 < 56) {
          g = TouchGesture::SWIPE_DOWN_TOP_EDGE;
        } else if (dy < 0 && y0 > (logicalH - 64)) {
          g = TouchGesture::SWIPE_UP_BOTTOM_EDGE;
        } else {
          g = (dy < 0) ? TouchGesture::SWIPE_UP : TouchGesture::SWIPE_DOWN;
        }
      } else if (adx >= 80 && adx * 2 >= ady * 3) {
        g = (dx < 0) ? TouchGesture::SWIPE_LEFT : TouchGesture::SWIPE_RIGHT;
      }

      if (g == TouchGesture::TAP) {
        // Suppress GT911 capacitive lift-off bounce at the same spot (< 85ms),
        // while letting fast taps on different keys fire with zero delay.
        const int rdx = x0 - lastTapEmitX;
        const int rdy = y0 - lastTapEmitY;
        const int ardx = rdx < 0 ? -rdx : rdx;
        const int ardy = rdy < 0 ? -rdy : rdy;
        if ((now - lastTapEmitMs) >= 85 || ardx > 28 || ardy > 28) {
          lastTapEmitMs = now;
          lastTapEmitX = x0;
          lastTapEmitY = y0;
          pushGesture(TouchGesture::TAP, x0, y0, x1, y1);
        }
      } else {
        pushGesture(g, x0, y0, x1, y1);
      }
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
  if (gestureQHead == gestureQTail) return false;
  if (gestureQ[gestureQHead].gesture != TouchGesture::TAP) return false;
  x = gestureQ[gestureQHead].x0;
  y = gestureQ[gestureQHead].y0;
  gestureQHead = (gestureQHead + 1) % GESTURE_Q_CAP;
  return true;
}

bool InputManager::consumeGesture(TouchGesture& gesture, int& x0, int& y0, int& x1, int& y1) {
  if (gestureQHead == gestureQTail) return false;
  const QueuedGesture& q = gestureQ[gestureQHead];
  gesture = q.gesture;
  x0 = q.x0;
  y0 = q.y0;
  x1 = q.x1;
  y1 = q.y1;
  gestureQHead = (gestureQHead + 1) % GESTURE_Q_CAP;
  return true;
}
