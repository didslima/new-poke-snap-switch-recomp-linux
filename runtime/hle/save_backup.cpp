// SPDX-License-Identifier: MIT
// Whole-save backups (see save_backup.h).
#include "save_backup.h"

#include <algorithm>
#include <chrono>
#include <thread>
#include <cctype>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#ifndef _WIN32
#include <unistd.h>
#endif

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "hle.h"
#include "hle_config.h"
#include "profiles.h"
#include "save_gen.h"

namespace hle {
namespace savebackup {

namespace fs = std::filesystem;
namespace sg = hle::savegen;

static fs::path P(const std::string& s) { return fs::u8path(s); }
static std::string S(const fs::path& p) { auto u = p.u8string(); return std::string(u.begin(), u.end()); }

int keep_count() {
  if (const char* e = std::getenv("SNAP_SAVE_BACKUP_KEEP")) if (*e) return std::max(0, std::min(1000, std::atoi(e)));
  const int c = config().save_backup_keep;
  return c < 0 ? kDefaultKeep : std::min(c, 1000);
}

std::string backup_root(const std::string& save_root) {
  fs::path p = P(save_root);
  while (!p.empty() && (p.filename().empty() || p.filename() == ".")) p = p.parent_path();   // trailing slash
  if (p.filename() == "save") return S(p.parent_path() / "backup");
  return S(p) + "-backup";
}

// "20261115-231045-launch": 15 characters of stamp, then the reason.
static bool parse_name(const std::string& n, std::string* reason, int64_t* when) {
  if (n.size() < 17 || n[8] != '-' || n[15] != '-') return false;
  for (int i = 0; i < 15; ++i) if (i != 8 && !std::isdigit((unsigned char)n[(size_t)i])) return false;
  const std::string r = n.substr(16);
  if (r != "launch" && r != "import" && r != "restore") return false;
  {   // a real date and time, not just digits
    const int mo = std::atoi(n.substr(4, 2).c_str()), d = std::atoi(n.substr(6, 2).c_str());
    const int h = std::atoi(n.substr(9, 2).c_str()), mi = std::atoi(n.substr(11, 2).c_str()), se = std::atoi(n.substr(13, 2).c_str());
    if (mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || se > 60) return false;
  }
  std::tm t{};
  t.tm_year = std::atoi(n.substr(0, 4).c_str()) - 1900;
  t.tm_mon = std::atoi(n.substr(4, 2).c_str()) - 1;
  t.tm_mday = std::atoi(n.substr(6, 2).c_str());
  t.tm_hour = std::atoi(n.substr(9, 2).c_str());
  t.tm_min = std::atoi(n.substr(11, 2).c_str());
  t.tm_sec = std::atoi(n.substr(13, 2).c_str());
  t.tm_isdst = -1;
  if (reason) *reason = r;
  if (when) *when = (int64_t)std::mktime(&t);
  return true;
}

static std::string stamp_now(const char* reason) {
  std::time_t tt = std::time(nullptr);
  std::tm t{};
#ifdef _WIN32
  localtime_s(&t, &tt);
#else
  localtime_r(&tt, &t);
#endif
  char b[40];
  std::strftime(b, sizeof b, "%Y%m%d-%H%M%S", &t);
  return std::string(b) + "-" + reason;
}

static int64_t tree_bytes(const fs::path& d) {
  int64_t n = 0;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(d, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code e2;
    if (it->is_regular_file(e2)) n += (int64_t)it->file_size(e2);
  }
  return n;
}

// uid folder name -> committed generation, for every user folder of a save root
static std::vector<std::pair<std::string, uint64_t>> generations(const fs::path& root) {
  std::vector<std::pair<std::string, uint64_t>> v;
  std::error_code ec;
  for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code e2;
    uint64_t n = 0;
    if (it->is_directory(e2) && sg::committed_gen(it->path(), &n)) v.emplace_back(it->path().filename().string(), n);
  }
  std::sort(v.begin(), v.end());
  return v;
}

std::vector<Entry> list(const std::string& save_root) {
  std::vector<Entry> out;
  std::error_code ec;
  const fs::path br = P(backup_root(save_root));
  for (fs::directory_iterator it(br, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code e2;
    if (!it->is_directory(e2)) continue;
    Entry e;
    e.folder = it->path().filename().string();
    if (!parse_name(e.folder, &e.reason, &e.when)) continue;   // .tmp folders and anything else are not ours to list
    e.bytes = tree_bytes(it->path());
    e.valid = !generations(it->path()).empty();   // a loadable save inside; a folder cut short or damaged from outside is listed, but is not a backup
    out.push_back(e);
  }
  std::sort(out.begin(), out.end(), [](const Entry& a, const Entry& b) { return a.folder > b.folder; });
  return out;
}

// Retention for one kind: "launch" backups keep the newest `keep`; the import/restore (safety) kind keeps at least kSafetyKeep, so launches, whose
// default is small, can never push out the copy taken before a destructive step. One kind never prunes the other. Only backups that hold a loadable
// save are counted and deleted: with keep >= 1 the newest valid backup of a kind always stays, and a damaged folder is never counted as a backup nor
// deleted here (it holds nothing a restore could use, but it is the user's file; restore() refuses it).
static void prune(const std::string& save_root, int keep, bool safety_kind) {
  keep = std::max(1, keep);
  if (safety_kind) keep = std::max(keep, kSafetyKeep);
  int n = 0;
  std::error_code ec;
  for (const Entry& e : list(save_root)) {   // newest first
    if ((e.reason != "launch") != safety_kind) continue;
    if (!e.valid) continue;
    if (++n <= keep) continue;
    const fs::path d = P(backup_root(save_root)) / e.folder;
    fs::remove_all(d, ec);
    log("save backup: removed the oldest %s backup %s (keeping %d)", safety_kind ? "safety" : "launch", e.folder.c_str(), keep);
  }
}

static TestHooks g_hooks;
void set_test_hooks(const TestHooks& h) { g_hooks = h; }

static std::string human_bytes(uint64_t b) {
  char t[40];
  if (b >= (1ull << 30)) std::snprintf(t, sizeof t, "%.1f GB", (double)b / (double)(1ull << 30));
  else std::snprintf(t, sizeof t, "%.1f MB", (double)b / (double)(1ull << 20));
  return t;
}

uint64_t estimate_backup_bytes(const std::string& save_root) {
  const fs::path root = P(save_root);
  uint64_t n = 0;
  for (const auto& g : generations(root)) n += (uint64_t)tree_bytes(sg::gen_dir(root / P(g.first), g.second));
  std::error_code ec;
  if (fs::is_directory(root / "photos_hd", ec)) n += (uint64_t)tree_bytes(root / "photos_hd");
  return n;
}

static bool free_space(const fs::path& dir, uint64_t* avail) {
  if (g_hooks.free_space) return g_hooks.free_space(S(dir), avail);
  std::error_code ec;
  const fs::space_info si = fs::space(dir, ec);
  if (ec || si.available == (uintmax_t)-1) return false;   // unknown: do not guess
  *avail = (uint64_t)si.available;
  return true;
}

// The finished copy against the live save: every user folder is there with a loadable generation, and each copied generation is the size of its source.
static bool verify_backup_copy(const fs::path& live_root, const fs::path& copy, std::string* err) {
  const auto got = generations(copy);
  if (got.empty()) { *err = "the copy holds no loadable save generation"; return false; }
  for (const auto& w : generations(live_root)) {
    bool have = false;
    for (const auto& g : got) if (g.first == w.first) have = true;
    if (!have) { *err = "the copy has no user folder " + w.first; return false; }
  }
  for (const auto& g : got) {
    const fs::path src = sg::gen_dir(live_root / P(g.first), g.second);
    std::error_code ec;
    if (sg::gen_valid(live_root / P(g.first), g.second) && fs::is_directory(src, ec) && tree_bytes(src) != tree_bytes(sg::gen_dir(copy / P(g.first), g.second))) {
      *err = "the copy of generation " + std::to_string(g.second) + " of " + g.first + " does not match its source";
      return false;
    }
  }
  return true;
}

// Names of the folders a backup is built in: "<stamp>-<kind>.<token>.tmp" (token: 1 to 16 lowercase hex digits, different for every copy, so two
// starts never share one), or the older "<stamp>-<kind>.tmp". Anything else ending in ".tmp" is somebody else's and is never touched.
static bool parse_tmp_name(const std::string& n) {
  if (n.size() < 5 || n.compare(n.size() - 4, 4, ".tmp") != 0) return false;
  std::string s = n.substr(0, n.size() - 4);
  const size_t dot = s.rfind('.');
  if (dot != std::string::npos) {
    const std::string tok = s.substr(dot + 1);
    if (tok.empty() || tok.size() > 16 || tok.find_first_not_of("0123456789abcdef") != std::string::npos) return false;
    s.resize(dot);
  }
  return parse_name(s, nullptr, nullptr);
}

// The newest modification time anywhere in a folder tree: a copy that is still running keeps writing files, so this stays recent while it works (a
// folder's own time only changes when an entry is added, and one big file can take long). Unreadable = treated as "now": when in doubt, leave it.
static fs::file_time_type newest_mtime(const fs::path& d) {
  std::error_code ec;
  fs::file_time_type best = fs::last_write_time(d, ec);
  if (ec) return fs::file_time_type::clock::now();
  for (fs::recursive_directory_iterator it(d, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code e2;
    const auto t = fs::last_write_time(it->path(), e2);
    if (e2) return fs::file_time_type::clock::now();
    if (t > best) best = t;
  }
  if (ec) return fs::file_time_type::clock::now();
  return best;
}

constexpr auto kStaleTmpAge = std::chrono::hours(1);

// A copy cut short by a kill leaves its ".tmp" folder; nobody finishes it. Only our own naming, only when nothing inside has been written for an
// hour (a start in another process may be copying right now), and never a link.
static void remove_stale_tmp(const fs::path& br) {
  std::error_code ec;
  for (fs::directory_iterator it(br, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code e2;
    const std::string n = it->path().filename().string();
    if (!parse_tmp_name(n)) continue;
    const auto st = fs::symlink_status(it->path(), e2);
    if (e2 || st.type() != fs::file_type::directory) continue;
    if (fs::file_time_type::clock::now() - newest_mtime(it->path()) < kStaleTmpAge) continue;
    fs::remove_all(it->path(), e2);
    log("save backup: removed the unfinished copy %s", n.c_str());
  }
}

// A new empty folder for one copy, created atomically (create_directory fails when the name is taken), never one another process owns.
static fs::path create_unique_tmp(const fs::path& br, const std::string& name, std::error_code& ec) {
  static std::atomic<unsigned> counter{0};
  std::random_device rd;
  for (int i = 0; i < 64; i++) {
#ifdef _WIN32
    const unsigned long long pid = (unsigned long long)GetCurrentProcessId();
#else
    const unsigned long long pid = (unsigned long long)::getpid();
#endif
    const uint32_t tok = (uint32_t)rd() ^ (uint32_t)(pid * 2654435761u) ^ (counter.fetch_add(1) * 40503u) ^ (uint32_t)std::chrono::steady_clock::now().time_since_epoch().count();
    char t[16];
    std::snprintf(t, sizeof t, "%08x", tok);
    const fs::path p = br / (name + "." + t + ".tmp");
    ec.clear();
    if (fs::create_directory(p, ec)) return p;
    if (ec) return fs::path();
  }
  ec = std::make_error_code(std::errc::file_exists);
  return fs::path();
}

// A save looks damaged when a user folder with generations has none the game could load (a torn or missing CURRENT with no valid
// generation behind it), or when CURRENT names a generation that is not valid and a scan would load an older one. A kill mid-commit is
// not damage: the leftover CURRENT.tmp or the newer unpublished generation are handled by the mount (runtime/hle/save_gen.h).
bool save_flagged(const std::string& save_root, std::string* why) {
  namespace sfs = std::filesystem;
  const sfs::path root = sfs::u8path(save_root);
  std::error_code ec;
  for (sfs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code e1;
    if (!it->is_directory(e1) || e1) continue;
    const sfs::path uid = it->path();
    const bool has_ptr = sfs::exists(uid / "CURRENT", e1) || sfs::exists(uid / "CURRENT.tmp", e1);
    const bool has_gens = sfs::is_directory(uid / "gens", e1) && sfs::directory_iterator(uid / "gens", e1) != sfs::directory_iterator();
    if (!has_ptr && !has_gens) continue;   // not a save folder, or an empty one
    uint64_t n = 0;
    bool pointed = false;
    if (!sg::committed_gen(uid, &n, &pointed)) { if (why) *why = "no complete save generation"; return true; }
    uint64_t p = 0;
    if (sg::read_pointer_file(uid / "CURRENT", &p) && !sg::gen_valid(uid, p) && !pointed) {
      if (why) *why = "the save pointer names an incomplete generation";
      return true;
    }
  }
  return false;
}

bool make(const std::string& save_root, const char* reason, std::string* made, std::string* err, int keep) {
  if (made) made->clear();
  if (keep < 0) keep = keep_count();
  if (keep == 0 || save_root.empty()) return true;
  std::string e2;
  std::string& E = err ? *err : e2;
  if (!profiles::looks_like_save(save_root)) return true;   // nothing saved yet
  const auto live = generations(P(save_root));
  if (live.empty()) return true;
  const auto have = list(save_root);
  if (!have.empty() && generations(P(backup_root(save_root)) / have.front().folder) == live) return true;   // the newest copy is current
  std::error_code ec;
  const fs::path br = P(backup_root(save_root));
  fs::create_directories(br, ec);
  if (ec) { E = "cannot create " + S(br) + ": " + ec.message(); return false; }
  std::string name = stamp_now(reason);
  fs::path fin = br / name;
  if (fs::exists(fin, ec)) return true;   // one taken this second for the same reason already
  remove_stale_tmp(br);
  {   // do not start a copy the disk clearly cannot hold; nothing is deleted to make room (retention is the only thing that deletes)
    const uint64_t need = estimate_backup_bytes(save_root);
    const uint64_t margin = std::max<uint64_t>(need / 10, 16ull << 20);
    uint64_t avail = 0;
    if (free_space(br, &avail) && avail < need + margin) {
      E = "not enough free space for a backup: it needs about " + human_bytes(need + margin) + " and " + human_bytes(avail) + " is free in " + S(br) +
          ". Nothing was copied and the save was not touched. Free some space, or lower save_backup_keep (docs/save-backups.md)";
      return false;
    }
  }
  const fs::path tmp = create_unique_tmp(br, name, ec);
  if (tmp.empty()) { E = "cannot create a folder for the copy in " + S(br) + ": " + ec.message(); return false; }
  if (!profiles::copy_consistent(save_root, S(tmp), &E)) {
    fs::remove_all(tmp, ec);
    if (E.empty()) E = "the copy failed";
    return false;
  }
  if (g_hooks.after_copy) g_hooks.after_copy(S(tmp));
  std::string verr;
  if (!verify_backup_copy(P(save_root), tmp, &verr)) {   // before it gets a final name, and before any older backup is touched
    fs::remove_all(tmp, ec);
    E = "the new backup did not verify, so it was thrown away: " + verr;
    return false;
  }
  fs::rename(tmp, fin, ec);
  if (ec) {
    std::error_code e3;
    fs::remove_all(tmp, e3);
    if (fs::is_directory(fin, e3)) return true;   // another start finished a backup with this name a moment ago: that one stands, ours is dropped
    E = "cannot finish " + name + ": " + ec.message();
    return false;
  }
  if (made) *made = name;
  prune(save_root, keep, std::strcmp(reason, "launch") != 0);
  return true;
}

std::string describe(const Entry& e) {
  const char* why = e.reason == "launch" ? "at start" : e.reason == "import" ? "before an import" : "before a restore";
  return profiles::format_time(e.when) + " (" + why + ")";
}

bool restore(const std::string& save_root, const std::string& folder, saveport::Report* rep, std::string* err, bool* refused_running) {
  std::string e2;
  std::string& E = err ? *err : e2;
  if (refused_running) *refused_running = false;
  if (folder.find_first_of("/\\") != std::string::npos || !parse_name(folder, nullptr, nullptr)) { E = "That is not one of the backups."; return false; }
  const fs::path src = P(backup_root(save_root)) / folder;
  std::error_code ec;
  if (!fs::is_directory(src, ec)) { E = "That backup is gone."; return false; }
  const auto gens = generations(src);
  if (gens.empty()) { E = "That backup holds no save."; return false; }
  std::string made, be;
  if (!make(save_root, "restore", &made, &be, std::max(1, keep_count()))) {   // a restore is the one case that always keeps a safety copy
    E = "The current save could not be backed up first (" + be + "), so nothing was changed.";
    return false;
  }
  bool all = true;
  for (const auto& g : gens) {
    saveport::Report r;
    std::string ie;
    bool running = false;
    if (!saveport::import_save(S(sg::gen_dir(src / P(g.first), g.second)), save_root, g.first, &r, &ie, &running)) {
      if (refused_running && running) *refused_running = true;
      E = ie;
      all = false;
      break;
    }
    if (rep) *rep = r;
  }
  return all;
}

static fs::path pending_file(const std::string& save_root) { return P(backup_root(save_root)) / "restore.pending"; }

bool queue_restore(const std::string& save_root, const std::string& folder, std::string* err) {
  std::string e2;
  std::string& E = err ? *err : e2;
  if (folder.find_first_of("/\\") != std::string::npos || !parse_name(folder, nullptr, nullptr)) { E = "That is not one of the backups."; return false; }
  std::error_code ec;
  if (!fs::is_directory(P(backup_root(save_root)) / folder, ec)) { E = "That backup is gone."; return false; }
  fs::create_directories(P(backup_root(save_root)), ec);
  const fs::path tmp = pending_file(save_root).string() + ".tmp";
  { std::ofstream f(tmp, std::ios::binary | std::ios::trunc); f << folder << "\n"; f.flush(); if (!f.good()) { E = "Could not write the restore request."; return false; } }
  fs::rename(tmp, pending_file(save_root), ec);
  if (ec) { fs::remove(tmp, ec); E = "Could not write the restore request."; return false; }
  return true;
}

std::string queued_restore(const std::string& save_root) {
  std::ifstream f(pending_file(save_root), std::ios::binary);
  std::string s;
  if (!f || !std::getline(f, s)) return "";
  while (!s.empty() && (s.back() == '\r' || s.back() == ' ')) s.pop_back();
  return s;
}

void cancel_queued_restore(const std::string& save_root) { std::error_code ec; fs::remove(pending_file(save_root), ec); }

// Linux keeps the request until the restore has succeeded (a failure, a game still closing, or a kill in the middle leaves it for the next start; the
// restore itself publishes a new generation atomically and takes a safety backup first, so a retry is safe). The Windows build keeps upstream's
// "one try" (the request is removed before the attempt), unchanged.
#ifdef _WIN32
constexpr bool kKeepRequestUntilDone = false;
#else
constexpr bool kKeepRequestUntilDone = true;
#endif

void apply_queued_restore() {
  const std::string root = config().save_root;
  const std::string name = queued_restore(root);
  if (name.empty()) return;
  if (!kKeepRequestUntilDone) cancel_queued_restore(root);   // one try: a restore that fails must not run again at every start
  std::string err;
  bool running = false;
  saveport::Report rep;
  bool ok = false;
  for (int i = 0; i < 12; i++) {   // the game that asked for the restart may still be closing: wait up to ~6 s for its save lock
    running = false;
    ok = restore(root, name, &rep, &err, &running);
    if (ok || !running) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(500));   // the loop below must really wait on every OS (it did nothing off Windows)
  }
  if (ok) {
    if (kKeepRequestUntilDone) cancel_queued_restore(root);   // only now
    log("save restore: %s put back as a new generation (the previous save is kept as an older generation and as a restore backup)", name.c_str());
  } else if (kKeepRequestUntilDone) {
    log("save restore: FAILED for %s: %s (the save was not changed; the request stays for the next start. Remove %s to drop it)", name.c_str(), err.c_str(),
        S(pending_file(root)).c_str());
  } else {
    log("save restore: FAILED for %s: %s (the save was not changed)", name.c_str(), err.c_str());
  }
}

void backup_at_launch() {
  const char* sd = std::getenv("SNAP_SAVE_DIR");
  const char* force = std::getenv("SNAP_SAVE_BACKUP");
  if (sd && *sd && !(force && *force == '1')) return;   // test runs keep their own folders
  const int keep = keep_count();
  if (keep == 0) { log("save backup: off (save_backup_keep 0)"); return; }
  const std::string root = config().save_root;
  std::string made, err;
  if (!make(root, "launch", &made, &err, keep)) { log("save backup: FAILED for %s: %s (the game starts anyway; the save was not changed)", root.c_str(), err.c_str()); return; }
  const size_t n = list(root).size();
  if (!made.empty()) log("save backup: %s (%zu kept, newest %d per kind)", made.c_str(), n, keep);
  else log("save backup: nothing new to copy (%zu kept)", n);
}

}  // namespace savebackup
}  // namespace hle
