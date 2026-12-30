# Solar AC-Side Power Monitor

Single-phase AC-side monitoring for a 3.3 kW rooftop solar installation. The
device measures inverter output with a PZEM-004T v3.0, displays live metrics
on a local OLED, buffers 15-minute readings to internal flash, and mirrors
them to a MilesWeb-hosted PHP/MySQL backend via two store-and-forward paths:

- **Wi-Fi** — when a known hotspot is in range, the ESP32 connects, NTP-syncs,
  POSTs buffered rows, and clears them on server ACK.
- **BLE** — a companion Android app pulls buffered rows over GATT and
  forwards them to the same MilesWeb endpoint over the phone's cellular
  data.

Without the Android app (e.g. on an iPhone), hold the BOOT button 3 s to open
a Wi-Fi setup hotspot with a setup page — see `docs/PROVISIONING.md` §4a.

The ESP32 is the source of truth. Cloud and app are catch-up mirrors.

## Repository layout

```
firmware/                 ESP32 firmware — three Arduino sketch variants
                          (see "Firmware variants" below)
backend/                  Website and API for MilesWeb (PHP + MySQL)
android/                  Companion app (Kotlin, Jetpack Compose)
docs/                     Wiring, provisioning, testing
tests/                    Automated tests for all three
tools/                    Bench-test helpers (fake_ingest.py)
```

## How fast does data reach the cloud?

The firmware aims for **seconds, not minutes**, when Wi-Fi is reachable.
Once a 15-minute row is appended to flash, the sampling task immediately
asks the connectivity task to run a Wi-Fi cycle; the next 1-second tick
picks it up, connects, NTP-syncs, POSTs, and (on ACK) deletes the row
from flash. The 2-minute periodic scan still runs as a fallback for when
the AP is out of range.

If neither the RTC nor NTP gave the device a wall clock, the firmware
still POSTs (`sync_wall_time` is empty); MilesWeb is expected to return a
`server_time` ISO 8601 string in the response. The firmware uses that to
seed its clock and the RTC, so subsequent rows carry real timestamps.

## What is in the box

| Part | State |
|---|---|
| Firmware 1.4.0, four sketches | Live readings, buffering, Wi-Fi and BLE sync, setup hotspot, updates over Wi-Fi |
| Backend and website | Data upload, dashboard, reports, device settings, users, firmware updates. See [`backend/README.md`](backend/README.md) |
| Android app 0.2.0 | Find and set up devices, live readings, sync over Bluetooth, cloud dashboard. See [`android/solar-monitor-app/README.md`](android/solar-monitor-app/README.md) |
| Tests | `tests/run_all.sh` and a hardware checklist. See [`docs/TESTING.md`](docs/TESTING.md) |

## Building the firmware

See [`docs/PROVISIONING.md`](docs/PROVISIONING.md) for the full step-by-step.
Quick path:

1. Arduino IDE 2.x with libraries: U8g2, PZEM-004T-v30 (mandulaj),
   ArduinoJson, NimBLE-Arduino, RTClib. A known-good set of all five is
   vendored once at [`firmware/libraries.zip`](firmware/libraries.zip),
   shared by every sketch variant.
2. Board: **ESP32 Dev Module**, partition scheme:
   **No OTA (2MB APP/2MB SPIFFS)**. That menu only sets the size shown after
   compiling; `partitions.csv` in each sketch folder sets the real layout: two
   app slots of 1664 KB and 640 KB for unsent readings.
3. Open the `.ino` for the variant matching your hardware and Upload. The exact
   board package, library versions and settings are at the top of each `.ino`.

After that first USB upload, new versions can be installed from the website:
[`docs/PROVISIONING.md`](docs/PROVISIONING.md) §8.

### Firmware variants

Pick the sketch folder that matches the board you built:

| Variant | Sketch folder | Display | RTC |
|---|---|---|---|
| OLED + DS3231 | `firmware/solar_monitor_SSD1306_ds3231/` | SSD1306 | DS3231 |
| OLED + DS1307 | `firmware/solar_monitor_SSD1306_ds1307/` | SSD1306 | DS1307 |
| Headless + DS1307 | `firmware/solar_monitor_ds1307/` | none | DS1307 |
| **Wi-Fi test** (bare ESP32) | `firmware/solar_monitor_wifi_test/` | none | none |

The **Wi-Fi test** build needs no PZEM and no RTC: it reports fixed dummy
readings (230 V, 1 A, 230 W, energy counting up from boot) and takes the time
from NTP / the server / the app. It uploads as its own device, `test-xxxxxx`,
so it never mixes into a real installation's data — use it to test Wi-Fi, the
app, the setup hotspot and the server on a bare board, then delete the test
device from the Devices page. It is a copy of `solar_monitor_ds1307` except
`pzem.cpp`, `rtc.cpp`, `coin_cell.cpp`, `identity.cpp` (the `test-` prefix),
`FW_VERSION`, `FW_VARIANT` and the `.ino` name; after changing the real firmware, copy the
changed files across (`tests/firmware/run.sh` fails on any it misses).

They share every module except the RTC driver and the display; the two OLED
builds are pin-compatible with each other, while the headless build moves I²C
onto the pins the OLED would use. See [`docs/PINOUT.md`](docs/PINOUT.md).

## Bench-testing without a backend

Run the stub:

```bash
python3 tools/fake_ingest.py --port 8080
```

Point `INGEST_HOST_DEFAULT` in your variant's `firmware/<sketch>/config.h` at
`http://<laptop-ip>:8080`, reflash, and the device will exercise its
full sync path against the stub.

## Architecture quick reference

- **Two FreeRTOS tasks** pinned to separate cores:
  - Core 0 — sampling: 1 Hz PZEM read + OLED render. Every 15 min appends
    one row to the log and advances `last_seq`.
  - Core 1 — connectivity: BLE GATT always advertising. Every 2 min
    attempts the Wi-Fi cycle (scan → connect → NTP → POST → delete what was ACKed).
- **Single mutex** protects the small shared-state POD; readers snapshot
  a value copy and release before doing any I/O.
- **Monotonic-µs clock** for energy integration (`esp_timer_get_time()`);
  wall-clock is only used for log timestamps and midnight rollover.
- **RTC** (DS3231 or DS1307, depending on variant) on I²C seeds wall-clock
  at boot so "Today: X kWh" is right immediately. NTP corrections are written
  back to the chip so it stays accurate across power loss. If the chip is
  absent or reports lost-power/halted, NTP and BLE Set-Wall-Time still work as
  before. I²C pins differ per variant — see [`docs/PINOUT.md`](docs/PINOUT.md).
- **NVS** uses two namespaces (`cfg` for Wi-Fi credentials, `state` for
  boot id / seq HWM / boot history) and a high-water-mark scheme that
  persists every 10 seqs to limit flash wear at the cost of small
  monotonic gaps across crashes.
- **The log** is a row of small files, `/log/<number>.csv`, about 16 KB each. A
  file is deleted once all its rows are uploaded; a saved "acknowledged up to"
  number covers the partly sent one, so nothing is ever copied or rewritten.
  A half-written last line (power cut) is trimmed at boot.
- **Unsent rows** are kept 60 days, then the oldest file is erased. If the
  storage runs full (about 80 days at one row per 15 minutes) the oldest file
  goes too. Logging never stops.
- **Updates over Wi-Fi** go into the app slot that is not running. A new version
  must upload once within 15 minutes, or the device returns to the old one. The
  file is signed and encrypted, and carries its hardware variant and version.

BLE access is gated by an HMAC-SHA256 challenge-response over a pre-shared key
(never sent over the air) — see [`docs/PROVISIONING.md`](docs/PROVISIONING.md)
§3a. Remaining security TODOs (no BLE link encryption, no cert pinning, no
HMAC payload signing on the Wi-Fi POST) are listed in `docs/PROVISIONING.md`.
