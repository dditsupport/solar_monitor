<?php
// Device management for a device's owner, and for admins on every device.
//   action=list           -> the caller's devices (admins: all) + owner + meta
//   action=bind           -> assign owner_user_id to a device (or null to unbind).
//                            Owners may only release their own device (user_id
//                            blank); handing a device to someone else is admin-only.
//   action=rename         -> set friendly_name / location / capacity_kw / notes
//   action=set_interval   -> override device_meta.log_interval_sec
//                            (0 / blank = follow DEFAULT_LOG_INTERVAL_SEC)
//   action=set_maintenance-> nightly-reboot window + radio-rest knobs, pushed to
//                            the device on its next ingest response (blank = clear,
//                            i.e. leave the device on its compiled default)
//   action=reset_pzem     -> queue "zero the PZEM energy counter" for the device's
//                            next Wi-Fi sync (device_commands; ingest.php sends
//                            it, the firmware confirms with cmd_done). Once
//                            per device while one is pending.
//   action=check_firmware -> is there newer firmware for this device (the app)
//   action=update_firmware-> admin only: install the uploaded firmware of this
//                            device's variant on its next Wi-Fi sync
//   action=cancel_update  -> admin only: take that back
//   action=upload_firmware-> admin only, no device_id: store a .bin (field
//                            "file") as its variant's current firmware
//   action=delete         -> delete device + all its records in the cloud
//                            (cascades). Cloud only: the device keeps running
//                            and re-registers, unowned, on its next sync.

declare(strict_types=1);
require_once __DIR__ . '/_db.php';
require_once __DIR__ . '/_fw.php';

if ($_SERVER['REQUEST_METHOD'] !== 'POST') {
    json_response(405, ['ok' => false, 'error' => 'method_not_allowed']);
}
$user = require_login();
check_csrf();

$pdo      = db();
$action   = (string)($_POST['action'] ?? '');
$is_admin = !empty($user['is_admin']);

// Firmware runs on the hardware at somebody's site: a bad file can take every
// device of a variant offline, so owners see the update state but only admins
// upload and start updates.
if (in_array($action, ['upload_firmware', 'update_firmware', 'cancel_update'], true) && !$is_admin) {
    json_response(403, ['ok' => false, 'error' => 'admin_only']);
}

// Every action but list and upload_firmware names a device: it must exist, and a non-admin must
// own it. Checked once here so no action can forget it.
if ($action !== 'list' && $action !== 'upload_firmware') {
    $device_id = (string)($_POST['device_id'] ?? '');
    if ($device_id === '') json_response(400, ['ok' => false, 'error' => 'bad_input']);
    $st = $pdo->prepare('SELECT owner_user_id FROM energy_devices WHERE device_id = ?');
    $st->execute([$device_id]);
    $dev = $st->fetch();
    if (!$dev) json_response(404, ['ok' => false, 'error' => 'unknown_device']);
    if (!$is_admin && (int)($dev['owner_user_id'] ?? 0) !== (int)$user['id']) {
        json_response(403, ['ok' => false, 'error' => 'not_your_device']);
    }
}

switch ($action) {

case 'list':
    $st = $pdo->prepare(
        'SELECT d.device_id, d.friendly_name, d.location, d.capacity_kw, d.adjustment_kwh, d.notes,
                d.owner_user_id, u.username AS owner_username, d.first_seen_at,
                m.fw_version, m.last_sync_at, m.last_seq, m.last_boot_id,
                m.total_readings, m.log_interval_sec,
                m.heap_free, m.heap_largest, m.heap_min, m.heap_at,
                m.nightly_reboot_enable, m.nightly_reboot_start_hour,
                m.nightly_reboot_end_hour
           FROM energy_devices d
           LEFT JOIN users        u ON u.id = d.owner_user_id
           LEFT JOIN device_meta  m ON m.device_id = d.device_id
          WHERE ? OR d.owner_user_id = ?
          ORDER BY d.friendly_name'
    );
    $st->execute([(int)$is_admin, (int)$user['id']]);
    json_response(200, ['ok' => true, 'devices' => $st->fetchAll()]);

case 'bind':
    $user_id   = $_POST['user_id'] ?? '';
    $user_id   = ($user_id === '' || $user_id === '0') ? null : (int)$user_id;
    if (!$is_admin && $user_id !== null && $user_id !== (int)$user['id']) {
        json_response(403, ['ok' => false, 'error' => 'admin_only']);
    }
    if ($user_id !== null) {
        $st = $pdo->prepare('SELECT 1 FROM users WHERE id = ?');
        $st->execute([$user_id]);
        if (!$st->fetchColumn()) json_response(404, ['ok' => false, 'error' => 'no_such_user']);
    }
    $pdo->prepare('UPDATE energy_devices SET owner_user_id = ? WHERE device_id = ?')
        ->execute([$user_id, $device_id]);
    json_response(200, ['ok' => true]);

case 'rename':
    $friendly     = trim((string)($_POST['friendly_name'] ?? ''));
    $location     = trim((string)($_POST['location'] ?? '')) ?: null;
    $capacity_kw  = ($_POST['capacity_kw'] ?? '') === '' ? null : (float)$_POST['capacity_kw'];
    // Signed correction; empty means "no adjustment" = 0 (column is NOT NULL).
    $adjustment   = ($_POST['adjustment_kwh'] ?? '') === '' ? 0.0 : (float)$_POST['adjustment_kwh'];
    // Notes are only touched when the caller actually sent the field. The
    // admin page has no notes input, so treating "absent" as "empty" wiped the
    // notes the Android app saves at claim time on every Save click.
    $set_notes    = array_key_exists('notes', $_POST);
    $notes        = trim((string)($_POST['notes'] ?? '')) ?: null;
    if ($friendly === '') {
        json_response(400, ['ok' => false, 'error' => 'bad_input']);
    }
    $pdo->prepare(
        'UPDATE energy_devices
            SET friendly_name = ?, location = ?, capacity_kw = ?, adjustment_kwh = ?,
                notes = CASE WHEN ? THEN ? ELSE notes END
          WHERE device_id = ?'
    )->execute([$friendly, $location, $capacity_kw, $adjustment, (int)$set_notes, $notes, $device_id]);
    json_response(200, ['ok' => true]);

case 'set_interval':
    $sec       = (int)($_POST['log_interval_sec'] ?? 0);
    if ($sec !== 0 && ($sec < 60 || $sec > 86400)) {
        json_response(400, ['ok' => false, 'error' => 'interval_out_of_range']);
    }
    // 0 is stored as 0: ingest.php reads it as "no override" and pushes the
    // global DEFAULT_LOG_INTERVAL_SEC. Storing 900 here instead pinned the
    // device to 15 min for good, whatever the global default became.
    $pdo->prepare(
        'INSERT INTO device_meta (device_id, log_interval_sec) VALUES (?, ?)
         ON DUPLICATE KEY UPDATE log_interval_sec = VALUES(log_interval_sec)'
    )->execute([$device_id, $sec]);
    json_response(200, ['ok' => true]);

case 'set_maintenance':
    // Every field is independent and may be cleared: an empty string stores
    // NULL, which makes ingest.php omit it, which makes the firmware keep its
    // own cached/compiled value. So clearing is "stop managing this", not
    // "disable it" -- to actually disable the nightly reboot, set enable=0.

    $nullable = static function (string $key): ?int {
        $raw = $_POST[$key] ?? '';
        return ($raw === '' || $raw === null) ? null : (int)$raw;
    };
    $en = $nullable('nightly_reboot_enable');
    $sh = $nullable('nightly_reboot_start_hour');
    $eh = $nullable('nightly_reboot_end_hour');

    // Validate to the same bounds the firmware enforces, so an out-of-range
    // value is rejected here rather than silently dropped on the device.
    if ($en !== null && $en !== 0 && $en !== 1) {
        json_response(400, ['ok' => false, 'error' => 'enable_must_be_0_or_1']);
    }
    // The window must be a non-empty span inside one local day, and both ends
    // must be set together -- a start without an end is not a window.
    if (($sh === null) !== ($eh === null)) {
        json_response(400, ['ok' => false, 'error' => 'window_needs_both_hours']);
    }
    if ($sh !== null && ($sh < 0 || $sh > 23 || $eh < 1 || $eh > 24 || $eh <= $sh)) {
        json_response(400, ['ok' => false, 'error' => 'bad_reboot_window']);
    }

    $pdo->prepare(
        'INSERT INTO device_meta
           (device_id, nightly_reboot_enable, nightly_reboot_start_hour,
            nightly_reboot_end_hour)
         VALUES (?, ?, ?, ?)
         ON DUPLICATE KEY UPDATE
           nightly_reboot_enable     = VALUES(nightly_reboot_enable),
           nightly_reboot_start_hour = VALUES(nightly_reboot_start_hour),
           nightly_reboot_end_hour   = VALUES(nightly_reboot_end_hour)'
    )->execute([$device_id, $en, $sh, $eh]);
    json_response(200, ['ok' => true]);

case 'reset_pzem':
    try {
        $st = $pdo->prepare(
            "SELECT id FROM device_commands
              WHERE device_id = ? AND cmd = 'reset_pzem' AND done_at IS NULL LIMIT 1"
        );
        $st->execute([$device_id]);
        if (!$st->fetchColumn()) {
            $pdo->prepare(
                "INSERT INTO device_commands (device_id, cmd, created_by) VALUES (?, 'reset_pzem', ?)"
            )->execute([$device_id, (int)$user['id']]);
        }
    } catch (Throwable $e) {
        json_response(500, ['ok' => false, 'error' => 'run_migration_010']);
    }
    json_response(200, ['ok' => true, 'pending' => true]);

case 'upload_firmware':
    $f   = $_FILES['file'] ?? null;
    $err = is_array($f) ? $f['error'] : UPLOAD_ERR_NO_FILE;
    if (is_array($err) || $err === UPLOAD_ERR_NO_FILE) {
        json_response(400, ['ok' => false, 'error' => 'no_file']);
    }
    if ($err === UPLOAD_ERR_INI_SIZE || $err === UPLOAD_ERR_FORM_SIZE) {
        json_response(400, ['ok' => false, 'error' => 'server_upload_limit_' . ini_get('upload_max_filesize')]);
    }
    if ($err !== UPLOAD_ERR_OK) json_response(500, ['ok' => false, 'error' => "upload_failed_$err"]);
    if ($f['size'] > FW_MAX_BYTES) json_response(400, ['ok' => false, 'error' => 'too_big']);
    if (fw_dir() === null) json_response(500, ['ok' => false, 'error' => 'secrets_inside_web_folder']);
    $bin = (string)file_get_contents($f['tmp_name']);
    $fw  = fw_check($bin);
    if (isset($fw['error'])) json_response(400, ['ok' => false, 'error' => $fw['error']]);
    if (!fw_store($bin, $fw['variant'], $fw['version'])) {
        json_response(500, ['ok' => false, 'error' => 'folder_not_writable']);
    }
    try {
        // Devices still waiting for this variant's previous file get the new one.
        $pdo->prepare('UPDATE device_meta SET ota_version = ? WHERE fw_variant = ? AND ota_version IS NOT NULL')
            ->execute([$fw['version'], $fw['variant']]);
    } catch (PDOException) { /* migration 013 not run yet: nothing is waiting */ }
    json_response(200, ['ok' => true, 'name' => FW_VARIANTS[$fw['variant']]] + $fw);

case 'check_firmware':
    try {
        $st = $pdo->prepare('SELECT fw_version, fw_variant, ota_slot, ota_version, ota_result
                               FROM device_meta WHERE device_id = ?');
        $st->execute([$device_id]);
        $fw = fw_status($st->fetch() ?: []);
    } catch (PDOException) {
        json_response(500, ['ok' => false, 'error' => 'run_migration_013']);
    }
    json_response(200, ['ok' => true, 'fw' => $fw, 'can_update' => $is_admin]);

case 'update_firmware':
case 'cancel_update':
    try {
        $st = $pdo->prepare('SELECT fw_version, fw_variant, ota_slot, ota_version, ota_result
                               FROM device_meta WHERE device_id = ?');
        $st->execute([$device_id]);
        $m  = $st->fetch() ?: [];
        $to = null;
        if ($action === 'update_firmware') {
            $now = fw_status($m);
            if (!in_array($now['state'], ['available', 'failed', 'waiting'], true)) {
                json_response(409, ['ok' => false, 'error' => 'no_update_for_this_device']);
            }
            $to = $now['version'];
        }
        $pdo->prepare('UPDATE device_meta SET ota_version = ?, ota_result = NULL WHERE device_id = ?')
            ->execute([$to, $device_id]);
    } catch (PDOException) {
        json_response(500, ['ok' => false, 'error' => 'run_migration_013']);
    }
    json_response(200, ['ok' => true, 'can_update' => true,
                        'fw' => fw_status(['ota_version' => $to, 'ota_result' => null] + $m)]);

case 'delete':
    $pdo->prepare('DELETE FROM energy_devices WHERE device_id = ?')->execute([$device_id]);
    json_response(200, ['ok' => true]);

default:
    json_response(400, ['ok' => false, 'error' => 'unknown_action']);
}
