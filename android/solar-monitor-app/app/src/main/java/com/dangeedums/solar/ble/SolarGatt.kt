package com.dangeedums.solar.ble

import com.juul.kable.AndroidPeripheral
import com.juul.kable.Peripheral
import com.juul.kable.WriteType
import com.juul.kable.characteristicOf
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.map
import kotlinx.serialization.builtins.ListSerializer
import kotlinx.serialization.json.Json
import java.util.UUID
import kotlin.time.Duration.Companion.milliseconds
import kotlin.uuid.toKotlinUuid

private fun solarChar(uuid: UUID) = characteristicOf(BleUuids.SERVICE.toKotlinUuid(), uuid.toKotlinUuid())

private val DEVICE_INFO_CHAR    = solarChar(BleUuids.DEVICE_INFO)
private val SET_WALL_TIME_CHAR  = solarChar(BleUuids.SET_WALL_TIME)
private val BOOT_HISTORY_CHAR   = solarChar(BleUuids.BOOT_HISTORY)
private val DATA_STREAM_CHAR    = solarChar(BleUuids.DATA_STREAM)
private val SYNC_ACK_CHAR       = solarChar(BleUuids.SYNC_ACK)
private val WIFI_CONFIG_CHAR    = solarChar(BleUuids.WIFI_CONFIG)
private val WIFI_STATUS_CHAR    = solarChar(BleUuids.WIFI_STATUS)
private val WIFI_SCAN_CHAR      = solarChar(BleUuids.WIFI_SCAN)
private val SERVER_CONFIG_CHAR  = solarChar(BleUuids.SERVER_CONFIG)
private val AUTH_CHALLENGE_CHAR = solarChar(BleUuids.AUTH_CHALLENGE)
private val AUTH_RESPONSE_CHAR  = solarChar(BleUuids.AUTH_RESPONSE)
private val DEVICE_COMMAND_CHAR = solarChar(BleUuids.DEVICE_COMMAND)
private val LIVE_CHAR           = solarChar(BleUuids.LIVE_READINGS)
private val COMMAND_RESULT_CHAR = solarChar(BleUuids.COMMAND_RESULT)

/**
 * Higher-level operations on a Solar Monitor peripheral. Caller is
 * responsible for calling [connect] before any other method, [disconnect] to
 * drop the link (it can be connected again later), and [close] once the
 * peripheral is no longer needed at all.
 */
class SolarGatt(
    private val peripheral: Peripheral,
    private val json: Json = Json { ignoreUnknownKeys = true },
) {
    suspend fun connect() {
        peripheral.connect()
        // Request a larger MTU so the data-stream chunks fit. Negotiated value
        // ends up being min(requested, server-supported). 247 matches what the
        // firmware sets via NimBLEDevice::setMTU.
        (peripheral as? AndroidPeripheral)?.requestMtu(247)
    }

    suspend fun disconnect() = peripheral.disconnect()

    /**
     * Releases the peripheral for good: cancels its scope, which also tears
     * down any live connection. Not suspending, so it is safe from
     * ViewModel.onCleared() and finally blocks. Unusable afterwards.
     */
    fun close() = peripheral.close()

    /** Current Auth Challenge: the firmware's per-connection nonce + auth flag. */
    suspend fun readAuthChallenge(): AuthChallenge {
        val text = peripheral.read(AUTH_CHALLENGE_CHAR).decodeToString()
        return json.decodeFromString(AuthChallenge.serializer(), text)
    }

    /**
     * Prove possession of the pre-shared key so the firmware opens the
     * sensitive characteristics. Reads the current nonce, writes
     * HMAC_SHA256(key, nonce), then confirms the firmware flipped
     * `authenticated` to true. Returns true on success.
     *
     * Must be called after [connect] and before any other operation — until it
     * succeeds every other read returns {"error":"unauthorized"} and every
     * write is silently dropped by the firmware.
     */
    suspend fun authenticate(key: String = BleAuth.PRESHARED_KEY): Boolean {
        val challenge = readAuthChallenge()
        if (challenge.authenticated) return true
        if (challenge.nonce.isBlank()) return false

        val response = BleAuth.response(challenge.nonce, key)
        peripheral.write(AUTH_RESPONSE_CHAR, response.toByteArray(), WriteType.WithResponse)

        // The firmware sets authenticated=true (or rotates the nonce on
        // failure) synchronously in its write callback; re-read to confirm.
        // Retry a couple of times to absorb any propagation delay.
        repeat(5) {
            val c = runCatching { readAuthChallenge() }.getOrNull()
            if (c?.authenticated == true) return true
            delay(150.milliseconds)
        }
        return false
    }

    suspend fun readDeviceInfo(): DeviceInfoBle {
        val bytes = peripheral.read(DEVICE_INFO_CHAR)
        return json.decodeFromString(DeviceInfoBle.serializer(), bytes.decodeToString())
    }

    suspend fun readBootHistory(): List<BootRecord> {
        val bytes = peripheral.read(BOOT_HISTORY_CHAR)
        val text = bytes.decodeToString()
        if (text.isBlank() || text == "[]") return emptyList()
        return json.decodeFromString(ListSerializer(BootRecord.serializer()), text)
    }

    /** ISO 8601 string, e.g. "2026-06-20T17:24:32+05:30". */
    suspend fun setWallTime(iso8601: String) {
        peripheral.write(SET_WALL_TIME_CHAR, iso8601.toByteArray(), WriteType.WithResponse)
    }

    /** Also sets the RTC chip, even if it is already running. */
    suspend fun setRtcTime(iso8601: String) = setWallTime("rtc:$iso8601")

    /** Throws [NoSuchElementException] on firmware older than 1.3.0. */
    suspend fun readLive(): LiveReadings =
        json.decodeFromString(LiveReadings.serializer(), peripheral.read(LIVE_CHAR).decodeToString())

    /** {"ssid":"...","password":"..."} or {"action":"scan"} */
    suspend fun writeWifiConfig(payload: String) {
        peripheral.write(WIFI_CONFIG_CHAR, payload.toByteArray(), WriteType.WithResponse)
    }

    /** {"host":"http://solar.aromen.biz"} */
    suspend fun writeServerConfig(payload: String) {
        peripheral.write(SERVER_CONFIG_CHAR, payload.toByteArray(), WriteType.WithResponse)
    }

    /** Highest seq the server has acknowledged. The device deletes its rows up to it. */
    suspend fun writeSyncAck(seq: Long) {
        peripheral.write(SYNC_ACK_CHAR, seq.toString().toByteArray(), WriteType.WithResponse)
    }

    /** Last-known Wi-Fi status. Returns null if char is empty / unparseable. */
    suspend fun readWifiStatus(): WifiStatus? = runCatching {
        val text = peripheral.read(WIFI_STATUS_CHAR).decodeToString()
        if (text.isBlank()) null
        else json.decodeFromString(WifiStatus.serializer(), text)
    }.getOrNull()

    /** Live Wi-Fi status pushes from the device. */
    fun observeWifiStatus(): Flow<WifiStatus> = peripheral.observe(WIFI_STATUS_CHAR).map {
        json.decodeFromString(WifiStatus.serializer(), it.decodeToString())
    }

    /** Live Wi-Fi scan results — emits whenever the firmware completes a scan. */
    fun observeWifiScan(): Flow<List<WifiScanResult>> = peripheral.observe(WIFI_SCAN_CHAR).map { bytes ->
        val text = bytes.decodeToString()
        if (text.isBlank() || text == "[]") emptyList()
        else json.decodeFromString(
            ListSerializer(WifiScanResult.serializer()),
            text,
        )
    }

    suspend fun readWifiScan(): List<WifiScanResult> {
        val text = peripheral.read(WIFI_SCAN_CHAR).decodeToString()
        return if (text.isBlank() || text == "[]") emptyList()
        else json.decodeFromString(
            ListSerializer(WifiScanResult.serializer()),
            text,
        )
    }

    /**
     * Subscribes to the Data Stream characteristic and emits each chunk as
     * a string. Terminator chunk "END\n" is included so the caller can
     * detect end-of-stream and stop accumulating.
     */
    fun observeDataStream(): Flow<String> =
        peripheral.observe(DATA_STREAM_CHAR).map { it.decodeToString() }

    /**
     * Requests zeroing the PZEM's cumulative energy counter. `ok:true` means
     * the firmware queued the request — the actual Modbus reset happens on
     * its next sample (within ~1s), not before this call returns. Today/
     * session totals on the device self-heal once the counter rolls back.
     */
    suspend fun resetPzemEnergy(): CommandResult = sendDeviceCommand("""{"cmd":"reset_pzem"}""")

    /**
     * Tells the device the highest reading number (seq) the server holds for
     * it, after the server refused a relay with seq_base_required. The
     * firmware renumbers its buffered rows above it on its next tick (~1 s).
     */
    suspend fun setSeqBase(base: Long): CommandResult =
        sendDeviceCommand("""{"cmd":"seq_base","base":$base}""")

    /** Makes the device contact the server over its Wi-Fi now. Firmware 1.4.0 and newer. */
    suspend fun syncNow(): CommandResult = sendDeviceCommand("""{"cmd":"sync_now"}""")

    /**
     * Requests a factory reset: wipes Wi-Fi credentials, ingest host/log-
     * interval overrides, and boot/sync history from the device's NVS, then
     * it reboots. `ok:true` means the firmware queued the request — the
     * actual wipe + reboot happen moments later in its main loop, not before
     * this call returns. Device identity (derived from its MAC) is
     * unaffected. The BLE link drops once the device actually reboots.
     */
    suspend fun eraseNvs(): CommandResult =
        sendDeviceCommand("""{"cmd":"erase_nvs","confirm":true}""")

    // Firmware executes the write's onWrite() callback — including setting
    // the Command Result value — synchronously before it sends back the ATT
    // write response, so by the time this WithResponse write suspend returns,
    // a plain read already sees the fresh result (same read-after-write
    // pattern used for Wi-Fi config elsewhere in this class).
    private suspend fun sendDeviceCommand(cmdJson: String): CommandResult {
        peripheral.write(DEVICE_COMMAND_CHAR, cmdJson.toByteArray(), WriteType.WithResponse)
        val text = peripheral.read(COMMAND_RESULT_CHAR).decodeToString()
        return json.decodeFromString(CommandResult.serializer(), text)
    }
}

/**
 * Build a Peripheral from a MAC address. Kable owns its coroutine scope;
 * connect()/disconnect() drive the link and close() disposes of it.
 */
fun peripheralForAddress(address: String): Peripheral = Peripheral(address)
