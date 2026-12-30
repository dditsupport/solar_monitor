#include "ota.h"
#include "config.h"
#include "identity.h"
#include "storage.h"
#include "time_source.h"
#include "setup_ap.h"
#include "ble_service.h"
#include "log_serial.h"

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <Update.h>
#include <esp_heap_caps.h>
#include <esp_ota_ops.h>
#include <esp_random.h>
#include <esp_task_wdt.h>
#include <mbedtls/aes.h>
#include <mbedtls/md.h>
#include <mbedtls/sha256.h>

// Keep a new version on trial at boot; on_upload_ok() or tick() decides. Without
// this the Arduino core accepts it before setup() has even run.
extern "C" bool verifyRollbackLater() { return true; }

namespace ota {

// The website reads the hardware variant and version from this text inside the
// .bin (backend api/_fw.php).
static const char FW_MARK[] = "SOLARMON-FW:" FW_VARIANT ":" FW_VERSION ";";

static bool     s_unconfirmed = false;
static char     s_result[40] = "";
static char     s_offered[24] = "";
static uint64_t s_retry_at_us = 0;

static void set_result(const char *kind, const char *detail) {
  snprintf(s_result, sizeof(s_result), "%s:%s", kind, detail);
  LOG_PRINTF("[ota] %s\n", s_result);
}

static bool valid_version(const char *v) {
  size_t n = strlen(v);
  if (n == 0 || n >= sizeof(s_offered)) return false;
  for (; *v; ++v) {
    if (!isalnum((unsigned char)*v) && *v != '.' && *v != '-') return false;
  }
  return true;
}

static bool hex_to_bytes(const char *hex, uint8_t *out, size_t n) {
  if (strlen(hex) != 2 * n) return false;
  for (size_t i = 0; i < n; ++i) {
    char pair[3] = {hex[2 * i], hex[2 * i + 1], 0};
    char *end;
    out[i] = (uint8_t)strtoul(pair, &end, 16);
    if (end != pair + 2) return false;
  }
  return true;
}

// HMAC-SHA256 with DEVICE_TOKEN; the server computes the same (api/_fw.php).
static bool hmac(const char *msg, uint8_t out[32]) {
  return mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                         (const uint8_t *)DEVICE_TOKEN, strlen(DEVICE_TOKEN),
                         (const uint8_t *)msg, strlen(msg), out) == 0;
}

uint32_t slot_bytes() {
  const esp_partition_t *next = esp_ota_get_next_update_partition(nullptr);
  return next && next != esp_ota_get_running_partition() ? next->size : 0;
}

void begin() {
  esp_ota_img_states_t st;
  s_unconfirmed =
      esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK &&
      st == ESP_OTA_IMG_PENDING_VERIFY;

  // "try" is the version installed before the last restart. If another one is
  // running, the new one failed. Kept until the website has been told.
  Preferences p;
  if (p.begin("ota", false)) {
    if (p.isKey("try")) {
      String tried = p.getString("try", "");
      if (tried == FW_VERSION) {
        if (!s_unconfirmed) p.remove("try");
      } else {
        set_result("rolled_back", tried.c_str());
      }
    }
    p.end();
  }
  LOG_PRINTF("[ota] %s slot=%u%s\n", FW_MARK, (unsigned)slot_bytes(),
             s_unconfirmed ? " NEW, waiting for a good upload" : "");
}

const char *result() { return s_result; }
bool unconfirmed() { return s_unconfirmed; }

void offer(const char *version) {
  s_offered[0] = 0;   // no longer offered: cancelled on the website
  if (!valid_version(version) || strcmp(version, FW_VERSION) == 0) return;
  strlcpy(s_offered, version, sizeof(s_offered));
}

void on_upload_ok() {
  bool clear = s_unconfirmed || strncmp(s_result, "rolled_back", 11) == 0;
  if (s_unconfirmed) {
    if (esp_ota_mark_app_valid_cancel_rollback() != ESP_OK) return;   // next upload
    s_unconfirmed = false;
    LOG_PRINTLN("[ota] new version works, keeping it");
  }
  if (clear) {
    Preferences p;
    if (p.begin("ota", false)) {
      p.remove("try");
      p.end();
    }
  }
  s_result[0] = 0;
}

void tick() {
  if (s_unconfirmed &&
      time_source::monotonic_us() / 1000000ULL > OTA_CONFIRM_SEC) {
    LOG_PRINTLN("[ota] no good upload with the new version - going back");
    delay(300);
    // Any restart of an unconfirmed version makes the bootloader start the old one.
    esp_restart();
  }
}

// Read exactly n bytes; short gaps between packets are normal.
static bool read_full(NetworkClient &in, uint8_t *out, size_t n) {
  size_t got = 0;
  uint32_t last = millis();
  while (got < n) {
    int r = in.available() > 0 ? in.read(out + got, n - got) : 0;
    if (r > 0) {
      got += r;
      last = millis();
    } else if ((!in.connected() && !in.available()) || millis() - last > OTA_STALL_MS) {
      return false;
    } else {
      delay(5);
    }
    esp_task_wdt_reset();
  }
  return true;
}

// Decrypt and write the body, checking its SHA-256. nullptr = ready to start.
// The running firmware is not touched: Update writes the other app slot, and
// only Update.end(), after the check, makes it the one to start.
static const char *download(NetworkClient &in, uint32_t size, const uint8_t key[32],
                            const uint8_t iv[16], const uint8_t want_sha[32]) {
  if (!Update.begin(size)) return "flash";
  mbedtls_aes_context aes;
  mbedtls_sha256_context sha;
  mbedtls_aes_init(&aes);
  mbedtls_sha256_init(&sha);
  uint8_t buf[1024];   // CONN_TASK_STACK has room; .bss would cost the heap for good
  uint8_t counter[16], stream[16], got_sha[32];
  size_t  nc_off = 0;
  memcpy(counter, iv, 16);

  const char *err = nullptr;
  if (mbedtls_aes_setkey_enc(&aes, key, 256) != 0 || mbedtls_sha256_starts(&sha, 0) != 0) {
    err = "crypto";
  }
  uint32_t started = millis();
  for (uint32_t done = 0; !err && done < size;) {
    size_t n = min((uint32_t)sizeof(buf), size - done);
    if (millis() - started > OTA_MAX_MS || !read_full(in, buf, n)) {
      err = "download";
    } else if (mbedtls_aes_crypt_ctr(&aes, n, &nc_off, counter, stream, buf, buf) != 0 ||
               mbedtls_sha256_update(&sha, buf, n) != 0) {
      err = "crypto";
    } else if (Update.write(buf, n) != n) {
      err = "flash";
    }
    done += n;
    esp_task_wdt_reset();
  }
  if (!err && (mbedtls_sha256_finish(&sha, got_sha) != 0 || memcmp(got_sha, want_sha, 32) != 0)) {
    err = "checksum";
  }
  mbedtls_aes_free(&aes);
  mbedtls_sha256_free(&sha);
  if (!err && !Update.end()) err = "flash";
  if (err) Update.abort();
  return err;
}

// Check the server's signature over the reply headers, then install the body.
static const char *check_and_download(HTTPClient &http, const char *version, const char *nonce) {
  String size_s = http.header("X-Fw-Size"), sha_s = http.header("X-Fw-Sha256");
  String iv_s = http.header("X-Fw-Iv"), sign_s = http.header("X-Fw-Sign");
  const char *id = identity::device_id().c_str();
  char msg[288];
  uint8_t sign[32], good[32], key[32], iv[16], sha[32];
  // The same lines the server signed. The device id and the nonce tie the
  // reply to this device and this request.
  int m = snprintf(msg, sizeof(msg), "solar-fw\n%s\n%s\n%s\n%s\n%s\n%s\n%s", id, nonce,
                   FW_VARIANT, version, size_s.c_str(), sha_s.c_str(), iv_s.c_str());
  if (m <= 0 || m >= (int)sizeof(msg) || !hmac(msg, good) ||
      !hex_to_bytes(sign_s.c_str(), sign, 32) || memcmp(sign, good, 32) != 0) {
    return "signature";
  }
  uint32_t size = strtoul(size_s.c_str(), nullptr, 10);
  if (size == 0 || size > slot_bytes()) return "size";
  snprintf(msg, sizeof(msg), "solar-fw-key\n%s\n%s", id, iv_s.c_str());
  if (!hex_to_bytes(iv_s.c_str(), iv, 16) || !hex_to_bytes(sha_s.c_str(), sha, 32) ||
      !hmac(msg, key)) {
    return "crypto";
  }
  return download(*http.getStreamPtr(), size, key, iv, sha);
}

static const char *install(const char *version) {
  char nonce[33], body[160];
  for (int i = 0; i < 4; ++i) snprintf(nonce + 8 * i, 9, "%08x", (unsigned)esp_random());
  int len = snprintf(body, sizeof(body),
                     "{\"device_id\":\"%s\",\"variant\":\"%s\",\"firmware\":\"%s\",\"nonce\":\"%s\"}",
                     identity::device_id().c_str(), FW_VARIANT, version, nonce);

  String host = storage::ingest_host();
  if (host.isEmpty()) host = INGEST_HOST_DEFAULT;
  while (host.endsWith("/")) host.remove(host.length() - 1);
  String url = host + FIRMWARE_PATH;

  WiFiClientSecure client;   // outlives http, which uses it
  client.setInsecure();
  client.setHandshakeTimeout(TLS_HANDSHAKE_TIMEOUT_S);
  HTTPClient http;
  http.setConnectTimeout(TCP_CONNECT_TIMEOUT_MS);
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.useHTTP10(true);   // plain body, no chunk headers in between
  if (!(url.startsWith("https://") ? http.begin(client, url) : http.begin(url))) return "address";
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-Device-Token", DEVICE_TOKEN);
  const char *want[] = {"X-Fw-Size", "X-Fw-Sha256", "X-Fw-Iv", "X-Fw-Sign"};
  http.collectHeaders(want, 4);
  esp_task_wdt_reset();   // the same time budget as an upload, see config.h
  int code = http.POST((uint8_t *)body, len);
  const char *err;
  if (code != 200) {
    LOG_PRINTF("[ota] server answered %d\n", code);
    err = code < 0 ? "download" : "refused";
  } else {
    LOG_PRINTF("[ota] downloading, heap free=%u min=%u\n", (unsigned)esp_get_free_heap_size(),
               (unsigned)esp_get_minimum_free_heap_size());
    err = check_and_download(http, version, nonce);
  }
  http.end();
  return err;
}

void run() {
  if (!s_offered[0]) return;
  if (s_unconfirmed || slot_bytes() == 0 || !WiFi.isConnected() || ble_service::is_connected() ||
      setup_ap::active() || time_source::monotonic_us() < s_retry_at_us) {
    return;   // the offer comes again with every upload
  }
  char version[sizeof(s_offered)];
  strlcpy(version, s_offered, sizeof(version));
  s_offered[0] = 0;
  LOG_PRINTF("[ota] installing %s, heap free=%u largest=%u\n", version,
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  // The download needs what an upload needs: the TLS handshake is the peak
  // (~59 KB, see HEAP_MIN_FREE_BYTES), and the 4 KB Update takes later, for one
  // flash sector, fits in what the handshake has given back by then.
  const char *err =
      esp_get_free_heap_size() < HEAP_MIN_FREE_BYTES ||
              heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < HEAP_MIN_LARGEST_BLOCK_BYTES
          ? "memory"
          : install(version);
  if (err) {
    // The running firmware is untouched. Report it and try again later.
    s_retry_at_us = time_source::monotonic_us() + (uint64_t)OTA_RETRY_SEC * 1000000ULL;
    set_result("error", err);
    return;
  }
  Preferences p;
  if (p.begin("ota", false)) {
    p.putString("try", version);
    p.end();
  }
  LOG_PRINTF("[ota] %s installed, restarting\n", version);
  delay(300);
  esp_restart();
}

}  // namespace ota
