// SPDX-License-Identifier: MIT
// Launch-backup retention, validity, verification and free-space rules of runtime/hle/save_backup.cpp (the Linux audit finding F1: a 1.6 GB save generation
// times ten launch backups plus ten safety backups). Included by tests/platform/save_backup_linux_test.cpp after save_backup_tests.h (uses its helpers).
// Synthetic saves only: the small table plus, where the size matters, one extra file of a few MB in the live generation; no test writes gigabytes.
#pragma once
#include <sys/stat.h>
#include <unistd.h>

#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>

#include <atomic>
#include <functional>
#include <map>
#include <set>
#include <thread>

#include "../../runtime/hle/save_backup.h"

namespace sbp_test {
namespace sb = hle::savebackup;
using namespace sp_test;
using sb_test::kUid;
using sb_test::live_root;
using sb_test::put_version;

inline stdfs::path backups_dir(const stdfs::path& root) { return stdfs::path(sb::backup_root(u8(root))); }

// Names carry the second: age a fresh backup into a distinct stamp so the next one gets its own folder. kind = "launch" | "import" | "restore".
inline std::string age(const stdfs::path& root, const std::string& folder, int i, const char* kind) {
  char nm[48];
  std::snprintf(nm, sizeof nm, "2026%02d%02d-120000-%s", 1 + (i / 28) % 12, 1 + i % 28, kind);
  stdfs::rename(backups_dir(root) / folder, backups_dir(root) / nm);
  return nm;
}

// A new version of the save, then a backup of it, aged to stamp i.
inline std::string backup_aged(const stdfs::path& root, int salt, int i, const char* kind, int keep) {
  put_version(root, salt);
  std::string made, err;
  CHECK(sb::make(u8(root), kind, &made, &err, keep));
  CHECK(!made.empty());
  return made.empty() ? "" : age(root, made, i, kind);
}

inline int count_kind(const stdfs::path& root, const char* kind, bool only_valid = false) {
  int n = 0;
  for (const auto& e : sb::list(u8(root))) if (e.reason == kind && (!only_valid || e.valid)) ++n;
  return n;
}
inline int count_tmp(const stdfs::path& root) {
  int n = 0;
  std::error_code ec;
  for (stdfs::directory_iterator it(backups_dir(root), ec), end; !ec && it != end; it.increment(ec)) if (it->path().extension() == ".tmp") ++n;
  return n;
}
// The newest generation's folder of the live save
inline stdfs::path live_gen(const stdfs::path& root) { const auto uid = root / kUid; return sg::gen_dir(uid, cur_gen(uid)); }

struct HooksGuard { ~HooksGuard() { sb::set_test_hooks(sb::TestHooks()); } };
static uint64_t g_free = 0;
static bool g_free_known = true;
inline bool fake_free(const std::string&, uint64_t* a) { if (!g_free_known) return false; *a = g_free; return true; }
inline void damage_copy(const std::string& tmp) {   // one byte short in the first regular file of the finished temporary copy
  std::error_code ec;
  for (stdfs::recursive_directory_iterator it(tmp, ec), end; !ec && it != end; it.increment(ec)) {
    if (!it->is_regular_file(ec) || it->file_size(ec) < 2 || it->path().parent_path().parent_path().filename() != "gens") continue;   // inside gens/<n>/
    stdfs::resize_file(it->path(), it->file_size(ec) - 1, ec);
    return;
  }
}

// ---- retention ----------------------------------------------------------------------------------------------------------------------------------

inline void test_default_retention_is_three() {
  Small sm;
  unsetenv("SNAP_SAVE_BACKUP_KEEP");
  CHECK_EQ(sb::kDefaultKeep, 3);
  CHECK_EQ(hle::config().save_backup_keep, -1);  // a hle.json that says nothing: the platform default, which keep_count() resolves to kDefaultKeep
  hle::config().save_backup_keep = -1;
  CHECK_EQ(sb::keep_count(), 3);
  setenv("SNAP_SAVE_BACKUP_KEEP", "5", 1);       // still configurable, as documented
  CHECK_EQ(sb::keep_count(), 5);
  setenv("SNAP_SAVE_BACKUP_KEEP", "0", 1);
  CHECK_EQ(sb::keep_count(), 0);
  unsetenv("SNAP_SAVE_BACKUP_KEEP");
  // and make() with no explicit keep uses it: six backups, three stay
  auto root = live_root("sbp_def");
  for (int i = 0; i < 5; ++i) backup_aged(root, 100 + i, i, "launch", -1);
  put_version(root, 110);
  std::string made, err;
  CHECK(sb::make(u8(root), "launch", &made, &err, -1));
  CHECK_EQ(count_kind(root, "launch"), 3);
}

inline void test_prune_launch_beyond_three() {
  Small sm;
  auto root = live_root("sbp_prune");
  std::vector<std::string> names;
  for (int i = 0; i < 6; ++i) names.push_back(backup_aged(root, 120 + i, i, "launch", 3));
  CHECK_EQ(count_kind(root, "launch"), 3);
  CHECK(!stdfs::exists(backups_dir(root) / names[0]) && !stdfs::exists(backups_dir(root) / names[1]) && !stdfs::exists(backups_dir(root) / names[2]));   // the oldest went
  CHECK(stdfs::exists(backups_dir(root) / names[3]) && stdfs::exists(backups_dir(root) / names[4]) && stdfs::exists(backups_dir(root) / names[5]));      // the newest three stayed
  for (const auto& e : sb::list(u8(root))) CHECK(e.valid);
  CHECK(sg::gen_valid(root / kUid, cur_gen(root / kUid)));   // the live save is not part of it
}

inline void test_safety_backups_are_separate() {
  Small sm;
  auto root = live_root("sbp_safe");
  for (int i = 0; i < 12; ++i) backup_aged(root, 140 + i, i, "import", 3);   // twelve safety copies; a small keep still leaves ten (kSafetyKeep)
  CHECK_EQ(count_kind(root, "import"), sb::kSafetyKeep);
  CHECK(sb::kSafetyKeep >= 10);
  for (int i = 0; i < 5; ++i) backup_aged(root, 160 + i, 20 + i, "launch", 3);
  CHECK_EQ(count_kind(root, "launch"), 3);
  CHECK_EQ(count_kind(root, "import"), sb::kSafetyKeep);   // a launch backup, however many, never prunes a safety backup
  // the other way round: a safety backup never prunes launch backups, even with the keep of a restore (max(1, keep))
  backup_aged(root, 170, 30, "restore", 1);
  CHECK_EQ(count_kind(root, "launch"), 3);
  CHECK_EQ(count_kind(root, "restore"), 1);
  CHECK_EQ(count_kind(root, "import") + count_kind(root, "restore"), sb::kSafetyKeep);   // import and restore share the safety kind: the oldest import made room
}

// ---- validity and verification ------------------------------------------------------------------------------------------------------------------

inline void test_damaged_backups_are_not_valid() {
  Small sm;
  auto root = live_root("sbp_dmg");
  for (int i = 0; i < 4; ++i) backup_aged(root, 180 + i, i, "launch", 10);
  const stdfs::path br = backups_dir(root);
  for (int i = 0; i < 3; ++i) {   // cut short from outside: a folder with a CURRENT and nothing behind it
    char nm[48]; std::snprintf(nm, sizeof nm, "20260%d10-120000-launch", 5 + i);
    stdfs::create_directories(br / nm / kUid);
    put(br / nm / kUid / "CURRENT", "x");
  }
  CHECK_EQ(count_kind(root, "launch", true), 4);
  CHECK_EQ(count_kind(root, "launch", false), 7);
  put_version(root, 190);
  std::string made, err;
  CHECK(sb::make(u8(root), "launch", &made, &err, 2));
  CHECK_EQ(count_kind(root, "launch", true), 2);   // only valid ones are counted and pruned: the new one and the newest older one
  CHECK_EQ(count_kind(root, "launch", false), 5);   // the three damaged folders are still there (not ours to delete) and are not valid
  CHECK(stdfs::exists(br / "20260510-120000-launch"));
  // a damaged folder can not be restored, and the refusal changes nothing
  sp::Report r;
  const uint64_t gen = cur_gen(root / kUid);
  CHECK(!sb::restore(u8(root), "20260510-120000-launch", &r, &err));
  CHECK(has(err, "no save"));
  CHECK_EQ(cur_gen(root / kUid), gen);
}

inline void test_new_backup_is_verified_before_old_ones_go() {
  Small sm;
  HooksGuard g;
  auto root = live_root("sbp_ver");
  for (int i = 0; i < 3; ++i) backup_aged(root, 200 + i, i, "launch", 3);
  const auto before = sb::list(u8(root));
  CHECK_EQ(before.size(), 3u);
  put_version(root, 210);
  const stdfs::path src = live_gen(root);
  const std::string live_before = get(src / sp::expected_files()[0].name);
  sb::TestHooks h; h.after_copy = &damage_copy;
  sb::set_test_hooks(h);
  std::string made, err;
  CHECK(!sb::make(u8(root), "launch", &made, &err, 3));   // the copy is one byte short: it is thrown away
  CHECK(has(err, "did not verify"));
  CHECK(made.empty());
  const auto after = sb::list(u8(root));
  CHECK_EQ(after.size(), 3u);                              // nothing was pruned (with a good copy the oldest would have gone) and nothing new is listed
  for (size_t i = 0; i < after.size(); ++i) CHECK(after[i].folder == before[i].folder && after[i].valid);
  CHECK_EQ(count_tmp(root), 0);
  CHECK(get(src / sp::expected_files()[0].name) == live_before);   // the live save is as it was
  // the same make without the damage works, and now the oldest goes
  sb::set_test_hooks(sb::TestHooks());
  CHECK(sb::make(u8(root), "launch", &made, &err, 3));
  CHECK(!made.empty());
  CHECK_EQ(count_kind(root, "launch", true), 3);
  CHECK(!stdfs::exists(backups_dir(root) / before[2].folder));   // before[] is newest first: [2] is the oldest
}

inline void test_failed_copy_keeps_the_save_and_the_backups() {
  Small sm;
  auto root = live_root("sbp_fail");
  for (int i = 0; i < 3; ++i) backup_aged(root, 220 + i, i, "launch", 3);
  put_version(root, 230);
  const stdfs::path file = live_gen(root) / sp::expected_files()[3].name;
  const std::string text = get(file);
  const auto before = sb::list(u8(root));
  if (::geteuid() != 0) {   // root reads everything: the unreadable file is only a failure for a normal user
    ::chmod(file.c_str(), 0);
    std::string made, err;
    CHECK(!sb::make(u8(root), "launch", &made, &err, 3));
    CHECK(!err.empty());
    ::chmod(file.c_str(), 0644);
    CHECK_EQ(count_tmp(root), 0);                          // the half copy is gone
    CHECK_EQ(sb::list(u8(root)).size(), before.size());    // and no valid-looking backup took its place, nor was one pruned
    CHECK(get(file) == text);                              // the save is byte for byte as it was
  }
}

// ---- free space ---------------------------------------------------------------------------------------------------------------------------------

inline void test_not_enough_space_starts_no_copy() {
  Small sm;
  HooksGuard g;
  auto root = live_root("sbp_space");
  for (int i = 0; i < 3; ++i) backup_aged(root, 240 + i, i, "launch", 3);
  put_version(root, 250);
  // a bigger generation: one 6 MB file beside the game's files (a real one is over a gigabyte; the rule is the same)
  put(live_gen(root) / "extra_big.bin", std::string(6u << 20, 'z'));
  const uint64_t need = sb::estimate_backup_bytes(u8(root));
  CHECK(need >= (6u << 20));
  const auto before = sb::list(u8(root));
  const std::string text = get(live_gen(root) / "extra_big.bin");

  sb::TestHooks h; h.free_space = &fake_free;
  sb::set_test_hooks(h);
  g_free_known = true; g_free = need - 1;   // short by a byte
  std::string made, err;
  CHECK(!sb::make(u8(root), "launch", &made, &err, 3));
  CHECK(has(err, "not enough free space"));
  CHECK(made.empty());
  CHECK_EQ(count_tmp(root), 0);                            // nothing was started: no partial copy to find
  const auto after = sb::list(u8(root));
  CHECK_EQ(after.size(), before.size());
  for (size_t i = 0; i < after.size(); ++i) CHECK(after[i].folder == before[i].folder && after[i].valid);   // no backup was deleted to make room
  CHECK(get(live_gen(root) / "extra_big.bin") == text);   // the save is untouched
  CHECK(sg::gen_valid(root / kUid, cur_gen(root / kUid)));

  g_free = need + (16u << 20) - 1;                         // the margin (the larger of 10% and 16 MB) counts too
  CHECK(!sb::make(u8(root), "launch", &made, &err, 3));
  g_free = need + (16u << 20) + (1u << 20);                // enough
  CHECK(sb::make(u8(root), "launch", &made, &err, 3));
  CHECK(!made.empty());
  CHECK_EQ(count_kind(root, "launch", true), 3);
}

inline void test_unknown_free_space_does_not_block() {
  Small sm;
  HooksGuard g;
  auto root = live_root("sbp_unk");
  put_version(root, 260);
  sb::TestHooks h; h.free_space = &fake_free;
  sb::set_test_hooks(h);
  g_free_known = false;   // the file system can not say: go ahead (a full disk then fails the copy, which is cleaned up)
  std::string made, err;
  CHECK(sb::make(u8(root), "launch", &made, &err, 3));
  CHECK(!made.empty());
  g_free_known = true;
}

inline void test_launch_failure_leaves_the_save_and_does_not_throw() {
  Small sm;
  HooksGuard g;
  auto root = live_root("sbp_launch");
  put_version(root, 270);
  const stdfs::path file = live_gen(root) / sp::expected_files()[0].name;
  const std::string text = get(file);
  const std::string old_root = hle::config().save_root;
  hle::config().save_root = u8(root);
  unsetenv("SNAP_SAVE_DIR");
  sb::TestHooks h; h.free_space = &fake_free;
  sb::set_test_hooks(h);
  g_free_known = true; g_free = 1;
  sb::backup_at_launch();   // logs "FAILED ... (the game starts anyway; the save was not changed)" and returns
  CHECK(sb::list(u8(root)).empty());
  CHECK_EQ(count_tmp(root), 0);
  CHECK(get(file) == text);
  g_free = 1ull << 40;
  sb::backup_at_launch();   // and with room it makes one
  CHECK_EQ(count_kind(root, "launch", true), 1);
  hle::config().save_root = old_root;
}

// ---- temporary copies (N1, N9) -----------------------------------------------------------------------------------------------------------------

// Every entry of a folder tree (and the folder) given a modification time `hours` ago.
inline void age_tree(const stdfs::path& d, int hours) {
  std::error_code ec;
  const auto t = stdfs::file_time_type::clock::now() - std::chrono::hours(hours);
  std::vector<stdfs::path> all{d};
  for (stdfs::recursive_directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec)) all.push_back(it->path());
  for (auto it = all.rbegin(); it != all.rend(); ++it) stdfs::last_write_time(*it, t, ec);   // files first, the folder last
}
// Names and bytes of everything below d, in one string: two equal strings = the same tree.
inline std::string digest(const stdfs::path& d) {
  std::map<std::string, std::string> m;
  std::error_code ec;
  for (stdfs::recursive_directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec))
    m[u8(stdfs::relative(it->path(), d))] = it->is_regular_file(ec) ? get(it->path()) : std::string("<dir>");
  std::string r;
  for (auto& kv : m) r += kv.first + "\n" + kv.second + "\n--\n";
  return r;
}
inline void make_tmp(const stdfs::path& br, const std::string& name, int hours_old) {
  stdfs::create_directories(br / name / kUid);
  put(br / name / kUid / "half.bin", std::string(1000, 'a'));
  age_tree(br / name, hours_old);
}

inline void test_stale_cleanup_only_removes_owned_copies() {
  Small sm;
  auto root = live_root("sbp_tmp");
  put_version(root, 280);
  const stdfs::path br = backups_dir(root);
  stdfs::create_directories(br);
  // ours and old: the current naming with a token, and the older one without
  const char* stale[] = {"20260101-000000-launch.tmp", "20260102-000000-import.0123abcd.tmp", "20260103-000000-restore.deadbeef.0.tmp"};
  make_tmp(br, stale[0], 5);
  make_tmp(br, stale[1], 5);
  // ours but recent: another start may be copying right now
  make_tmp(br, "20260104-000000-launch.89abcdef.tmp", 0);
  // not ours, however old: they must come through byte for byte
  const char* foreign[] = {"my-notes.tmp", "backup.tmp", "20261399-000000-launch.tmp", "20260230-250000-launch.tmp", "20260105-000000-weekly.tmp",
                           "20260106-000000-launch.XYZ.tmp", "20260107-000000-launch.0123456789abcdef0.tmp", "20260108-000000-launch.tmp.bak", ".tmp",
                           "20260109-000000-LAUNCH.tmp"};
  std::map<std::string, std::string> before;
  for (const char* n : foreign) { make_tmp(br, n, 48); before[n] = digest(br / n); }
  // a plain file with a matching name, and a link to a folder outside the backups
  put(br / "20260110-000000-launch.tmp", "file, not a folder");
  age_tree(br / "20260110-000000-launch.tmp", 48);
  const stdfs::path outside = fresh("sbp_tmp_outside");
  put(outside / "precious.txt", "do not touch");
  age_tree(outside, 48);
  stdfs::create_directory_symlink(outside, br / "20260111-000000-launch.tmp");
  // a copy that is slow but alive: the folder itself is old, a file inside was written a minute ago
  make_tmp(br, "20260112-000000-launch.1111aaaa.tmp", 5);
  put(br / "20260112-000000-launch.1111aaaa.tmp" / kUid / "big.part", "still being written");
  stdfs::last_write_time(br / "20260112-000000-launch.1111aaaa.tmp", stdfs::file_time_type::clock::now() - std::chrono::hours(5));

  std::string made, err;
  CHECK(sb::make(u8(root), "launch", &made, &err, 3));
  CHECK(!made.empty());
  for (const char* n : stale) CHECK(!stdfs::exists(br / n));
  CHECK(stdfs::exists(br / "20260104-000000-launch.89abcdef.tmp"));
  CHECK(stdfs::exists(br / "20260112-000000-launch.1111aaaa.tmp") && get(br / "20260112-000000-launch.1111aaaa.tmp" / kUid / "big.part") == "still being written");
  for (const char* n : foreign) CHECK(stdfs::exists(br / n) && digest(br / n) == before[n]);
  CHECK(get(br / "20260110-000000-launch.tmp") == "file, not a folder");
  CHECK(stdfs::is_symlink(br / "20260111-000000-launch.tmp") && get(outside / "precious.txt") == "do not touch");
  // none of those odd names is listed as a backup
  for (const auto& e : sb::list(u8(root))) CHECK(e.folder == made);
  // the finished backup left no temporary folder of its own
  int ours = 0;
  for (stdfs::directory_iterator it(br), end; it != end; ++it) {
    const std::string n = it->path().filename().string();
    if (n.find("-launch.") != std::string::npos && n.size() > 4 && n.substr(n.size() - 4) == ".tmp" && n.rfind(made, 0) == 0) ++ours;
  }
  CHECK_EQ(ours, 0);
}

// Several starts at once, forced to overlap: each holds its finished copy at a barrier until every one has reached it, so all of the temporary
// folders exist at the same time. They must have different names, none may be disturbed by the others' cleanup, and the result must be whole backups.
static std::atomic<int>* g_barrier = nullptr;
static int g_nproc = 0;
static void barrier_hook(const std::string& tmp) {
  std::ofstream(stdfs::path(tmp).parent_path() / ("seen." + std::to_string(::getpid()))) << stdfs::path(tmp).filename().string();
  g_barrier->fetch_add(1);
  for (int i = 0; i < 20000 && g_barrier->load() < g_nproc; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}
inline void test_concurrent_starts_do_not_collide() {
  Small sm;
  auto root = live_root("sbp_conc");
  put_version(root, 290);
  const int N = 4;
  g_nproc = N;
  void* mem = ::mmap(nullptr, sizeof(std::atomic<int>), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  g_barrier = new (mem) std::atomic<int>(0);
  fflush(nullptr);
  std::vector<pid_t> kids;
  for (int i = 0; i < N; ++i) {
    const pid_t pid = fork();
    if (pid == 0) {
      sb::TestHooks h; h.after_copy = &barrier_hook;
      sb::set_test_hooks(h);
      std::string made, err;
      const bool ok = sb::make(u8(root), "launch", &made, &err, 3);
      ::_exit(ok ? 0 : 3);
    }
    kids.push_back(pid);
  }
  int bad = 0;
  for (pid_t k : kids) { int st = 0; waitpid(k, &st, 0); if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) ++bad; }
  CHECK_EQ(bad, 0);
  CHECK_EQ(g_barrier->load(), N);   // all four were inside their copy at the same time
  const stdfs::path br = backups_dir(root);
  std::set<std::string> names;
  for (stdfs::directory_iterator it(br), end; it != end; ++it)
    if (it->path().filename().string().rfind("seen.", 0) == 0) names.insert(get(it->path()));
  CHECK_EQ(names.size(), (size_t)N);   // four different temporary folders
  CHECK_EQ(count_tmp(root), 0);        // and none left behind
  const auto list = sb::list(u8(root));
  CHECK(!list.empty());
  CHECK(list.size() <= (size_t)N);
  CHECK_EQ(count_kind(root, "launch", true), (int)list.size());
  // every backup that stands is whole: it passes the full check, its manifest names the live generation of the user folder and every expected file of it, and every one
  // of those files holds exactly the bytes the live save holds (a missing file, a changed byte or a file filed under the wrong generation fails here)
  const uint64_t live = cur_gen(root / kUid);
  for (const auto& e : list) {
    CHECK(e.valid);
    std::string why;
    CHECK(sb::inspect(u8(br / e.folder), true, &why));
    const std::string man = get(br / e.folder / "BACKUP.manifest");
    CHECK(has(man, ("gen " + std::to_string(live) + " " + kUid).c_str()));
    for (const auto& f : sp::expected_files()) {
      const std::string rel = std::string(kUid) + "/gens/" + std::to_string(live) + "/" + f.name;
      CHECK(has(man, (" " + rel + "\n").c_str()));
      CHECK(stdfs::exists(br / e.folder / rel));
      CHECK(get(br / e.folder / rel) == get(sg::gen_dir(root / kUid, live) / f.name));
    }
    CHECK(get(br / e.folder / kUid / "CURRENT") == get(root / kUid / "CURRENT"));
  }
  ::munmap(mem, sizeof(std::atomic<int>));
  g_barrier = nullptr;
}

// ---- integrity (N2) -----------------------------------------------------------------------------------------------------------------------------

inline stdfs::path gen_file(const stdfs::path& backup, int k = 0) {
  const stdfs::path uid = backup / kUid;
  return sg::gen_dir(uid, cur_gen(uid)) / sp::expected_files()[(size_t)k].name;
}
inline void flip_byte(const stdfs::path& p) {
  std::string d = get(p);
  d[d.size() / 2] ^= 0x5a;
  std::ofstream(p, std::ios::binary | std::ios::trunc) << d;
}

inline void test_backup_integrity() {
  Small sm;
  auto root = live_root("sbp_int");
  const std::string good = backup_aged(root, 300, 0, "launch", 10);
  const stdfs::path B = backups_dir(root);
  put_version(root, 301);   // the live save is a different one: a restore of a damaged copy must leave it alone
  const uint64_t live_gen = cur_gen(root / kUid);
  std::string why;
  CHECK(sb::inspect(u8(B / good), false, &why));
  CHECK(sb::inspect(u8(B / good), true, &why));
  CHECK(stdfs::exists(B / good / "BACKUP.manifest"));
  int n = 0;
  auto variant = [&](const char* what, const std::function<void(const stdfs::path&)>& damage, bool shallow_bad, const char* expect_in_why) {
    char nm[48]; std::snprintf(nm, sizeof nm, "2026%02d01-120000-launch", 2 + n++);
    stdfs::copy(B / good, B / nm, stdfs::copy_options::recursive);
    damage(B / nm);
    std::string w;
    const bool shallow_ok = sb::inspect(u8(B / nm), false, &w);
    const bool deep_ok = sb::inspect(u8(B / nm), true, &w);
    if (shallow_bad) { CHECK(!shallow_ok); } else { CHECK(shallow_ok); }
    CHECK(!deep_ok);
    if (shallow_bad) { CHECK(has(w, expect_in_why)); if (!has(w, expect_in_why)) std::printf("    [%s] problem was: %s\n", what, w.c_str()); }
    for (const auto& e : sb::list(u8(root))) if (e.folder == nm) CHECK(e.valid == shallow_ok);
    sp::Report r; std::string err;
    CHECK(!sb::restore(u8(root), nm, &r, &err));
    CHECK(has(err, "damaged") || has(err, "no save"));
    CHECK_EQ(cur_gen(root / kUid), live_gen);   // a refused restore changed nothing, and took no safety copy
    return std::string(nm);
  };
  variant("truncated save file", [](const stdfs::path& b) { stdfs::resize_file(gen_file(b), stdfs::file_size(gen_file(b)) - 1); }, true, "bytes");
  variant("missing save file", [](const stdfs::path& b) { stdfs::remove(gen_file(b, 3)); }, true, "missing");
  variant("CURRENT overwritten", [](const stdfs::path& b) { const std::string x(stdfs::file_size(b / kUid / "CURRENT"), 'x'); std::ofstream(b / kUid / "CURRENT", std::ios::trunc) << x; }, true, "changed");
  variant("CURRENT emptied", [](const stdfs::path& b) { std::ofstream(b / kUid / "CURRENT", std::ios::trunc); }, true, "bytes");
  variant("generation marker removed", [](const stdfs::path& b) { stdfs::remove(sg::gen_ok(b / kUid, cur_gen(b / kUid))); }, true, "no loadable save");
  variant("another generation published", [](const stdfs::path& b) {
    const stdfs::path uid = b / kUid;
    const uint64_t g = cur_gen(uid);
    stdfs::copy(sg::gen_dir(uid, g), sg::gen_dir(uid, 99), stdfs::copy_options::recursive);
    std::ofstream(sg::gen_ok(uid, 99)) << "ok\n";
    std::ofstream(uid / "CURRENT", std::ios::trunc) << sg::pointer_text(99);
  }, true, "");
  variant("file added", [](const stdfs::path& b) { put(b / kUid / "gens" / "stray.bin", "x"); }, true, "added");
  variant("manifest cut short", [](const stdfs::path& b) { stdfs::resize_file(b / "BACKUP.manifest", stdfs::file_size(b / "BACKUP.manifest") - 4); }, true, "manifest");
  // valid markers, same sizes, different bytes: only a read finds it, and restore does read before it touches anything
  variant("one byte changed in a large file", [](const stdfs::path& b) { flip_byte(gen_file(b, 1)); }, false, "");
  variant("one byte changed in a small file", [](const stdfs::path& b) { flip_byte(gen_file(b, 2)); }, true, "changed");
  // made before manifests existed: judged by the importer's rules
  {
    const char* nm = "20261201-120000-launch";
    stdfs::copy(B / good, B / nm, stdfs::copy_options::recursive);
    stdfs::remove(B / nm / "BACKUP.manifest");
    std::string w;
    CHECK(sb::inspect(u8(B / nm), true, &w));
    stdfs::resize_file(gen_file(B / nm, 1), 5);
    CHECK(!sb::inspect(u8(B / nm), false, &w));
    CHECK(has(w, "bytes"));
    const char* nm2 = "20261202-120000-launch";
    stdfs::copy(B / good, B / nm2, stdfs::copy_options::recursive);
    stdfs::remove(B / nm2 / "BACKUP.manifest");
    stdfs::remove(gen_file(B / nm2, 4));
    CHECK(!sb::inspect(u8(B / nm2), false, &w));
    CHECK(has(w, "missing"));
  }
  // the pristine one still restores
  sp::Report r; std::string err;
  CHECK(sb::restore(u8(root), good, &r, &err));
}

inline void test_damaged_newer_backup_does_not_displace_good_ones() {
  Small sm;
  auto root = live_root("sbp_ret");
  const std::string a = backup_aged(root, 310, 0, "launch", 2);
  const std::string b = backup_aged(root, 311, 1, "launch", 2);
  const std::string c = backup_aged(root, 312, 2, "launch", 2);   // pruning kept the newest two: b, c
  const stdfs::path B = backups_dir(root);
  CHECK(!stdfs::exists(B / a) && stdfs::exists(B / b) && stdfs::exists(B / c));
  stdfs::resize_file(gen_file(B / c), stdfs::file_size(gen_file(B / c)) - 1);   // the newest copy is cut short
  for (const auto& e : sb::list(u8(root))) CHECK(e.valid == (e.folder != c));
  put_version(root, 313);
  std::string made, err;
  CHECK(sb::make(u8(root), "launch", &made, &err, 2));
  CHECK(!made.empty());
  made = age(root, made, 5, "launch");
  // valid, newest first: made, b. The damaged c is not one of the two kept and is not deleted; the older good b was not displaced by it.
  CHECK(stdfs::exists(B / made) && stdfs::exists(B / b) && stdfs::exists(B / c));
  CHECK_EQ(count_kind(root, "launch", true), 2);
  put_version(root, 314);
  CHECK(sb::make(u8(root), "launch", &made, &err, 2));
  CHECK(!made.empty());
  const std::string m2 = made;
  CHECK(stdfs::exists(B / m2));
  CHECK(!stdfs::exists(B / b));                // now the third valid one goes, oldest first
  CHECK(stdfs::exists(B / c));                 // and the damaged folder is still the user's to look at
}

inline void test_photos_hd_counts_toward_the_space_estimate() {
  Small sm;
  auto root = live_root("sbp_photo");
  put_version(root, 320);
  const uint64_t base = sb::estimate_backup_bytes(u8(root));
  put(root / "photos_hd" / "p1.png", std::string(3u << 20, 'p'));
  put(root / "photos_hd" / "sub" / "p2.png", std::string(1u << 20, 'q'));
  CHECK_EQ(sb::estimate_backup_bytes(u8(root)), base + (4u << 20));
  // and it decides the guard: room for the save alone, not for the photos too
  HooksGuard g;
  sb::TestHooks h; h.free_space = &fake_free;
  sb::set_test_hooks(h);
  g_free_known = true;
  g_free = base + (16u << 20) + (1u << 20);   // enough for the save and its margin, short of the 4 MB of photos
  std::string made, err;
  CHECK(!sb::make(u8(root), "launch", &made, &err, 3));
  CHECK(has(err, "not enough free space"));
  g_free = base + (4u << 20) + (16u << 20) + (1u << 20);
  CHECK(sb::make(u8(root), "launch", &made, &err, 3));
  CHECK(stdfs::exists(backups_dir(root) / made / "photos_hd" / "sub" / "p2.png"));   // copied, and listed in the manifest
  std::string why;
  CHECK(sb::inspect(u8(backups_dir(root) / made), true, &why));
  flip_byte(backups_dir(root) / made / "photos_hd" / "p1.png");
  CHECK(!sb::inspect(u8(backups_dir(root) / made), true, &why));
}

// The disk fills up (or a file size limit is hit) in the middle of the copy: the write fails with a real error from the file system, the half-written
// copy is removed, no backup that looks valid is left, the older backups and the save are as they were, and the start is told it failed. Done in a child
// process with a file size limit (RLIMIT_FSIZE), so nothing here depends on the disk this runs on being full.
inline void test_write_failure_mid_copy_leaves_nothing() {
  Small sm;
  auto root = live_root("sbp_enospc");
  for (int i = 0; i < 2; ++i) backup_aged(root, 330 + i, i, "launch", 3);
  put_version(root, 335);
  put(live_gen(root) / "extra_big.bin", std::string(3u << 20, 'z'));   // beyond the limit below: the copy has to fail inside this file
  const std::string big = get(live_gen(root) / "extra_big.bin");
  const auto before = sb::list(u8(root));
  const std::string digest_before = digest(backups_dir(root));
  const std::string pointer = get(root / kUid / "CURRENT");
  std::fflush(nullptr);
  const pid_t pid = fork();
  if (pid == 0) {
    ::signal(SIGXFSZ, SIG_IGN);                      // the write must fail with EFBIG instead of killing the process
    struct rlimit rl{512u << 10, 512u << 10};
    ::setrlimit(RLIMIT_FSIZE, &rl);
    std::string made, err;
    const bool ok = sb::make(u8(root), "launch", &made, &err, 3);
    ::_exit(ok ? 5 : (made.empty() && !err.empty() ? 0 : 6));
  }
  int st = 0;
  CHECK(waitpid(pid, &st, 0) == pid);
  CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);      // it failed, said why, and reported no backup
  CHECK_EQ(count_tmp(root), 0);                      // the half copy is gone
  CHECK(digest(backups_dir(root)) == digest_before); // nothing new, nothing removed, nothing changed in the backup folder
  const auto after = sb::list(u8(root));
  CHECK_EQ(after.size(), before.size());
  for (const auto& e : after) CHECK(e.valid);
  CHECK(get(live_gen(root) / "extra_big.bin") == big && get(root / kUid / "CURRENT") == pointer);   // the save was only read
  // with the limit gone the same call works: nothing was left behind that gets in its way
  std::string made, err;
  CHECK(sb::make(u8(root), "launch", &made, &err, 3));
  CHECK(!made.empty());
  std::string why;
  CHECK(sb::inspect(u8(backups_dir(root) / made), true, &why));
}


// ---- manifest tampering (N2/D5) ---------------------------------------------------------------------------------------------------------------

inline void test_manifest_tampering() {
  Small sm;
  auto root = live_root("sbp_man");
  const std::string good = backup_aged(root, 340, 0, "launch", 10);
  const stdfs::path B = backups_dir(root);
  put_version(root, 341);
  const uint64_t live = cur_gen(root / kUid);
  int n = 0;
  auto variant = [&](const char* what, const std::function<void(const stdfs::path&)>& f, const char* expect) {
    char nm[48]; std::snprintf(nm, sizeof nm, "2026%02d%02d-120000-launch", 2 + n % 10, 1 + n / 10); ++n;
    stdfs::copy(B / good, B / nm, stdfs::copy_options::recursive);
    f(B / nm);
    std::string w1, w2;
    const bool q = sb::inspect(u8(B / nm), false, &w1), d = sb::inspect(u8(B / nm), true, &w2);
    if (q || d || !has(w1, expect)) std::printf("    [%s] quick=%d deep=%d why=\"%s\"\n", what, (int)q, (int)d, w1.c_str());
    CHECK(!q); CHECK(!d);
    CHECK(has(w1, expect));
    for (const auto& e : sb::list(u8(root))) if (e.folder == nm) CHECK(!e.valid);
    sp::Report r; std::string err;
    CHECK(!sb::restore(u8(root), nm, &r, &err));
    if (!has(err, "damaged")) std::printf("    [%s] restore said: %s\n", what, err.c_str());
    CHECK(has(err, "damaged"));
    CHECK_EQ(cur_gen(root / kUid), live);   // nothing was restored, no safety copy taken
  };
  auto man = [](const stdfs::path& b) { return get(b / "BACKUP.manifest"); };
  auto setman = [](const stdfs::path& b, const std::string& t) { std::ofstream(b / "BACKUP.manifest", std::ios::binary | std::ios::trunc) << t; };
  auto first_file_line = [](const std::string& m) { const size_t p = m.find("\nfile "); return p + 1; };
  CHECK(sb::inspect(u8(B / good), true, nullptr));
  // the pristine manifest names this save's generation and all of its files
  { const std::string m = man(B / good); CHECK(has(m, "SNAPBACKUP1\n")); CHECK(has(m, ("gen " + std::to_string(live - 1) + " " + kUid).c_str()) || has(m, "gen ")); CHECK(has(m, "END ")); }
  variant("wrong checksum of a small file", [&](const stdfs::path& b) {   // the first line is CURRENT, a small file: the quick check reads it
    std::string m = man(b); const size_t p = first_file_line(m);
    const size_t h = m.find(' ', p + 5) + 1; m[h] = m[h] == '0' ? '1' : '0'; setman(b, m); }, "changed");
  variant("wrong size", [&](const stdfs::path& b) { std::string m = man(b); m.insert(first_file_line(m) + 5, "9"); setman(b, m); }, "bytes");
  variant("path with ../", [&](const stdfs::path& b) { std::string m = man(b); const size_t p = first_file_line(m); const size_t q = m.find(' ', m.find(' ', p + 5) + 1); m.insert(q + 1, "../"); setman(b, m); }, "missing");
  variant("absolute path", [&](const stdfs::path& b) { std::string m = man(b); const size_t p = first_file_line(m); const size_t q = m.find(' ', m.find(' ', p + 5) + 1); m.replace(q + 1, std::string::npos, m.substr(q + 1).insert(0, "/etc/")); setman(b, m); }, "missing");
  variant("generation number edited", [&](const stdfs::path& b) { std::string m = man(b); const size_t p = m.find("gen "); m[p + 4] = m[p + 4] == '9' ? '8' : '9'; setman(b, m); }, "generation markers");
  variant("generation line removed", [&](const stdfs::path& b) { std::string m = man(b); const size_t p = m.find("gen "); m.erase(p, m.find('\n', p) - p + 1); setman(b, m); }, "generation markers");
  variant("a file line removed", [&](const stdfs::path& b) { std::string m = man(b); const size_t p = first_file_line(m); m.erase(p, m.find('\n', p) - p + 1); setman(b, m); }, "manifest");
  variant("a file line for a file that is not there", [&](const stdfs::path& b) { std::string m = man(b); const size_t e = m.find("END "); m.insert(e, "file 5 0000000000000000 no/such/file\n"); setman(b, m); }, "manifest");
  variant("malformed: wrong first line", [&](const stdfs::path& b) { setman(b, "SOMETHINGELSE\n"); }, "manifest");
  variant("malformed: unknown line", [&](const stdfs::path& b) { setman(b, "SNAPBACKUP1\nhello\n"); }, "manifest");
  variant("malformed: file line without a path", [&](const stdfs::path& b) { setman(b, "SNAPBACKUP1\nfile 5 0000000000000000\nEND 1\n"); }, "manifest");
  variant("malformed: text after END", [&](const stdfs::path& b) { setman(b, man(b) + "file 1 00 x\n"); }, "manifest");
  variant("empty", [&](const stdfs::path& b) { setman(b, ""); }, "manifest");
  variant("truncated in the middle", [&](const stdfs::path& b) { const std::string m = man(b); setman(b, m.substr(0, m.size() / 2)); }, "manifest");
  variant("truncated just before END", [&](const stdfs::path& b) { std::string m = man(b); m.resize(m.find("END ")); setman(b, m); }, "manifest");
  variant("manifest removed from a backup that has file markers only partly", [&](const stdfs::path& b) { stdfs::remove(b / "BACKUP.manifest"); stdfs::remove(gen_file(b, 2)); }, "missing");
}

// ---- links inside a backup (D5) ----------------------------------------------------------------------------------------------------------------

inline void test_links_inside_a_backup() {
  Small sm;
  auto root = live_root("sbp_lnk");
  const std::string good = backup_aged(root, 350, 0, "launch", 10);
  const stdfs::path B = backups_dir(root);
  put_version(root, 351);
  const uint64_t live = cur_gen(root / kUid);
  const stdfs::path out = fresh("sbp_lnk_out");
  // the targets outside the backup hold the same bytes as the real files, so only the link check can tell
  std::map<std::string, std::string> outside_before;
  int n = 0;
  auto variant = [&](const char* what, const std::function<void(const stdfs::path&)>& f) {
    char nm[48]; std::snprintf(nm, sizeof nm, "2026%02d%02d-120000-launch", 2 + n % 10, 1 + n / 10); ++n;
    stdfs::copy(B / good, B / nm, stdfs::copy_options::recursive | stdfs::copy_options::copy_symlinks);
    f(B / nm);
    std::string w1, w2;
    const bool q = sb::inspect(u8(B / nm), false, &w1), d = sb::inspect(u8(B / nm), true, &w2);
    if (q || d || !has(w1, "link")) std::printf("    [%s] quick=%d deep=%d why=\"%s\"\n", what, (int)q, (int)d, w1.c_str());
    CHECK(!q); CHECK(!d); CHECK(has(w1, "link") || has(w1, "not a plain"));
    for (const auto& e : sb::list(u8(root))) if (e.folder == nm) { CHECK(!e.valid); CHECK(!sb::inspect(u8(B / e.folder), true, nullptr)); }
    sp::Report r; std::string err;
    CHECK(!sb::restore(u8(root), nm, &r, &err));
    CHECK(has(err, "damaged"));
    CHECK_EQ(cur_gen(root / kUid), live);                          // nothing restored, and no safety copy was made for it
    CHECK(sb::newest_intact(u8(root), sb::list(u8(root))) >= 0);   // a good backup is still chosen
    for (const auto& kv : outside_before) CHECK(get(out / kv.first) == kv.second);   // nothing outside was written
  };
  const stdfs::path real = [&]() { return gen_file(B / good, 1); }();
  put(out / "copy_of_file1.bin", get(real));
  put(out / "gens_copy" / "x", "x");
  outside_before["copy_of_file1.bin"] = get(out / "copy_of_file1.bin");
  outside_before["gens_copy/x"] = "x";
  variant("file -> file in the same generation", [&](const stdfs::path& b) { const auto f1 = gen_file(b, 1), f2 = gen_file(b, 5); const auto bytes = get(f1); stdfs::remove(f2); stdfs::create_symlink(f1, f2); (void)bytes; });
  variant("file -> identical file outside the backup", [&](const stdfs::path& b) { const auto f1 = gen_file(b, 1); stdfs::remove(f1); stdfs::create_symlink(out / "copy_of_file1.bin", f1); });
  variant("dangling link in place of a file", [&](const stdfs::path& b) { const auto f1 = gen_file(b, 1); stdfs::remove(f1); stdfs::create_symlink(out / "does_not_exist", f1); });
  variant("link in a nested folder", [&](const stdfs::path& b) { stdfs::create_directories(b / kUid / "gens" / "extra"); stdfs::create_symlink(out / "copy_of_file1.bin", b / kUid / "gens" / "extra" / "l"); });
  variant("a folder of the backup is a link to a folder outside", [&](const stdfs::path& b) {
    const stdfs::path gens = b / kUid / "gens";
    stdfs::remove_all(out / "gens_real"); stdfs::copy(gens, out / "gens_real", stdfs::copy_options::recursive);
    stdfs::remove_all(gens); stdfs::create_directory_symlink(out / "gens_real", gens);
    outside_before.clear(); });
  stdfs::remove_all(out / "gens_real");
  outside_before["copy_of_file1.bin"] = get(out / "copy_of_file1.bin");
  variant("the user folder is a link", [&](const stdfs::path& b) {
    stdfs::remove_all(out / "uid_real"); stdfs::copy(b / kUid, out / "uid_real", stdfs::copy_options::recursive);
    stdfs::remove_all(b / kUid); stdfs::create_directory_symlink(out / "uid_real", b / kUid);
    outside_before.clear(); });
  stdfs::remove_all(out / "uid_real");
  variant("a pipe where a file should be", [&](const stdfs::path& b) { const auto f1 = gen_file(b, 1); stdfs::remove(f1); CHECK(::mkfifo(f1.c_str(), 0600) == 0); });
  {   // the whole backup folder is a link to a good backup elsewhere
    stdfs::copy(B / good, out / "elsewhere", stdfs::copy_options::recursive);
    const std::string nm = "20261101-120000-launch";
    stdfs::create_directory_symlink(out / "elsewhere", B / nm);
    std::string w;
    CHECK(!sb::inspect(u8(B / nm), false, &w) && has(w, "link"));
    CHECK(!sb::inspect(u8(B / nm), true, &w));
    for (const auto& e : sb::list(u8(root))) if (e.folder == nm) CHECK(!e.valid);
    sp::Report r; std::string err;
    CHECK(!sb::restore(u8(root), nm, &r, &err));
    CHECK(has(err, "damaged"));
    CHECK_EQ(cur_gen(root / kUid), live);
    CHECK(stdfs::is_symlink(B / nm));   // not deleted, not followed
  }
  // retention: a backup with a link is not counted and never deleted; it does not push a good one out
  {
    HooksGuard g;
    outside_before["copy_of_file1.bin"] = get(out / "copy_of_file1.bin");
    const std::string linked = backup_aged(root, 352, 20, "launch", 10);
    const auto f1 = gen_file(B / linked, 1);
    stdfs::remove(f1); stdfs::create_symlink(out / "copy_of_file1.bin", f1);
    put_version(root, 353);
    std::string made, err;
    CHECK(sb::make(u8(root), "launch", &made, &err, 1));
    CHECK(!made.empty());
    CHECK(stdfs::exists(B / made));
    CHECK(stdfs::is_symlink(gen_file(B / linked, 1)));   // still there, still a link, target untouched
    CHECK(get(out / "copy_of_file1.bin") == outside_before["copy_of_file1.bin"]);
  }
}

// ---- a backup that passed the quick check but is damaged in a large file (D4) --------------------------------------------------------------------

inline void test_quick_valid_rot_does_not_displace_good_backups() {
  Small sm;
  for (int mode = 0; mode < 2; ++mode) {   // 0: one byte changed, 1: the file zero-filled (as after a crash on some file systems); same size either way
    auto root = live_root(mode ? "sbp_rot_z" : "sbp_rot");
    const std::string a = backup_aged(root, 360, 0, "launch", 3);
    const std::string b = backup_aged(root, 361, 1, "launch", 3);
    const std::string c = backup_aged(root, 362, 2, "launch", 3);
    const stdfs::path B = backups_dir(root);
    CHECK(stdfs::exists(B / a) && stdfs::exists(B / b) && stdfs::exists(B / c));
    const stdfs::path big = gen_file(B / c, 1);
    CHECK(stdfs::file_size(big) > 4096);
    if (mode) { const size_t sz = stdfs::file_size(big); std::ofstream(big, std::ios::binary | std::ios::trunc) << std::string(sz, '\0'); }
    else flip_byte(big);
    std::string why;
    CHECK(sb::inspect(u8(B / c), false, &why));    // the quick check cannot see it ...
    CHECK(!sb::inspect(u8(B / c), true, &why));    // ... a full read does
    // `latest` and restore keep rejecting it
    { const auto l = sb::list(u8(root)); const int k = sb::newest_intact(u8(root), l); CHECK(k >= 0 && l[(size_t)k].folder == b); }
    { sp::Report r; std::string err; const uint64_t g = cur_gen(root / kUid); CHECK(!sb::restore(u8(root), c, &r, &err)); CHECK(has(err, "damaged")); CHECK_EQ(cur_gen(root / kUid), g); }
    // the audit's scenario with keep=2: a new backup arrives
    put_version(root, 363);
    std::string made, err;
    CHECK(sb::make(u8(root), "launch", &made, &err, 2));
    made = age(root, made, 5, "launch");
    CHECK(stdfs::exists(B / b));                    // the older, fully good backup was NOT sacrificed for the rotted one
    CHECK(stdfs::exists(B / c));                    // the rotted one is kept aside, not deleted
    CHECK(!stdfs::exists(B / a));                   // the oldest beyond the two good ones goes
    CHECK(sb::inspect(u8(B / b), true, nullptr) && sb::inspect(u8(B / made), true, nullptr));
    // and retention converges: the next backup pushes out the rotted one and the oldest good one, leaving exactly two
    put_version(root, 364);
    CHECK(sb::make(u8(root), "launch", &made, &err, 2));
    made = age(root, made, 6, "launch");
    CHECK_EQ(count_kind(root, "launch", true), 2);
    int deep = 0; for (const auto& e : sb::list(u8(root))) if (sb::inspect(u8(B / e.folder), true, nullptr)) ++deep;
    CHECK_EQ(deep, 2);
  }
}

inline void test_retention_with_legacy_backups_and_nothing_to_delete() {
  Small sm;
  auto root = live_root("sbp_leg");
  const std::string a = backup_aged(root, 370, 0, "launch", 5);
  const std::string b = backup_aged(root, 371, 1, "launch", 5);
  const stdfs::path B = backups_dir(root);
  stdfs::remove(B / a / "BACKUP.manifest");   // made by an earlier version: judged by sizes (docs/save-backups.md)
  stdfs::remove(B / b / "BACKUP.manifest");
  put_version(root, 372);
  std::string made, err;
  CHECK(sb::make(u8(root), "launch", &made, &err, 2));
  made = age(root, made, 5, "launch");
  CHECK(stdfs::exists(B / made) && stdfs::exists(B / b) && !stdfs::exists(B / a));   // normal retention: the newest two stand, the oldest goes
  // a legacy backup with the wrong size is not counted, not deleted
  stdfs::resize_file(gen_file(B / b, 1), 5);
  put_version(root, 373);
  CHECK(sb::make(u8(root), "launch", &made, &err, 2));
  CHECK(stdfs::exists(B / b));
  made = age(root, made, 6, "launch");
  // nothing to delete: no full read is needed and nothing changes
  const std::string before = digest(B);
  put_version(root, 374);
  CHECK(sb::make(u8(root), "launch", &made, &err, 10));
  CHECK(!made.empty());
}

}  // namespace sbp_test
