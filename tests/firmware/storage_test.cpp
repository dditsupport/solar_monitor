// The real storage.cpp on a fake flash: full storage, 60-day limit, power cuts
// at every kind of flash operation. Built and run by run.sh.
#include "fake_flash.h"
#include <map>
#include <sys/mman.h>
#include <sys/wait.h>
#include "storage.cpp"
#include "time.h"

static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { if (++fails < 6) { printf("FAIL " __VA_ARGS__); printf("\n"); } } } while (0)

// What really happened, kept outside the "device" so it survives a power cut.
constexpr uint32_t MAX_ROWS = 20000;
constexpr uint64_t SERVER_HAS = 500;   // seqs the server holds from before
struct Truth {
  uint32_t next_id;                    // each row carries its id in sec_since_boot
  uint64_t seq[MAX_ROWS];              // seq it was given
  bool logged[MAX_ROWS];               // append_next_row() returned true
  bool sent[MAX_ROWS];                 // the ack was applied (truncate returned true)
  bool sending[MAX_ROWS];              // the ack was being applied
  bool before_shift[MAX_ROWS];         // logged before the renumbering was planned
};
static Truth *T;
static int *g_child_fails;             // survives fresh_flash()

static void fresh_flash(const char *name) {
  g_root = std::string(getenv("STORAGE_TMP")) + "/" + name;
  sfs::remove_all(g_root);
  memset(T, 0, sizeof *T);
}
// Run `f` as one power-on of the device. Returns true if the power was cut.
static bool power_on(const std::function<void()> &f, long cut = -1, long fail = -1) {
  fflush(stdout);
  pid_t p = fork();
  if (p == 0) {
    fails = 0; srand(cut * 31 + fail * 7 + T->next_id);
    g_op = 0; g_cut_at = cut; g_fail_at = fail;
    f();
    *g_child_fails += fails; fflush(stdout); _exit(0);
  }
  int st; waitpid(p, &st, 0);
  bool was_cut = WIFEXITED(st) && WEXITSTATUS(st) == POWER_CUT;
  CHECK(was_cut || (WIFEXITED(st) && WEXITSTATUS(st) == 0), "crashed, status %d", st);
  return was_cut;
}
static bool log_row(uint32_t epoch = 0) {
  uint32_t id = T->next_id++;
  storage::RowFields r{};
  r.boot_id = storage::boot_id(); r.sec_since_boot = id; r.epoch = epoch;
  r.V = 233.5f; r.I = 7.123f; r.P = 1851.9f; r.Wh = 1191554.0f; r.PF = 0.99f; r.Hz = 50.0f;
  T->before_shift[id] = storage::seq_fresh() && !storage::s_state.isKey("rb_off");
  bool ok = storage::append_next_row(r);
  if (ok) { T->seq[id] = r.seq; T->logged[id] = true; }
  return ok;
}
static void upload(uint32_t batch) {
  std::vector<uint32_t> ids; uint64_t top = 0;
  storage::stream_rows_up_to(storage::snapshot_max_seq(), [&](const storage::RowFields &r) {
    if (ids.size() >= batch) return false;
    ids.push_back(r.sec_since_boot); top = r.seq; return true;
  });
  if (ids.empty()) return;
  for (uint32_t i : ids) T->sending[i] = true;
  bool ok = storage::truncate_up_to(top);
  for (uint32_t i : ids) { T->sending[i] = !ok; if (ok) T->sent[i] = true; }
}
static void renumber() {
  storage::apply_seq_base(SERVER_HAS);
}
// Everything logged and not uploaded is there, once, in order, right seq.
static void verify(const char *when) {
  uint64_t last = 0; uint32_t n = 0;
  std::vector<int> seen(MAX_ROWS);
  storage::stream_rows_up_to(UINT64_MAX, [&](const storage::RowFields &r) {
    uint32_t id = r.sec_since_boot;
    n++; seen[id]++;
    CHECK(r.seq > last, "%s: seq %llu after %llu", when, (unsigned long long)r.seq, (unsigned long long)last);
    last = r.seq;
    CHECK(!T->sent[id], "%s: uploaded row %u is back", when, id);
    if (T->logged[id]) {
      uint64_t want = T->seq[id] + (!storage::seq_fresh() && T->before_shift[id] ? SERVER_HAS : 0);
      CHECK(r.seq == want, "%s: row %u has seq %llu, want %llu", when, id, (unsigned long long)r.seq, (unsigned long long)want);
    }
    return true;
  });
  for (uint32_t i = 0; i < T->next_id; ++i)
    if (T->logged[i] && !T->sent[i] && !T->sending[i]) CHECK(seen[i] == 1, "%s: unsent row %u found %d times", when, i, seen[i]);
  CHECK(n == storage::current_unsynced_count(), "%s: %u rows, counter says %u", when, n, storage::current_unsynced_count());
  CHECK(storage::last_seq() >= last, "%s: counter below the last row", when);
}

int main() {
  char *shared = (char *)mmap(nullptr, sizeof(Truth) + 64, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  g_child_fails = (int *)shared;
  T = (Truth *)(shared + 64);

  // Storage full, never uploaded: logging goes on, the oldest go, no gaps.
  fresh_flash("full");
  power_on([] {
    storage::begin();
    for (int i = 0; i < 15000; ++i) CHECK(log_row(), "row %d not logged on a full storage", i);
    uint32_t first = 0, n = 0;
    storage::stream_rows_up_to(UINT64_MAX, [&](const storage::RowFields &r) {
      if (!n++) first = r.sec_since_boot;
      CHECK(r.sec_since_boot == first + n - 1, "gap at row %u", r.sec_since_boot);
      return true;
    });
    CHECK(first + n == 15000 && n > 6000 && n == storage::current_unsynced_count(), "kept %u rows from %u", n, first);
    printf("full storage: 15000 rows logged, newest %u kept (%.0f days at 15 min)\n", n, n / 96.0);
    // Clearing needs no free space: all of it uploads, 25 rows at a time.
    int rounds = 0;
    while (storage::current_unsynced_count() && rounds++ < 2000) upload(25);
    CHECK(rounds == (int)((n + 24) / 25), "%d uploads for %u rows", rounds, n);
    CHECK(sfs::is_empty(host(LOG_DIR)), "files left after everything was uploaded");
  });

  // 60 days, at one row per 15 minutes.
  fresh_flash("days");
  power_on([] {
    storage::begin();
    uint32_t t = 1790000000, first = 0;
    for (int i = 0; i < 6600; ++i) log_row(t += 900);
    storage::stream_rows_up_to(UINT64_MAX, [&](const storage::RowFields &r) { first = r.epoch; return false; });
    double days = (t - first) / 86400.0;
    CHECK(days >= 60 && days < 66, "oldest kept row is %.1f days old", days);
    printf("60-day limit: oldest kept reading is %.1f days old\n", days);
  });
  fresh_flash("clock");
  power_on([] {
    storage::begin();
    uint32_t t = 1790000000;
    for (int i = 0; i < 3000; ++i) log_row(t += 900);
    for (int i = 0; i < 500; ++i) log_row(t + 400 * 86400u);   // the clock jumps a year ahead
    CHECK(storage::current_unsynced_count() == 3500, "a wrong clock erased readings");
  });

  // Power cuts at random moments of normal life: log, upload, renumber once.
  int cuts = 0, runs = 0;
  for (int round = 0; round < 60; ++round) {
    fresh_flash("cut");
    srand(round);
    for (int life = 0; life < 12; ++life) {
      long cut = 1 + rand() % (life == 5 ? 60 : 400);
      int mix = 1 + rand() % 40;
      runs++;
      cuts += power_on([&] {
        storage::begin();
        verify("after a power cut");
        if (life >= 5 && storage::seq_fresh()) renumber();
        for (int i = 0; i < 700; ++i) {
          if (rand() % mix) log_row();
          else if (!storage::seq_fresh()) upload(1 + rand() % 25);
        }
        verify("before power off");
      }, cut);
    }
    power_on([] { storage::begin(); verify("at the end"); });
  }
  printf("power cuts: %d in %d runs\n", cuts, runs);

  // Every single flash operation of a renumbering, cut and failing.
  long ops = 0;
  for (int mode = 0; mode < 2; ++mode) for (long at = 1; ; ++at) {
    fresh_flash("shift");
    power_on([] { storage::begin(); for (int i = 0; i < 900; ++i) log_row(); });
    bool hit = false;
    if (mode == 0) {
      hit = power_on([] { storage::begin(); g_op = 0; renumber(); }, at);
    } else {
      power_on([&] {
        storage::begin(); g_op = 0; renumber();
        for (int i = 0; i < 300; ++i) log_row();   // logging goes on meanwhile
        if (storage::seq_fresh()) renumber();
        CHECK(!storage::seq_fresh(), "renumbering did not finish on the second try");
        verify("after a failed renumbering");
      }, -1, at);
      hit = at < 40;
    }
    power_on([] {
      storage::begin();
      if (storage::seq_fresh()) renumber();
      for (int i = 0; i < 10; ++i) log_row();
      verify("renumbered");
    });
    if (!hit) break;
    ops++;
  }
  printf("renumbering: cut or failed at each of %ld operations\n", ops);

  fails += *g_child_fails;
  printf("storage: %d failure(s)\n", fails);
  return fails != 0;
}
