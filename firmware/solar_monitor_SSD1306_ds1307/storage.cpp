#include "storage.h"
#include "config.h"

#include <LittleFS.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include "log_serial.h"

namespace storage {

static Preferences s_cfg;
static Preferences s_state;
static SemaphoreHandle_t s_log_mutex = nullptr;

static uint32_t s_boot_id = 0;
static uint64_t s_last_seq = 0;
static uint64_t s_seq_hwm = 0;
static bool s_seq_fresh = false;
static uint32_t s_unsynced_count = 0;
static bool s_buffer_full = false;
static uint32_t s_partition_total = 0;

// The log is a run of small files, LOG_DIR/<number>.csv (8 hex digits), in the
// order written: numbers s_seg_first..s_seg_last, none when first > last. New
// rows go to the last file until it reaches LOG_SEGMENT_BYTES.
//
// Why files and not one /log.csv: clearing uploaded rows from a single file
// meant copying every unsent row into /log.tmp first. With the log more than
// about half the storage that copy did not fit, the write results were not
// checked, and the half-written copy then REPLACED the log: unsent rows were
// lost, and the rest were uploaded again after every batch. Now a file whose
// rows are all on the server is simply deleted, which needs no free space.
static uint32_t s_seg_first = 1;
static uint32_t s_seg_last = 0;
// The last file ends in a torn line (power cut, or a write that failed half
// way): the next row starts a new file so it is not glued onto that line.
static bool s_seg_closed = false;
// Rows with seq <= this are on the server but sit in a file that also holds
// unsent rows. Every reader skips them; they go when the whole file is acked.
// Saved in NVS ("ack") so a restart does not upload them again.
static uint64_t s_acked_seq = 0;

// ---- Helpers ----------------------------------------------------------------

static bool lock_log(TickType_t ticks = pdMS_TO_TICKS(2000)) {
  return xSemaphoreTake(s_log_mutex, ticks) == pdTRUE;
}
static void unlock_log() { xSemaphoreGive(s_log_mutex); }

static bool parse_row(const String &line, RowFields &out) {
  // Exactly ten fields: "seq,boot_id,sec,V,I,P,Wh,PF,Hz,epoch".
  const char *s = line.c_str();
  char *end;

  out.seq = strtoull(s, &end, 10);
  if (end == s || *end != ',') return false;
  s = end + 1;

  out.boot_id = strtoul(s, &end, 10);
  if (end == s || *end != ',') return false;
  s = end + 1;

  out.sec_since_boot = strtoul(s, &end, 10);
  if (end == s || *end != ',') return false;
  s = end + 1;

  float *fields[] = {&out.V, &out.I, &out.P, &out.Wh, &out.PF, &out.Hz};
  for (float *f : fields) {
    *f = strtof(s, &end);
    if (end == s || *end != ',') return false;
    s = end + 1;
  }

  out.epoch = strtoul(s, &end, 10);
  if (end == s) return false;
  return *end == '\0' || *end == '\r' || *end == '\n';
}
// [host-test parse end]

static String seg_path(uint32_t n) {
  char b[24];
  snprintf(b, sizeof(b), LOG_DIR "/%08x.csv", (unsigned)n);
  return String(b);
}

// Call cb for each complete, valid row of one file, acknowledged ones included,
// in file order (= seq order). A line without its newline (torn by a power cut)
// or that does not parse is skipped. Returns false if cb stopped the read.
static bool read_segment(uint32_t n, const std::function<bool(const RowFields &)> &cb) {
  String path = seg_path(n);
  if (!LittleFS.exists(path)) return true;   // cleared meanwhile, or a gap
  File f = LittleFS.open(path, "r");
  if (!f) return true;
  // Read in blocks: one VFS call per byte made a boot-time scan of a full log
  // take many seconds.
  uint8_t buf[256];
  char line[160];
  size_t len = 0;
  bool too_long = false;
  for (;;) {
    int got = f.read(buf, sizeof(buf));
    if (got <= 0) break;
    for (int i = 0; i < got; ++i) {
      char c = (char)buf[i];
      if (c == '\n') {
        line[len] = '\0';
        RowFields rf;
        if (!too_long && parse_row(String(line), rf) && !cb(rf)) {
          f.close();
          return false;
        }
        len = 0;
        too_long = false;
      } else if (c != '\r') {
        if (len < sizeof(line) - 1) line[len++] = c;
        else too_long = true;   // garbage, not a row
      }
    }
  }
  f.close();
  return true;
}

// Number in "<8 hex>.csv", or false for any other name.
static bool seg_number(const char *name, uint32_t &n) {
  const char *slash = strrchr(name, '/');
  if (slash) name = slash + 1;
  char *end;
  n = strtoul(name, &end, 16);
  return end != name && strcmp(end, ".csv") == 0;
}

// Find the log files, count the unsent rows, and get the previous boot's length
// (its last row's uptime).
static void scan_log(uint32_t prev_boot_id, uint32_t &max_sec) {
  max_sec = 0;
  uint64_t max_seq = 0;
  s_unsynced_count = 0;
  s_seg_first = UINT32_MAX;
  s_seg_last = 0;
  s_seg_closed = false;
  File dir = LittleFS.open(LOG_DIR);
  if (dir) {
    for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
      uint32_t n;
      if (seg_number(f.name(), n)) {
        if (n < s_seg_first) s_seg_first = n;
        if (n > s_seg_last) s_seg_last = n;
      }
      f.close();
    }
    dir.close();
  }
  if (s_seg_first == UINT32_MAX) {
    s_seg_first = 1;
    s_seg_last = 0;
    return;
  }
  for (uint32_t n = s_seg_first; n <= s_seg_last; ++n) {
    read_segment(n, [&](const RowFields &r) -> bool {
      if (r.boot_id == prev_boot_id && r.sec_since_boot > max_sec) max_sec = r.sec_since_boot;
      if (r.seq > s_acked_seq) s_unsynced_count++;
      if (r.seq > max_seq) max_seq = r.seq;
      return true;
    });
  }
  // Readers rely on seq order, so new rows must continue above the buffered
  // ones. The saved counter always is, unless the settings were wiped (or lost
  // in a power cut) while the log files survived.
  if (max_seq > s_last_seq) {
    s_last_seq = max_seq;
    s_seq_hwm = max_seq + SEQ_HWM_STRIDE;
    s_state.putULong64("seq_hwm", s_seq_hwm);
  }
  // A power cut can leave the last line unfinished. It is ignored when reading;
  // new rows just must not be glued to it.
  File f = LittleFS.open(seg_path(s_seg_last), "r");
  if (f) {
    size_t sz = f.size();
    if (sz > 0 && f.seek(sz - 1, SeekSet)) s_seg_closed = f.read() != '\n';
    f.close();
  }
}

// Write `n`'s rows to `dest` with `offset` added to every seq, leaving out the
// acknowledged ones. Through LOG_TMP_PATH + rename, so `dest` either does not
// exist or is complete. Every write is checked.
static bool shift_segment(uint32_t n, uint32_t dest, uint64_t offset) {
  File w = LittleFS.open(LOG_TMP_PATH, "w");
  if (!w) return false;
  bool ok = true;
  size_t total = 0;
  read_segment(n, [&](const RowFields &r) -> bool {
    if (r.seq <= s_acked_seq) return true;
    RowFields rf = r;
    rf.seq += offset;
    char buf[128];
    int len = format_row(rf, buf, sizeof(buf) - 1);
    if (len <= 0) return true;
    buf[len++] = '\n';
    ok = w.write((const uint8_t *)buf, len) == (size_t)len;
    total += len;
    return ok;
  });
  w.flush();
  ok = ok && w.size() == total;   // a full disk can show up only here
  w.close();
  ok = ok && LittleFS.rename(LOG_TMP_PATH, seg_path(dest));
  if (!ok) LittleFS.remove(LOG_TMP_PATH);
  return ok;
}

// The renumbering of apply_seq_base(), resumable after a power cut. NVS holds
// the offset and the range of original files ("rb_*", see apply_seq_base()).
// Original file n becomes file rb_last + 1 + (n - rb_first); the original is
// deleted only once its copy is complete. So every original either still exists
// (not done: redo it, its copy is written again from scratch) or does not
// (done), and no row can be shifted twice. Caller holds the log lock (or runs
// in begin(), before any task logs).
static bool run_rebase() {
  if (!s_state.isKey("rb_off")) return true;
  uint64_t offset = s_state.getULong64("rb_off", 0);
  uint64_t hwm    = s_state.getULong64("rb_hwm", 0);
  uint32_t first  = s_state.getUInt("rb_first", 1);
  uint32_t last   = s_state.getUInt("rb_last", 0);
  // New rows must stay above the renumbered ones, from now on (RAM) and after
  // every restart (NVS), whatever fails below.
  if (s_seq_hwm < hwm) s_seq_hwm = hwm;
  if (s_last_seq + SEQ_HWM_STRIDE < hwm) s_last_seq = hwm - SEQ_HWM_STRIDE;
  if (s_state.getULong64("seq_hwm", 0) < hwm && !s_state.putULong64("seq_hwm", s_seq_hwm)) return false;
  for (uint32_t n = first; last >= first && n <= last; ++n) {
    if (!LittleFS.exists(seg_path(n))) continue;
    uint32_t dest = last + 1 + (n - first);
    if (!LittleFS.exists(seg_path(dest)) && !shift_segment(n, dest, offset)) return false;
    if (!LittleFS.remove(seg_path(n))) return false;
  }
  // Saved before the plan is dropped, or a restart would renumber once more.
  if (!s_state.putBool("seq_fresh", false)) return false;
  s_seq_fresh = false;
  s_state.remove("rb_off");   // first: without it the rest is never read
  s_state.remove("rb_hwm");
  s_state.remove("rb_first");
  s_state.remove("rb_last");
  LOG_PRINTF("[storage] seq counter now starts above %llu (rows shifted by %llu)\n",
             (unsigned long long)s_last_seq, (unsigned long long)offset);
  return true;
}

// While a renumbering is unfinished, file numbers rb_last+1 .. rb_last+count
// are its copies: new rows go after them.
static void reserve_rebase_files() {
  if (!s_state.isKey("rb_off")) return;
  uint32_t first = s_state.getUInt("rb_first", 1);
  uint32_t last  = s_state.getUInt("rb_last", 0);
  if (last < first) return;
  uint32_t end = last + (last - first + 1);
  if (s_seg_last < end) s_seg_last = end;
  s_seg_closed = true;
}

// ---- Public API -------------------------------------------------------------

bool begin() {
  s_log_mutex = xSemaphoreCreateMutex();
  if (!s_log_mutex) return false;

  if (!LittleFS.begin(true)) {
    LOG_PRINTLN("[storage] LittleFS mount failed");
    return false;
  }
  s_partition_total = LittleFS.totalBytes();

  LittleFS.mkdir(LOG_DIR);
  // A half-written copy of a renumbering that a power cut interrupted.
  if (LittleFS.exists(LOG_TMP_PATH)) LittleFS.remove(LOG_TMP_PATH);

  // Open NVS namespaces.
  s_cfg.begin("cfg", false);
  s_state.begin("state", false);

  // Pull previous boot identity & seq HWM.
  uint32_t prev_boot_id = s_state.getUInt("boot_id", 0);
  s_seq_hwm = s_state.getULong64("seq_hwm", 0);

  // Restore last_seq from HWM (never reuse seqs).
  s_last_seq = s_seq_hwm;
  s_acked_seq = s_state.getULong64("ack", 0);

  // No saved counter at all means this NVS has never logged a row: a new board,
  // a full flash erase or a factory reset. Its seqs restart at 1 and would
  // collide with the readings the server already holds for this device_id, so
  // flag it until the server tells us where to start (apply_seq_base). The
  // flag lives in NVS too: by the next reboot seq_hwm may well exist.
  bool never_logged = !s_state.isKey("seq_hwm");
  if (never_logged) s_state.putBool("seq_fresh", true);
  s_seq_fresh = never_logged || s_state.getBool("seq_fresh", false);

  // Finish a renumbering that a power cut interrupted.
  if (!run_rebase()) LOG_PRINTLN("[storage] renumbering not finished, will retry");

  uint32_t prev_boot_sec = 0;
  scan_log(prev_boot_id, prev_boot_sec);
  reserve_rebase_files();

  // If previous boot exists AND it ran long enough to log at least one row,
  // append a boot record. Zero-duration boots (dev reflashes, brief power
  // glitches) carry no readings and would just clutter boot_history with
  // entries the server doesn't need.
  if (prev_boot_id > 0 && prev_boot_sec > 0) {
    BootRecord rec = {prev_boot_id, prev_boot_sec};
    push_boot_record(rec);
  }

  // Bump and persist new boot_id.
  s_boot_id = prev_boot_id + 1;
  s_state.putUInt("boot_id", s_boot_id);

  is_buffer_full();

  LOG_PRINTF("[storage] boot_id=%u last_seq=%llu unsynced=%u files=%u free=%u\n",
                s_boot_id, (unsigned long long)s_last_seq, s_unsynced_count,
                (unsigned)(s_seg_last >= s_seg_first ? s_seg_last - s_seg_first + 1 : 0),
                (unsigned)free_bytes());
  return true;
}

uint32_t boot_id() { return s_boot_id; }
uint64_t last_seq() { return s_last_seq; }
uint64_t seq_hwm() { return s_seq_hwm; }
bool seq_fresh() { return s_seq_fresh; }

// Record `seq` as used. Caller holds the log lock.
static void advance_last_seq(uint64_t seq) {
  s_last_seq = seq;
  // Advance HWM only when we cross it.
  if (seq >= s_seq_hwm && s_state.putULong64("seq_hwm", seq + SEQ_HWM_STRIDE)) {
    s_seq_hwm = seq + SEQ_HWM_STRIDE;   // not saved: the next row tries again
  }
}

// ---- Boot history (circular buffer in NVS) ----------------------------------

void push_boot_record(const BootRecord &rec) {
  // Stored as a JSON array string for simplicity (max 32 entries x ~30 bytes ~ <1 KB).
  String json = s_state.getString("boots", "[]");
  StaticJsonDocument<1500> doc;
  if (deserializeJson(doc, json)) {
    doc.clear();
    doc.to<JsonArray>();
  }
  JsonArray arr = doc.as<JsonArray>();
  JsonObject obj = arr.createNestedObject();
  obj["b"] = rec.boot_id;
  obj["d"] = rec.duration_sec;
  while (arr.size() > MAX_BOOT_HISTORY) arr.remove(0);
  String out;
  serializeJson(doc, out);
  s_state.putString("boots", out);
}

void prune_boot_history_below(uint32_t min_keep_boot_id) {
  String json = s_state.getString("boots", "[]");
  StaticJsonDocument<1500> doc;
  if (deserializeJson(doc, json)) return;
  JsonArray arr = doc.as<JsonArray>();
  bool changed = false;
  for (int i = (int)arr.size() - 1; i >= 0; --i) {
    uint32_t bid = arr[i]["b"] | 0;
    if (bid < min_keep_boot_id) {
      arr.remove(i);
      changed = true;
    }
  }
  if (changed) {
    String out;
    serializeJson(doc, out);
    s_state.putString("boots", out);
  }
}

void clear_boot_history() {
  s_state.putString("boots", "[]");
}

size_t get_boot_history(BootRecord *out, size_t max_out) {
  String json = s_state.getString("boots", "[]");
  StaticJsonDocument<1500> doc;
  if (deserializeJson(doc, json)) return 0;
  JsonArray arr = doc.as<JsonArray>();
  size_t n = 0;
  for (JsonObject o : arr) {
    if (n >= max_out) break;
    out[n].boot_id = o["b"] | 0;
    out[n].duration_sec = o["d"] | 0;
    n++;
  }
  return n;
}

// ---- Wi-Fi creds ------------------------------------------------------------

size_t get_wifi_creds(WifiCred *out, size_t max_out) {
  String json = s_cfg.getString("wifi", "[]");
  StaticJsonDocument<1024> doc;
  if (deserializeJson(doc, json)) return 0;
  JsonArray arr = doc.as<JsonArray>();
  size_t n = 0;
  for (JsonObject o : arr) {
    if (n >= max_out) break;
    out[n].ssid = (const char *)(o["s"] | "");
    out[n].password = (const char *)(o["p"] | "");
    if (out[n].ssid.length()) n++;
  }
  return n;
}

bool add_wifi_cred(const String &ssid, const String &password) {
  if (ssid.isEmpty()) return false;
  // Single-credential model: replace any prior entry with this one.
  StaticJsonDocument<512> doc;
  JsonArray arr = doc.to<JsonArray>();
  JsonObject o = arr.createNestedObject();
  o["s"] = ssid;
  o["p"] = password;
  String out;
  serializeJson(doc, out);
  s_cfg.putString("wifi", out);
  return true;
}

void clear_wifi_creds() {
  s_cfg.putString("wifi", "[]");
}

bool wifi_never_set() {
  return !s_cfg.isKey("wifi");
}

uint32_t done_cmd_id() {
  return s_state.getUInt("cmd_done", 0);
}
void set_done_cmd_id(uint32_t id) {
  s_state.putUInt("cmd_done", id);
}

void set_last_sync_at(uint32_t epoch) {
  s_state.putUInt("sync_at", epoch);
}
uint32_t last_sync_at() {
  return s_state.getUInt("sync_at", 0);
}

uint32_t last_nightly_reboot_day() {
  return s_state.getUInt("nrb_day", 0);
}
void set_last_nightly_reboot_day(uint32_t day) {
  s_state.putUInt("nrb_day", day);
}

// ---- Server-pushed maintenance config --------------------------------------

bool nightly_reboot_enabled() {
  return s_cfg.getBool("nrb_en", NIGHTLY_REBOOT_ENABLE_DEFAULT != 0);
}
uint8_t nightly_reboot_start_hour() {
  return s_cfg.getUChar("nrb_sh", NIGHTLY_REBOOT_START_HOUR_DEFAULT);
}
uint8_t nightly_reboot_end_hour() {
  return s_cfg.getUChar("nrb_eh", NIGHTLY_REBOOT_END_HOUR_DEFAULT);
}
bool set_nightly_reboot(bool enabled, uint8_t start_hour, uint8_t end_hour) {
  // The window must be a non-empty span inside one local day. Rejecting rather
  // than clamping means a malformed push leaves the previous schedule intact.
  if (start_hour > 23 || end_hour > 24 || end_hour <= start_hour) return false;
  if (s_cfg.getBool ("nrb_en", NIGHTLY_REBOOT_ENABLE_DEFAULT != 0) != enabled)
    s_cfg.putBool ("nrb_en", enabled);
  if (s_cfg.getUChar("nrb_sh", NIGHTLY_REBOOT_START_HOUR_DEFAULT) != start_hour)
    s_cfg.putUChar("nrb_sh", start_hour);
  if (s_cfg.getUChar("nrb_eh", NIGHTLY_REBOOT_END_HOUR_DEFAULT) != end_hour)
    s_cfg.putUChar("nrb_eh", end_hour);
  return true;
}

String ingest_host() {
  return s_cfg.getString("host", "");
}
bool set_ingest_host(const String &host) {
  if (host.length() > 128) return false;  // sanity cap
  s_cfg.putString("host", host);
  return true;
}

uint32_t log_interval_sec() {
  return s_cfg.getUInt("log_int", LOG_INTERVAL_SEC_DEFAULT);
}
bool set_log_interval_sec(uint32_t sec) {
  if (sec < LOG_INTERVAL_SEC_MIN || sec > LOG_INTERVAL_SEC_MAX) return false;
  // Avoid an NVS write if the value didn't change — limits flash wear on
  // chatty servers that include the field in every response.
  if (s_cfg.getUInt("log_int", 0) == sec) return true;
  s_cfg.putUInt("log_int", sec);
  return true;
}

float today_anchor_wh() {
  return s_state.getFloat("tdy_wh", -1.0f);
}
uint32_t today_anchor_day() {
  return s_state.getUInt("tdy_day", 0);
}
bool today_anchor_clean() {
  return s_state.getBool("tdy_cln", false);
}
void set_today_anchor(float wh, uint32_t day, bool clean) {
  s_state.putFloat("tdy_wh", wh);
  s_state.putUInt("tdy_day", day);
  s_state.putBool("tdy_cln", clean);
}

// ---- Log files --------------------------------------------------------------

uint32_t free_bytes() {
  return LittleFS.totalBytes() - LittleFS.usedBytes();
}

bool is_buffer_full() {
  uint32_t threshold = max((uint32_t)BUFFER_FREE_MIN_BYTES,
                           (uint32_t)(s_partition_total * BUFFER_FREE_MIN_PCT / 100));
  s_buffer_full = (free_bytes() < threshold);
  return s_buffer_full;
}

int format_row(const RowFields &row, char *buf, size_t len) {
  int n = snprintf(buf, len, "%llu,%u,%u,%.2f,%.3f,%.2f,%.2f,%.3f,%.2f,%lu",
                   (unsigned long long)row.seq, row.boot_id, row.sec_since_boot,
                   row.V, row.I, row.P, row.Wh, row.PF, row.Hz,
                   (unsigned long)row.epoch);
  return (n > 0 && n < (int)len) ? n : -1;
}
// [host-test format end]

// Delete the oldest file, unsent rows included. Caller holds the log lock.
static bool drop_oldest_segment(const char *why) {
  if (s_seg_first > s_seg_last) return false;
  uint32_t lost = 0;
  read_segment(s_seg_first, [&](const RowFields &r) -> bool {
    if (r.seq > s_acked_seq) lost++;
    return true;
  });
  String path = seg_path(s_seg_first);
  if (LittleFS.exists(path) && !LittleFS.remove(path)) return false;   // being read
  s_seg_first++;
  s_unsynced_count = s_unsynced_count > lost ? s_unsynced_count - lost : 0;
  if (lost) LOG_PRINTF("[storage] %s: erased the oldest %u unsent readings\n", why, (unsigned)lost);
  return true;
}

// True if every unsent row of the oldest file is more than LOG_KEEP_DAYS old.
// The clock alone is not trusted with this: a wrong RTC date must never erase
// recent readings. So the rows logged AFTER that file must also cover that many
// days at the logging interval. A device that was switched off for a while
// therefore keeps its readings longer, never shorter.
static bool oldest_segment_expired(uint32_t now_epoch) {
  const uint32_t keep_sec = LOG_KEEP_DAYS * 86400UL;
  if (now_epoch == 0 || s_seg_first >= s_seg_last) return false;
  if ((uint64_t)s_unsynced_count * log_interval_sec() < keep_sec) return false;   // cheap check first
  uint32_t newest = 0, here = 0;
  read_segment(s_seg_first, [&](const RowFields &r) -> bool {
    if (r.seq > s_acked_seq) here++;
    if (r.epoch > newest) newest = r.epoch;
    return true;
  });
  uint32_t after = s_unsynced_count > here ? s_unsynced_count - here : 0;
  if ((uint64_t)after * log_interval_sec() < keep_sec) return false;
  return newest != 0 && now_epoch > newest && now_epoch - newest > keep_sec;
}

// Append one finished line (newline included) to the last file, or to a new one
// if that is full or ends in a torn line. Caller holds the log lock.
static bool write_line(const char *line, size_t n, uint32_t now_epoch) {
  File f;
  bool start_new = s_seg_first > s_seg_last || s_seg_closed;
  if (!start_new) {
    f = LittleFS.open(seg_path(s_seg_last), "a");
    if (!f) {
      start_new = true;
    } else if (f.size() >= LOG_SEGMENT_BYTES) {
      f.close();
      start_new = true;
    }
  }
  if (start_new) {
    // Once per file (about 2.5 days at 15 min) is often enough to look.
    while (oldest_segment_expired(now_epoch)) {
      if (!drop_oldest_segment("older than the limit")) break;
    }
    f = LittleFS.open(seg_path(s_seg_last + 1), "a");
    if (!f) return false;
    if (s_seg_first > s_seg_last) s_seg_first = s_seg_last + 1;
    s_seg_last++;
    s_seg_closed = false;
  }
  // flush() is where LittleFS really commits, and it cannot report an error, so
  // a full disk may only show up in the file's size.
  size_t before = f.size();
  bool ok = f.write((const uint8_t *)line, n) == n;
  f.flush();
  ok = ok && f.size() == before + n;
  f.close();
  if (!ok) s_seg_closed = true;   // part of the line may be there
  return ok;
}

bool append_next_row(RowFields &row) {
  if (!lock_log()) return false;
  // Out of space: the newest readings matter more than the oldest. If nothing
  // can be erased just now (the file is being read), the reserve kept by
  // is_buffer_full() still has room for this row.
  while (is_buffer_full()) {
    if (!drop_oldest_segment("storage full")) break;
  }
  bool ok = false;
  row.seq = s_last_seq + 1;
  char line[128];
  int n = format_row(row, line, sizeof(line) - 1);
  if (n > 0) {
    line[n++] = '\n';
    ok = write_line(line, n, row.epoch);
    // Once more, in a new file (write_line() closed this one). Nothing is erased
    // for it: a full storage was dealt with above, so this is a flash hiccup,
    // and that must not cost days of older readings.
    if (!ok) ok = write_line(line, n, row.epoch);
    if (ok) {
      s_unsynced_count++;
      advance_last_seq(row.seq);
    }
  }
  unlock_log();
  return ok;
}

bool apply_seq_base(uint64_t base) {
  if (!lock_log()) return false;
  bool ok = true;
  if (!s_state.isKey("rb_off")) {
    // Save the plan before touching a file; "rb_off" last, it makes the plan
    // valid. run_rebase() carries it out, now or after a power cut.
    uint64_t top = (s_seq_hwm > s_last_seq ? s_seq_hwm : s_last_seq) + base;
    ok = s_state.putULong64("rb_hwm", top + SEQ_HWM_STRIDE) > 0 &&
         s_state.putUInt("rb_first", s_seg_first) > 0 &&
         s_state.putUInt("rb_last", s_seg_last) > 0 &&
         s_state.putULong64("rb_off", base) > 0;
    if (ok) {
      // The counter moves now, so rows logged from here on are above the
      // renumbered ones whatever happens next.
      s_last_seq = top;
      reserve_rebase_files();
    }
  }
  ok = ok && run_rebase();
  // Skip the numbers whose files are gone now.
  while (s_seg_first < s_seg_last && !LittleFS.exists(seg_path(s_seg_first))) s_seg_first++;
  unlock_log();
  return ok;
}

uint32_t row_count() {
  return s_unsynced_count;
}

uint32_t current_unsynced_count() {
  return s_unsynced_count;
}

uint64_t snapshot_max_seq() {
  return s_last_seq;
}

uint32_t stream_rows_up_to(uint64_t max_seq, std::function<bool(const RowFields &)> cb) {
  uint32_t emitted = 0;
  for (uint32_t n = s_seg_first; n <= s_seg_last; ++n) {
    bool go_on = read_segment(n, [&](const RowFields &r) -> bool {
      if (r.seq <= s_acked_seq) return true;
      if (r.seq > max_seq) return false;   // rows are in seq order
      if (!cb(r)) return false;
      emitted++;
      return true;
    });
    if (!go_on) break;
  }
  return emitted;
}

bool truncate_up_to(uint64_t acked_seq) {
  if (!lock_log()) return false;
  if (acked_seq > s_last_seq) acked_seq = s_last_seq;   // never skip rows still to come
  // Count the rows this ack clears, and find the first file it does not cover.
  uint32_t cleared = 0;
  uint32_t keep = s_seg_first;
  for (; keep <= s_seg_last; ++keep) {
    bool all = read_segment(keep, [&](const RowFields &r) -> bool {
      if (r.seq > acked_seq) return false;
      if (r.seq > s_acked_seq) cleared++;
      return true;
    });
    if (!all) break;
  }
  while (s_seg_first < keep) {
    String path = seg_path(s_seg_first);
    if (LittleFS.exists(path) && !LittleFS.remove(path)) {
      // Still being read; the next ack deletes it.
      LOG_PRINTF("[storage] %s is in use, deleting it later\n", path.c_str());
      break;
    }
    s_seg_first++;
  }
  bool ok = true;
  if (s_seg_first > s_seg_last) {
    s_seg_closed = false;
  } else if (acked_seq > s_acked_seq) {
    // Sent rows remain in a file: remember how far instead of rewriting it.
    s_acked_seq = acked_seq;
    ok = s_state.putULong64("ack", acked_seq) > 0;
  }
  s_unsynced_count = s_unsynced_count > cleared ? s_unsynced_count - cleared : 0;
  unlock_log();
  return ok;
}

// ---- Serial helpers ---------------------------------------------------------

void dump_log_to_serial() {
  LOG_PRINTLN("---BEGIN LOG---");
  for (uint32_t n = s_seg_first; n <= s_seg_last; ++n) {
    String path = seg_path(n);
    if (!LittleFS.exists(path)) continue;
    File f = LittleFS.open(path, "r");
    if (!f) continue;
    while (f.available()) LOG_WRITE(f.read());
    f.close();
  }
  LOG_PRINTLN("---END LOG---");
}

void dump_boots_to_serial() {
  BootRecord recs[MAX_BOOT_HISTORY];
  size_t n = get_boot_history(recs, MAX_BOOT_HISTORY);
  LOG_PRINTF("[storage] current boot_id=%u, history has %u records\n",
                s_boot_id, (unsigned)n);
  for (size_t i = 0; i < n; ++i) {
    LOG_PRINTF("  boot %u: %u sec\n", recs[i].boot_id, recs[i].duration_sec);
  }
}

void clear_log() {
  if (!lock_log()) return;
  for (; s_seg_first <= s_seg_last; ++s_seg_first) LittleFS.remove(seg_path(s_seg_first));
  s_seg_closed = false;
  s_unsynced_count = 0;
  unlock_log();
  LOG_PRINTLN("[storage] log cleared");
}

void erase_all_nvs() {
  s_cfg.clear();
  s_state.clear();
  LOG_PRINTLN("[storage] NVS erased (cfg + state namespaces)");
}

static volatile bool s_factory_reset_requested = false;
void request_factory_reset() { s_factory_reset_requested = true; }
bool consume_factory_reset_request() {
  if (!s_factory_reset_requested) return false;
  s_factory_reset_requested = false;
  return true;
}

}  // namespace storage
