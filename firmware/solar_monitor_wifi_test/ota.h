#pragma once

#include <Arduino.h>

// Firmware update over Wi-Fi.
//
// An admin uploads the .bin on the website (Devices page) and presses Update
// for a device. The next upload's reply then carries {"ota":"1.3.1"}, and the
// device downloads that version from FIRMWARE_PATH into the unused app slot and
// restarts. The server keeps one file per hardware variant (FW_VARIANT) and
// offers a device only its own.
//
// The connection is HTTPS, but the server's certificate is not checked
// (setInsecure(), see wifi_sync.cpp), so somebody in between could swap the
// file. The reply is therefore signed with DEVICE_TOKEN together with a
// one-time number, and the file, which contains the keys, is encrypted.
//
// A new version must complete an upload within OTA_CONFIRM_SEC. If it does not,
// or it crashes or loses power before that, the previous version is started
// again and the website is told.

namespace ota {

void begin();

// Free app slot in bytes; 0 = flashed without the two-slot layout
// (partitions.csv), needs one USB upload.
uint32_t slot_bytes();

// Outcome of the last update still to be reported, e.g. "rolled_back:1.3.1" or
// "error:download". Empty if none.
const char *result();

// Version offered by the latest server reply, "" if none. Installed by run().
void offer(const char *version);

// An upload was accepted: the running firmware works, and result() was reported.
void on_upload_ok();

// Install an offered version. Call from the connectivity task between uploads,
// when no other TLS session is open; takes up to a few minutes, and restarts on
// success.
void run();

// Go back to the previous version once OTA_CONFIRM_SEC has passed unconfirmed.
void tick();

// True until a new version is confirmed: no planned restarts in this time, they
// would count as a failure.
bool unconfirmed();

}  // namespace ota
