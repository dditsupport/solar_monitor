package com.dangeedums.solar.ble

import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable

/**
 * JSON shape exposed by the firmware on the Device Info characteristic.
 * Keep in sync with build_device_info_json() in firmware/ble_service.cpp.
 */
@Serializable
data class DeviceInfoBle(
    @SerialName("device_id")          val deviceId: String,
    @SerialName("fw")                 val fw: String,
    @SerialName("unsynced_count")     val unsyncedCount: Int = 0,
    @SerialName("current_boot_id")    val currentBootId: Int = 0,
    @SerialName("uptime_sec")         val uptimeSec: Long = 0,
    @SerialName("last_seq")           val lastSeq: Long = 0,
    // True while the device's reading counter has not been lined up with the
    // server (new board, flash erase, factory reset). Forwarded on ingest.
    @SerialName("seq_fresh")          val seqFresh: Boolean,
    @SerialName("expected_row_count") val expectedRowCount: Int = 0,
    // Heap at the moment of this BLE read.
    @SerialName("heap_free")          val heapFree: Long,
    @SerialName("heap_largest")       val heapLargest: Long,
    @SerialName("heap_min")           val heapMin: Long,
    @SerialName("wall_clock_known")   val wallClockKnown: Boolean = false,
    @SerialName("rtc_ok")             val rtcOk: Boolean = false,
    @SerialName("ingest_host")        val ingestHost: String = "",
    @SerialName("ingest_path")        val ingestPath: String = "",
    @SerialName("log_interval_sec")   val logIntervalSec: Int = 900,
)

/**
 * Live Readings characteristic (firmware 1.3.0 and newer). The PZEM values are
 * null until the device has had one good read; [ageSec] says how old they are.
 * Keep in sync with build_live_json() in firmware/ble_service.cpp.
 */
@Serializable
data class LiveReadings(
    /** "ok" | "no_response" | "sensor_fault" | "unknown" */
    @SerialName("pzem")      val pzemStatus: String = "unknown",
    @SerialName("v")         val volts: Double? = null,
    @SerialName("i")         val amps: Double? = null,
    @SerialName("w")         val watts: Double? = null,
    @SerialName("wh")        val wattHours: Double? = null,
    @SerialName("pf")        val powerFactor: Double? = null,
    @SerialName("hz")        val hertz: Double? = null,
    @SerialName("age")       val ageSec: Long? = null,
    /** Coin cell of the RTC; null until measured. */
    @SerialName("coin_v")    val coinCellV: Double? = null,
    /** "ok" | "not_found" | "stopped" | "bad_time" */
    @SerialName("rtc")       val rtcStatus: String = "",
    /** The RTC chip's own time (UTC), 0 if it can't be read. */
    @SerialName("rtc_epoch") val rtcEpoch: Long = 0,
) {
    val pzemOk: Boolean get() = pzemStatus == "ok" && volts != null
}

@Serializable
data class BootRecord(
    @SerialName("boot_id")      val bootId: Int,
    @SerialName("duration_sec") val durationSec: Int,
)

/** Wi-Fi Scan characteristic shape: [{"s":"SSID","r":-65,"e":1}, ...] */
@Serializable
data class WifiScanResult(
    @SerialName("s") val ssid: String,
    @SerialName("r") val rssi: Int,
    @SerialName("e") val encrypted: Int = 0,
) {
    val isEncrypted: Boolean get() = encrypted != 0
}

/**
 * Auth Challenge characteristic shape: {"nonce":"<hex>","authenticated":false}.
 * `nonce` is the random per-connection challenge; `authenticated` flips to true
 * once the firmware has accepted this connection's HMAC response.
 */
@Serializable
data class AuthChallenge(
    val nonce: String = "",
    val authenticated: Boolean = false,
)

/** Wi-Fi Status characteristic shape: {"status":"connected","ssid":"..."} */
@Serializable
data class WifiStatus(
    val status: String,
    val ssid: String? = null,
    val ip: String? = null,
    val detail: String? = null,
    val next: String? = null,
    // The SSID from the single Wi-Fi credential stored in NVS, present
    // regardless of current connection state (unlike `ssid`, which is only
    // set while actually associated).
    @SerialName("saved_ssid") val savedSsid: String? = null,
)

/**
 * Command Result characteristic shape: {"cmd":"reset_pzem","ok":true} or
 * {"cmd":"erase_nvs","ok":false,"error":"confirm_required"}. Reply to a
 * Device Command write — see SolarGatt.resetPzemEnergy() / eraseNvs().
 */
@Serializable
data class CommandResult(
    val cmd: String,
    val ok: Boolean,
    val error: String? = null,
)
