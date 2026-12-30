#pragma once

// The keys and passwords of this build, apart from the settings in config.h.
// Each sketch folder has its own copy: Arduino compiles only what is in it.

// API key. Uploads and firmware downloads are encrypted and signed with it, and
// it is never sent (see server_link.h). It MUST equal DEVICE_TOKEN in the
// website's secrets.php, or every upload is refused with 401.
#define DEVICE_TOKEN            "hs2AfGYZqZSFbb_rp-t3zy_I_rXb5TJISpn6Okih4pg"

// Wi-Fi for bench tests (optional). Saved at boot when the device has no router
// yet. Leave both empty to set the Wi-Fi only with the app or the hotspot.
#define WIFI_SSID               "TP-Link_Second_Floor"
#define WIFI_PASSWORD           "1234567890"

// Bluetooth key, see "BLE access" in config.h. MUST equal BleAuth.PRESHARED_KEY
// in the Android app (ble/BleAuth.kt).
#define BLE_PRESHARED_KEY       "change-me-solar-monitor-preshared-key-v1"

// Password of the Wi-Fi setup hotspot, 8-63 characters. Print it on the label.
#define SETUP_AP_PASSWORD       "Solar123"
