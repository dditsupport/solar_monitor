package com.dangeedums.solar.ui

import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material.icons.filled.CloudUpload
import androidx.compose.material.icons.filled.Delete
import androidx.compose.material.icons.filled.KeyboardArrowDown
import androidx.compose.material.icons.filled.KeyboardArrowUp
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material.icons.filled.SystemUpdate
import androidx.compose.material.icons.filled.Sync
import androidx.compose.material.icons.filled.Wifi
import androidx.compose.material.icons.rounded.Memory
import androidx.compose.material.icons.rounded.MoreHoriz
import androidx.compose.material.icons.rounded.Schedule
import androidx.compose.material.icons.rounded.Speed
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.compose.LocalLifecycleOwner
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.repeatOnLifecycle
import com.dangeedums.solar.ble.DeviceInfoBle
import com.dangeedums.solar.ble.LiveReadings
import com.dangeedums.solar.ble.WifiStatus
import com.dangeedums.solar.cloud.FirmwareResponse
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter

@Composable
fun DeviceDetailScreen(
    deviceName: String,
    vm: DeviceDetailViewModel,
    onBack: () -> Unit,
    onConfigureWifi: () -> Unit,
    onConfigureServer: () -> Unit,
) {
    val ui by vm.ui.collectAsStateWithLifecycle()
    ToastEffect(ui.toast, vm::toastShown)
    var open by rememberSaveable { mutableStateOf(emptyList<String>()) }

    // Read live values only while they can be seen: section open, app in front.
    // Not during a sync or a command, which need the connection to themselves.
    val poll = ui.connState == ConnState.Connected && !ui.liveUnsupported &&
        !ui.syncing && !ui.commandRunning && (PZEM in open || RTC in open)
    val lifecycle = LocalLifecycleOwner.current.lifecycle
    LaunchedEffect(poll, lifecycle) {
        if (poll) lifecycle.repeatOnLifecycle(Lifecycle.State.STARTED) { vm.pollLive() }
    }

    var showClaim by remember { mutableStateOf(false) }
    var showResetPzemConfirm by remember { mutableStateOf(false) }
    var showEraseConfirm by remember { mutableStateOf(false) }

    // The erase is only offered once we know the cloud rows can go with it, so
    // re-check as soon as the device_id is known (and again on every reconnect).
    LaunchedEffect(ui.info?.deviceId) {
        if (!ui.info?.deviceId.isNullOrBlank()) vm.checkEraseGate()
    }

    if (showResetPzemConfirm) {
        AlertDialog(
            onDismissRequest = { showResetPzemConfirm = false },
            title = { Text("Reset energy meter?") },
            text = { Text("Zeroes the PZEM's cumulative energy counter (lifetime kWh). " +
                          "This can't be undone. Today's and this session's totals on the " +
                          "device recover automatically.") },
            confirmButton = {
                Button(onClick = { showResetPzemConfirm = false; vm.resetPzemEnergy() }) {
                    Text("Reset")
                }
            },
            dismissButton = {
                TextButton(onClick = { showResetPzemConfirm = false }) { Text("Cancel") }
            },
        )
    }

    if (showEraseConfirm) {
        AlertDialog(
            onDismissRequest = { showEraseConfirm = false },
            title = { Text("Erase device data?") },
            text = { Text("Wipes saved Wi-Fi credentials, backend host/log-interval " +
                          "overrides, and boot/sync history from this device, then it " +
                          "reboots. Deletes this device's stored readings from the cloud " +
                          "in the same run — the two have to happen together, or the " +
                          "device's next readings are dropped as duplicates. This can't be " +
                          "undone, and you'll need to reconnect and reconfigure Wi-Fi " +
                          "afterward.") },
            confirmButton = {
                Button(
                    onClick = { showEraseConfirm = false; vm.eraseNvs() },
                    colors = ButtonDefaults.buttonColors(
                        containerColor = MaterialTheme.colorScheme.error,
                    ),
                ) { Text("Erase") }
            },
            dismissButton = {
                TextButton(onClick = { showEraseConfirm = false }) { Text("Cancel") }
            },
        )
    }

    if (showClaim && ui.info != null) {
        ClaimDeviceDialog(
            defaultName = ui.info!!.deviceId,
            onDismiss = { showClaim = false; vm.resetClaimState() },
            onConfirm = { name, loc, kw ->
                vm.claimToCloud(name, loc, kw)
            },
            stage = ui.claimStage,
        )
    }

    ui.eraseWarning?.let {
        AlertDialog(
            onDismissRequest = {},   // only the button: this must be read
            title = { Text("Cloud readings not cleared") },
            text = { Text(it) },
            confirmButton = { Button(onClick = vm::eraseWarningRead) { Text("OK") } },
        )
    }

    DeviceDetailContent(
        deviceName = deviceName,
        ui = ui,
        open = open,
        onToggle = { open = if (it in open) open - it else open + it },
        onBack = onBack,
        onConnect = vm::connect,
        onRefresh = { vm.refreshInfo() },
        onSync = vm::syncNow,
        onConfigureWifi = onConfigureWifi,
        onSetRtc = vm::setRtc,
        onCheckFirmware = vm::checkFirmware,
        onUpdateFirmware = vm::updateFirmware,
        onConfigureServer = onConfigureServer,
        onClaim = { showClaim = true },
        onResetPzem = { showResetPzemConfirm = true },
        onEraseNvs = { showEraseConfirm = true },
        onRecheckEraseGate = vm::checkEraseGate,
    )
}

// Names of the collapsible sections, also their titles.
internal const val DEVICE = "Device"
internal const val PZEM = "PZEM"
internal const val RTC = "RTC"
internal const val MORE = "More actions"

private val DeviceDetailUi.syncing: Boolean
    get() = syncStage == SyncStage.Reading || syncStage == SyncStage.Forwarding ||
        syncStage == SyncStage.Acking

/** The screen without its view model. [open] holds the sections that are expanded. */
@Composable
internal fun DeviceDetailContent(
    deviceName: String,
    ui: DeviceDetailUi,
    open: List<String>,
    onToggle: (String) -> Unit,
    onBack: () -> Unit,
    onConnect: () -> Unit,
    onRefresh: () -> Unit,
    onSync: () -> Unit,
    onConfigureWifi: () -> Unit,
    onSetRtc: () -> Unit,
    onCheckFirmware: () -> Unit,
    onUpdateFirmware: () -> Unit,
    onConfigureServer: () -> Unit,
    onClaim: () -> Unit,
    onResetPzem: () -> Unit,
    onEraseNvs: () -> Unit,
    onRecheckEraseGate: () -> Unit,
) {
    Column(
        modifier = Modifier.fillMaxSize().padding(16.dp).verticalScroll(rememberScrollState()),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            IconButton(onClick = onBack) {
                Icon(Icons.AutoMirrored.Filled.ArrowBack, contentDescription = "Back")
            }
            Column(modifier = Modifier.weight(1f)) {
                Text(deviceName, style = MaterialTheme.typography.titleLarge)
                Text(connStateLabel(ui.connState),
                     style = MaterialTheme.typography.bodySmall,
                     color = MaterialTheme.colorScheme.onSurfaceVariant)
            }
            if (ui.connState == ConnState.Connecting ||
                ui.connState == ConnState.Authenticating) {
                CircularProgressIndicator(modifier = Modifier.size(20.dp))
            }
        }

        // Why there is no connection; stays on screen, unlike the toasts.
        ui.error?.let { Text(it, color = MaterialTheme.colorScheme.error) }

        if (ui.connState == ConnState.Failed || ui.connState == ConnState.Disconnected) {
            Button(onClick = onConnect) { Text("Retry connect") }
        }

        val info = ui.info ?: return@Column
        ActionsCard(info.unsyncedCount, ui.syncing, onRefresh, onSync, onConfigureWifi)
        if (ui.syncing) SyncProgressCard(ui)

        InfoCard(info, ui.wifi, DEVICE in open, firmware = {
            FirmwareUpdate(ui.firmware, ui.firmwareNote, ui.firmwareBusy, onCheckFirmware, onUpdateFirmware)
        }) { onToggle(DEVICE) }

        // Why there are no live values to show, if there aren't any.
        val noLive = when {
            ui.connState != ConnState.Connected -> "Not connected."
            ui.liveUnsupported -> "Needs newer firmware: 1.3.0 or later. If the device was just " +
                "updated, turn the phone's Bluetooth off and on."
            ui.syncing || ui.commandRunning -> "Paused while the device is busy."
            else -> "Reading…"
        }
        PzemCard(ui.live, noLive, PZEM in open) { onToggle(PZEM) }
        RtcCard(ui.live, noLive, ui.settingRtc, onSetRtc, RTC in open) { onToggle(RTC) }

        MoreActionsCard(
            running = ui.commandRunning,
            eraseGate = ui.eraseGate,
            eraseGateMessage = ui.eraseGateMessage,
            onConfigureServer = onConfigureServer,
            onClaim = onClaim,
            onResetPzem = onResetPzem,
            onEraseNvs = onEraseNvs,
            onRecheckEraseGate = onRecheckEraseGate,
            expanded = MORE in open,
        ) { onToggle(MORE) }
    }
}

/** A card that shows only its title until tapped. */
@Composable
private fun ExpandableCard(
    title: String,
    icon: ImageVector,
    expanded: Boolean,
    onToggle: () -> Unit,
    content: @Composable ColumnScope.() -> Unit,
) {
    Card(elevation = CardDefaults.cardElevation(defaultElevation = 1.dp)) {
        Row(
            modifier = Modifier.fillMaxWidth()
                .clickable(onClickLabel = if (expanded) "Collapse" else "Expand", onClick = onToggle)
                .padding(16.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Icon(icon, contentDescription = null, tint = MaterialTheme.colorScheme.primary)
            Text(title, style = MaterialTheme.typography.titleMedium,
                 modifier = Modifier.weight(1f).padding(start = 12.dp))
            Icon(if (expanded) Icons.Default.KeyboardArrowUp else Icons.Default.KeyboardArrowDown,
                 contentDescription = null)
        }
        if (expanded) {
            Column(Modifier.fillMaxWidth().padding(start = 16.dp, end = 16.dp, bottom = 16.dp),
                   content = content)
        }
    }
}

@Composable
private fun PzemCard(live: LiveReadings?, noLive: String, expanded: Boolean, onToggle: () -> Unit) {
    ExpandableCard(PZEM, Icons.Rounded.Speed, expanded, onToggle) {
        val muted = MaterialTheme.colorScheme.onSurfaceVariant
        val age = live?.ageSec
        when {
            live == null -> Text(noLive, color = muted)
            !live.pzemOk -> {
                Text(when (live.pzemStatus) {
                    "sensor_fault" -> "The PZEM sends values that can't be right. Check its wiring."
                    "unknown"      -> "The device is busy. Trying again…"
                    else           -> "The PZEM is not answering. Check its wiring and mains supply."
                }, color = MaterialTheme.colorScheme.error)
                Text(if (age != null) "Last good reading: ${ageText(age)}." else "No good reading since the device started.",
                     style = MaterialTheme.typography.bodySmall, color = muted)
            }
            else -> {
                Field("Voltage",      "%.1f V".format(live.volts))
                Field("Current",      "%.3f A".format(live.amps ?: 0.0))
                Field("Power",        "%.1f W".format(live.watts ?: 0.0))
                Field("Energy",       "%.3f kWh".format((live.wattHours ?: 0.0) / 1000))
                Field("Power factor", "%.2f".format(live.powerFactor ?: 0.0))
                Field("Frequency",    "%.1f Hz".format(live.hertz ?: 0.0))
                Field("Measured",     ageText(age ?: 0))
            }
        }
    }
}

private fun ageText(sec: Long): String = when {
    sec < 2    -> "just now"
    sec < 120  -> "$sec s ago"
    sec < 7200 -> "${sec / 60} min ago"
    else       -> "${sec / 3600} h ago"
}

private val RTC_TIME: DateTimeFormatter = DateTimeFormatter.ofPattern("dd MMM yyyy, HH:mm:ss")

@Composable
private fun RtcCard(
    live: LiveReadings?,
    noLive: String,
    setting: Boolean,
    onSetTime: () -> Unit,
    expanded: Boolean,
    onToggle: () -> Unit,
) {
    ExpandableCard(RTC, Icons.Rounded.Schedule, expanded, onToggle) {
        if (live == null) {
            Text(noLive, color = MaterialTheme.colorScheme.onSurfaceVariant)
            return@ExpandableCard
        }
        Field("Status", when (live.rtcStatus) {
            "ok"        -> "OK"
            "not_found" -> "Not found. Check its wiring."
            "stopped"   -> "Stopped. Set the time; if it stops again, change the coin cell."
            "bad_time"  -> "Wrong time"
            else        -> live.rtcStatus
        }, if (live.rtcStatus == "ok") Color.Unspecified else MaterialTheme.colorScheme.error)
        Field("Time", if (live.rtcEpoch > 0)
            RTC_TIME.withZone(ZoneId.systemDefault()).format(Instant.ofEpochSecond(live.rtcEpoch))
            else "—")
        Field("Coin cell", live.coinCellV?.let { "%.2f V".format(it) } ?: "Not measured yet")
        Spacer(Modifier.height(8.dp))
        OutlinedButton(onClick = onSetTime, enabled = !setting, modifier = Modifier.fillMaxWidth()) {
            Text("Set to phone time")
        }
    }
}

@Composable
private fun MoreActionsCard(
    running: Boolean,
    eraseGate: EraseGate,
    eraseGateMessage: String,
    onConfigureServer: () -> Unit,
    onClaim: () -> Unit,
    onResetPzem: () -> Unit,
    onEraseNvs: () -> Unit,
    onRecheckEraseGate: () -> Unit,
    expanded: Boolean,
    onToggle: () -> Unit,
) {
    val eraseAllowed = eraseGate.permitsErase
    ExpandableCard(MORE, Icons.Rounded.MoreHoriz, expanded, onToggle) {
        Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
            OutlinedButton(onClick = onConfigureServer, modifier = Modifier.fillMaxWidth()) {
                Text("Configure backend host")
            }
            OutlinedButton(onClick = onClaim, modifier = Modifier.fillMaxWidth()) {
                Icon(Icons.Default.CloudUpload, contentDescription = null)
                Spacer(Modifier.size(8.dp))
                Text("Register with cloud")
            }
            OutlinedButton(
                onClick = onResetPzem,
                enabled = !running,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text("Reset energy meter to 0")
            }
            OutlinedButton(
                onClick = onEraseNvs,
                enabled = !running && eraseAllowed,
                colors = ButtonDefaults.outlinedButtonColors(
                    contentColor = MaterialTheme.colorScheme.error,
                ),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Icon(Icons.Default.Delete, contentDescription = null)
                Spacer(Modifier.size(8.dp))
                Text("Erase device data (factory reset)")
            }
            // Why the button is unavailable, and a way to re-check after the
            // user signs in on the Cloud tab without leaving this screen.
            if (!eraseAllowed && eraseGateMessage.isNotBlank()) {
                Text(
                    eraseGateMessage,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                if (eraseGate != EraseGate.Checking) {
                    TextButton(onClick = onRecheckEraseGate, enabled = !running) {
                        Text("Check again")
                    }
                }
            }
            if (running) {
                LinearProgressIndicator(modifier = Modifier.fillMaxWidth())
            }
        }
    }
}

@Composable
private fun InfoCard(
    info: DeviceInfoBle,
    wifi: WifiStatus?,
    expanded: Boolean,
    firmware: @Composable () -> Unit,
    onToggle: () -> Unit,
) {
    ExpandableCard(DEVICE, Icons.Rounded.Memory, expanded, onToggle) {
        Field("Device ID", info.deviceId)
        Field("Firmware",  info.fw)
        WifiField(wifi)
        Field("Boot ID",   "${info.currentBootId}  (uptime ${info.uptimeSec}s)")
        Field("Last seq",  info.lastSeq.toString())
        Field("Unsynced",  info.unsyncedCount.toString())
        Field("RTC",       if (info.rtcOk) "ok" else "missing / lost power")
        Field("Wall clock",if (info.wallClockKnown) "known" else "unknown")
        Field("Log interval", "${info.logIntervalSec}s")
        if (info.ingestHost.isNotBlank()) {
            Field("Backend", "${info.ingestHost}${info.ingestPath}")
        }
        firmware()
    }
}

/** Newer firmware: asked for on the website, installed by the device itself. */
@Composable
private fun FirmwareUpdate(
    status: FirmwareResponse?,
    note: String?,
    busy: Boolean,
    onCheck: () -> Unit,
    onUpdate: () -> Unit,
) {
    Spacer(Modifier.height(8.dp))
    val version = status?.startable
    val text = note ?: status?.fw?.let {
        if (it.state == "available" && !status.canUpdate) "${it.text} Ask an admin to install it." else it.text
    }
    if (text != null) Text(text, modifier = Modifier.padding(bottom = 8.dp))
    if (version != null) {
        Button(onClick = onUpdate, enabled = !busy, modifier = Modifier.fillMaxWidth()) {
            Icon(Icons.Default.SystemUpdate, contentDescription = null)
            Spacer(Modifier.size(8.dp))
            Text("Update to $version")
        }
    }
    OutlinedButton(onClick = onCheck, enabled = !busy, modifier = Modifier.fillMaxWidth()) {
        Text(if (busy) "Checking…" else "Check for new firmware")
    }
}

@Composable
private fun WifiField(wifi: WifiStatus?) {
    val connected = wifi?.status.equals("connected", ignoreCase = true)
    val value = when {
        wifi == null -> "—"
        connected    -> buildString {
            append("Connected")
            wifi.ssid?.takeIf { it.isNotBlank() }?.let { append(" · ").append(it) }
            wifi.ip?.takeIf { it.isNotBlank() }?.let { append(" · ").append(it) }
        }
        else -> wifi.status.replaceFirstChar { it.uppercase() } +
            (wifi.detail?.takeIf { it.isNotBlank() }?.let { " · $it" } ?: "")
    }
    Row(modifier = Modifier.fillMaxWidth().padding(vertical = 2.dp)) {
        Text("Wi-Fi", modifier = Modifier.weight(0.4f),
             color = MaterialTheme.colorScheme.onSurfaceVariant)
        Text(
            value,
            fontWeight = FontWeight.Medium,
            modifier = Modifier.weight(0.6f),
            color = when {
                wifi == null -> MaterialTheme.colorScheme.onSurface
                connected    -> MaterialTheme.colorScheme.primary
                else         -> MaterialTheme.colorScheme.error
            },
        )
    }
}

@Composable
private fun ActionsCard(
    unsyncedCount: Int,
    syncing: Boolean,
    onRefresh: () -> Unit,
    onSync: () -> Unit,
    onConfigureWifi: () -> Unit,
) {
    Card(elevation = CardDefaults.cardElevation(defaultElevation = 1.dp)) {
        Column(modifier = Modifier.fillMaxWidth().padding(16.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
            Button(onClick = onRefresh, modifier = Modifier.fillMaxWidth()) {
                Icon(Icons.Default.Refresh, contentDescription = null)
                Spacer(Modifier.size(8.dp))
                Text("Refresh device info")
            }
            Button(
                onClick = onSync,
                enabled = !syncing,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Icon(Icons.Default.Sync, contentDescription = null)
                Spacer(Modifier.size(8.dp))
                Text(if (unsyncedCount > 0) "Sync $unsyncedCount row(s) now" else "Sync now")
            }
            OutlinedButton(onClick = onConfigureWifi, modifier = Modifier.fillMaxWidth()) {
                Icon(Icons.Default.Wifi, contentDescription = null)
                Spacer(Modifier.size(8.dp))
                Text("Configure Wi-Fi")
            }
        }
    }
}

@Composable
private fun ClaimDeviceDialog(
    defaultName: String,
    onDismiss: () -> Unit,
    onConfirm: (name: String, location: String?, capacityKw: Double?) -> Unit,
    stage: ClaimStage,
) {
    var name        by remember { mutableStateOf(defaultName) }
    var location    by remember { mutableStateOf("") }
    var capacityStr by remember { mutableStateOf("") }

    val submitting = stage == ClaimStage.Submitting

    // The effect outlives recompositions; always call the latest callback.
    val currentOnDismiss by rememberUpdatedState(onDismiss)
    LaunchedEffect(stage) {
        // The result is a toast; after a failure the form stays for another try.
        if (stage == ClaimStage.Done) currentOnDismiss()
    }

    AlertDialog(
        onDismissRequest = { if (!submitting) onDismiss() },
        title = { Text("Register device with cloud") },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                Text("Device ID: $defaultName",
                     style = MaterialTheme.typography.bodySmall,
                     color = MaterialTheme.colorScheme.onSurfaceVariant)
                OutlinedTextField(
                    value = name, onValueChange = { name = it },
                    label = { Text("Friendly name") },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
                OutlinedTextField(
                    value = location, onValueChange = { location = it },
                    label = { Text("Location (optional)") },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
                OutlinedTextField(
                    value = capacityStr, onValueChange = { capacityStr = it },
                    // capacity_kw is repurposed as the replaced meter's reading
                    // at install; the dashboard totals continue from it.
                    label = { Text("Old meter reading in kWh (optional)") },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
            }
        },
        confirmButton = {
            Button(
                enabled = !submitting && name.isNotBlank(),
                onClick = {
                    onConfirm(
                        name.trim(),
                        location.trim().ifBlank { null },
                        capacityStr.trim().toDoubleOrNull(),
                    )
                },
            ) {
                if (submitting) CircularProgressIndicator(modifier = Modifier.size(16.dp))
                else            Text("Register")
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss, enabled = !submitting) { Text("Cancel") }
        },
    )
}

@Composable
private fun SyncProgressCard(ui: DeviceDetailUi) {
    Card(elevation = CardDefaults.cardElevation(defaultElevation = 1.dp)) {
        Column(modifier = Modifier.fillMaxWidth().padding(16.dp)) {
            Text(syncStageLabel(ui.syncStage), style = MaterialTheme.typography.titleMedium)
            if (ui.syncMessage.isNotBlank()) {
                Text(ui.syncMessage,
                     style = MaterialTheme.typography.bodySmall,
                     color = MaterialTheme.colorScheme.onSurfaceVariant)
            }
            Spacer(Modifier.height(8.dp))
            LinearProgressIndicator(modifier = Modifier.fillMaxWidth())
        }
    }
}

@Composable
private fun Field(label: String, value: String, color: Color = Color.Unspecified) {
    Row(modifier = Modifier.fillMaxWidth().padding(vertical = 2.dp)) {
        Text(label, modifier = Modifier.weight(0.4f),
             color = MaterialTheme.colorScheme.onSurfaceVariant)
        Text(value, fontWeight = FontWeight.Medium, modifier = Modifier.weight(0.6f), color = color)
    }
}

private fun connStateLabel(s: ConnState): String = when (s) {
    ConnState.Idle           -> "Idle"
    ConnState.Connecting     -> "Connecting…"
    ConnState.Authenticating -> "Authenticating…"
    ConnState.Connected      -> "Connected"
    ConnState.Disconnected   -> "Disconnected"
    ConnState.Failed         -> "Connect failed"
}

private fun syncStageLabel(s: SyncStage): String = when (s) {
    SyncStage.Idle       -> ""
    SyncStage.Reading    -> "Reading from device"
    SyncStage.Forwarding -> "Forwarding to server"
    SyncStage.Acking     -> "Acknowledging device"
    SyncStage.Done       -> "Done"
    SyncStage.Failed     -> "Failed"
}
