#pragma once

#include <Arduino.h>
#include <time.h>

// The battery-backed clock chip: a DS1307 or DS3231, depending on the variant
// (rtc.cpp). Safe to call from any task.
namespace rtc {

// Initialize Wire on the configured I2C pins and probe the chip. Returns true
// if it answers and holds a trustworthy time.
bool begin();

// True if the chip was found and its clock is running, from begin() or since a
// later write_epoch().
bool available();

// Read the current time as a Unix epoch (UTC, assuming the RTC was previously
// written with UTC). Returns 0 on failure or if not available.
time_t read_epoch();

// Write a Unix epoch (UTC). Returns true on success, false if the chip does not
// answer. Also clears the chip's "time is invalid" flag, so future reads are
// considered valid.
bool write_epoch(time_t epoch);

// True if the chip had lost its time at boot (coin cell flat, missing or badly
// seated, or never set) and has not been set since.
bool lost_power();

// Health right now, for the app's Live Readings:
//   "ok"         answers, clock running, time sensible
//   "not_found"  no answer on I2C (wiring, supply, or no RTC in this build)
//   "stopped"    answers, but it lost its time and has not been set since
//   "bad_time"   running, but the time is wrong
const char *status();

}  // namespace rtc
