#pragma once

#include <Arduino.h>

namespace ble_service {

void begin();

// Called periodically (e.g. 1 Hz) so the service can refresh dynamic values
// like the Device Info JSON, drive the data-stream pump, and update SharedState
// with current connection status.
void tick();

// True if the radio is currently streaming notifications (informational).
bool is_streaming();

// True if BLE is in a healthy state: either advertising or a client is
// currently connected. The stuck-BLE watchdog in the connectivity task
// reboots the chip if this stays false for too long.
bool is_alive();

// True while a phone is currently connected over BLE. The nightly reboot
// consults this so a provisioning session is not cut off (see
// NIGHTLY_REBOOT_FORCE_LAST_MIN in config.h).
bool is_connected();

}  // namespace ble_service
