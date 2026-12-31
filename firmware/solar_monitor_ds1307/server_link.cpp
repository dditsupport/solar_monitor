#include "server_link.h"
#include "config.h"
#include "storage.h"
#include "log_serial.h"

#include <esp_mac.h>
#include <esp_random.h>
#include <mbedtls/aes.h>
#include <mbedtls/base64.h>
#include <mbedtls/md.h>

namespace server_link {

// Fixed positions inside the envelope, see server_link.h.
static const size_t IV_AT = 7, SIGN_AT = 49, DATA_AT = 123;

// HMAC-SHA256 with DEVICE_TOKEN over the parts, one after the other.
struct Part { const char *p; size_t n; };
static bool hmac(std::initializer_list<Part> parts, uint8_t out[32]) {
  mbedtls_md_context_t c;
  mbedtls_md_init(&c);
  bool ok = mbedtls_md_setup(&c, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1) == 0 &&
            mbedtls_md_hmac_starts(&c, (const uint8_t *)DEVICE_TOKEN, strlen(DEVICE_TOKEN)) == 0;
  for (const Part &x : parts) {
    ok = ok && mbedtls_md_hmac_update(&c, (const uint8_t *)x.p, x.n) == 0;
  }
  ok = ok && mbedtls_md_hmac_finish(&c, out) == 0;
  mbedtls_md_free(&c);
  return ok;
}

static void to_hex(const uint8_t *in, size_t n, char *out) {
  static const char D[] = "0123456789abcdef";
  for (size_t i = 0; i < n; ++i) {
    out[2 * i] = D[in[i] >> 4];
    out[2 * i + 1] = D[in[i] & 15];
  }
}

// AES-256-CTR in place; the same call encrypts and decrypts.
static bool crypt(const char *label, const char *iv_hex, char *buf, size_t len) {
  uint8_t key[32], counter[16], stream[16];
  if (!hmac({{label, strlen(label)}, {iv_hex, 32}}, key)) return false;
  for (int i = 0; i < 16; ++i) {
    char pair[3] = {iv_hex[2 * i], iv_hex[2 * i + 1], 0};
    counter[i] = (uint8_t)strtoul(pair, nullptr, 16);
  }
  size_t off = 0;
  mbedtls_aes_context aes;
  mbedtls_aes_init(&aes);
  bool ok = mbedtls_aes_setkey_enc(&aes, key, 256) == 0 &&
            mbedtls_aes_crypt_ctr(&aes, len, &off, counter, stream, (uint8_t *)buf,
                                  (uint8_t *)buf) == 0;
  mbedtls_aes_free(&aes);
  return ok;
}

String url(const char *path) {
  String host = storage::ingest_host();
  if (host.isEmpty()) host = INGEST_HOST_DEFAULT;
  while (host.endsWith("/")) host.remove(host.length() - 1);
  // An address saved by older firmware or typed in the app may say https.
  if (host.startsWith("https://")) host = "http://" + host.substring(8);
  return host + path;
}

const char *mac() {
  static char s[13] = "";
  if (!s[0]) {
    uint8_t m[6] = {0};
    esp_read_mac(m, ESP_MAC_WIFI_STA);
    to_hex(m, 6, s);
  }
  return s;
}

size_t seal(char *buf, size_t len, size_t cap, char iv_out[33]) {
  size_t total = sealed_size(len);
  if (len == 0 || total > cap) return 0;
  uint8_t iv[16], sign[32];
  esp_fill_random(iv, sizeof(iv));
  to_hex(iv, 16, iv_out);
  iv_out[32] = 0;
  if (!crypt("solar-up-key\n", iv_out, buf, len)) return 0;

  // Base64 in the same buffer, to save a second one: the bytes move to its end
  // and are encoded from the front. The output never catches up with the input,
  // because the whole envelope fits in cap.
  char *in = buf + cap - len, *out = buf + DATA_AT;
  memmove(in, buf, len);
  uint8_t part[192];
  while (len) {
    size_t n = min(len, sizeof(part)), wrote = 0;
    unsigned char enc[257];   // mbedtls also writes a closing NUL
    memcpy(part, in, n);
    if (mbedtls_base64_encode(enc, sizeof(enc), &wrote, part, n) != 0) return 0;
    memcpy(out, enc, wrote);
    in += n; len -= n; out += wrote;
  }
  size_t data_len = out - (buf + DATA_AT);
  if (!hmac({{"solar-up\n", 9}, {iv_out, 32}, {"\n", 1}, {buf + DATA_AT, data_len}}, sign)) return 0;
  memcpy(buf, "{\"iv\":\"", 7);
  memcpy(buf + IV_AT, iv_out, 32);
  memcpy(buf + IV_AT + 32, "\",\"sign\":\"", 10);
  to_hex(sign, 32, buf + SIGN_AT);
  memcpy(buf + SIGN_AT + 64, "\",\"data\":\"", 10);
  memcpy(out, "\"}", 2);
  return total;
}

bool open(const String &reply, const char *iv, char *out, size_t cap) {
  const char *r = reply.c_str();
  size_t len = reply.length();
  if (len < DATA_AT + 2 || memcmp(r, "{\"iv\":\"", 7) != 0) return false;
  const char *data = r + DATA_AT;
  size_t data_len = len - DATA_AT - 2, n = 0;
  uint8_t sign[32];
  char hex[64];
  // The signature first: nothing else in the reply is trusted before it.
  if (!hmac({{"solar-down\n", 11}, {iv, 32}, {"\n", 1}, {r + IV_AT, 32}, {"\n", 1},
             {data, data_len}}, sign)) {
    return false;
  }
  to_hex(sign, 32, hex);
  uint8_t diff = 0;
  for (int i = 0; i < 64; ++i) diff |= hex[i] ^ r[SIGN_AT + i];
  if (diff != 0) return false;
  if (mbedtls_base64_decode((unsigned char *)out, cap - 1, &n, (const unsigned char *)data,
                            data_len) != 0 ||
      !crypt("solar-down-key\n", r + IV_AT, out, n)) {
    return false;
  }
  out[n] = 0;
  return true;
}

void log_status(int code) {
  if (code == 401) {
    LOG_PRINTLN("[server] 401: DEVICE_TOKEN in secrets.h and in the website's secrets.php differ");
  } else if (code == 301 || code == 302 || code == 307 || code == 308) {
    LOG_PRINTLN("[server] redirected: the website must answer /api/ over plain http "
                "(see backend/README.md)");
  }
}

}  // namespace server_link
