// The device's side of the website on a PC: the real ota.cpp and server_link.cpp
// with a small HTTP client, against the running PHP. Driven by
// tests/backend/ota_test.py, which also breaks the connection in various ways.
//
//   ota_test <version> <file for the installed image>
//   ota_test --post <path>   send stdin encrypted, print the status and the
//                            decrypted reply, or "refused"
//   ota_test --seal          stdin's lines encrypted, each in a buffer that just fits
// Environment: OTA_HOST (http://127.0.0.1:port), OTA_DEVICE, OTA_ROOT (folder),
//   OTA_FLIP / OTA_CUT = byte of the body to damage / to stop at,
//   OTA_GAPS = small packets with nothing to read in between,
//   OTA_HEADER = "Name:value" to replace in the reply, OTA_HEAP = free heap,
//   LINK_SAVE / LINK_USE = file to keep the raw reply in / to take it from.
// Prints "installed" (the device would restart now) or its ota::result().
#include "fake_flash.h"
#include <arpa/inet.h>
#include <iostream>
#include <iterator>
#include <map>
#include <mbedtls/version.h>
#include <mbedtls/md.h>
#include <mbedtls/aes.h>
#include <mbedtls/base64.h>
#include <mbedtls/sha256.h>
#if MBEDTLS_VERSION_MAJOR < 3   // the device has 3.x, where these return an error code
#define mbedtls_sha256_starts mbedtls_sha256_starts_ret
#define mbedtls_sha256_update mbedtls_sha256_update_ret
#define mbedtls_sha256_finish mbedtls_sha256_finish_ret
#endif

static long env(const char *k, long d) { const char *v = getenv(k); return v ? atol(v) : d; }
static std::string g_image_path;
static uint32_t g_ms = 0;            // fake clock: moves only while waiting
static uint32_t millis() { return g_ms; }
static void delay(uint32_t ms) { g_ms += ms; }
static size_t strlcpy_(char *d, const char *s, size_t n) { snprintf(d, n, "%s", s); return strlen(s); }
#define strlcpy strlcpy_
static uint32_t esp_random() { return ((uint32_t)rand() << 16) ^ rand(); }
static void esp_fill_random(void *p, size_t n) { while (n--) ((uint8_t *)p)[n] = rand() >> 7; }
#define ESP_MAC_WIFI_STA 0
static int esp_read_mac(uint8_t *m, int) {   // ends in the digits of the device id, as on a board
  std::string id = getenv("OTA_DEVICE"); unsigned v = strtoul(id.substr(id.size() - 6).c_str(), nullptr, 16);
  uint8_t b[6] = {0xa0, 0xb1, 0xc2, (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v}; memcpy(m, b, 6); return 0;
}
static uint32_t esp_get_free_heap_size() { return env("OTA_HEAP", 72000); }
static uint32_t esp_get_minimum_free_heap_size() { return 13000; }
#define MALLOC_CAP_8BIT 0
static uint32_t heap_caps_get_largest_free_block(int) { return 47000; }
static void esp_task_wdt_reset() {}

// Bootloader state: a fresh, confirmed app unless OTA_TRIAL is set.
typedef int esp_ota_img_states_t;
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_OTA_IMG_VALID 2
#define ESP_OTA_IMG_PENDING_VERIFY 1
struct esp_partition_t { uint32_t size; };
static esp_partition_t g_app0{1664 * 1024}, g_app1{1664 * 1024};
static const esp_partition_t *esp_ota_get_running_partition() { return &g_app0; }
static const esp_partition_t *esp_ota_get_next_update_partition(const void *) { return &g_app1; }
static int esp_ota_get_state_partition(const esp_partition_t *, esp_ota_img_states_t *st) {
  *st = getenv("OTA_TRIAL") ? ESP_OTA_IMG_PENDING_VERIFY : ESP_OTA_IMG_VALID; return ESP_OK;
}
static int esp_ota_mark_app_valid_cancel_rollback() { printf("kept\n"); return ESP_OK; }
[[noreturn]] static void esp_restart() { printf("restart\n"); exit(0); }

class NetworkClient {
 public:
  bool open(const std::string &host, int port) {
    fd_ = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(port); inet_pton(AF_INET, host.c_str(), &a.sin_addr);
    return connect(fd_, (sockaddr *)&a, sizeof a) == 0;
  }
  void send(const std::string &s) { if (::send(fd_, s.data(), s.size(), 0) < 0) perror("send"); }
  bool fill() {                      // blocking read, so no time passes on the fake clock
    char b[8192]; ssize_t n = recv(fd_, b, sizeof b, 0);
    if (n <= 0) return false;
    buf_.append(b, n); return true;
  }
  std::string header_block() {
    size_t e; while ((e = buf_.find("\r\n\r\n")) == std::string::npos) if (!fill()) return "";
    std::string h = buf_.substr(0, e + 2); buf_.erase(0, e + 4); return h;
  }
  // With OTA_GAPS the data comes in packets of up to 1460 bytes with nothing
  // there in between, as over the internet: the device reads faster than it arrives.
  int available() {
    if (gap_ > 0) { gap_--; return 0; }
    if (buf_.empty()) fill();
    long cut = env("OTA_CUT", -1);
    if (cut >= 0) return (int)std::min<long>(buf_.size(), std::max<long>(0, cut - at_));
    return (int)buf_.size();
  }
  bool connected() { return gap_ > 0 ? true : env("OTA_CUT", -1) >= 0 && getenv("OTA_STALL") ? true : !buf_.empty(); }
  int read(uint8_t *out, size_t n) {
    n = std::min(n, (size_t)available());
    if (getenv("OTA_GAPS")) { n = std::min<size_t>(n, 1 + rand() % 1460); gap_ = 2 + rand() % 5; }
    memcpy(out, buf_.data(), n); buf_.erase(0, n);
    long flip = env("OTA_FLIP", -1);
    if (flip >= at_ && flip < at_ + (long)n) out[flip - at_] ^= 1;
    at_ += n; return (int)n;
  }
 private:
  int fd_ = -1, gap_ = 0; std::string buf_; long at_ = 0;
};
struct { bool isConnected() { return true; } } WiFi;

class HTTPClient {
 public:
  void setConnectTimeout(int) {} void setTimeout(int) {} void useHTTP10(bool) {} void end() {}
  bool begin(String url) { return parse(url.c_str(), own_); }
  void addHeader(const char *k, const char *v) { req_ += std::string(k) + ": " + v + "\r\n"; }
  void collectHeaders(const char **, int) {}
  int POST(uint8_t *b, int n) {
    if (!c_->open(host_, port_)) return -1;
    c_->send("POST " + path_ + " HTTP/1.0\r\nHost: " + host_ + "\r\n" + req_ +
             "Content-Length: " + std::to_string(n) + "\r\n\r\n" + std::string((char *)b, n));
    std::string h = c_->header_block();
    int code = -1; sscanf(h.c_str(), "HTTP/%*s %d", &code);
    for (size_t p = h.find("\r\n") + 2, e; (e = h.find("\r\n", p)) != std::string::npos; p = e + 2) {
      size_t c = h.find(": ", p); if (c < e) got_[h.substr(p, c - p)] = h.substr(c + 2, e - c - 2);
    }
    if (const char *o = getenv("OTA_HEADER")) { std::string s = o; size_t c = s.find(':'); got_[s.substr(0, c)] = s.substr(c + 1); }
    return code;
  }
  String header(const char *k) { return String(got_[k].c_str()); }
  NetworkClient *getStreamPtr() { return c_; }
  String getString() {
    std::string s; uint8_t b[512]; int n;
    while (c_->available() && (n = c_->read(b, sizeof b)) > 0) s.append((char *)b, n);
    return String(s.c_str());
  }
 private:
  bool parse(const std::string &u, NetworkClient &c) {
    c_ = &c; size_t s = u.find("://") + 3, p = u.find('/', s), q = u.find(':', s);
    host_ = u.substr(s, q - s); port_ = atoi(u.c_str() + q + 1); path_ = u.substr(p); return true;
  }
  NetworkClient own_, *c_ = nullptr; std::string host_, path_, req_; int port_ = 0;
  std::map<std::string, std::string> got_;
};

struct {                             // the other app slot: visible only after end()
  std::string data; size_t size = 0;
  bool begin(size_t n) { size = n; return true; }
  size_t write(uint8_t *b, size_t n) { data.append((char *)b, n); return n; }
  bool end() { if (data.size() != size) return false; spew(g_image_path, data); return true; }
  void abort() {}
} Update;

#include "server_link.cpp"
#include "ota.cpp"

namespace identity { const String &device_id() { static String s(getenv("OTA_DEVICE")); return s; } }
namespace storage { String ingest_host() { return String(getenv("OTA_HOST")); } }
namespace time_source { uint64_t monotonic_us() { return g_ms * 1000ULL + 1; } }
namespace ble_service { bool is_connected() { return false; } }
namespace setup_ap { bool active() { return false; } }

static int link_main(const std::string &mode, const char *path) {
  static char buf[POST_BODY_BUF_BYTES];
  char iv[33];
  if (mode == "--seal") {
    for (std::string line; std::getline(std::cin, line);) {
      size_t cap = server_link::sealed_size(line.size());
      std::vector<char> b(cap + 1, '#');
      memcpy(b.data(), line.data(), line.size());
      if (server_link::seal(b.data(), line.size(), cap - 1, iv) != 0) return 1;
      if (server_link::seal(b.data(), line.size(), cap, iv) != cap || b[cap] != '#') return 1;
      printf("%.*s\n", (int)cap, b.data());
    }
    return 0;
  }
  std::string in((std::istreambuf_iterator<char>(std::cin)), {});
  memcpy(buf, in.data(), in.size());
  size_t n = server_link::seal(buf, in.size(), sizeof buf, iv);
  HTTPClient http; http.begin(server_link::url(path));
  int code = http.POST((uint8_t *)buf, n);
  String reply = http.getString();
  if (const char *f = getenv("LINK_SAVE")) spew(f, reply.c_str());
  if (const char *f = getenv("LINK_USE")) reply = String(slurp(f).c_str());
  printf("%d %s\n", code, server_link::open(reply, iv, buf, sizeof buf) ? buf : "refused");
  return 0;
}

int main(int argc, char **argv) {
  srand(time(nullptr) ^ getpid());
  if (argv[1][0] == '-') return link_main(argv[1], argc > 2 ? argv[2] : "");
  g_root = getenv("OTA_ROOT"); g_image_path = argv[2];
  sfs::create_directories(g_root + "/nvs");
  ota::begin();
  if (getenv("OTA_TRIAL")) {         // a new version on its first boot
    if (getenv("OTA_UPLOAD_OK")) ota::on_upload_ok();
    g_ms = (OTA_CONFIRM_SEC - 1) * 1000; ota::tick(); printf("still running\n");
    g_ms = (OTA_CONFIRM_SEC + 2) * 1000; ota::tick();
    printf("%s\n", ota::unconfirmed() ? "on trial" : "confirmed");
    return 0;
  }
  if (*argv[1]) { ota::offer(argv[1]); ota::run(); }
  printf("%s\n", ota::result());
}
