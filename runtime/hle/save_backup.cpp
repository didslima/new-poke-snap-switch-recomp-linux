// SPDX-License-Identifier: MIT
// Whole-save backups (see save_backup.h).
#include "save_backup.h"

#include <algorithm>
#include <cerrno>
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
#include <map>
#include <random>
#include <set>
#include <vector>
#ifndef _WIN32
#include <unistd.h>
#endif

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#endif

#include "hle.h"
#include "hle_config.h"
#include "profiles.h"
#include "save_gen.h"
#include "save_port.h"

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

// ---- integrity (docs/save-backups.md "What counts as a good backup") -----------------------------------------------------------------------------

constexpr const char* kManifestName = "BACKUP.manifest";
constexpr uint64_t kSmallFile = 4096;   // files up to this size (CURRENT, the .ok markers, small saves) are checksummed on every inspection, not only a deep one

// A fast, non-cryptographic checksum of a file (8 bytes per step): it detects truncation, a torn write and bit rot, not tampering.
static bool hash_file(const fs::path& p, uint64_t* h, uint64_t* size) {
  std::ifstream f(p, std::ios::binary);
  if (!f) return false;
  std::vector<char> buf(1u << 20);
  uint64_t x = 0x9E3779B97F4A7C15ull, total = 0;
  while (f) {
    f.read(buf.data(), (std::streamsize)buf.size());
    const size_t n = (size_t)f.gcount();
    if (!n) break;
    total += n;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) { uint64_t w; std::memcpy(&w, &buf[i], 8); x = (x ^ w) * 0xff51afd7ed558ccdull; x ^= x >> 32; }
    for (; i < n; i++) x = (x ^ (uint8_t)buf[i]) * 0x100000001b3ull;
  }
  if (f.bad()) return false;
  *h = x ^ (total * 0x9E3779B97F4A7C15ull);
  *size = total;
  return true;
}

// relative path (generic, UTF-8) -> size, for every regular file below `dir` except the manifest. false: the tree could not be read completely.
// A backup holds plain folders and plain files. A link (to a file or a folder, dangling or not), a pipe, a device: none of it is ours, and none is ever followed.
// true = the backup folder or something in it is not plain; *what says what.
static bool tree_has_odd_entry(const fs::path& dir, std::string* what) {
  std::error_code ec;
  if (fs::symlink_status(dir, ec).type() != fs::file_type::directory) { *what = "the backup folder is a link or not a folder"; return true; }
  for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {   // does not enter linked folders
    std::error_code e2;
    const fs::file_type t = fs::symlink_status(it->path(), e2).type();
    if (e2) { *what = "it could not be read completely"; return true; }
    if (t == fs::file_type::directory || t == fs::file_type::regular) continue;
    *what = S(it->path().lexically_relative(dir).generic_u8string()) + (t == fs::file_type::symlink ? " is a link, and a backup holds none" : " is not a plain file");
    return true;
  }
  if (ec) { *what = "it could not be read completely"; return true; }
  return false;
}

static bool file_sizes(const fs::path& dir, std::map<std::string, uint64_t>* out, bool skip_manifest) {
  std::error_code ec;
  for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code e2;
    if (fs::symlink_status(it->path(), e2).type() != fs::file_type::regular) continue;
    const std::string rel = S(it->path().lexically_relative(dir).generic_u8string());
    if (skip_manifest && rel == kManifestName) continue;
    const uint64_t n = (uint64_t)it->file_size(e2);
    if (e2) return false;
    (*out)[rel] = n;
  }
  return !ec;
}

struct ManFile { uint64_t size = 0, hash = 0; };
struct Manifest {
  std::map<std::string, ManFile> files;
  std::map<std::string, uint64_t> gens;   // uid folder -> committed generation
};

static bool write_manifest(const fs::path& dir, std::string* err) {
  std::string out = "SNAPBACKUP1\n";
  for (const auto& g : generations(dir)) out += "gen " + std::to_string(g.second) + " " + g.first + "\n";
  std::map<std::string, uint64_t> sizes;
  if (!file_sizes(dir, &sizes, true)) { *err = "the new backup could not be listed"; return false; }
  for (const auto& kv : sizes) {
    if (kv.first.find('\n') != std::string::npos || kv.first.find('\r') != std::string::npos) { *err = "a file name holds a line break: " + kv.first; return false; }
    uint64_t h = 0, n = 0;
    if (!hash_file(dir / fs::u8path(kv.first), &h, &n) || n != kv.second) { *err = "could not read " + kv.first + " back"; return false; }
    char b[48];
    std::snprintf(b, sizeof b, "file %llu %016llx ", (unsigned long long)n, (unsigned long long)h);
    out += b + kv.first + "\n";
  }
  out += "END " + std::to_string(sizes.size()) + "\n";
  std::ofstream f(dir / kManifestName, std::ios::binary | std::ios::trunc);
  f << out;
  f.flush();
  if (!f) { *err = "could not write the backup manifest"; return false; }
  return true;
}

// false with *why == "" when there is no manifest; false with a reason when it is there but unreadable
static bool read_manifest(const fs::path& dir, Manifest* m, std::string* why) {
  why->clear();
  std::ifstream f(dir / kManifestName, std::ios::binary);
  if (!f) return false;
  std::string line;
  if (!std::getline(f, line) || line != "SNAPBACKUP1") { *why = "its manifest is not one this version wrote"; return false; }
  bool end = false;
  size_t declared = 0;
  while (std::getline(f, line)) {
    if (end) { *why = "its manifest has text after the end"; return false; }
    if (line.rfind("gen ", 0) == 0) {
      const size_t sp = line.find(' ', 4);
      if (sp == std::string::npos) { *why = "its manifest is damaged"; return false; }
      m->gens[line.substr(sp + 1)] = std::strtoull(line.substr(4, sp - 4).c_str(), nullptr, 10);
    } else if (line.rfind("file ", 0) == 0) {
      unsigned long long size = 0, hash = 0;
      int used = 0;
      if (std::sscanf(line.c_str(), "file %llu %llx %n", &size, &hash, &used) < 2 || used <= 0 || (size_t)used >= line.size()) { *why = "its manifest is damaged"; return false; }
      m->files[line.substr((size_t)used)] = ManFile{size, hash};
    } else if (line.rfind("END ", 0) == 0) {
      end = true;
      declared = (size_t)std::strtoull(line.c_str() + 4, nullptr, 10);
    } else { *why = "its manifest is damaged"; return false; }
  }
  if (!end || declared != m->files.size()) { *why = "its manifest is cut short"; return false; }
  return true;
}

bool inspect(const std::string& backup_folder, bool deep, std::string* problem) {
  std::string dummy;
  std::string& why = problem ? *problem : dummy;
  why.clear();
  const fs::path dir = P(backup_folder);
  if (tree_has_odd_entry(dir, &why)) return false;   // before anything is read through it
  const auto gens = generations(dir);
  if (gens.empty()) { why = "it holds no loadable save"; return false; }
  Manifest m;
  std::string mwhy;
  if (!read_manifest(dir, &m, &mwhy)) {
    if (!mwhy.empty()) { why = mwhy; return false; }
    for (const auto& g : gens) {   // made before manifests existed: what the importer requires of a save
      std::string w;
      if (!saveport::check_generation_files(S(sg::gen_dir(dir / P(g.first), g.second)), &w)) { why = "generation " + std::to_string(g.second) + " of " + g.first + ": " + w; return false; }
    }
    return true;
  }
  std::map<std::string, uint64_t> have;
  if (!file_sizes(dir, &have, true)) { why = "it could not be read completely"; return false; }
  for (const auto& kv : m.files) {
    const auto it = have.find(kv.first);
    if (it == have.end()) { why = kv.first + " is missing"; return false; }
    if (it->second != kv.second.size) { why = kv.first + " is " + std::to_string(it->second) + " bytes, it was " + std::to_string(kv.second.size) + " when the backup was made"; return false; }
  }
  for (const auto& kv : have) if (!m.files.count(kv.first)) { why = kv.first + " was added after the backup was made"; return false; }
  std::map<std::string, uint64_t> now;
  for (const auto& g : gens) now[g.first] = g.second;
  if (now != m.gens) { why = "the generation markers no longer match the backup"; return false; }
  for (const auto& kv : m.files) {
    if (!deep && kv.second.size > kSmallFile) continue;
    uint64_t h = 0, n = 0;
    if (!hash_file(dir / fs::u8path(kv.first), &h, &n)) { why = kv.first + " cannot be read"; return false; }
    if (h != kv.second.hash || n != kv.second.size) { why = kv.first + " has changed since the backup was made"; return false; }
  }
  return true;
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
    e.valid = inspect(S(it->path()), false, &e.problem);   // intact (see save_backup.h); a folder cut short or damaged from outside is listed, but is not a backup
    out.push_back(e);
  }
  std::sort(out.begin(), out.end(), [](const Entry& a, const Entry& b) { return a.folder > b.folder; });
  return out;
}

// Retention for one kind: "launch" backups keep the newest `keep`; the import/restore (safety) kind keeps at least kSafetyKeep, so launches, whose
// default is small, can never push out the copy taken before a destructive step. One kind never prunes the other. Only backups that hold a loadable
// save are counted and deleted: with keep >= 1 the newest valid backup of a kind always stays, and a damaged folder is never counted as a backup nor
// deleted here (it holds nothing a restore could use, but it is the user's file; restore() refuses it).
// A backup folder that a restore is reading is held with a shared flock on the folder itself; retention takes the exclusive lock before it deletes one and skips
// the folder when it cannot (audit F-B: restoring the oldest of ten safety backups made a safety copy first, and that copy's retention deleted the very backup being
// restored). A lock belongs to the open file, so it works between processes and goes away with the process, whatever happens to it.
static int g_hooks_lock_errno = 0;   // tests only (set_test_lock_errno): makes every folder lock fail with this errno
enum class Pin { Held, Busy, Missing, Failed };   // Busy: another holder (contention). Missing: the folder is not there. Failed: this folder cannot be locked here (errno in `why`)
struct FolderLock {
  int fd = -1;
  FolderLock() = default;
  FolderLock(const FolderLock&) = delete;
  FolderLock& operator=(const FolderLock&) = delete;
  ~FolderLock() { release(); }
  void release() {
#ifndef _WIN32
    if (fd >= 0) ::close(fd);
#endif
    fd = -1;
  }
  Pin take(const fs::path& d, bool exclusive, std::string* why = nullptr) {
#ifndef _WIN32
    release();
    const int f = ::open(d.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (f < 0) {
      const int e = errno;
      if (why) *why = std::strerror(e);
      return e == ENOENT || e == ENOTDIR ? Pin::Missing : Pin::Failed;
    }
    if (g_hooks_lock_errno) { errno = g_hooks_lock_errno; }
    if (!g_hooks_lock_errno && ::flock(f, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0) { fd = f; return Pin::Held; }
    const int e = errno;
    ::close(f);
    if (e == EWOULDBLOCK || e == EAGAIN) return Pin::Busy;
    if (why) *why = std::strerror(e);
    return Pin::Failed;
#else
    (void)d; (void)exclusive; (void)why;
    return Pin::Held;
#endif
  }
};

// `fresh` is the backup this call just made and checked (its manifest was written from a read of every byte): it needs no second read.
// The quick check cannot see a changed byte in a large file, so before anything is deleted the backups that are to be KEPT are read in full: one that fails is not
// counted (it stays on disk for the player to look at, like any damaged backup) and the next older one takes its place. A backup that merely passed the quick check
// therefore never costs a fully verified one its place. The reading is only done when something is about to be deleted.
static void prune(const std::string& save_root, int keep, bool safety_kind, const std::string& fresh) {
  keep = std::max(1, keep);
  if (safety_kind) keep = std::max(keep, kSafetyKeep);
  std::vector<Entry> mine;
  for (const Entry& e : list(save_root))   // newest first
    if ((e.reason != "launch") == safety_kind && e.valid) mine.push_back(e);
  if ((int)mine.size() <= keep) return;
  int n = 0;
  std::error_code ec;
  for (const Entry& e : mine) {
    const fs::path d = P(backup_root(save_root)) / e.folder;
    if (n < keep) {
      std::string why;
      if (e.folder == fresh || inspect(S(d), true, &why)) { ++n; continue; }
      log("save backup: %s failed its full check (%s); it is kept aside for you to look at and does not count toward the %d kept", e.folder.c_str(), why.c_str(), keep);
      continue;
    }
    FolderLock held;
    std::string lw;
    const Pin got = held.take(d, true, &lw);
    if (got == Pin::Missing) continue;   // already gone
    if (got == Pin::Busy) { log("save backup: %s is in use by a restore, so it was not removed", e.folder.c_str()); continue; }
    if (got != Pin::Held) {   // cannot be locked here (a filesystem without flock, or no permission): never removed without the lock, and said so
      log("save backup: %s cannot be locked (%s), so it was NOT removed; retention cannot run on this folder until that is fixed", e.folder.c_str(), lw.c_str());
      continue;
    }
    fs::remove_all(d, ec);
    log("save backup: removed the oldest %s backup %s (keeping %d)", safety_kind ? "safety" : "launch", e.folder.c_str(), keep);
  }
}

static TestHooks g_hooks;
void set_test_lock_errno(int e) { g_hooks_lock_errno = e; }
void prune_for_test(const std::string& save_root, int keep, bool safety_kind) { prune(save_root, keep, safety_kind, ""); }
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

// The finished copy against the live save: every user folder is there with a loadable generation, and each copied generation has the same files, each
// of the same size, as its source.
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
    if (!sg::gen_valid(live_root / P(g.first), g.second) || !fs::is_directory(src, ec)) continue;
    std::map<std::string, uint64_t> a, b;
    if (!file_sizes(src, &a, false) || !file_sizes(sg::gen_dir(copy / P(g.first), g.second), &b, false) || a != b) {
      *err = "the copy of generation " + std::to_string(g.second) + " of " + g.first + " does not match its source (files or sizes differ)";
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
  if (!write_manifest(tmp, &verr)) { fs::remove_all(tmp, ec); E = "the new backup could not be sealed: " + verr; return false; }
  if (!inspect(S(tmp), false, &verr)) { fs::remove_all(tmp, ec); E = "the new backup did not pass its own check, so it was thrown away: " + verr; return false; }
  fs::rename(tmp, fin, ec);
  if (ec) {
    std::error_code e3;
    fs::remove_all(tmp, e3);
    if (fs::is_directory(fin, e3)) return true;   // another start finished a backup with this name a moment ago: that one stands, ours is dropped
    E = "cannot finish " + name + ": " + ec.message();
    return false;
  }
  if (made) *made = name;
  prune(save_root, keep, std::strcmp(reason, "launch") != 0, name);
  return true;
}

int newest_intact(const std::string& save_root, const std::vector<Entry>& backups) {
  for (size_t i = 0; i < backups.size(); ++i)
    if (backups[i].valid && inspect(S(P(backup_root(save_root)) / backups[i].folder), true, nullptr)) return (int)i;
  return -1;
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
  {   // nothing is read through a link, not even to find out what the backup holds
    std::string odd;
    if (tree_has_odd_entry(src, &odd)) { E = "That backup is damaged (" + odd + "), so it was not restored and nothing was changed."; return false; }
  }
  FolderLock pin;   // held until this function returns: retention (this process's safety copy below, or another start's) cannot delete the source meanwhile
  {
    std::string lw;
    const Pin got = pin.take(src, false, &lw);
    if (got == Pin::Missing) { E = "That backup is gone."; return false; }
    if (got == Pin::Busy) { E = "That backup is being cleaned up or is in use by another start right now. Nothing was changed; try again."; return false; }
    if (got != Pin::Held) { E = "That backup folder cannot be locked on this filesystem (" + lw + "), so it was not restored and nothing was changed. Backups need a filesystem that supports flock."; return false; }
  }
  const auto gens = generations(src);
  if (gens.empty()) { E = "That backup holds no save."; return false; }
  {   // read all of it first: a damaged backup must not replace a good save, and the safety copy below should not be spent on it
    std::string why;
    if (!inspect(S(src), true, &why)) { E = "That backup is damaged (" + why + "), so it was not restored and nothing was changed."; return false; }
  }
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

// restore.pending: the backup folder name, then "queued <unix seconds>". Older versions wrote the name alone.
static bool write_request(const std::string& save_root, const std::string& folder, int64_t when, std::string* E) {
  std::error_code ec;
  fs::create_directories(P(backup_root(save_root)), ec);
  const fs::path tmp = pending_file(save_root).string() + ".tmp";
  { std::ofstream f(tmp, std::ios::binary | std::ios::trunc); f << folder << "\nqueued " << (long long)when << "\n"; f.flush(); if (!f.good()) { fs::remove(tmp, ec); *E = "Could not write the restore request."; return false; } }
  fs::rename(tmp, pending_file(save_root), ec);
  if (ec) { fs::remove(tmp, ec); *E = "Could not write the restore request."; return false; }
  return true;
}

bool queue_restore(const std::string& save_root, const std::string& folder, std::string* err) {
  std::string e2;
  std::string& E = err ? *err : e2;
  if (folder.find_first_of("/\\") != std::string::npos || !parse_name(folder, nullptr, nullptr)) { E = "That is not one of the backups."; return false; }
  std::error_code ec;
  if (!fs::is_directory(P(backup_root(save_root)) / folder, ec)) { E = "That backup is gone."; return false; }
  fs::create_directories(P(backup_root(save_root)), ec);
  return write_request(save_root, folder, (int64_t)std::time(nullptr), &E);
}

std::string queued_restore(const std::string& save_root) {
  std::ifstream f(pending_file(save_root), std::ios::binary);
  std::string s;
  if (!f || !std::getline(f, s)) return "";
  while (!s.empty() && (s.back() == '\r' || s.back() == ' ')) s.pop_back();
  return s;
}

void cancel_queued_restore(const std::string& save_root) { std::error_code ec; fs::remove(pending_file(save_root), ec); }

bool queued_restore_info(const std::string& save_root, RestoreRequest* out) {
  const std::string name = queued_restore(save_root);
  if (name.empty()) return false;
  RestoreRequest r;
  r.folder = name;
  std::ifstream f(pending_file(save_root), std::ios::binary);
  std::string l1, l2;
  std::getline(f, l1);
  const int64_t now = (int64_t)std::time(nullptr);
  if (std::getline(f, l2) && l2.rfind("queued ", 0) == 0) {
    while (!l2.empty() && (l2.back() == '\r' || l2.back() == ' ')) l2.pop_back();
    const std::string digits = l2.size() > 7 ? l2.substr(7) : std::string();   // (a bare "queued " has none: untrusted, below)
    r.stamped = true;
    if (digits.empty() || digits.find_first_not_of("0123456789") != std::string::npos) { r.queued_at = now; r.future = true; r.why = "its date is not a number"; }
    else {
      errno = 0;
      const long long t = std::strtoll(digits.c_str(), nullptr, 10);
      if (errno == ERANGE || t <= 0) { r.queued_at = now; r.future = true; r.why = "its date is out of range"; }
      else r.queued_at = t;
    }
  }
  if (!r.stamped) {
    std::error_code ec;
    const auto ft = fs::last_write_time(pending_file(save_root), ec);
    if (!ec) r.queued_at = now - (int64_t)std::chrono::duration_cast<std::chrono::seconds>(fs::file_time_type::clock::now() - ft).count();
    else r.queued_at = now;   // unknown: do not call it old
  }
  if (!r.future && r.queued_at > now + (int64_t)kRestoreRequestClockSkewHours * 3600) { r.future = true; r.why = "it is dated more than " + std::to_string(kRestoreRequestClockSkewHours) + " hours ahead of this computer's clock"; }   // a stamp from a clock that was far ahead: not believed
  r.age_seconds = std::max<int64_t>(0, now - r.queued_at);   // a little ahead (clock drift) counts as brand new
  r.stale = r.age_seconds > (int64_t)kRestoreRequestMaxAgeHours * 3600;
  if (out) *out = r;
  return true;
}

bool renew_queued_restore(const std::string& save_root, std::string* err) {
  std::string e2;
  std::string& E = err ? *err : e2;
  const std::string name = queued_restore(save_root);
  if (name.empty()) { E = "No restore is queued."; return false; }
  std::error_code ec;
  if (!fs::is_directory(P(backup_root(save_root)) / name, ec)) { E = "That backup is gone, so the request cannot be confirmed. Cancel it."; return false; }
  return write_request(save_root, name, (int64_t)std::time(nullptr), &E);   // same name, new time; the safety backups are not touched
}

// Linux keeps the request until the restore has succeeded (a failure, a game still closing, or a kill in the middle leaves it for the next start; the
// restore itself publishes a new generation atomically and takes a safety backup first, so a retry is safe). The Windows build keeps upstream's
// "one try" (the request is removed before the attempt), unchanged.
#ifdef _WIN32
constexpr bool kKeepRequestUntilDone = false;
#else
constexpr bool kKeepRequestUntilDone = true;
#endif

// The startup pin (audit N1): init holds the source of a queued restore before backup_at_launch() runs its retention, and apply_queued_restore() lets go when it is done.
static FolderLock g_startup_pin;
void hold_queued_restore_source() {
  g_startup_pin.release();
  const std::string root = config().save_root;
  const std::string name = queued_restore(root);
  if (name.empty() || name.find_first_of("/\\") != std::string::npos || !parse_name(name, nullptr, nullptr)) return;   // nothing queued, or not a backup name: nothing to protect
  std::string lw;
  const Pin got = g_startup_pin.take(P(backup_root(root)) / name, false, &lw);
  if (got == Pin::Failed) log("save restore: the backup %s named by the queued restore cannot be locked (%s); the launch backup's retention might remove it", name.c_str(), lw.c_str());
}
void release_queued_restore_source() { g_startup_pin.release(); }

void apply_queued_restore() {
  struct Release { ~Release() { g_startup_pin.release(); } } release_pin;   // every way out, success or failure
  const std::string root = config().save_root;
  const std::string name = queued_restore(root);
  if (name.empty()) return;
  RestoreRequest req;
  if (kKeepRequestUntilDone && queued_restore_info(root, &req) && req.future) {
    log("save restore: NOT applied: the request to restore %s cannot be trusted (%s), so it is not known how old it is. Your save is unchanged. "
        "To apply it anyway run --restore-backup pending confirm, then start again; to drop it run --restore-backup pending cancel (or delete %s)",
        name.c_str(), req.why.c_str(), S(pending_file(root)).c_str());
    return;
  }
  if (kKeepRequestUntilDone && req.stale) {
    // not applied, not deleted: the request, the backup it names and every safety backup stay exactly as they are
    const std::string when = profiles::format_time(req.queued_at);
    log("save restore: NOT applied: the request to restore %s was made %s (%lld hours ago%s), longer ago than the %d hours a request stays valid. Your save is unchanged. "
        "To apply it anyway run --restore-backup pending confirm, then start again; to drop it run --restore-backup pending cancel (or delete %s)",
        name.c_str(), when.c_str(), (long long)(req.age_seconds / 3600), req.stamped ? "" : ", from the file's date", kRestoreRequestMaxAgeHours, S(pending_file(root)).c_str());
    return;
  }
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

void startup_backup_and_restore() {
  hold_queued_restore_source();
  backup_at_launch();
  apply_queued_restore();   // lets go of the hold on every path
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
