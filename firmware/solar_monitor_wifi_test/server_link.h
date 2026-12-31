#pragma once

#include <Arduino.h>

// How the device talks to the website: plain HTTP, with the content encrypted
// here and decrypted by the server (api/_sealed.php).
//
// Not HTTPS, to save memory: a TLS connection took up to 59 KB of the ~72 KB
// this board has free, and it did not check the server's certificate anyway.
//
// Both directions carry the same envelope, always in this order:
//   {"iv":"<32 hex>","sign":"<64 hex>","data":"<base64>"}
//   data = AES-256-CTR of the JSON text, key = HMAC(DEVICE_TOKEN, "solar-up-key\n" iv)
//   sign = HMAC(DEVICE_TOKEN, "solar-up\n" iv "\n" data)
// The API key itself is never sent. A reply uses "solar-down-key" and
// "solar-down" and also signs the iv of the request it answers: a forged or an
// old "received" would make the device delete readings the server never got.
// Base64 inside JSON, because web hosts often refuse binary uploads.

namespace server_link {

// Buffer needed to seal n bytes of text.
constexpr size_t sealed_size(size_t n) { return 123 + (n + 2) / 3 * 4 + 2; }

// Address of a page on the configured server. Always http://.
String url(const char *path);

// The Wi-Fi MAC as 12 hex digits. The server checks it against the device_id.
const char *mac();

// Replace the len bytes of text in buf by their envelope. Returns its length, or
// 0 if cap is too small. iv_out identifies this request to open().
size_t seal(char *buf, size_t len, size_t cap, char iv_out[33]);

// Check the reply to request iv and decrypt it into out (NUL-terminated).
// False if it is not from our server, not for this request, or too long.
bool open(const String &reply, const char *iv, char *out, size_t cap);

// Log what a failed HTTP status means, where the cause is known.
void log_status(int code);

}  // namespace server_link
