<?php
// Firmware download for the devices (ota.cpp). POST
//   {"device_id":"solar-xxxxxx","mac":"…","variant":"ds1307","firmware":"1.4.1","nonce":"<32 hex>"}
// encrypted like an upload (_sealed.php). Answers only a device an admin has chosen
// for exactly this version (Devices page), with the file of its own variant.
//
// The devices use plain HTTP, so the reply must prove itself: it is signed with
// DEVICE_TOKEN together with the device's one-time nonce, and the file, which
// contains the token, is sent AES-256-CTR encrypted.

declare(strict_types=1);
require_once __DIR__ . '/_db.php';
require_once __DIR__ . '/_fw.php';
require_once __DIR__ . '/_sealed.php';

if ($_SERVER['REQUEST_METHOD'] !== 'POST') {
    json_response(405, ['ok' => false, 'error' => 'method_not_allowed']);
}
$body = sealed_request();
if ($body === null) json_response(401, ['ok' => false, 'error' => 'unauthorized']);

$str     = fn(string $k): string => is_string($body[$k] ?? null) ? $body[$k] : '';
$id      = $str('device_id');
$variant = $str('variant');
$version = $str('firmware');
$nonce   = $str('nonce');
if (!preg_match('/^[0-9a-f]{32}$/D', $nonce)) {
    json_response(400, ['ok' => false, 'error' => 'bad_nonce']);
}

try {
    $st = db()->prepare('SELECT fw_variant, ota_version FROM device_meta WHERE device_id = ?');
    $st->execute([$id]);
    $m = $st->fetch() ?: [];
} catch (PDOException) {
    $m = [];                       // migration 013 not run yet
}
$fw = fw_info($variant);
if (!$fw || $version !== $fw['version'] || ($m['ota_version'] ?? null) !== $version
    || ($m['fw_variant'] ?? null) !== $variant) {
    json_response(404, ['ok' => false, 'error' => 'no_update']);
}
$bin = (string)@file_get_contents(fw_path($variant, $version));
if (!hash_equals($fw['sha256'], hash('sha256', $bin))) {
    json_response(500, ['ok' => false, 'error' => 'file_damaged']);
}

$iv  = bin2hex(random_bytes(16));
$key = fw_sign("solar-fw-key\n$id\n$iv");
$enc = openssl_encrypt($bin, 'aes-256-ctr', (string)hex2bin($key), OPENSSL_RAW_DATA, (string)hex2bin($iv));
if ($enc === false) json_response(500, ['ok' => false, 'error' => 'encrypt_failed']);

ini_set('zlib.output_compression', '0');
while (ob_get_level()) ob_end_clean();
set_time_limit(700);               // a slow device; it gives up after 10 minutes
header('Content-Type: application/octet-stream');
header('Cache-Control: no-store');
header('Content-Length: ' . strlen($enc));
header("X-Fw-Size: {$fw['size']}");
header("X-Fw-Sha256: {$fw['sha256']}");
header("X-Fw-Iv: $iv");
header('X-Fw-Sign: ' . fw_sign("solar-fw\n$id\n$nonce\n$variant\n$version\n{$fw['size']}\n{$fw['sha256']}\n$iv"));
echo $enc;
