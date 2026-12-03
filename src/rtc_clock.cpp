#include "rtc_clock.h"

#include <Arduino.h>
#include <Wire.h>
#include <board_pins.h>
#include <esp_sntp.h>
#include <ctime>
#include <sys/time.h>

static constexpr uint8_t PCF8563_ADDR = 0x51;
static bool ntpRequested = false;

static uint8_t bcd2dec(uint8_t v) { return (uint8_t)(((v >> 4) * 10) + (v & 0x0F)); }
static uint8_t dec2bcd(uint8_t v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

static bool readPcf8563(struct tm& out) {
  Wire1.beginTransmission(PCF8563_ADDR);
  Wire1.write(0x02);
  if (Wire1.endTransmission(false) != 0) return false;
  if (Wire1.requestFrom((int)PCF8563_ADDR, 7) != 7) return false;

  uint8_t sec = Wire1.read();
  uint8_t min = Wire1.read();
  uint8_t hour = Wire1.read();
  uint8_t day = Wire1.read();
  Wire1.read();
  uint8_t mon = Wire1.read();
  uint8_t year = Wire1.read();

  if (sec & 0x80) return false;
  memset(&out, 0, sizeof(out));
  out.tm_sec = bcd2dec(sec & 0x7F);
  out.tm_min = bcd2dec(min & 0x7F);
  out.tm_hour = bcd2dec(hour & 0x3F);
  out.tm_mday = bcd2dec(day & 0x3F);
  out.tm_mon = bcd2dec(mon & 0x1F) - 1;
  out.tm_year = 100 + bcd2dec(year);
  return (out.tm_year >= 124 && out.tm_mon >= 0 && out.tm_mon < 12);
}

static void writePcf8563(const struct tm& t) {
  Wire1.beginTransmission(PCF8563_ADDR);
  Wire1.write(0x02);
  Wire1.write(dec2bcd((uint8_t)t.tm_sec));
  Wire1.write(dec2bcd((uint8_t)t.tm_min));
  Wire1.write(dec2bcd((uint8_t)t.tm_hour));
  Wire1.write(dec2bcd((uint8_t)t.tm_mday));
  Wire1.write((uint8_t)t.tm_wday);
  Wire1.write(dec2bcd((uint8_t)(t.tm_mon + 1)));
  Wire1.write(dec2bcd((uint8_t)((t.tm_year >= 100) ? (t.tm_year - 100) : 0)));
  Wire1.endTransmission();
}

static void onSntpSync(struct timeval* tv) {
  if (!tv || tv->tv_sec < 1700000000) return;
  struct tm t;
  localtime_r(&tv->tv_sec, &t);
  writePcf8563(t);
  Serial.printf("[RTC] NTP synced -> PCF8563 updated (%04d-%02d-%02d %02d:%02d)\n",
                t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min);
}

void rtcBegin() {
  setenv("TZ", "KST-9", 1);
  tzset();
  struct tm t;
  if (readPcf8563(t)) {
    time_t epoch = mktime(&t);
    if (epoch > 1700000000) {
      struct timeval tv = { .tv_sec = epoch, .tv_usec = 0 };
      settimeofday(&tv, nullptr);
    }
  }
}

void rtcSyncFromNtp() {
  if (!ntpRequested) {
    sntp_set_time_sync_notification_cb(onSntpSync);
    configTzTime("KST-9", "pool.ntp.org", "time.google.com", "time.cloudflare.com");
    ntpRequested = true;
  }
}

bool rtcIsTimeValid() { return time(nullptr) > 1700000000; }

void rtcFormatHHMM(char* buf, size_t len) {
  time_t now = time(nullptr);
  if (now < 1700000000) {
    snprintf(buf, len, "--:--");
    return;
  }
  struct tm t;
  localtime_r(&now, &t);
  snprintf(buf, len, "%02d:%02d", t.tm_hour, t.tm_min);
}

void rtcFormatDate(char* buf, size_t len) {
  static const char* WDAYS[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
  time_t now = time(nullptr);
  if (now < 1700000000) {
    snprintf(buf, len, "Date syncing...");
    return;
  }
  struct tm t;
  localtime_r(&now, &t);
  int wd = (t.tm_wday >= 0 && t.tm_wday < 7) ? t.tm_wday : 0;
  snprintf(buf, len, "%04d.%02d.%02d (%s)",
           t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, WDAYS[wd]);
}
