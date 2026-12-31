// The parts of Arduino, LittleFS and Preferences (NVS) that storage.cpp and
// ota.cpp use, for running them on a PC (storage_test.cpp, ota_test.cpp). Files live in a real folder, so
// they survive a "power cut": the test process ending inside flash operation
// number g_cut_at. As on the device, a file changes only at flush()/close(), a
// rename happens in one step, a full disk shows as a file that did not grow,
// and an open file cannot be removed.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>
using std::max;
using std::min;
namespace sfs = std::filesystem;

inline std::string g_root;          // folder holding fs/ and nvs/
inline size_t g_capacity = 640 * 1024;
inline long g_op = 0;               // flash operations so far
inline long g_cut_at = -1;          // the power goes during this one
inline long g_fail_at = -1;         // this one fails, power stays on
enum Op { OP_OK, OP_FAIL, OP_CUT };
inline Op flash_op() {
  ++g_op;
  return g_op == g_cut_at ? OP_CUT : g_op == g_fail_at ? OP_FAIL : OP_OK;
}
constexpr int POWER_CUT = 77;
[[noreturn]] inline void power_off() { _exit(POWER_CUT); }
// An all-or-nothing change. Returns false if it failed.
inline bool atomic_op(const std::function<void()> &change) {
  Op op = flash_op();
  if (op == OP_FAIL) return false;
  if (op == OP_OK || rand() % 2) change();
  if (op == OP_CUT) power_off();
  return true;
}
inline std::string slurp(const std::string &p) {
  std::string s; FILE *f = fopen(p.c_str(), "rb"); if (!f) return s;
  char b[4096]; size_t n; while ((n = fread(b, 1, sizeof b, f)) > 0) s.append(b, n);
  fclose(f); return s;
}
inline void spew(const std::string &p, const std::string &s) {
  FILE *f = fopen(p.c_str(), "wb"); fwrite(s.data(), 1, s.size(), f); fclose(f);
}

class String {
 public:
  String(const char *c = "") : s_(c ? c : "") {}
  const char *c_str() const { return s_.c_str(); }
  size_t length() const { return s_.size(); }
  bool isEmpty() const { return s_.empty(); }
  unsigned char concat(const char *c) { s_ += c; return 1; }
  bool startsWith(const char *p) const { return s_.rfind(p, 0) == 0; }
  bool endsWith(const char *p) const { return s_.ends_with(p); }
  void remove(unsigned i) { s_.resize(i); }
  bool operator==(const char *o) const { return s_ == o; }
  String operator+(const char *o) const { return String((s_ + o).c_str()); }
  String substring(unsigned from) const { return String(s_.substr(from).c_str()); }
  friend String operator+(const char *a, const String &b) { return String((a + b.s_).c_str()); }
 private:
  std::string s_;
};
class StringSumHelper : public String {};

typedef uint32_t TickType_t;
typedef bool *SemaphoreHandle_t;
#define pdMS_TO_TICKS(x) (x)
#define pdTRUE 1
inline SemaphoreHandle_t xSemaphoreCreateMutex() { return new bool(false); }
inline int xSemaphoreTake(SemaphoreHandle_t m, TickType_t) { if (*m) return 0; *m = true; return pdTRUE; }
inline void xSemaphoreGive(SemaphoreHandle_t m) { *m = false; }

#define LOG_PRINTF(...)  do { if (getenv("VERBOSE")) printf(__VA_ARGS__); } while (0)
#define LOG_PRINTLN(x)   LOG_PRINTF("%s\n", x)
#define LOG_WRITE(c)     do { (void)(c); } while (0)

enum SeekMode { SeekSet };
constexpr size_t BLOCK = 4096;
inline size_t in_blocks(size_t n) { return (n + BLOCK - 1) / BLOCK * BLOCK; }
inline std::string host(const std::string &p) { return g_root + "/fs" + p; }
inline std::multiset<std::string> g_open;
struct FileImpl {
  std::string path, name, data;
  size_t committed = 0, pos = 0, next = 0;
  bool writing = false, dir = false;
  std::vector<std::string> list;
  ~FileImpl() { commit(); if (!dir) g_open.erase(g_open.find(path)); }
  void commit();
};
class File {
 public:
  File() {}
  explicit File(std::shared_ptr<FileImpl> p) : p_(p) {}
  explicit operator bool() const { return (bool)p_; }
  size_t size() const { return p_->writing ? p_->committed : p_->data.size(); }
  size_t write(const uint8_t *b, size_t n) { p_->data.append((const char *)b, n); return n; }
  void flush() { p_->commit(); }
  void close() { p_.reset(); }
  int available() { return (int)(p_->data.size() - p_->pos); }
  int read() { return available() ? (uint8_t)p_->data[p_->pos++] : -1; }
  int read(uint8_t *b, size_t n) {
    n = min(n, (size_t)available());
    memcpy(b, p_->data.data() + p_->pos, n); p_->pos += n; return (int)n;
  }
  bool seek(size_t pos, SeekMode) { p_->pos = pos; return true; }
  const char *name() const { return p_->name.c_str(); }
  File openNextFile();
 private:
  std::shared_ptr<FileImpl> p_;
};
inline struct FakeLittleFS {
  bool begin(bool) { sfs::create_directories(host("")); sfs::create_directories(g_root + "/nvs"); return true; }
  size_t totalBytes() { return g_capacity; }
  size_t usedBytes() {
    size_t n = 2 * BLOCK;
    for (auto &e : sfs::recursive_directory_iterator(host(""))) n += e.is_directory() ? 2 * BLOCK : in_blocks(e.file_size());
    return min(n, g_capacity);
  }
  bool exists(const String &p) { return sfs::exists(host(p.c_str())); }
  bool mkdir(const String &p) { sfs::create_directories(host(p.c_str())); return true; }
  bool remove(const String &p) {
    return !g_open.count(p.c_str()) && exists(p) && atomic_op([&] { sfs::remove(host(p.c_str())); });
  }
  bool rename(const String &a, const String &b) {
    return exists(a) && atomic_op([&] { sfs::rename(host(a.c_str()), host(b.c_str())); });
  }
  File open(const String &sp, const char *mode = "r") {
    auto i = std::make_shared<FileImpl>();
    i->path = sp.c_str(); i->name = sfs::path(i->path).filename(); i->dir = true;
    std::string h = host(i->path);
    if (sfs::is_directory(h)) {
      for (auto &e : sfs::directory_iterator(h)) i->list.push_back(i->path + "/" + e.path().filename().string());
      return File(i);
    }
    if (mode[0] == 'r' && !sfs::exists(h)) return File();
    if (mode[0] != 'w') i->data = slurp(h);
    i->committed = i->data.size(); i->writing = mode[0] != 'r'; i->dir = false;
    g_open.insert(i->path);
    return File(i);
  }
} LittleFS;
inline File File::openNextFile() {
  return p_->next < p_->list.size() ? LittleFS.open(p_->list[p_->next++].c_str()) : File();
}
inline void FileImpl::commit() {
  if (!writing || (committed == data.size() && sfs::exists(host(path)))) return;
  size_t have = committed, fits = in_blocks(have) + (g_capacity - LittleFS.usedBytes()) / BLOCK * BLOCK;
  size_t n = min(data.size(), fits);
  Op op = flash_op();
  if (op == OP_FAIL) n = have;
  if (op == OP_CUT && n > have) n = have + rand() % (n - have + 1);   // torn line
  data.resize(n);
  spew(host(path), data);
  committed = n;
  if (op == OP_CUT) power_off();
}

class Preferences {   // one file per key
 public:
  bool begin(const char *ns, bool) { ns_ = ns; return true; }
  void end() {}
  bool isKey(const char *k) { return sfs::exists(path(k)); }
  bool remove(const char *k) { return atomic_op([&] { sfs::remove(path(k)); }); }
  void clear() {}
#define NVS_TYPE(T, N) \
  T get##N(const char *k, T d = 0) { std::string s = slurp(path(k)); if (s.size() == sizeof d) memcpy(&d, s.data(), sizeof d); return d; } \
  size_t put##N(const char *k, T v) { return atomic_op([&] { spew(path(k), std::string((char *)&v, sizeof v)); }) ? sizeof v : 0; }
  NVS_TYPE(uint32_t, UInt) NVS_TYPE(uint64_t, ULong64) NVS_TYPE(uint8_t, UChar) NVS_TYPE(bool, Bool) NVS_TYPE(float, Float)
  String getString(const char *k, const char *d = "") { return isKey(k) ? String(slurp(path(k)).c_str()) : String(d); }
  size_t putString(const char *k, const String &v) { return atomic_op([&] { spew(path(k), v.c_str()); }) ? v.length() : 0; }
 private:
  std::string ns_;
  std::string path(const char *k) { return g_root + "/nvs/" + ns_ + "." + k; }
};
