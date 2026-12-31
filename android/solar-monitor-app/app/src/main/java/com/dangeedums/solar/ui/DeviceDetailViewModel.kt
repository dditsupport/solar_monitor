package com.dangeedums.solar.ui

import android.app.Application
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import androidx.lifecycle.viewModelScope
import com.dangeedums.solar.SolarApp
import com.dangeedums.solar.ble.DeviceInfoBle
import com.dangeedums.solar.ble.LiveReadings
import com.dangeedums.solar.ble.SolarGatt
import com.dangeedums.solar.ble.WifiStatus
import com.dangeedums.solar.ble.peripheralForAddress
import com.dangeedums.solar.cloud.CloudClient
import com.dangeedums.solar.cloud.CloudSignIn
import com.dangeedums.solar.cloud.FirmwareResponse
import com.dangeedums.solar.data.DeviceStore
import com.dangeedums.solar.sync.BulkSyncManager
import com.dangeedums.solar.sync.DeviceSyncer
import com.juul.kable.NotConnectedException
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.delay
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.catch
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.launchIn
import kotlinx.coroutines.flow.onEach
import kotlinx.coroutines.launch
import kotlinx.coroutines.withTimeout
import java.time.OffsetDateTime
import java.time.format.DateTimeFormatter
import kotlin.time.Duration.Companion.milliseconds
import kotlin.time.Duration.Companion.seconds

enum class ConnState  { Idle, Connecting, Authenticating, Connected, Disconnected, Failed }
enum class SyncStage  { Idle, Reading, Forwarding, Acking, Done, Failed }
enum class ClaimStage { Idle, Submitting, Done, Failed }

/**
 * Whether "Erase device data" may run. The wipe restarts the firmware's seq
 * counter at 1, and solar_readings keys on (device_id, seq) — so any cloud row
 * that outlives the wipe shadows a new reading, which ingest.php then drops
 * while still acking it, and the firmware deletes its only copy. The device is
 * therefore only erased when this app can clear those rows in the same breath,
 * which takes a live session that owns the device.
 */
enum class EraseGate {
    Unknown,        // device_id not read yet
    Checking,
    Allowed,        // signed in, and this device is ours (or we're admin)
    NotRegistered,  // signed in; device unknown to the cloud, so nothing to clear
    NeedsLogin,
    NotLinked,      // signed in; device is registered but not ours to reset
    Unreachable,
}

/** The two states with no cloud rows at risk: ours to delete, or none exist. */
val EraseGate.permitsErase: Boolean
    get() = this == EraseGate.Allowed || this == EraseGate.NotRegistered

/** Attempts at the post-wipe cloud cleanup before reporting it unfinished. */
private const val CLOUD_CLEAR_ATTEMPTS = 3

data class DeviceDetailUi(
    val connState: ConnState = ConnState.Idle,
    val info: DeviceInfoBle? = null,
    val wifi: WifiStatus? = null,
    val error: String? = null,
    val syncStage: SyncStage = SyncStage.Idle,
    val syncRows: Int = 0,
    /** Progress while a sync runs; the result is a toast. */
    val syncMessage: String = "",
    val claimStage: ClaimStage = ClaimStage.Idle,
    val commandRunning: Boolean = false,
    /** Filled only while the PZEM or RTC section is open. */
    val live: LiveReadings? = null,
    /** The firmware is too old to send live readings. */
    val liveUnsupported: Boolean = false,
    val settingRtc: Boolean = false,
    /** What the website last said about newer firmware; null until asked. */
    val firmware: FirmwareResponse? = null,
    val firmwareBusy: Boolean = false,
    /** An update was started from here: what happens next. */
    val firmwareNote: String? = null,
    /** One-off message for the screen to show as a toast, then clear. */
    val toast: String? = null,
    /** The device was erased but its cloud readings were not: too important,
     *  and too long, for a toast. Stays until it is confirmed. */
    val eraseWarning: String? = null,
    val eraseGate: EraseGate = EraseGate.Unknown,
    val eraseGateMessage: String = "",
)

class DeviceDetailViewModel(
    application: Application,
    private val address: String,
    private val cloud: CloudClient,
    private val signIn: CloudSignIn,
    private val syncer: DeviceSyncer,
    private val bulkSync: BulkSyncManager,
    private val store: DeviceStore,
) : AndroidViewModel(application) {

    private val peripheral = peripheralForAddress(address)
    val gatt = SolarGatt(peripheral)

    private val _ui = MutableStateFlow(DeviceDetailUi())
    val ui: StateFlow<DeviceDetailUi> = _ui.asStateFlow()

    init {
        connect()
    }

    fun toastShown() {
        _ui.value = _ui.value.copy(toast = null)
    }

    fun eraseWarningRead() {
        _ui.value = _ui.value.copy(eraseWarning = null)
    }

    private fun toast(message: String) {
        _ui.value = _ui.value.copy(toast = message)
    }

    fun connect() {
        if (_ui.value.connState == ConnState.Connecting) return
        // A Sync-now-all pass may still be holding the radio (possibly on this
        // very device). Opening a device outranks it.
        bulkSync.cancelForUserAction()
        _ui.value = _ui.value.copy(connState = ConnState.Connecting, error = null, liveUnsupported = false)
        viewModelScope.launch {
            try {
                withTimeout(20.seconds) { gatt.connect() }
                // BLE is closed until we prove we hold the pre-shared key. Every
                // read/write below would otherwise be rejected by the firmware.
                _ui.value = _ui.value.copy(connState = ConnState.Authenticating)
                val authed = withTimeout(15.seconds) { gatt.authenticate() }
                if (!authed) {
                    runCatching { gatt.disconnect() }
                    _ui.value = _ui.value.copy(
                        connState = ConnState.Failed,
                        error = "Authentication failed — the app's pre-shared key doesn't match this device.",
                    )
                    return@launch
                }
                _ui.value = _ui.value.copy(connState = ConnState.Connected)
                readInfoNow()
                // Set wall time from the phone — best-effort, helps the device
                // if its RTC is missing/dead.
                runCatching { gatt.setWallTime(nowIso()) }
                // Keep the Wi-Fi line in Device Info live as the device
                // connects / drops, without a manual refresh.
                gatt.observeWifiStatus()
                    .onEach { _ui.value = _ui.value.copy(wifi = it) }
                    .catch { /* connection ended; ignore */ }
                    .launchIn(viewModelScope)
            } catch (t: Throwable) {
                _ui.value = _ui.value.copy(connState = ConnState.Failed, error = t.message ?: "connect failed")
            }
        }
    }

    fun refreshInfo(announce: Boolean = true) {
        viewModelScope.launch { if (readInfoNow() && announce) toast("Device info updated.") }
    }

    /**
     * Refreshes [DeviceDetailUi.live] every 2 s. The screen runs this only while
     * the PZEM or RTC section is open, and cancels it otherwise.
     */
    suspend fun pollLive() {
        var failures = 0
        try {
            while (true) {
                try {
                    val live = gatt.readLive()
                    failures = 0
                    _ui.value = _ui.value.copy(live = live)
                } catch (_: NoSuchElementException) {
                    _ui.value = _ui.value.copy(liveUnsupported = true)
                    return
                } catch (e: Exception) {
                    currentCoroutineContext().ensureActive()   // the section was closed
                    if (e is NotConnectedException || ++failures >= 3) {
                        _ui.value = _ui.value.copy(connState = ConnState.Disconnected,
                                                   toast = "Connection to the device lost.")
                        viewModelScope.launch { runCatching { gatt.disconnect() } }
                        return
                    }
                }
                delay(2.seconds)
            }
        } finally {
            // Never leave old values to be shown as if they were current.
            _ui.value = _ui.value.copy(live = null)
        }
    }

    /** Sets the device's RTC chip to the phone's time and reads it back to confirm. */
    fun setRtc() {
        if (_ui.value.settingRtc) return
        _ui.value = _ui.value.copy(settingRtc = true)
        viewModelScope.launch {
            val live = runCatching { gatt.setRtcTime(nowIso()); gatt.readLive() }.getOrNull()
            _ui.value = _ui.value.copy(settingRtc = false)
            toast(when {
                live == null -> "Couldn't set the RTC. Try again."
                live.rtcStatus == "ok" &&
                    live.rtcEpoch - System.currentTimeMillis() / 1000 in -3..3 ->
                    "RTC set to phone time."
                else -> "RTC was not set. Its chip or battery may need checking."
            })
        }
    }

    /** Asks the website, over the phone's internet, for newer firmware for this device. */
    fun checkFirmware() = firmwareCall { deviceId ->
        val r = cloud.checkFirmware(deviceId)
        _ui.value = _ui.value.copy(firmware = r.takeIf { it.ok }, firmwareNote = null)
        if (!r.ok) toast(firmwareError(r.error))
    }

    /**
     * Starts the update on the website, then has the device fetch it. The device
     * downloads over its own Wi-Fi, and only while no phone is connected (the
     * memory is needed), so the app lets go of it.
     */
    fun updateFirmware() = firmwareCall { deviceId ->
        val r = cloud.updateFirmware(deviceId)
        if (!r.ok) {
            toast(firmwareError(r.error))
            return@firmwareCall
        }
        val onWifi = _ui.value.wifi?.status.equals("connected", ignoreCase = true)
        val asked = onWifi && runCatching { gatt.syncNow().ok }.getOrDefault(false)
        if (asked) runCatching { gatt.disconnect() }
        _ui.value = _ui.value.copy(
            firmware = r,
            connState = if (asked) ConnState.Disconnected else _ui.value.connState,
            firmwareNote = if (asked)
                "The device is updating over its Wi-Fi and restarts by itself. Give it about " +
                "5 minutes, then connect again."
            else "The device installs it at its next Wi-Fi sync, once this screen is closed.",
        )
    }

    private fun firmwareCall(block: suspend (deviceId: String) -> Unit) {
        val deviceId = _ui.value.info?.deviceId ?: return
        if (_ui.value.firmwareBusy) return
        _ui.value = _ui.value.copy(firmwareBusy = true)
        viewModelScope.launch {
            try {
                when (signIn.ensureSignedIn()) {
                    CloudSignIn.Status.SignedIn    -> block(deviceId)
                    CloudSignIn.Status.NeedsSignIn -> toast("Sign in on the Cloud tab first.")
                    CloudSignIn.Status.Unreachable -> toast("Can't reach the server. Check the internet connection.")
                }
            } catch (_: Exception) {
                currentCoroutineContext().ensureActive()   // the screen was closed
                toast("Can't reach the server. Try again.")
            } finally {
                _ui.value = _ui.value.copy(firmwareBusy = false)
            }
        }
    }

    private fun firmwareError(error: String?): String = when (error) {
        "unknown_device"            -> "The cloud doesn't know this device yet. Sync it first."
        "not_your_device"           -> "This device isn't linked to your account. Use \"Register with cloud\"."
        "admin_only"                -> "Only an admin can start an update."
        "no_update_for_this_device" -> "There is no update for this device any more. Check again."
        else                        -> "The server couldn't check: ${error ?: "unknown error"}"
    }

    /** Suspending device-info read so callers can await it (e.g. after a sync). */
    private suspend fun readInfoNow(): Boolean {
        val read = runCatching { gatt.readDeviceInfo() }
            .onSuccess {
                _ui.value = _ui.value.copy(info = it, error = null)
                persistDeviceId(it.deviceId)
            }
            .onFailure { toast("Couldn't read the device. Try again.") }
        // Best-effort Wi-Fi status so the Device Info card can show
        // connected / disconnected without the user opening Configure Wi-Fi.
        runCatching { gatt.readWifiStatus() }.getOrNull()?.let {
            _ui.value = _ui.value.copy(wifi = it)
        }
        return read.isSuccess
    }

    /**
     * Saves the firmware-derived device_id onto this device's entry in the
     * saved-devices store. Scanning alone often can't fill this in (the BLE
     * advertised name isn't always captured — see BleScanner's MAC-based
     * fallback name), so it stays null for a saved device until the first
     * successful connect. Without it, nothing that matches on device_id
     * (e.g. the cloud friendly_name overlay on the My devices list) can find
     * this device.
     */
    private suspend fun persistDeviceId(deviceId: String) {
        val current = store.devices.first().firstOrNull { it.address == address } ?: return
        if (current.id == deviceId) return
        store.add(current.copy(id = deviceId))
    }

    /**
     * BLE-relay sync for this one device, driven by the shared [DeviceSyncer]
     * so it behaves identically to the all-devices pass.
     */
    fun syncNow() {
        viewModelScope.launch {
            try {
                // Rows are uploaded with the cloud session: check it (renewing
                // it with the saved sign-in) before reading anything off the
                // device, rather than streaming only to fail at the upload.
                _ui.value = _ui.value.copy(
                    syncStage = SyncStage.Reading, syncRows = 0,
                    syncMessage = "Checking cloud sign-in…",
                )
                val notReady = when (signIn.ensureSignedIn()) {
                    CloudSignIn.Status.SignedIn -> null
                    CloudSignIn.Status.NeedsSignIn ->
                        "Sign in on the Cloud tab first. Nothing was read from the device."
                    CloudSignIn.Status.Unreachable ->
                        "Can't reach the server. Nothing was read from the device."
                }
                if (notReady != null) {
                    _ui.value = _ui.value.copy(syncStage = SyncStage.Failed, toast = notReady)
                    return@launch
                }
                _ui.value = _ui.value.copy(syncMessage = "Subscribing to data stream…")
                val result = syncer.syncConnected(gatt) { p ->
                    _ui.value = when (p) {
                        DeviceSyncer.Progress.Reading -> _ui.value.copy(
                            syncStage = SyncStage.Reading,
                            syncMessage = "Subscribing to data stream…",
                        )
                        is DeviceSyncer.Progress.Forwarding -> _ui.value.copy(
                            syncStage = SyncStage.Forwarding,
                            syncRows = p.rows,
                            syncMessage = "Forwarding ${p.rows} row(s)…",
                        )
                        is DeviceSyncer.Progress.Acking -> _ui.value.copy(
                            syncStage = SyncStage.Acking,
                            syncMessage = "Acking seq ${p.seq}…",
                        )
                    }
                }
                when (result) {
                    is DeviceSyncer.Result.Synced -> {
                        // The syncer already waited for the firmware to act on
                        // the ACK, so the refreshed count is the post-truncate one.
                        readInfoNow()
                        _ui.value = _ui.value.copy(
                            syncStage = SyncStage.Done,
                            syncRows = result.rows,
                            toast = "Synced ${result.rows} row(s).",
                        )
                    }
                    DeviceSyncer.Result.NothingPending ->
                        _ui.value = _ui.value.copy(
                            syncStage = SyncStage.Done,
                            toast = "Nothing to sync.",
                        )
                    is DeviceSyncer.Result.Failed ->
                        _ui.value = _ui.value.copy(
                            syncStage = SyncStage.Failed,
                            toast = result.message,
                        )
                }
            } catch (t: Throwable) {
                _ui.value = if (t is NotConnectedException) {
                    _ui.value.copy(syncStage = SyncStage.Failed,
                                   toast = "Connection to the device lost.",
                                   connState = ConnState.Disconnected)
                } else {
                    _ui.value.copy(syncStage = SyncStage.Failed,
                                   toast = t.message ?: "Sync failed. Try again.")
                }
            }
        }
    }

    /**
     * Register/claim this device with the cloud server under the currently-
     * logged-in user. Requires the user to have already signed in on the
     * Cloud tab (otherwise the server returns 401 / no CSRF token). Claiming
     * is self-service reassignment: if the device already belongs to a
     * different user, this hands it to whoever is logged in now.
     */
    fun claimToCloud(friendlyName: String, location: String?, capacityKw: Double?) {
        val deviceId = _ui.value.info?.deviceId
        if (deviceId.isNullOrBlank()) {
            _ui.value = _ui.value.copy(
                claimStage = ClaimStage.Failed,
                toast = "Read device info first.",
            )
            return
        }
        // No CSRF check here — claimDevice() lazy-refreshes the token if the
        // session cookie is still alive. If the session is genuinely dead the
        // server will respond 401 and we surface that as a friendly message
        // in the onSuccess block below.
        _ui.value = _ui.value.copy(claimStage = ClaimStage.Submitting)
        viewModelScope.launch {
            runCatching {
                cloud.claimDevice(
                    deviceId     = deviceId,
                    friendlyName = friendlyName.ifBlank { deviceId },
                    location     = location?.ifBlank { null },
                    capacityKw   = capacityKw,
                )
            }.onSuccess { resp ->
                _ui.value = when {
                    resp.ok -> _ui.value.copy(
                        claimStage = ClaimStage.Done,
                        toast = if (resp.created) "Registered & bound to your account."
                                       else "Updated & bound to your account.",
                    )
                    resp.error == "login_required" || resp.error == "unauthorized" ->
                        _ui.value.copy(
                            claimStage = ClaimStage.Failed,
                            toast = "Sign in on the Cloud tab first, then try again.",
                        )
                    resp.error == "bad_csrf" ->
                        _ui.value.copy(
                            claimStage = ClaimStage.Failed,
                            toast = "Session expired. Sign out and in on the Cloud tab, then retry.",
                        )
                    resp.error == "device_owned_by_other_user" ->
                        _ui.value.copy(
                            claimStage = ClaimStage.Failed,
                            toast = "This device belongs to another account. Ask an admin to move it.",
                        )
                    else -> _ui.value.copy(
                        claimStage = ClaimStage.Failed,
                        toast = "Not registered: ${resp.error ?: "unknown error"}",
                    )
                }
            }.onFailure {
                _ui.value = _ui.value.copy(
                    claimStage = ClaimStage.Failed,
                    toast = "Not registered. Check the internet connection.",
                )
            }
        }
    }

    fun resetClaimState() {
        _ui.value = _ui.value.copy(claimStage = ClaimStage.Idle)
    }

    /**
     * Zeroes the PZEM's cumulative energy counter. The firmware only queues
     * the request here — the actual Modbus reset happens on the device's next
     * sample (within ~1s) so it can't race that same task's own PZEM reads.
     * Today/session totals self-heal once the counter rolls backward.
     */
    fun resetPzemEnergy() {
        _ui.value = _ui.value.copy(commandRunning = true)
        viewModelScope.launch {
            runCatching { gatt.resetPzemEnergy() }
                .onSuccess { r ->
                    _ui.value = _ui.value.copy(
                        commandRunning = false,
                        toast = if (r.ok) "Energy meter reset to 0."
                                else "Reset failed: ${r.error ?: "unknown error"}",
                    )
                    if (r.ok) {
                        delay(1500.milliseconds)
                        readInfoNow()
                    }
                }
                .onFailure {
                    _ui.value = _ui.value.copy(
                        commandRunning = false,
                        toast = "Reset failed. Couldn't reach the device.",
                    )
                }
        }
    }

    /**
     * Factory reset: wipes Wi-Fi credentials, backend host/log-interval
     * overrides, and boot/sync history from the device, then it reboots —
     * the BLE link drops right after. The firmware only queues the request
     * here; the actual flash erase + reboot happen moments later in the
     * device's main loop, not inside the BLE write itself. Device identity
     * (MAC-derived) survives, so the device will show up again under the
     * same name once reconnected, but Wi-Fi will need reconfiguring.
     *
     * Requires a cloud session that owns this device — see [EraseGate]. The
     * gate is re-checked here rather than trusted from the last screen refresh.
     */
    fun eraseNvs() {
        val deviceId = _ui.value.info?.deviceId
        _ui.value = _ui.value.copy(commandRunning = true)
        viewModelScope.launch {
            // Preflight. A session can lapse between opening this screen and
            // confirming the dialog, and the wipe can't be taken back once the
            // firmware has queued it — so check before touching the device,
            // not after.
            val gate = evaluateEraseGate()
            if (!gate.permitsErase) {
                _ui.value = _ui.value.copy(
                    commandRunning = false,
                    // The reason is shown under the button.
                    toast = "Erase cancelled. Nothing was erased.",
                )
                return@launch
            }
            runCatching { gatt.eraseNvs() }
                .onSuccess { r ->
                    if (!r.ok) {
                        _ui.value = _ui.value.copy(
                            commandRunning = false,
                            toast = "Erase failed: ${r.error ?: "unknown error"}",
                        )
                        return@onSuccess
                    }
                    // The device's seq counter restarts at 1 after the wipe, and
                    // the server keys readings on (device_id, seq) — stale rows
                    // would shadow every new reading and get it silently dropped.
                    // Clear them so both sides start from the same clean slate.
                    val cloudProblem = clearCloudData(deviceId)
                    _ui.value = _ui.value.copy(
                        commandRunning = false,
                        toast = "Erased. The device is restarting; set up its Wi-Fi again."
                            .takeIf { cloudProblem == null },
                        eraseWarning = cloudProblem?.let { "The device was erased and is restarting. $it" },
                        connState = ConnState.Disconnected,
                    )
                }
                .onFailure {
                    _ui.value = _ui.value.copy(
                        commandRunning = false,
                        toast = "Erase failed. Couldn't reach the device.",
                    )
                }
        }
    }

    /**
     * Re-evaluates whether the erase may run, and publishes the reason when it
     * may not. devices.php returns exactly the set this account is allowed to
     * reset — every device for an admin, owned devices otherwise — so
     * membership in it mirrors the ownership check inside reset_device_data.php
     * without needing a second contract.
     */
    fun checkEraseGate() {
        viewModelScope.launch { evaluateEraseGate() }
    }

    private suspend fun evaluateEraseGate(): EraseGate {
        val deviceId = _ui.value.info?.deviceId
        if (deviceId.isNullOrBlank()) return applyEraseGate(EraseGate.Unknown)
        _ui.value = _ui.value.copy(eraseGate = EraseGate.Checking, eraseGateMessage = "")
        val gate = runCatching { cloud.devices() }.fold(
            onSuccess = { resp ->
                when {
                    !resp.ok -> EraseGate.NeedsLogin
                    resp.devices.any { it.deviceId == deviceId } -> EraseGate.Allowed
                    // Signed in, but not in our list. Either the cloud has never
                    // heard of this device (no rows, so erasing is harmless) or
                    // it is registered and not ours to reset. device_names.php
                    // needs no session and separates those two.
                    //
                    // "Not ours" covers both an unclaimed device -- ingest.php
                    // auto-registers with owner_user_id NULL, and devices.php
                    // hides those from non-admins -- and one owned by another
                    // account. Neither is distinguishable from here (devices
                    // .php omits both, device_names.php returns only names),
                    // and reset_device_data.php refuses both alike, so they
                    // share one state and one remedy: claim it.
                    isRegisteredInCloud(deviceId) -> EraseGate.NotLinked
                    else -> EraseGate.NotRegistered
                }
            },
            onFailure = { EraseGate.Unreachable },
        )
        return applyEraseGate(gate)
    }

    /** Defaults to true: an unanswerable lookup should block the erase, not wave it through. */
    private suspend fun isRegisteredInCloud(deviceId: String): Boolean =
        runCatching { cloud.deviceNames(listOf(deviceId)) }
            .getOrNull()?.names?.containsKey(deviceId) ?: true

    private fun applyEraseGate(gate: EraseGate): EraseGate {
        _ui.value = _ui.value.copy(eraseGate = gate, eraseGateMessage = eraseGateText(gate))
        return gate
    }

    private fun eraseGateText(gate: EraseGate): String = when (gate) {
        EraseGate.Allowed       -> ""
        EraseGate.Checking      -> "Checking your cloud sign-in…"
        EraseGate.NotRegistered ->
            "This device isn't registered in the cloud, so the erase affects the device only."
        EraseGate.NeedsLogin    ->
            "Sign in on the Cloud tab first. The wipe restarts this device's reading counter, " +
            "so its cloud readings have to be cleared at the same time."
        EraseGate.NotLinked     ->
            "This device isn't linked to your account, so its cloud readings can't be cleared " +
            "from here. Use \"Register with cloud\" to claim it, or ask an admin to " +
            "assign it to you."
        EraseGate.Unreachable   ->
            "Can't reach the server to check your sign-in. Reconnect and try again."
        EraseGate.Unknown       ->
            "The device ID hasn't been read yet — reconnect to this device and try again."
    }

    /**
     * Wipes this device's readings on the server, run straight after the device
     * wipe. The device is already erased by the time this runs, so a failure
     * here is precisely the state the preflight exists to prevent — stale rows
     * shadowing every reading the device posts next. Retried a few times before
     * being reported, and reported loudly when it still doesn't land.
     *
     * @return what went wrong, or null when no old rows are left in the cloud
     */
    private suspend fun clearCloudData(deviceId: String?): String? {
        if (deviceId.isNullOrBlank()) {
            return "Cloud readings were left alone (device ID unknown — open the device and retry)."
        }
        var last = ""
        repeat(CLOUD_CLEAR_ATTEMPTS) { attempt ->
            val outcome = attemptCloudClear(deviceId)
            if (outcome.settled) return outcome.problem
            last = outcome.problem.orEmpty()
            if (attempt < CLOUD_CLEAR_ATTEMPTS - 1) {
                delay(1500.milliseconds * (attempt + 1))
            }
        }
        return "$last Re-run Erase once the server is reachable — until those rows are gone, " +
               "readings this device posts will be dropped."
    }

    /** [settled] marks an outcome no retry can improve on: done, or refused for good. */
    private data class CloudClearOutcome(val problem: String?, val settled: Boolean)

    private suspend fun attemptCloudClear(deviceId: String): CloudClearOutcome =
        runCatching { cloud.resetDeviceData(deviceId) }.fold(
            onSuccess = { r ->
                when {
                    r.ok -> CloudClearOutcome(null, true)
                    r.error == "login_required" || r.error == "unauthorized" -> CloudClearOutcome(
                        "Cloud readings were NOT cleared — your session expired mid-erase. " +
                        "Sign in on the Cloud tab, then use Erase again.", true)
                    r.error == "not_your_device" -> CloudClearOutcome(
                        "Cloud readings were NOT cleared — this device belongs to another account.", true)
                    r.error == "unknown_device" -> CloudClearOutcome(null, true)   // never uploaded: nothing to clear
                    else -> CloudClearOutcome(
                        "Cloud readings were NOT cleared: ${r.error ?: "unknown error"}.", false)
                }
            },
            onFailure = { CloudClearOutcome(
                "Cloud readings were NOT cleared: ${it.message ?: "network error"}.", false) },
        )

    private fun nowIso(): String =
        OffsetDateTime.now().format(DateTimeFormatter.ISO_OFFSET_DATE_TIME)

    override fun onCleared() {
        // viewModelScope is already cancelled here, so a suspending disconnect
        // launched in it would never run. close() is synchronous and tears the
        // connection down along with the peripheral.
        gatt.close()
    }

    companion object {
        fun factory(application: Application, address: String) = viewModelFactory {
            initializer {
                val app = application as SolarApp
                DeviceDetailViewModel(
                    application, address,
                    app.cloudClient, app.cloudSignIn, app.deviceSyncer, app.bulkSync, app.deviceStore,
                )
            }
        }
    }
}
