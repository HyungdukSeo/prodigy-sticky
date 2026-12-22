#include <HalGPIO.h>
#include <Preferences.h>
#include <SPI.h>
#include <driver/gpio.h>
#include <esp_sleep.h>

#include "Bq27220.h"

static void releaseDeepSleepHolds() {
  gpio_deep_sleep_hold_dis();
  const gpio_num_t pins[] = {
    static_cast<gpio_num_t>(PWR_HOLD),
    static_cast<gpio_num_t>(PWR_LOCK),
    static_cast<gpio_num_t>(EPD_PWR_EN),
    static_cast<gpio_num_t>(TOUCH_EN),
    static_cast<gpio_num_t>(TOUCH_RST),
    static_cast<gpio_num_t>(SD_PWR_EN),
    static_cast<gpio_num_t>(MIC_EN),
    static_cast<gpio_num_t>(BUZZER_PIN),
    static_cast<gpio_num_t>(BTN_PIN_POWER),
    static_cast<gpio_num_t>(BTN_PIN_UP),
    static_cast<gpio_num_t>(BTN_PIN_DOWN),
  };
  for (auto p : pins) {
    gpio_hold_dis(p);
  }
}

static void holdOutputPin(int pin, int level) {
  gpio_num_t gp = static_cast<gpio_num_t>(pin);
  gpio_hold_dis(gp);
  gpio_set_direction(gp, GPIO_MODE_OUTPUT);
  gpio_set_level(gp, level);
  gpio_hold_en(gp);
}

static void holdPowerRails() {
  releaseDeepSleepHolds();
  pinMode(PWR_HOLD, OUTPUT);
  pinMode(PWR_LOCK, OUTPUT);
  digitalWrite(PWR_HOLD, HIGH);
  digitalWrite(PWR_LOCK, HIGH);

  // De-assert shared SPI2 chip-selects BEFORE powering peripherals or starting SPI
  pinMode(SD_CS, OUTPUT);
  digitalWrite(SD_CS, HIGH);
  pinMode(EPD_CS, OUTPUT);
  digitalWrite(EPD_CS, HIGH);

  pinMode(EN_BAT_CHG, OUTPUT);
  digitalWrite(EN_BAT_CHG, LOW);

  pinMode(EPD_PWR_EN, OUTPUT);
  digitalWrite(EPD_PWR_EN, HIGH);

  pinMode(SD_PWR_EN, OUTPUT);
  digitalWrite(SD_PWR_EN, HIGH);

  pinMode(TOUCH_EN, OUTPUT);
  digitalWrite(TOUCH_EN, HIGH);

  pinMode(CHARGE_STATE, INPUT);
}

void HalGPIO::begin() {
  holdPowerRails();
  Wire1.begin(GAUGE_SDA, GAUGE_SCL, 100000);
  inputMgr.begin();
  SPI.begin(EPD_SCLK, SPI_MISO, EPD_MOSI, EPD_CS);
}

void HalGPIO::beginLowPowerClockWake() {
  releaseDeepSleepHolds();
  pinMode(PWR_HOLD, OUTPUT);
  pinMode(PWR_LOCK, OUTPUT);
  digitalWrite(PWR_HOLD, HIGH);
  digitalWrite(PWR_LOCK, HIGH);

  pinMode(SD_CS, OUTPUT);
  digitalWrite(SD_CS, HIGH);
  pinMode(EPD_CS, OUTPUT);
  digitalWrite(EPD_CS, HIGH);

  pinMode(EN_BAT_CHG, OUTPUT);
  digitalWrite(EN_BAT_CHG, LOW);

  pinMode(EPD_PWR_EN, OUTPUT);
  digitalWrite(EPD_PWR_EN, HIGH);

  // Keep Touch & SD powered OFF for ultra-low-power 1-minute clock tick
  pinMode(SD_PWR_EN, OUTPUT);
  digitalWrite(SD_PWR_EN, LOW);
  pinMode(TOUCH_EN, OUTPUT);
  digitalWrite(TOUCH_EN, LOW);
  pinMode(CHARGE_STATE, INPUT);

  Wire1.begin(GAUGE_SDA, GAUGE_SCL, 100000);
  SPI.begin(EPD_SCLK, SPI_MISO, EPD_MOSI, EPD_CS);
}

void HalGPIO::update() { inputMgr.update(); }

bool HalGPIO::isPressed(uint8_t buttonIndex) const { return inputMgr.isPressed(buttonIndex); }

bool HalGPIO::wasPressed(uint8_t buttonIndex) const { return inputMgr.wasPressed(buttonIndex); }

bool HalGPIO::wasAnyPressed() const { return inputMgr.wasAnyPressed(); }

bool HalGPIO::wasReleased(uint8_t buttonIndex) const { return inputMgr.wasReleased(buttonIndex); }

bool HalGPIO::wasAnyReleased() const { return inputMgr.wasAnyReleased(); }

unsigned long HalGPIO::getHeldTime() const { return inputMgr.getHeldTime(); }

void HalGPIO::setUiOrientation(uint8_t orientation) { inputMgr.setUiOrientation(orientation); }

bool HalGPIO::consumeTap(int& x, int& y) { return inputMgr.consumeTap(x, y); }

bool HalGPIO::consumeGesture(TouchGesture& gesture, int& x0, int& y0, int& x1, int& y1) {
  return inputMgr.consumeGesture(gesture, x0, y0, x1, y1);
}


void HalGPIO::startDeepSleep(uint64_t timerWakeSec) {
  pinMode(BTN_PIN_POWER, INPUT_PULLUP);
  pinMode(BTN_PIN_UP, INPUT_PULLUP);
  pinMode(BTN_PIN_DOWN, INPUT_PULLUP);
  // Wait until ALL physical buttons are released so letting go never re-wakes
  while (digitalRead(BTN_PIN_POWER) == LOW ||
         digitalRead(BTN_PIN_UP) == LOW ||
         digitalRead(BTN_PIN_DOWN) == LOW) {
    delay(30);
  }
  delay(50);

  // Official Seeed Sticky deep-sleep pin hold sequence:
  // Latch board power rails HIGH so RTC timer & memory survive on battery,
  // while cutting Touch, SD, and Buzzer rails.
  holdOutputPin(PWR_HOLD, 1);
  holdOutputPin(PWR_LOCK, 1);
  holdOutputPin(EPD_PWR_EN, 1);
  holdOutputPin(TOUCH_EN, 0);
  holdOutputPin(TOUCH_RST, 0);
  holdOutputPin(SD_PWR_EN, 0);
  holdOutputPin(MIC_EN, 0);
  holdOutputPin(BUZZER_PIN, 0);

  // Enable single-press wake from ANY of the 3 physical buttons (Power / Up / Down)
  const gpio_num_t wakePins[] = {
    static_cast<gpio_num_t>(BTN_PIN_POWER),
    static_cast<gpio_num_t>(BTN_PIN_UP),
    static_cast<gpio_num_t>(BTN_PIN_DOWN),
  };
  uint64_t wakeMask = 0;
  for (auto p : wakePins) {
    gpio_hold_dis(p);
    gpio_set_direction(p, GPIO_MODE_INPUT);
    gpio_pullup_en(p);
    gpio_pulldown_dis(p);
    gpio_hold_en(p);
    wakeMask |= (1ULL << static_cast<uint32_t>(p));
  }

  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  esp_sleep_enable_ext1_wakeup_io(wakeMask, ESP_EXT1_WAKEUP_ANY_LOW);
  if (timerWakeSec > 0) {
    esp_sleep_enable_timer_wakeup(timerWakeSec * 1000000ULL);
  }
  gpio_deep_sleep_hold_en();
  delay(30);
  esp_deep_sleep_start();
}

int HalGPIO::getBatteryPercentage() const {
  static Bq27220 gauge;
  static bool gaugeReady = false;
  static int cachedPct = -1;
  static unsigned long lastReadMs = 0;

  if (!gaugeReady) {
    gaugeReady = gauge.begin(Wire1, GAUGE_SDA, GAUGE_SCL, GAUGE_I2C_ADDR);
  }

  unsigned long now = millis();
  if (cachedPct < 0 || (now - lastReadMs) >= 15000) {
    int soc = gauge.readSoc();
    if (soc < 0) {
      delay(15);
      soc = gauge.readSoc();
    }
    if (soc >= 0) cachedPct = soc;
    lastReadMs = now;
  }
  return cachedPct < 0 ? 0 : cachedPct;
}

bool HalGPIO::isUsbConnected() const {
  return digitalRead(CHARGE_STATE) == HIGH;
}

HalGPIO::WakeupReason HalGPIO::getWakeupReason() const {
  const bool usbConnected = isUsbConnected();
  const auto wakeupCause = esp_sleep_get_wakeup_cause();
  const auto resetReason = esp_reset_reason();

  if ((wakeupCause == ESP_SLEEP_WAKEUP_UNDEFINED && resetReason == ESP_RST_POWERON && !usbConnected) ||
      (wakeupCause == ESP_SLEEP_WAKEUP_GPIO && resetReason == ESP_RST_DEEPSLEEP && usbConnected) ||
      ((wakeupCause == ESP_SLEEP_WAKEUP_EXT0 || wakeupCause == ESP_SLEEP_WAKEUP_EXT1) &&
       resetReason == ESP_RST_DEEPSLEEP)) {
    return WakeupReason::PowerButton;
  }
  if (wakeupCause == ESP_SLEEP_WAKEUP_UNDEFINED && resetReason == ESP_RST_UNKNOWN && usbConnected) {
    return WakeupReason::AfterFlash;
  }
  if (wakeupCause == ESP_SLEEP_WAKEUP_UNDEFINED && resetReason == ESP_RST_POWERON && usbConnected) {
    return WakeupReason::AfterUSBPower;
  }
  return WakeupReason::Other;
}
