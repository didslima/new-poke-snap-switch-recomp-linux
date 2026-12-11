// SPDX-License-Identifier: MIT
// Whole-save backups, save import/export and the zip profile backups on Linux (runtime/hle/save_backup.cpp, save_port.cpp, sync_backup.cpp).
// Runs upstream v1.5.0's own test bodies (tests/hle/{save_port,save_backup,sync_backup}_tests.h, unchanged) and adds what those only run on Windows:
// "a running game holds the save folder" through the same flock the game takes (hle_host_posix.cpp), in this process and from another one.
// Every folder is under the temp directory; nothing reads or writes real user data.
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "hle/hle.h"
#include "hle/hle_config.h"
#include "hle/hle_host.h"
#include "hle/profiles.h"
#include "hle/save_gen.h"

namespace stdfs = std::filesystem;
extern "C" void os_get_stats(void*) {}

static int g_checks = 0, g_failed = 0;
static const char* g_test = "";
#define CHECK(cond) do { ++g_checks; if (!(cond)) { ++g_failed; std::printf("  FAIL [%s] %s:%d: %s\n", g_test, __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { ++g_checks; auto va = (a); auto vb = (b); if (!(va == vb)) { ++g_failed; std::printf("  FAIL [%s] %s:%d: %s == %s (got %lld vs %lld)\n", g_test, __FILE__, __LINE__, #a, #b, (long long)va, (long long)vb); } } while (0)
static stdfs::path g_tmp;
// The upstream test header calls the Windows CRT's _putenv_s, where an empty value removes the variable.
static int _putenv_s(const char* k, const char* v) { return (v && *v) ? ::setenv(k, v, 1) : ::unsetenv(k); }

#include "../hle/save_port_tests.h"
#include "../hle/save_backup_tests.h"
#include "../hle/sync_backup_tests.h"

namespace lx_test {
using namespace sp_test;
namespace sb = hle::savebackup;

// Holds <root>/.snap.lock the way a running game does (fs_core.cpp mount_save -> try_acquire_save_lock).
struct GameHoldsSave {
  void* h = nullptr;
  explicit GameHoldsSave(const stdfs::path& root) {
    std::error_code ec;
    stdfs::create_directories(root, ec);
    CHECK_EQ(hle::host::try_acquire_save_lock(u8(root / ".snap.lock"), &h), 0);
  }
  ~GameHoldsSave() { release(); }
  void release() { if (h) { hle::host::release_save_lock(h); h = nullptr; } }
};

inline void test_import_refused_while_running() {
  Small sm;
  auto src = fresh("lx_src"), root = fresh("lx_root");
  make_save(src, 12);
  sp::Report r; std::string err; bool running = false;
  {
    GameHoldsSave game(root);
    CHECK(hle::profiles::save_in_use(u8(root)));
    CHECK(!sp::import_save(u8(src), u8(root), "", &r, &err, &running));
    CHECK(running);
    CHECK(has(err, "running"));
    CHECK(!stdfs::exists(root / "534e4150524543310000000000000001" / "CURRENT"));   // nothing was written
  }
  CHECK(!hle::profiles::save_in_use(u8(root)));
  CHECK(sp::import_save(u8(src), u8(root), "", &r, &err, &running));   // released: works
  CHECK(!running);
  CHECK(!hle::profiles::save_in_use(u8(root)));                          // the import let go of the lock again
}

inline void test_restore_refused_while_running() {
  Small sm;
  auto root = sb_test::live_root("lx_sb");
  std::string made, err;
  sb_test::put_version(root, 60);
  CHECK(sb::make(u8(root), "launch", &made, &err, 10));
  sb_test::put_version(root, 61);
  const auto uid = root / sb_test::kUid;
  const uint64_t gen = sb_test::cur_gen(uid);
  sp::Report r; bool running = false;
  {
    GameHoldsSave game(root);
    CHECK(!sb::restore(u8(root), made, &r, &err, &running));
    CHECK(running);
    CHECK_EQ(sb_test::cur_gen(uid), gen);   // nothing changed
  }
  CHECK(sb::restore(u8(root), made, &r, &err, &running));
  CHECK(sb_test::cur_gen(uid) > gen);       // after the game closed the restore goes in as a NEW generation
  CHECK(sg::gen_valid(uid, gen));            // and the generation that was current is still there
}

// Another process holds the lock: refused. The lock must go away with that process (a crashed game never blocks a restore).
inline void test_lock_held_by_another_process() {
  Small sm;
  auto src = fresh("lx2_src"), root = fresh("lx2_root");
  make_save(src, 14);
  int up[2];
  CHECK(pipe(up) == 0);
  const pid_t pid = fork();
  if (pid == 0) {   // the "game": take the lock, say so, then wait to be killed
    GameHoldsSave game(root);
    const char ok = game.h ? 'y' : 'n';
    (void)!write(up[1], &ok, 1);
    for (;;) pause();
  }
  char c = 0;
  CHECK(read(up[0], &c, 1) == 1 && c == 'y');
  sp::Report r; std::string err; bool running = false;
  CHECK(hle::profiles::save_in_use(u8(root)));
  CHECK(!sp::import_save(u8(src), u8(root), "", &r, &err, &running));
  CHECK(running);
  CHECK(!stdfs::exists(root / "534e4150524543310000000000000001" / "CURRENT"));
  kill(pid, SIGKILL);
  int st = 0;
  waitpid(pid, &st, 0);
  CHECK(!hle::profiles::save_in_use(u8(root)));
  CHECK(sp::import_save(u8(src), u8(root), "", &r, &err, &running));   // the dead process's lock did not block it
  close(up[0]); close(up[1]);
}

// The wait loop for a closing game must really wait on Linux (it used to be a no-op without Windows' Sleep): a lock released after ~1 s lets the
// queued restore through.
inline void test_queued_restore_waits_for_the_closing_game() {
  Small sm;
  auto root = sb_test::live_root("lx3_sb");
  std::string made, err;
  sb_test::put_version(root, 70);
  CHECK(sb::make(u8(root), "launch", &made, &err, 10));
  sb_test::put_version(root, 71);
  const auto uid = root / sb_test::kUid;
  const uint64_t gen = sb_test::cur_gen(uid);
  CHECK(sb::queue_restore(u8(root), made, &err));
  hle::config().save_root = u8(root);
  GameHoldsSave game(root);
  std::thread closer([&] { std::this_thread::sleep_for(std::chrono::milliseconds(1200)); game.release(); });
  const auto t0 = std::chrono::steady_clock::now();
  sb::apply_queued_restore();
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  closer.join();
  CHECK(secs >= 1.0 && secs < 6.0);                      // it waited for the lock, did not give up at once, and did not wait out the whole 6 s
  CHECK(sb_test::cur_gen(uid) > gen);                    // and the queued restore was applied
  CHECK(sb::queued_restore(u8(root)).empty());
}
}  // namespace lx_test

int main() {
  g_tmp = stdfs::temp_directory_path() / ("snap_save_backup_linux_" + std::to_string((unsigned long long)getpid()));
  std::error_code ec;
  stdfs::remove_all(g_tmp, ec);
  stdfs::create_directories(g_tmp, ec);
  struct T { const char* name; void (*fn)(); };
  const T tests[] = {
      {"saveport.folder", sp_test::test_folder},
      {"saveport.zip", sp_test::test_zip_and_nested},
      {"saveport.nested", sp_test::test_nested_folder},
      {"saveport.ryujinx", sp_test::test_ryujinx_layout},
      {"saveport.yuzu", sp_test::test_yuzu_layout},
      {"saveport.rejects", sp_test::test_rejects},
      {"saveport.old_version", sp_test::test_old_version_warns},
      {"saveport.backup", sp_test::test_backup_preserved},
      {"saveport.export", sp_test::test_export},
      {"saveport.zip_export", sp_test::test_zip_export},
      {"saveport.detect", sp_test::test_detect},
      {"savebackup.make", sb_test::test_make_and_list},
      {"savebackup.prune", sb_test::test_prune_and_off},
      {"savebackup.restore", sb_test::test_restore},
      {"syncbackup.settings", sy_test::test_sha_and_settings},
      {"syncbackup.zip", sy_test::test_backup_zip_and_manifest},
      {"syncbackup.zip64", sy_test::test_zip64},
      {"syncbackup.rotation", sy_test::test_rotation},
      {"syncbackup.interrupted", sy_test::test_interrupted_write},
      {"syncbackup.not_ready", sy_test::test_save_not_ready},
      {"syncbackup.restore_new", sy_test::test_restore_new_profile},
      {"syncbackup.restore_replace", sy_test::test_restore_replace_current},
      {"linux.import_refused_while_running", lx_test::test_import_refused_while_running},
      {"linux.restore_refused_while_running", lx_test::test_restore_refused_while_running},
      {"linux.lock_held_by_another_process", lx_test::test_lock_held_by_another_process},
      {"linux.queued_restore_waits", lx_test::test_queued_restore_waits_for_the_closing_game},
  };
  int ran = 0, bad_before = 0;
  for (const auto& t : tests) {
    g_test = t.name;
    bad_before = g_failed;
    t.fn();
    ++ran;
    std::printf("%s %s\n", g_failed == bad_before ? "ok  " : "FAIL", t.name);
  }
  stdfs::remove_all(g_tmp, ec);
  std::printf("save_backup_linux_test: %d tests, %d checks, %d failed\n", ran, g_checks, g_failed);
  return g_failed ? 1 : 0;
}
