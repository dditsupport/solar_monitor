<?php
// Device firmware for updates over Wi-Fi: the uploaded .bin files and each
// device's update state. One file per hardware variant, kept in firmware/ next
// to secrets.php, outside the web folder, because a .bin contains DEVICE_TOKEN.
// Devices download from api/firmware.php; admins upload on the Devices page.

declare(strict_types=1);

const FW_MAX_BYTES = 1703936;      // one app slot (firmware partitions.csv)

/** FW_VARIANT in each sketch's config.h => name shown on the website. */
const FW_VARIANTS = [
    'ssd1306_ds3231' => 'Display + DS3231',
    'ssd1306_ds1307' => 'Display + DS1307',
    'ds1307'         => 'No display, DS1307',
    'wifi_test'      => 'Wi-Fi test board',
];

/** Folder of the .bin files, or null if secrets.php sits inside the web folder. */
function fw_dir(): ?string {
    $webroot = realpath(dirname(__DIR__));
    $base    = realpath(SOLAR_SECRETS_DIR);
    if ($base === false || ($webroot !== false && str_starts_with($base . '/', $webroot . '/'))) return null;
    return $base . '/firmware';
}

function fw_path(string $variant, string $version): string {
    return fw_dir() . "/$variant-$version.bin";
}

/** ['version', 'size', 'sha256', 'uploaded_at'] of a variant's file, or null. */
function fw_info(string $variant): ?array {
    if (!isset(FW_VARIANTS[$variant]) || fw_dir() === null) return null;
    $j = @file_get_contents(fw_dir() . "/$variant.json");
    $i = $j ? json_decode($j, true) : null;
    return is_array($i) && isset($i['version'], $i['size'], $i['sha256'], $i['uploaded_at'])
        && @filesize(fw_path($variant, $i['version'])) === $i['size'] ? $i : null;
}

/** ['variant', 'version'] of a .bin, or ['error']. Only this project's own firmware passes. */
function fw_check(string $bin): array {
    // ESP32 app image: magic 0xE9, chip id 0 (plain ESP32), app description at 32.
    // A merged or bootloader .bin fails here.
    if (strlen($bin) < 100000 || $bin[0] !== "\xE9" || substr($bin, 12, 2) !== "\0\0"
        || substr($bin, 32, 4) !== "\x32\x54\xCD\xAB") {
        return ['error' => 'not_firmware'];
    }
    if (strlen($bin) > FW_MAX_BYTES) return ['error' => 'too_big'];
    // The marker text, see FW_MARK in ota.cpp. Same version rule as there.
    if (!preg_match('/SOLARMON-FW:([a-z0-9_]{1,24}):([0-9][0-9A-Za-z.-]{0,15});/', $bin, $m)) {
        return ['error' => 'no_version'];
    }
    if (!isset(FW_VARIANTS[$m[1]])) return ['error' => 'unknown_variant'];
    // With another token the updated device could never upload again.
    if (!str_contains($bin, DEVICE_TOKEN)) return ['error' => 'wrong_token'];
    return ['variant' => $m[1], 'version' => $m[2]];
}

/** Store a checked .bin as its variant's current firmware; false if that failed. */
function fw_store(string $bin, string $variant, string $version): bool {
    $dir = fw_dir();
    if ($dir === null || (!is_dir($dir) && !@mkdir($dir, 0700, true))) return false;
    $info = ['version' => $version, 'size' => strlen($bin), 'sha256' => hash('sha256', $bin),
             'uploaded_at' => date('Y-m-d H:i')];
    // The .bin first: the .json is what makes it the current one.
    $files = [fw_path($variant, $version) => $bin, "$dir/$variant.json" => json_encode($info)];
    foreach ($files as $path => $data) {
        if (@file_put_contents("$path.tmp", $data) !== strlen($data) || !@rename("$path.tmp", $path)) {
            return false;
        }
    }
    foreach (glob("$dir/$variant-*.bin") ?: [] as $f) {
        if ($f !== fw_path($variant, $version)) @unlink($f);
    }
    return true;
}

/** HMAC over $msg with DEVICE_TOKEN, as hex; ota.cpp computes the same. */
function fw_sign(string $msg): string {
    return hash_hmac('sha256', $msg, DEVICE_TOKEN);
}

/**
 * Keep a device's update state current from its own upload, and return the
 * version to offer in the reply, or null. Throws before migration 013.
 */
function fw_ingest(PDO $pdo, string $device_id, string $running, array $body): ?string {
    if (!isset($body['ota_slot'], $body['fw_variant'])) return null;      // before 1.3.0
    $slot    = max(0, (int)$body['ota_slot']);
    $variant = substr((string)$body['fw_variant'], 0, 24);
    $pdo->prepare('UPDATE device_meta SET fw_variant = ?, ota_slot = ? WHERE device_id = ?')
        ->execute([$variant, $slot, $device_id]);
    $st = $pdo->prepare('SELECT ota_version FROM device_meta WHERE device_id = ?');
    $st->execute([$device_id]);
    $wanted = (string)($st->fetchColumn() ?: '');
    $result = substr((string)($body['ota_result'] ?? ''), 0, 40);

    if ($wanted !== '' && $wanted === $running) {
        $result = "ok:$running";
        $wanted = '';
    } elseif (str_starts_with($result, 'rolled_back:')) {
        $wanted = '';                                // not again until an admin says so
    }
    if ($result !== '') {
        $pdo->prepare('UPDATE device_meta SET ota_version = ?, ota_result = ?, ota_at = NOW() WHERE device_id = ?')
            ->execute([$wanted ?: null, $result, $device_id]);
    }
    $fw = $wanted !== '' ? fw_info($variant) : null;
    return $fw && $fw['version'] === $wanted && $fw['size'] <= $slot ? $wanted : null;
}

/**
 * What the Devices page shows for one device, from its device_meta row:
 * ['state' => available|waiting|current|usb|failed|none, 'text', 'version'].
 * Only 'available' and 'failed' can be started, only 'waiting' cancelled.
 */
function fw_status(array $m): array {
    $running = (string)($m['fw_version'] ?? '');
    $variant = (string)($m['fw_variant'] ?? '');
    $s = fn(string $state, string $text, ?string $v = null): array =>
        ['state' => $state, 'text' => $text, 'version' => $v];

    if ($running === '') return $s('none', 'Waiting for the first sync.');
    if ($variant === '' || (int)($m['ota_slot'] ?? 0) === 0) {
        return $s('usb', 'Needs one USB upload first. Sync the device before: it erases unsent readings.');
    }
    [$kind, $detail] = array_pad(explode(':', (string)($m['ota_result'] ?? ''), 2), 2, '');
    $wanted = (string)($m['ota_version'] ?? '');
    if ($wanted !== '') {
        $why = ['download' => 'the download broke off', 'memory' => 'too little free memory',
                'refused' => 'the server refused it', 'signature' => 'the signature did not match',
                'checksum' => 'the file arrived damaged'][$detail] ?? $detail;
        return $s('waiting', "Waiting: $wanted installs at the next Wi-Fi sync."
            . ($kind === 'error' ? " Last try failed ($why); it tries again." : ''), $wanted);
    }
    $fw = fw_info($variant);
    if (!$fw) return $s('none', 'No update file for this type (' . (FW_VARIANTS[$variant] ?? $variant) . ').');
    if (version_compare($fw['version'], $running, '<=')) return $s('current', "Up to date ($running).");
    if ($kind === 'rolled_back' && $detail === $fw['version']) {
        return $s('failed', "$detail did not work; the device went back to $running.", $detail);
    }
    return $s('available', "{$fw['version']} is available.", $fw['version']);
}
