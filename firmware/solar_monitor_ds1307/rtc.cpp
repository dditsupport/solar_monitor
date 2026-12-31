#include "rtc.h"
#include "config.h"
#include "time_source.h"

#include <Wire.h>
#include <RTClib.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include "log_serial.h"

namespace rtc {

// ---- The only part that differs between the DS1307 and DS3231 builds ----
static RTC_DS1307 s_rtc;
static const char CHIP[] = "DS1307";
// The DS1307 has no "time was lost" flag; losing power halts its clock instead
// (CH bit), which means the same.
static bool clock_stopped() { return !s_rtc.isrunning(); }
// -------------------------------------------------------------------------

static constexpr uint8_t RTC_I2C_ADDR = 0x68;   // both chips
// More than this far from a known-good clock is a wrong time, not drift.
static constexpr long BAD_TIME_SEC = 300;

static bool s_available = false;
static bool s_lost_power_at_boot = false;

// The app's Live Readings are answered on the BLE task while the connectivity
// task measures drift. A read is "set register, then fetch", so two at once
// could fetch each other's register.
static SemaphoreHandle_t s_mutex = nullptr;
struct Lock {
  Lock()  { if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY); }
  ~Lock() { if (s_mutex) xSemaphoreGive(s_mutex); }
};

// Does the chip answer right now? RTClib's now()/adjust() ignore I2C errors, so
// without this a missing chip looks like a working one.
static bool present() {
  Wire.beginTransmission(RTC_I2C_ADDR);
  return Wire.endTransmission() == 0;
}

bool begin() {
  s_mutex = xSemaphoreCreateMutex();
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL, I2C_FREQ_HZ);
  if (!s_rtc.begin()) {
    LOG_PRINTF("[rtc] %s not found on I2C\n", CHIP);
    return false;
  }
  s_lost_power_at_boot = clock_stopped();
  if (s_lost_power_at_boot) {
    LOG_PRINTF("[rtc] %s lost its time; unknown until NTP/BLE sync\n", CHIP);
    return false;   // present, but time not trustworthy
  }
  s_available = true;
  return true;
}

bool available() { return s_available; }
bool lost_power() { return s_lost_power_at_boot; }

time_t read_epoch() {
  Lock l;
  if (!s_available || !present()) return 0;
  DateTime now = s_rtc.now();
  return now.isValid() ? now.unixtime() : 0;
}

bool write_epoch(time_t epoch) {
  if (epoch < 1700000000) return false;
  Lock l;
  // adjust() cannot report a failure. Without this check a board with no RTC
  // was marked "available" by its first time sync.
  if (!present()) return false;
  s_rtc.adjust(DateTime((uint32_t)epoch));   // also restarts a stopped clock
  s_available = true;
  s_lost_power_at_boot = false;
  return true;
}

const char *status() {
  Lock l;
  if (!present())      return "not_found";
  if (clock_stopped()) return "stopped";
  DateTime now = s_rtc.now();
  if (!now.isValid() || now.unixtime() < 1700000000UL) return "bad_time";
  if (time_source::wall_clock_known()) {
    long diff = (long)now.unixtime() - (long)time(nullptr);
    if (labs(diff) > BAD_TIME_SEC) return "bad_time";
  }
  return "ok";
}

}  // namespace rtc
