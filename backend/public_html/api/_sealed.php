<?php
// What the devices send and get: plain HTTP with encrypted content, because an
// HTTPS connection takes most of the device's memory. The device side, with the
// format described, is firmware server_link.h / server_link.cpp.
// The key (DEVICE_TOKEN) is never sent; knowing it is what proves a device.

declare(strict_types=1);

function sealed_key(string $what, string $iv): string {
    return hash_hmac('sha256', "$what\n$iv", DEVICE_TOKEN, true);
}

/**
 * The decrypted request of a device, or null when the request is not encrypted
 * (the Android app or a browser). Ends with 401 when the signature is wrong. After
 * this, json_response() encrypts its reply for the device.
 */
function sealed_request(): ?array {
    $m = json_body();
    $iv = $m['iv'] ?? null; $sign = $m['sign'] ?? null; $data = $m['data'] ?? null;
    if (!is_string($iv) || !is_string($sign) || !is_string($data)) return null;

    $good = hash_hmac('sha256', "solar-up\n$iv\n$data", DEVICE_TOKEN);
    if (!preg_match('/^[0-9a-f]{32}$/D', $iv) || !hash_equals($good, $sign)) {
        json_response(401, ['ok' => false, 'error' => 'unauthorized']);
    }
    $text = openssl_decrypt($data, 'aes-256-ctr', sealed_key('solar-up-key', $iv), 0, (string)hex2bin($iv));
    $body = json_decode((string)$text, true);
    $GLOBALS['sealed_reply_to'] = $iv;
    if (!is_array($body)) json_response(400, ['ok' => false, 'error' => 'invalid_json']);

    // A device_id ends in the last 6 digits of the board's Wi-Fi MAC.
    $id = is_string($body['device_id'] ?? null) ? $body['device_id'] : '';
    $mac = is_string($body['mac'] ?? null) ? $body['mac'] : '';
    if ($id === '' || !str_ends_with($mac, substr($id, -6))) {
        json_response(400, ['ok' => false, 'error' => 'wrong_mac']);
    }
    return $body;
}

/**
 * The reply as an envelope. Its signature covers the iv of the request, so an old
 * or forged "received" cannot make a device delete readings.
 */
function sealed_reply(string $text, string $request_iv): string {
    $iv   = bin2hex(random_bytes(16));
    $data = (string)openssl_encrypt($text, 'aes-256-ctr', sealed_key('solar-down-key', $iv), 0, (string)hex2bin($iv));
    $sign = hash_hmac('sha256', "solar-down\n$request_iv\n$iv\n$data", DEVICE_TOKEN);
    // This order: the device reads the fields by position.
    return json_encode(['iv' => $iv, 'sign' => $sign, 'data' => $data], JSON_UNESCAPED_SLASHES | JSON_THROW_ON_ERROR);
}
