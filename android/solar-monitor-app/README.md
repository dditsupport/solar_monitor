# Solar Monitor — Android companion app

Kotlin + Jetpack Compose. Built with Gradle Kotlin DSL.

## What it does

- **Devices:** scan for devices nearby (**+**), save them, and see their cloud
  names. **Sync now** uploads what all of them have buffered.
- **One device:** Refresh, Sync and Configure Wi-Fi on top. Below, collapsed
  until tapped:
  - **Device:** ID, firmware, Wi-Fi, unsent rows, log interval, backend, and
    **Check for new firmware** (asks the website over HTTPS; admins can start the
    update).
  - **PZEM** and **RTC:** live values, read every 2 seconds while a section is
    open; coin cell voltage; **Set to phone time**. Needs firmware 1.3.0.
  - **More actions:** backend host, register with cloud, reset the energy meter,
    erase device data. The erase is only offered when the device's cloud readings
    can be cleared with it.
- **Cloud:** the same figures and charts as the web dashboard.

Results show as short messages (toasts). Only things that must be read stay on
the screen: why a connection failed, and cloud readings that could not be
cleared after an erase.

## Uploading buffered rows — Sync now

**My devices** has a **Sync now** button that drains any log rows still
buffered on the saved devices over BLE, so the user doesn't have to open
each device individually. Nothing syncs on its own — the pass runs only
when the button is tapped.

On tap:

1. **Bluetooth is checked first.** If it's off, or the
   `BLUETOOTH_CONNECT` permission is missing, the pass is skipped and the
   screen says why instead of failing device by device.
2. Otherwise each saved device is handled **one at a time** — connect,
   authenticate, pull rows, POST to the backend, ACK back so the firmware
   deletes them, disconnect — before the next device starts. A
   phone's BLE stack does not cope with parallel GATT connections, and an
   unreachable device only costs its connect timeout before the pass moves
   on.
3. Progress and per-device results are shown on the list; the button is
   disabled while a pass runs so repeat taps can't stack.

Opening a device detail screen cancels a running pass — that screen needs
the radio, and the user's action wins. Nothing is ever ACKed unless the
server accepted the rows, so a failure anywhere leaves the buffer intact
on the device for the next tap, the device's own **Sync now**, or the
firmware's Wi-Fi path.

The relay itself lives in `sync/DeviceSyncer.kt` and is shared verbatim
with the per-device **Sync now** button, so both paths behave identically.
`sync/BulkSyncManager.kt` only orchestrates the walk across devices.

## Build

1. Install **Android Studio Quail 2** (2026.1.2) or newer, with the
   Android SDK Platform **37** (Android 17) and JDK 17+ (the bundled JBR is
   fine).
2. Open the directory `android/solar-monitor-app/` (not the project
   root). Android Studio syncs with the checked-in Gradle wrapper.
   From a terminal: `./gradlew assembleDebug`.
3. Run on a physical device — emulators don't have BLE radios. Minimum
   Android version is 8.0 (API 26).
4. On Android 12+ the system will prompt for **Nearby devices**
   (Bluetooth) permission the first time you tap Scan. On Android 11
   and below it prompts for **Location** instead — the OS requires it
   for BLE scan even though we set `neverForLocation`.

## Project layout

```
solar-monitor-app/
├── settings.gradle.kts
├── build.gradle.kts
├── gradle.properties
├── gradlew, gradlew.bat           ← Gradle wrapper
├── gradle/libs.versions.toml      ← version catalog
├── gradle/wrapper/                ← wrapper jar + Gradle version
└── app/
    ├── build.gradle.kts
    ├── proguard-rules.pro
    └── src/main/
        ├── AndroidManifest.xml
        ├── res/values/{strings,themes}.xml
        └── java/com/dangeedums/solar/
            ├── SolarApp.kt        ← Application, holds singletons
            ├── MainActivity.kt    ← Compose host + nav graph
            ├── ble/
            │   ├── BleScanner.kt  ← BluetoothLeScanner wrapper as Flow
            │   ├── BleAuth.kt     ← answers the device's key check
            │   ├── BleUuids.kt, BleModels.kt ← same as the firmware's config.h / JSON
            │   └── SolarGatt.kt   ← everything the app reads from / writes to a device
            ├── cloud/             ← API client, session, sign-in
            ├── data/
            │   ├── Device.kt      ← @Serializable model
            │   └── DeviceStore.kt ← Preferences DataStore persistence
            ├── sync/
            │   ├── DeviceSyncer.kt    ← one device: pull → POST → ACK
            │   └── BulkSyncManager.kt ← Sync now: walk all saved devices
            └── ui/
                ├── MainViewModel.kt
                ├── ScanScreen.kt, SavedDevicesScreen.kt
                ├── DeviceDetailScreen.kt, DeviceDetailViewModel.kt
                ├── WifiConfigScreen.kt, ServerConfigScreen.kt
                ├── CloudLoginScreen.kt, CloudDashboardScreen.kt
                ├── ToastEffect.kt ← shows a result message as a toast
                └── theme/Theme.kt
```

## Library choices

- **Scanning** uses Android's own `BluetoothLeScanner` with a `ScanFilter` on
  the firmware's service UUID; **connections** use Kable.
- **DataStore Preferences** instead of Room for the saved-device list.
  A single JSON blob is simpler than a database table for a list that
  rarely exceeds 5 entries.
- **Compose** for UI, **Navigation Compose** between screens,
  **Material 3** for theming. No XML layouts.

## Permissions rationale

`AndroidManifest.xml` declares scan permissions split by API level. The
`neverForLocation` flag on `BLUETOOTH_SCAN` (Android 12+) lets us skip
the location grant on modern devices because we identify our target by
name prefix and service UUID, not by physical location. Older devices
(API 30 and below) still need `ACCESS_FINE_LOCATION` because the
platform enforces it for BLE scan.

## Toolchain

| | Version |
|---|---|
| Android Gradle plugin | 9.3.2 (built-in Kotlin, no `kotlin-android` plugin) |
| Gradle | 9.8.0 (wrapper) |
| Kotlin | 2.4.20 |
| compileSdk / targetSdk | 37 (Android 17) |
| minSdk | 26 (Android 8.0) |
| JDK | 17 |

AGP, Gradle and Kotlin are upgraded together: Kotlin 2.4.20 is tested up to
AGP 9.3, and runs on Gradle 9.8 without deprecation warnings. AGP 9.4 also
needs Android Studio Quail 4, so move to it once a Kotlin release that
supports it is out.
The versions live in `gradle/libs.versions.toml` and
`gradle/wrapper/gradle-wrapper.properties`.
