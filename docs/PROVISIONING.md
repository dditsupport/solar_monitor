# Provisioning Guide

This document covers first-time flashing, Wi-Fi setup via BLE, and the
bench-test workflow for Stages 6–7.

## 1. Toolchain & libraries

Verified against:

- **Arduino IDE 2.3.x** (or arduino-cli 1.6.1)
- **ESP32 by Espressif Systems** core **3.3.12** (Boards Manager URL:
  `https://espressif.github.io/arduino-esp32/package_esp32_index.json`).
  This series is built on ESP-IDF 5.x.
- Board: **ESP32 Dev Module**
- Partition Scheme: **No OTA (2MB APP/2MB SPIFFS)**
  *(The original spec called for "Default 4MB with spiffs (1.2MB
  APP/1.5MB SPIFFS)". The current binary — NimBLE 2.x + ArduinoJson 7 +
  RTC + Wi-Fi scan — runs ~1.5 MB and overflows the 1.2 MB APP slot.
  "No OTA 2MB/2MB" gives the app 2 MB and **increases** the LittleFS
  partition to 2 MB at the same time, so log capacity goes up too.)*
- Real layout: `partitions.csv` in each sketch folder replaces the menu's scheme.
  It has two app slots of 1664 KB, so an update can be written while the old
  version runs, and 640 KB for unsent readings (about 80 days). The menu entry
  only sets the size limit the IDE shows: keep the sketch under **1,703,936
  bytes** (1.4.0 uses about 1.55 MB).
- CPU Frequency: **240 MHz (WiFi/BT)**
- Flash Size: **4 MB**

Install via Library Manager. The exact versions of the last build
are at the top of each `.ino`. Pin to at least the versions noted below; NimBLE in particular has a hard 1.x → 2.x API break that this firmware
relies on.

| Library | Min version | Purpose |
|---|---|---|
| `U8g2` (olikraus) | 2.35.x | SSD1306 OLED (OLED variants only) |
| `PZEM-004T-v30` (mandulaj) | 1.1.x | PZEM read wrapper |
| `ArduinoJson` (bblanchon) | 7.x | JSON parsing/serialization |
| `NimBLE-Arduino` (h2zero) | **2.x** (required for core 3.x) | BLE GATT server |
| `RTClib` (Adafruit) | 2.1.x | DS3231 / DS1307 RTC |

Alternatively, skip Library Manager entirely: `firmware/libraries.zip`
is a vendored snapshot of exactly these five libraries at known-good
versions. Unpack it into your Arduino sketchbook so the contents land in
`Arduino/libraries/`. It sits at the `firmware/` root and is shared by all
four sketches — there is no per-variant copy.

If you previously had NimBLE-Arduino 1.x installed (paired with ESP32
core 2.x), upgrade it via Library Manager — the firmware uses the 2.x
`NimBLEConnInfo&` callback signatures and will not compile against
1.x.

LittleFS, WiFi, HTTPClient, WiFiClientSecure, and Preferences are built in.

## 2. Flash

1. Open the sketch for your hardware in Arduino IDE:

   | Your board | Sketch to open |
   |---|---|
   | OLED + DS3231 | `firmware/solar_monitor_SSD1306_ds3231/solar_monitor_SSD1306_ds3231.ino` |
   | OLED + DS1307 | `firmware/solar_monitor_SSD1306_ds1307/solar_monitor_SSD1306_ds1307.ino` |
   | Headless + DS1307 | `firmware/solar_monitor_ds1307/solar_monitor_ds1307.ino` |

   The variants share all application code — only the RTC driver, the
   display, and the I²C pins/speed differ. Check
   [`PINOUT.md`](PINOUT.md) before wiring: the headless build puts I²C on
   GPIO 22/23, which the OLED builds use for SPI.
2. Set board to **ESP32 Dev Module** and partition scheme as above.
3. Verify `INGEST_HOST_DEFAULT` in `config.h` and `DEVICE_TOKEN` in `secrets.h`. The token must
   be the one in the server's `secrets.php`.
4. Upload. **A device that still has 1.2.x or older must sync first:** this
   upload changes the flash layout and erases unsent readings. Settings (Wi-Fi,
   host, reading counter) stay.

## 3. First boot

On the OLED variants the display shows "Solar Monitor / booting...", then
live PZEM readings (zero if no load) after a few seconds. On the headless
variant there is nothing to watch but the serial log.

Either way, the device ID and boot banner are printed on the serial monitor
at 115200 baud — that is the check that works on every build.

Serial commands available at any time:

| Command | Effect |
|---|---|
| `INFO` | Print device id, firmware, last seq, unsynced row count |
| `DUMP` | Print all buffered rows |
| `BOOTS` | Print current boot id and the boot history NVS buffer |
| `CLEAR` | Erase the buffered rows (does **not** clear NVS state) |
| `WIFI` | List saved Wi-Fi SSIDs |

## 3a. BLE authentication (required before anything else)

BLE is no longer left open. Every characteristic except the two auth ones is
closed until the connecting client proves it holds the **pre-shared key**
(`BLE_PRESHARED_KEY` in `secrets.h`, mirrored by `BleAuth.PRESHARED_KEY` in the
Android app). Until then, sensitive reads return `{"error":"unauthorized"}` and
writes are silently dropped.

The key is **never** transmitted over BLE. Authentication is a challenge-
response:

| Operation | Characteristic | UUID | Payload |
|---|---|---|---|
| Read challenge | Auth Challenge (read or notify) | `85a1b1bb-7b81-43c8-9775-b5417e39e10d` | `{"nonce":"<hex>","authenticated":false}` |
| Send response | Auth Response (write) | `257b8e6b-5ae7-44e8-a327-d6712a2f87aa` | hex `HMAC_SHA256(key = PSK, msg = nonce_bytes)` |

Flow:

1. On every connection the firmware generates a fresh random 16-byte nonce and
   exposes it (hex) on Auth Challenge.
2. The client computes `HMAC_SHA256(key = PSK, msg = nonce)` and writes the
   64-char hex digest to Auth Response.
3. The firmware recomputes the same HMAC and constant-time compares. On a match
   it flips `authenticated` to `true` (re-read Auth Challenge to confirm) and
   opens every other characteristic. On a mismatch it rotates the nonce, so the
   next attempt starts from a fresh challenge — captured digests can't be
   replayed.

The companion app does this automatically right after connecting. To drive it
by hand from **nRF Connect** you'd have to compute the HMAC yourself (read the
nonce, run it through any HMAC-SHA256 tool with the shared key, write back the
hex) — practical only for debugging.

> **Change the key before deploying.** Set the same string in both
> `firmware/.../secrets.h` (`BLE_PRESHARED_KEY`) and
> `android/.../ble/BleAuth.kt` (`PRESHARED_KEY`). A mismatch shows up in the app
> as "Authentication failed — the app's pre-shared key doesn't match this
> device."

## 4. Wi-Fi provisioning via BLE (nRF Connect)

The firmware stores **exactly one** Wi-Fi credential; writing a new one
replaces the previous one. The companion app (or nRF Connect) drives
provisioning via three characteristics:

| Operation | Characteristic | UUID | Payload |
|---|---|---|---|
| Trigger a Wi-Fi scan | Wi-Fi Config (write) | `41310027-c18e-4452-a50e-861e77cf2743` | `{"action":"scan"}` |
| Read scan results | Wi-Fi Scan (read or notify) | `d4346c1c-6e36-4a0f-a164-84cd396a4697` | JSON array `[{"s":"SSID","r":-65,"e":1}, ...]` |
| Save credential | Wi-Fi Config (write) | `41310027-c18e-4452-a50e-861e77cf2743` | `{"ssid":"...","password":"..."}` |
| Watch progress | Wi-Fi Status (read or notify) | `28c3fa43-a1b5-4e0e-a51c-a1e979609d28` | JSON `{"status":"...","ssid":"..."}` |
| Update backend host | Server Config (write) | `9478f8ff-cb2f-4447-8a2f-49791de6bc09` | `{"host":"http://solar.aromen.biz"}` (path stays hardcoded in firmware) |
| Read current host | Device Info (read) | `56c4fe7d-1c7d-4042-9547-6170ec5c243c` | `ingest_host` and `ingest_path` fields in the JSON |

Recommended flow with nRF Connect:

1. Connect, discover services → custom 128-bit service.
2. **Subscribe** to notifications on Wi-Fi Status and Wi-Fi Scan.
3. Write `{"action":"scan"}` to Wi-Fi Config. Wi-Fi Status will push
   `{"status":"scanning"}` and Wi-Fi Scan will push the result JSON
   when the scan finishes (~3–5 s).
4. Pick an SSID from the scan list. Write the credential JSON
   (`{"ssid":"...","password":"..."}`) to Wi-Fi Config. Wi-Fi Status
   will push `{"status":"saved","ssid":"...","next":"connecting"}` and
   then progress through `connecting → connected → syncing → idle`.
5. No 2-minute wait — the firmware kicks off a Wi-Fi cycle the moment
   credentials are saved.

Scan result entries use short keys to keep notifications under the BLE
MTU: `s` = SSID, `r` = RSSI (negative dBm), `e` = 1 if encrypted else 0.
The list is capped at `MAX_SCAN_RESULTS = 12` strongest networks.

`Wi-Fi Status` strings emitted by the firmware:

| `status` | Meaning |
|---|---|
| `idle` | Wi-Fi radio is down |
| `scanning` | scan in progress (BLE-requested or periodic) |
| `connecting` | trying to join the saved SSID |
| `connected` | associated; about to NTP+POST |
| `syncing` | actively uploading buffered rows |
| `saved` | credential just written (will transition to `connecting` next) |
| `error` | with a `detail` field, e.g. `empty ssid`, `bad json`, `save failed` |

## 4a. Wi-Fi setup from any phone (iPhone or Android, no app)

For users without the Android app. Firmware 1.2.0 and later. The Android app
setup above is unchanged and still works.

1. **Hold the BOOT button for 3 seconds** (any time the device is running).
   The saved Wi-Fi is erased and the device opens its own setup network. The
   status LED **double-blinks**; on OLED builds the screen shows the network
   name and password.
2. On the phone, open Wi-Fi settings and join **`SolarMonitor-XXXX`** (XXXX =
   last 4 characters of the device ID). Password: **`Solar123`**
   (`SETUP_AP_PASSWORD` in `secrets.h`; put it on the device label).
3. The setup page opens by itself (iPhone shows it as a sign-in sheet). If it
   does not, open Safari / Chrome and go to **http://192.168.4.1**.
4. Tap your router in the list (or **Other network…** for a hidden one), type
   its password, tap **Save and connect**. The page shows *Connecting…*, then
   *Connected to … (IP)* or *Wrong password* / *not found*; fix and try again.
5. About a minute after it connects, the setup network closes by itself, the
   phone goes back to its usual Wi-Fi, and the device **restarts once** (a
   few seconds; this frees the memory the setup page used). It then comes
   back on the new Wi-Fi and data starts reaching the dashboard.

Notes:
- Holding BOOT also lifts the "BLE-only" safety mode that several quick
  restarts in a row turn on (`BOOT-LOOP TRIPPED` on serial), so setup works
  straight away instead of after its 10-minute wait.
- The hotspot **only** opens from the button. A router outage, or a device
  with no Wi-Fi saved, never opens it; the device just keeps retrying.
- While the setup network is open the device keeps measuring and buffering
  rows; it does not upload until it is back on a router.
- Holding BOOT 3 s again closes the setup network. With no phone joining it
  closes after 15 min, but only if a router is saved — right after a Wi-Fi
  reset it stays open until the device is configured.
- Nothing about the setup network is stored on the device; a reboot closes it.
  Only the router name / password you enter are saved (the same place the app
  saves them).
- If the page stops updating while connecting, the phone may have dropped off
  the setup network (the device switches channel to reach the router). Rejoin
  `SolarMonitor-XXXX` to see the result.
- **Android and "no internet":** the setup network has no internet, by design.
  Android may show *No internet* / *Connected without internet* and, with
  mobile data on, quietly send the browser over mobile data instead. Open the
  page from the **Sign in to network** notification (it always uses the setup
  network), or answer **Stay connected / Keep Wi-Fi** when asked; turning off
  mobile data during setup also works. iPhone shows the page as a sign-in
  sheet and stays on the network.
- The page shows the networks the device found when the setup network
  opened. **Scan again** looks once more (at most every 20 s): a scan takes
  the device's radio away from the setup network for a moment.

## 4b. Erase the device (factory reset) with the buttons

1. Press and **release** RESET (EN).
2. Within about 1–5 seconds, press **BOOT** and hold it for 3 seconds. During
   that window the LED stays **on** (steady) and the OLED says *Hold BOOT 3 s*.
   After 3 s the LED **blinks once** (OLED: *Release BOOT*): the erase is armed.
3. **Release BOOT.** The LED goes out and the device erases its buffered
   readings and settings (Wi-Fi, server host, log interval, maintenance
   settings, reading counters, boot history) and reboots — the same as the app's *Erase device data*. Releasing BOOT before
   the blink cancels.

Do **not** hold BOOT while releasing RESET: the ESP32 then starts its serial
download mode instead of the firmware (nothing happens, nothing is lost —
press RESET again). Readings that were not yet uploaded are lost; everything
already in the cloud stays. The device keeps its ID, renumbers its readings
with the server on the next sync, and needs Wi-Fi set up again (§4 or §4a)
unless `secrets.h` has a compiled default.

## 5. Wall-clock time sources

The firmware accepts time from four sources, in priority order:

1. **NTP** during any Wi-Fi sync cycle. The corrected time is written
   back to the RTC if it drifts more than `RTC_WRITEBACK_DRIFT_SEC`
   (default 2 s) from the chip's reading.
2. **The RTC** at boot. If the chip is present and its oscillator is
   running (DS3231: lost-power/OSF flag clear; DS1307: clock-halt bit
   clear), the firmware seeds the wall clock immediately so "Today:
   X kWh" is right from the first second.
3. **MilesWeb `server_time`** in the ingest response. If both the
   RTC and NTP failed, the device still POSTs (with empty
   `sync_wall_time`); the server's response carries a `server_time`
   ISO 8601 string that the firmware uses to seed the wall clock and
   write back to the RTC. Falls back to this automatically.
4. **BLE Set Wall Time** characteristic
   (`b90e068f-8856-4cba-a043-841081fbd1a1`). Accepts ISO 8601 strings
   like `2026-05-19T14:32:11+05:30` or `2026-05-19T09:02:11Z`. If the
   RTC is absent or reports lost-power/halted, the phone time also seeds
   the RTC. With `rtc:` in front (`rtc:2026-05-19T14:32:11+05:30`) the RTC is
   set even if it is running: the app's **Set to phone time**.

The Device Info characteristic exposes `rtc_ok` (true if the RTC is
present and healthy) and `wall_clock_known` (true after any source has
landed). On a fresh chip (CR2032 battery just installed) the RTC reports
itself untrustworthy until the first NTP or BLE writeback — which clears
the OSF bit on a DS3231, or starts the oscillator by clearing the
clock-halt bit on a DS1307. After that, power-cycling the ESP32 still
preserves time.

## 6. Bench-testing the sync path (Stage 6)

1. On your laptop:

   ```bash
   python3 tools/fake_ingest.py --port 8080 --token <DEVICE_TOKEN of secrets.h>
   ```

   Note the laptop's IP on the same network the ESP32 will join.

2. Edit `INGEST_HOST_DEFAULT` in `config.h` to:

   ```
   http://<laptop-ip>:8080
   ```

   Reflash. (Or set it with the app, Backend host.)

3. Provision the ESP32 with your laptop's hotspot SSID via BLE (step 4
   above). Within ~2 minutes the device should connect, NTP-sync, and
   POST any buffered rows to the laptop. The stub prints each row and
   acknowledges with the highest seq. Re-run `INFO` over serial — the
   unsynced count should drop to zero.

## 7. BLE data dump (Stage 7)

In nRF Connect:

1. Read **Device Info** to see `unsynced_count`.
2. Subscribe to notifications on **Data Stream**
   (`1199716e-692b-4d47-bd00-72792988364d`). You'll receive one or more
   notifications, each containing one or more CSV rows separated by `\n`,
   ending with `END,<number of rows>\n`.
3. After your client (or hand-rolled app) has forwarded the rows to your
   server, write the highest acknowledged `seq` as a decimal-string ASCII
   value to **Sync ACK** (`a4b32253-c2e3-42e8-93c3-a008325540b6`). The
   firmware deletes its rows up to and including that seq.

### Live Readings (firmware 1.3.0+)

Read `289b2d0d-1c04-4f2c-884c-45588ff4a0c1` after authenticating (§3a):

```json
{"pzem":"ok","v":230.1,"i":0.512,"w":117.4,"wh":1234,"pf":0.98,"hz":50.0,
 "age":1,"coin_v":3.01,"rtc":"ok","rtc_epoch":1767000000}
```

- `pzem`: `ok`, `no_response`, `sensor_fault` or `unknown`. The values and `age`
  (seconds since they were measured) are missing until the first good read.
- `coin_v`: coin cell of the RTC, missing until measured.
- `rtc`: `ok`, `not_found`, `stopped` or `bad_time`; `rtc_epoch` is the chip's own
  time (UTC seconds), 0 if it cannot be read.

## 8. Updating the firmware

**First time (a device with 1.2.x or older): USB, once.**

1. Sync the device until its unsynced count is 0 (app, or serial `INFO`).
2. Upload 1.4.0 or newer over USB (§2). Unsent readings are erased, settings stay.

**After that: over Wi-Fi, from the website (admins only).**

1. Arduino IDE: raise `FW_VERSION`, then *Sketch → Export Compiled Binary* for
   each hardware variant you use. With an unchanged version number the website
   says *Up to date*.
2. Website → Devices → **Firmware**: upload each `*.ino.bin` (not the merged or
   bootloader file). The website reads variant and version from the file and
   keeps one file per variant.
3. Press **Update** on **one** device and wait for *Up to date*, then do the rest.
   The device installs it at its next Wi-Fi sync and restarts.

**From the app:** open the device → **Device** → **Check for new firmware**. The
phone asks the website over HTTPS. Every owner sees the answer; admins also get
an **Update** button. It does the same as **Update** on the website, then tells
the device to sync at once and disconnects, because the device installs only
while no phone is connected. The device downloads the file itself over its own
Wi-Fi, so a device without Wi-Fi cannot be updated this way. (Telling the device
to sync at once needs firmware 1.4.0; an older one waits for its next sync.)

What can happen:

- The download breaks off: nothing changes, the device tries again at a later sync.
- The new version cannot upload within 15 minutes: the device returns to the old
  version by itself, and the page says it went back. There is no planned restart
  (nightly reboot, memory watchdog) in those 15 minutes.
- A device is never offered the file of another variant.

## Open security TODOs

These are documented now and will be addressed in a later session:

- **No BLE link encryption.** GATT access is gated by the HMAC-SHA256
  challenge-response above (§3a), so an attacker in range can't read the log
  or push Wi-Fi credentials without the pre-shared key. But the authenticated
  session's traffic is still cleartext on-air — a sniffer that captures a
  legitimate app session can read the buffered rows and any Wi-Fi password as
  they stream past. Full transport encryption (LE Secure Connections bonding)
  is the remaining hardening step.
- **A recorded upload can be sent again.** Device traffic is plain HTTP with
  encrypted, signed content (`server_link.h`), so it cannot be read or changed, and a
  recorded reply is refused. A recorded upload is not: its readings are already
  stored, so only "last sync" and the health values change.
