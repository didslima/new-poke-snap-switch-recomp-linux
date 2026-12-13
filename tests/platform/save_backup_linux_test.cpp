// SPDX-License-Identifier: MIT
// Whole-save backups, save import/export and the zip profile backups on Linux (runtime/hle/save_backup.cpp, save_port.cpp, sync_backup.cpp).
// Runs upstream v1.5.0's own test bodies (tests/hle/{save_port,save_backup,sync_backup}_tests.h, unchanged) and adds what those only run on Windows:
// "a running game holds the save folder" through the same flock the game takes (hle_host_posix.cpp), in this process and from another one.
// Every folder is under the temp directory; nothing reads or writes real user data.
#include <poll.h>
#include <signal.h>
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
#include "hle/sync_backup.h"
#include "linux/backups_linux.h"
#include "linux/crash_linux.h"
#include "linux/session_linux.h"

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
#include "../hle/save_backup_policy_tests.h"
#include "../hle/save_backup_test_api.h"
#include "../hle/sync_backup_tests.h"
#include "../hle/crash_resume_tests.h"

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
// The queued restore request is removed only after the restore succeeded (audit F3): kept when the restore fails, when the game still holds the save,
// and when the process dies in the middle; consumed by a success.
static void kill_in_copy(const std::string&) { ::_exit(42); }   // runs inside make() of the restore's safety backup: the process "dies" there
inline std::string pending_path(const stdfs::path& root) { return u8(stdfs::path(sb::backup_root(u8(root))) / "restore.pending"); }
inline void test_queued_restore_is_consumed_only_on_success() {
  Small sm;
  auto root = sb_test::live_root("lx5_q");
  std::string made, err;
  sb_test::put_version(root, 80);
  CHECK(sb::make(u8(root), "launch", &made, &err, 10));
  sb_test::put_version(root, 81);
  const auto uid = root / sb_test::kUid;
  const uint64_t gen = sb_test::cur_gen(uid);
  hle::config().save_root = u8(root);

  // failure: the named backup is gone by the next start (queue_restore itself refuses a name that does not exist). The request stays, the save is as it was.
  std::string gone;
  CHECK(sb::make(u8(root), "import", &gone, &err, 10));
  CHECK(sb::queue_restore(u8(root), gone, &err));
  stdfs::remove_all(stdfs::path(sb::backup_root(u8(root))) / gone);
  const std::string req = get(pending_path(root));
  sb::apply_queued_restore();
  CHECK(stdfs::exists(pending_path(root)) && get(pending_path(root)) == req);
  CHECK(sb::queued_restore(u8(root)) == gone);
  CHECK_EQ(sb_test::cur_gen(uid), gen);
  sb::apply_queued_restore();   // and the next start tries again, with the same result: it does not turn into something else
  CHECK(stdfs::exists(pending_path(root)));
  CHECK_EQ(sb_test::cur_gen(uid), gen);

  // failure: a damaged backup folder (nothing loadable inside) is refused the same way
  stdfs::create_directories(stdfs::path(sb::backup_root(u8(root))) / "20200102-000000-launch" / sb_test::kUid);
  CHECK(sb::queue_restore(u8(root), "20200102-000000-launch", &err));   // (a folder that exists is accepted; the restore itself refuses it)
  sb::apply_queued_restore();
  CHECK(stdfs::exists(pending_path(root)));
  CHECK_EQ(sb_test::cur_gen(uid), gen);

  // interruption: the process dies inside the restore (here: while it copies the safety backup). The request is still there afterwards, the save is
  // intact, and the next start finishes the job and removes the request.
  CHECK(sb::queue_restore(u8(root), made, &err));
  fflush(nullptr);
  const pid_t pid = fork();
  if (pid == 0) {
    sb::TestHooks h; h.after_copy = &kill_in_copy;
    sb::set_test_hooks(h);
    sb::apply_queued_restore();
    ::_exit(0);   // not reached when the hook fires
  }
  int st = 0;
  CHECK(waitpid(pid, &st, 0) == pid);
  CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 42);   // it did die inside the restore
  CHECK(stdfs::exists(pending_path(root)) && sb::queued_restore(u8(root)) == made);
  CHECK_EQ(sb_test::cur_gen(uid), gen);
  CHECK(sg::gen_valid(uid, gen));
  for (const auto& e : sb::list(u8(root))) CHECK(e.folder != "" );   // listing still works with the dead process's leftovers
  sb::apply_queued_restore();
  CHECK(!stdfs::exists(pending_path(root)));
  CHECK(sb_test::cur_gen(uid) > gen);   // the restore happened, as a new generation
  CHECK(sg::gen_valid(uid, sb_test::cur_gen(uid)));
}
// the game still holds the save for the whole wait: the restore does not happen and the request stays
inline void test_queued_restore_kept_while_game_runs() {
  Small sm;
  auto root = sb_test::live_root("lx5_run");
  std::string made, err;
  sb_test::put_version(root, 90);
  CHECK(sb::make(u8(root), "launch", &made, &err, 10));
  sb_test::put_version(root, 91);
  const auto uid = root / sb_test::kUid;
  const uint64_t gen = sb_test::cur_gen(uid);
  CHECK(sb::queue_restore(u8(root), made, &err));
  hle::config().save_root = u8(root);
  GameHoldsSave game(root);
  sb::apply_queued_restore();   // waits ~6 s, then gives up
  CHECK(stdfs::exists(pending_path(root)));
  CHECK_EQ(sb_test::cur_gen(uid), gen);
  game.release();
  sb::apply_queued_restore();   // once the game is gone the same request goes through
  CHECK(!stdfs::exists(pending_path(root)));
  CHECK(sb_test::cur_gen(uid) > gen);
}
// --backups (host/linux/backups_linux.cpp) end to end on real folders under the temp directory: now / list / verify / restore, the refusals,
// "auto" being a no-op when backups are off, and the process that starts after the game closes.
inline std::string joined(const std::vector<std::string>& v) { std::string r; for (auto& l : v) r += l + "\n"; return r; }
inline int cli(const std::vector<std::string>& a, std::vector<std::string>* out = nullptr) {
  std::vector<std::string> sink;
  return snap_linux::run_backups_command(a, [&](const std::string& l) { (out ? *out : sink).push_back(l); });
}
inline size_t count_zips(const stdfs::path& d) {
  size_t n = 0; std::error_code ec;
  for (auto& e : stdfs::directory_iterator(d, ec)) if (e.path().extension() == ".zip") ++n;
  return n;
}
inline void test_backups_command() {
  Small sm;
  const stdfs::path base = fresh("lx4_base"), out = base / "out";
  stdfs::create_directories(base / "cfg");
  setenv("SNAP_PROFILES_DIR", u8(base / "profiles").c_str(), 1);
  setenv("SNAP_CONFIG_DIR", u8(base / "cfg").c_str(), 1);
  unsetenv("SNAP_SAVE_DIR"); unsetenv("SNAP_SYNC_BACKUP_FOLDER"); unsetenv("SNAP_SYNC_BACKUP"); unsetenv("SNAP_PROFILE"); unsetenv("SNAP_SYNC_BACKUP_KEEP"); unsetenv("SNAP_SYNC_BACKUP_INCLUDE");
  std::vector<std::string> o;
  CHECK_EQ(cli({"bogus"}, &o), 2);
  CHECK_EQ(cli({}, &o), 0);                  // no folder chosen: list says so, exit 0
  CHECK_EQ(cli({"now"}, &o), 1);             // but a backup cannot be made
  CHECK(has(joined(o), "No backup folder"));
  // a save in the profile the next start uses
  std::string label;
  const std::string root = hle::tool_save_root("", &label);
  CHECK(!root.empty());
  auto src = fresh("lx4_src");
  make_save(src, 31);
  sp::Report r; std::string err;
  CHECK(sp::import_save(u8(src), root, "", &r, &err));
  setenv("SNAP_SYNC_BACKUP_FOLDER", u8(out).c_str(), 1);
  setenv("SNAP_SYNC_BACKUP", "1", 1);
  setenv("SNAP_SYNC_BACKUP_KEEP", "5", 1);
  o.clear();
  CHECK_EQ(cli({"config"}, &o), 0);          // the flags of this run become backup.json ...
  CHECK(stdfs::exists(base / "cfg" / "backup.json") && has(joined(o), "keep 5"));
  unsetenv("SNAP_SYNC_BACKUP_FOLDER"); unsetenv("SNAP_SYNC_BACKUP"); unsetenv("SNAP_SYNC_BACKUP_KEEP");
  {
    const auto saved = hle::syncbackup::read_settings(u8(base / "cfg"));   // ... and a later run with no flags reads them back
    CHECK(saved.enabled && saved.keep == 5 && saved.folder == u8(out));
  }
  setenv("SNAP_SYNC_BACKUP_FOLDER", u8(out).c_str(), 1);
  setenv("SNAP_SYNC_BACKUP", "0", 1);
  CHECK_EQ(cli({"auto"}, &o), 0);            // backups off: auto does nothing at all
  CHECK(!stdfs::exists(out) || count_zips(out) == 0);
  setenv("SNAP_SYNC_BACKUP", "1", 1);
  o.clear();
  CHECK_EQ(cli({"now"}, &o), 0);
  CHECK_EQ(count_zips(out), (size_t)1);
  o.clear();
  CHECK_EQ(cli({"list"}, &o), 0);
  CHECK(has(joined(o), "newest first") && has(joined(o), "1  "));
  CHECK_EQ(cli({"verify"}), 0);
  CHECK_EQ(cli({"verify", "7"}), 1);          // no such backup
  CHECK_EQ(cli({"verify", "x"}), 2);
  CHECK_EQ(cli({"restore", "latest", "--into-current"}), 2);   // replacing needs --yes
  CHECK_EQ(cli({"restore", "latest", "--what"}), 2);
  // the restore goes into a NEW profile; the profile in use is untouched
  size_t before = 0, after = 0;
  { hle::profiles::Store st(u8(base / "profiles")); st.load(); before = st.list().size(); }
  o.clear();
  CHECK_EQ(cli({"restore", "latest"}, &o), 0);
  { hle::profiles::Store st(u8(base / "profiles")); st.load(); after = st.list().size(); }
  CHECK_EQ(after, before + 1);
  CHECK(has(joined(o), "new profile"));
  // damaged zip: verify says so and exits 1
  stdfs::path z;
  for (auto& e : stdfs::directory_iterator(out)) if (e.path().extension() == ".zip") z = e.path();
  { std::string zb = get(z); CHECK(zb.size() > 400); for (size_t i = 0; i < 40; ++i) zb[zb.size() / 2 + i] ^= 0x5a; std::ofstream f(z, std::ios::binary | std::ios::trunc); f.write(zb.data(), (std::streamsize)zb.size()); }
  o.clear();
  CHECK_EQ(cli({"verify", "1"}, &o), 1);
  CHECK(has(joined(o), "did not verify"));
  unsetenv("SNAP_SYNC_BACKUP_FOLDER"); unsetenv("SNAP_SYNC_BACKUP"); unsetenv("SNAP_PROFILES_DIR"); unsetenv("SNAP_CONFIG_DIR");
}

inline void test_spawn_after_exit() {
  const stdfs::path base = fresh("lx5_base");
  stdfs::create_directories(base / "cfg");
  setenv("SNAP_CONFIG_DIR", u8(base / "cfg").c_str(), 1);
  unsetenv("SNAP_SAVE_DIR");
  const stdfs::path fake = base / "fake_appimage.sh", marker = base / "marker.txt";
  { std::ofstream f(fake); f << "#!/bin/sh\necho \"$@ sid=$(ps -o sid= -p $$ | tr -d ' ') pid=$$\" > '" << marker.string() << "'\n"; }
  stdfs::permissions(fake, stdfs::perms::owner_all);
  setenv("APPIMAGE", u8(fake).c_str(), 1);
  setenv("SNAP_SYNC_BACKUP", "0", 1);
  CHECK(!snap_linux::spawn_backup_after_exit());                       // off: nothing starts
  setenv("SNAP_SYNC_BACKUP", "1", 1);
  CHECK(!snap_linux::spawn_backup_after_exit());                       // on, but no folder chosen
  setenv("SNAP_SYNC_BACKUP_FOLDER", u8(base / "out").c_str(), 1);
  setenv("SNAP_SAVE_DIR", "/nonexistent-test-run", 1);
  unsetenv("SNAP_SYNC_BACKUP");
  setenv("SNAP_SYNC_BACKUP_FOLDER", u8(base / "out").c_str(), 1);
  CHECK(!snap_linux::spawn_backup_after_exit());                       // a test run with its own save folder never starts one
  unsetenv("SNAP_SAVE_DIR");
  setenv("SNAP_SYNC_BACKUP", "1", 1);
  CHECK(snap_linux::spawn_backup_after_exit());                        // through $APPIMAGE, as an AppImage start must
  std::string text;
  for (int i = 0; i < 100 && text.empty(); ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(50)); text = get(marker); }
  CHECK(has(text, "--backups auto"));
  // detached into its own session, so it outlives the game's process group
  const auto p = text.find("sid="), q = text.find(" pid=");
  CHECK(p != std::string::npos && q != std::string::npos && text.substr(p + 4, q - p - 4) == text.substr(q + 5, text.find('\n') - q - 5));
  unsetenv("APPIMAGE"); unsetenv("SNAP_SYNC_BACKUP"); unsetenv("SNAP_SYNC_BACKUP_FOLDER"); unsetenv("SNAP_CONFIG_DIR");
}
// ---- crash resume on Linux (host/linux/session_linux.cpp) --------------------------------------------------------------------------------------
inline void set_crash_dir(const stdfs::path& d) { stdfs::create_directories(d); setenv("SNAP_CRASH_DIR", u8(d).c_str(), 1); unsetenv("SNAP_CRASH_PROMPT"); }

inline void test_session_marker_lifecycle() {
  const stdfs::path d = fresh("lx6_dir");
  set_crash_dir(d);
  CHECK(snap_linux::session_enabled());
  CHECK(!snap_linux::session_previous("").found);                    // nothing yet
  CHECK(snap_linux::session_begin());
  CHECK(stdfs::exists(d / "session.marker") && !stdfs::exists(d / "session.marker.tmp"));
  auto p = snap_linux::session_previous("");
  CHECK(p.found && p.running && !p.unclean);                         // this process owns it and is alive: nothing to report
  CHECK(snap_linux::process_start_ticks(getpid()) != 0);
  snap_session_end();                                                // clean exit removes it
  CHECK(!stdfs::exists(d / "session.marker"));
  CHECK(!snap_linux::session_previous("").found);
  snap_session_end();                                                // twice, or with no marker: harmless
}

// A game that is killed (no handler, no cleanup: SIGKILL) leaves the marker, and the next start sees it with the dead owner.
inline void test_session_after_kill_and_clean_exit() {
  const stdfs::path d = fresh("lx7_dir");
  set_crash_dir(d);
  int up[2];
  CHECK(pipe(up) == 0);
  pid_t pid = fork();
  if (pid == 0) { const char ok = snap_linux::session_begin() ? 'y' : 'n'; (void)!write(up[1], &ok, 1); for (;;) pause(); }
  char c = 0;
  CHECK(read(up[0], &c, 1) == 1 && c == 'y');
  auto live = snap_linux::session_previous("");
  CHECK(live.found && live.running && !live.unclean);                // the game is still running
  CHECK(!snap_linux::session_begin());                               // a second one must not take the marker of a live game
  kill(pid, SIGKILL);
  int st = 0; waitpid(pid, &st, 0);
  auto dead = snap_linux::session_previous("");
  CHECK(dead.found && dead.unclean && !dead.running);
  CHECK(has(snap_linux::session_notice(dead), "closed unexpectedly") && has(snap_linux::session_notice(dead), "intact"));
  snap_session_end();                                                // not the owner: leaves another process's marker alone
  CHECK(stdfs::exists(d / "session.marker"));
  snap_linux::session_acknowledge();                                 // told once, then gone
  CHECK(!snap_linux::session_previous("").found);
  // a game that exits cleanly (child calls the clean-exit hook) leaves nothing
  pid = fork();
  if (pid == 0) { snap_linux::session_begin(); snap_session_end(); _exit(0); }
  waitpid(pid, &st, 0);
  CHECK(!snap_linux::session_previous("").found);
  close(up[0]); close(up[1]);
}

// ---- a shutdown signal and the session marker (host/linux/crash_linux.cpp + session_linux.cpp, as the present loop in init_linux.cpp uses them) ----
// Every wait below is bounded (poll with a deadline, waitpid with a deadline, then SIGKILL), so a broken handler fails the test and cannot hang CI.
extern "C" void snap_fs_drain_for_exit(int ms);   // runtime/hle/fs.cpp: what every graceful exit calls, and it ends the session
inline bool wait_readable(int fd, int ms) { struct pollfd p = {fd, POLLIN, 0}; return poll(&p, 1, ms) == 1 && (p.revents & POLLIN); }

// Waits for `pid` for at most `ms`; kills it when it does not end in time. Returns waitpid's status, or -1 when it had to be killed.
inline int reap_bounded(pid_t pid, int ms) {
  int st = 0;
  for (int i = 0; i < ms; ++i) {
    const pid_t r = waitpid(pid, &st, WNOHANG);
    if (r == pid) return st;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  kill(pid, SIGKILL);
  waitpid(pid, &st, 0);
  return -1;
}

// A child that owns the marker with the normal signal handlers installed. `ready` is written once both are in place. In the graceful mode it then
// does what the present loop does: poll check_present_exit, and on a request run snap_fs_drain_for_exit (which ends the session) and _Exit(code).
// In the forced mode it does not poll (nobody honours the first request): it reports through `ready` when the handler has recorded it, then waits
// to be forced out by the second one. Exit 9x means the child itself could not do its part.
inline pid_t spawn_signal_game(bool graceful, int ready[2]) {
  std::fflush(nullptr);
  const pid_t pid = fork();
  if (pid != 0) return pid;
  close(ready[0]);
  if (!snap_linux::install_signal_handlers(true)) _exit(91);
  if (!snap_linux::session_begin()) _exit(92);
  char c = 'r';
  if (write(ready[1], &c, 1) != 1) _exit(93);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  for (;;) {
    if (std::chrono::steady_clock::now() > deadline) _exit(94);
    if (graceful) {
      int code = 0;
      if (snap_linux::check_present_exit(false, &code)) {
        snap_fs_drain_for_exit(100);
        std::fflush(nullptr);
        std::_Exit(code);
      }
    } else if (snap_linux::shutdown_requested()) {
      c = 'q';
      if (write(ready[1], &c, 1) != 1) _exit(95);
      // the second request ends this process inside the handler; the wait only has to outlast it
      for (;;) { if (std::chrono::steady_clock::now() > deadline) _exit(96); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

// ONE SIGTERM from outside: the game leaves through the graceful path, so it exits 128 + SIGTERM and takes its marker with it.
inline void test_session_one_sigterm_is_graceful() {
  struct sigaction cur{};
  if (sigaction(SIGTERM, nullptr, &cur) != 0 || (!(cur.sa_flags & SA_SIGINFO) && cur.sa_handler == SIG_IGN)) return;   // ignored here (nohup): the installer keeps SIG_IGN
  const stdfs::path d = fresh("lx9_dir");
  set_crash_dir(d);
  int ready[2];
  CHECK(pipe(ready) == 0);
  const pid_t pid = spawn_signal_game(true, ready);
  close(ready[1]);
  char c = 0;
  const bool up = wait_readable(ready[0], 10000) && read(ready[0], &c, 1) == 1 && c == 'r';
  CHECK(up);
  if (up) {
    CHECK(stdfs::exists(d / "session.marker"));                       // the game owns it while it runs
    CHECK(kill(pid, SIGTERM) == 0);                                   // exactly one
  }
  const int st = reap_bounded(pid, 15000);
  if (!up) kill(pid, SIGKILL);
  CHECK(st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == 128 + SIGTERM);
  CHECK(!stdfs::exists(d / "session.marker"));                        // removed by the drain, not left for the next start to report
  CHECK(!snap_linux::session_previous("").found);
  close(ready[0]);
}

// A SECOND request that arrives before the first was honoured forces the exit at once (nobody is polling): still 128 + SIGTERM, but the drain never
// ran, so the marker stays and the next start reports an unclean session. The parent sends the second request only after the child reported that the
// handler recorded the first, so the order does not depend on timing (two requests sent together can merge into one).
inline void test_session_second_sigterm_forces_exit_and_keeps_marker() {
  struct sigaction cur{};
  if (sigaction(SIGTERM, nullptr, &cur) != 0 || (!(cur.sa_flags & SA_SIGINFO) && cur.sa_handler == SIG_IGN)) return;
  const stdfs::path d = fresh("lx10_dir");
  set_crash_dir(d);
  int ready[2];
  CHECK(pipe(ready) == 0);
  const pid_t pid = spawn_signal_game(false, ready);
  close(ready[1]);
  char c = 0;
  bool up = wait_readable(ready[0], 10000) && read(ready[0], &c, 1) == 1 && c == 'r';
  CHECK(up);
  bool recorded = false;
  if (up) {
    CHECK(kill(pid, SIGTERM) == 0);                                   // first: only recorded
    c = 0;
    recorded = wait_readable(ready[0], 10000) && read(ready[0], &c, 1) == 1 && c == 'q';
    CHECK(recorded);
    if (recorded) {
      CHECK(stdfs::exists(d / "session.marker"));                     // still there: the first request alone ends nothing
      CHECK(kill(pid, SIGTERM) == 0);                                 // second: forced out
    }
  }
  const int st = reap_bounded(pid, 15000);
  if (!recorded) kill(pid, SIGKILL);
  CHECK(st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == 128 + SIGTERM);
  CHECK(stdfs::exists(d / "session.marker"));
  const auto prev = snap_linux::session_previous("");
  CHECK(prev.found && prev.unclean && !prev.running);                 // the owner is gone: the next start reports it
  CHECK(has(snap_linux::session_notice(prev), "closed unexpectedly"));
  snap_linux::session_acknowledge();
  CHECK(!snap_linux::session_previous("").found);
  close(ready[0]);
}

inline void test_session_stale_pid_torn_marker_and_switch() {
  const stdfs::path d = fresh("lx8_dir");
  set_crash_dir(d);
  // the pid is alive (this process) but the recorded start time is not ours: the pid was reused, so the owner is gone
  { snap_resume::Session s; s.pid = (uint64_t)getpid(); s.start = snap_linux::process_start_ticks(getpid()) + 777; s.when = 1; std::ofstream(d / "session.marker") << snap_resume::format(s); }
  auto p = snap_linux::session_previous("");
  CHECK(p.found && p.unclean && !p.running);
  // a torn marker (no pid): unclean, not "no marker"
  { std::ofstream(d / "session.marker", std::ios::trunc) << "pid="; }
  p = snap_linux::session_previous("");
  CHECK(p.found && p.unclean);
  { std::ofstream(d / "session.marker", std::ios::trunc); }
  CHECK(snap_linux::session_previous("").unclean);
  // a scene in the marker is named in the notice
  { snap_resume::Session s; s.pid = 999999; s.scene = "map_select"; s.when = 1; std::ofstream(d / "session.marker", std::ios::trunc) << snap_resume::format(s); }
  CHECK(has(snap_linux::session_notice(snap_linux::session_previous("")), "the course map"));
  // the crash report is named when it is newer than the marker
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  { std::ofstream(d / "_crash.txt") << "x"; }
  CHECK(has(snap_linux::session_notice(snap_linux::session_previous("")), "_crash.txt"));
  // off switch: no marker is written and nothing is reported
  setenv("SNAP_CRASH_PROMPT", "0", 1);
  CHECK(!snap_linux::session_enabled() && !snap_linux::session_begin() && !snap_linux::session_previous("").found);
  setenv("SNAP_CRASH_PROMPT", "off", 1);
  CHECK(!snap_linux::session_enabled());
  unsetenv("SNAP_CRASH_PROMPT");
  // a save folder that is damaged is reported with how to get back; an intact one says so
  Small sm;
  auto root = sb_test::live_root("lx8_sb");
  sb_test::put_version(root, 81);
  CHECK(!snap_linux::session_previous(u8(root)).save_flagged);
  const auto uid = root / sb_test::kUid;
  stdfs::remove(sg::gen_ok(uid, sb_test::cur_gen(uid)));
  { std::ofstream(uid / "CURRENT", std::ios::trunc) << "garbage"; }
  p = snap_linux::session_previous(u8(root));
  CHECK(p.unclean && p.save_flagged);
  CHECK(has(snap_linux::session_notice(p), "looks damaged") && has(snap_linux::session_notice(p), "--restore-backup"));
  unsetenv("SNAP_CRASH_DIR");
}

// --restore-backup (host/linux/backups_linux.cpp): list, restore, the refusals, and the damaged-save path it exists for.
inline void test_restore_backup_command() {
  Small sm;
  const stdfs::path base = fresh("lx9_base");
  setenv("SNAP_PROFILES_DIR", u8(base / "profiles").c_str(), 1);
  unsetenv("SNAP_SAVE_DIR"); unsetenv("SNAP_PROFILE"); unsetenv("SNAP_SAVE_BACKUP_KEEP");
  std::vector<std::string> o;
  auto run = [&](const std::vector<std::string>& a) { o.clear(); return snap_linux::run_restore_backup_command(a, [&](const std::string& l) { o.push_back(l); }); };
  std::string label;
  const std::string root = hle::tool_save_root("", &label);
  CHECK(!root.empty());
  CHECK_EQ(run({}), 0);                                              // no backups yet
  CHECK(has(joined(o), "no backups"));
  auto src = fresh("lx9_src");
  make_save(src, 91);
  sp::Report r; std::string err;
  CHECK(sp::import_save(u8(src), root, "", &r, &err));
  std::string made;
  CHECK(hle::savebackup::make(root, "launch", &made, &err, 10));
  const stdfs::path uid = stdfs::path(root) / "534e4150524543310000000000000001";
  const uint64_t gen = sb_test::cur_gen(uid);
  CHECK_EQ(run({}), 0);
  CHECK(has(joined(o), "newest first") && has(joined(o), "1  "));
  CHECK_EQ(run({"zero"}), 2);
  CHECK_EQ(run({"0"}), 2);
  CHECK_EQ(run({"1", "2"}), 2);
  CHECK_EQ(run({"9"}), 1);                                           // no such backup
  // the game holds the save: refused, nothing changes
  { GameHoldsSave game{stdfs::path(root)}; CHECK(hle::profiles::save_in_use(root)); CHECK_EQ(run({"latest"}), 1); CHECK(has(joined(o), "not restored")); CHECK_EQ(sb_test::cur_gen(uid), gen); }
  // the damaged save this command exists for: flagged before, fine after
  stdfs::remove(sg::gen_ok(uid, gen));
  { std::ofstream(uid / "CURRENT", std::ios::trunc) << "garbage"; }
  CHECK(hle::savebackup::save_flagged(root, nullptr));
  CHECK_EQ(run({"latest"}), 0);
  CHECK(has(joined(o), "was restored"));
  CHECK(!hle::savebackup::save_flagged(root, nullptr));
  CHECK(same_save(src, sg::gen_dir(uid, sb_test::cur_gen(uid))));    // the backup's content is what is current now
  unsetenv("SNAP_PROFILES_DIR");
}
// A restore request that survives a failure must not put an old backup back unasked (audit N4): older than kRestoreRequestMaxAgeHours it is left alone until
// the player confirms it with `--restore-backup pending confirm` or drops it with `... cancel`.
static void die_before_publish() { ::_exit(42); }
inline void write_request(const std::string& root, const std::string& name, const char* second_line, int hours_old_file = 0) {
  const stdfs::path pf = stdfs::path(hle::savebackup::backup_root(root)) / "restore.pending";
  { std::ofstream f(pf, std::ios::binary | std::ios::trunc); f << name << "\n" << second_line; }
  if (hours_old_file) stdfs::last_write_time(pf, stdfs::file_time_type::clock::now() - std::chrono::hours(hours_old_file));
}
inline std::string dir_digest(const stdfs::path& d) {
  std::map<std::string, std::string> m;
  std::error_code ec;
  for (stdfs::recursive_directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec)) m[u8(stdfs::relative(it->path(), d))] = it->is_regular_file(ec) ? get(it->path()) : "<dir>";
  std::string r;
  for (auto& kv : m) r += kv.first + "\n" + kv.second + "\n--\n";
  return r;
}
inline void test_stale_restore_request() {
  Small sm;
  const stdfs::path base = fresh("lx11_base");
  setenv("SNAP_PROFILES_DIR", u8(base / "profiles").c_str(), 1);
  unsetenv("SNAP_SAVE_DIR"); unsetenv("SNAP_PROFILE"); unsetenv("SNAP_SAVE_BACKUP_KEEP");
  std::vector<std::string> o;
  std::string label;
  const std::string root = hle::tool_save_root("", &label);
  hle::config().save_root = root;
  // the command reloads the configuration (and with it the save folder), so a start that follows it must be pointed at the folder again
  auto run = [&](const std::vector<std::string>& a) { o.clear(); const int rc = snap_linux::run_restore_backup_command(a, [&](const std::string& l) { o.push_back(l); }); hle::config().save_root = root; return rc; };
  const stdfs::path uid = stdfs::path(root) / "534e4150524543310000000000000001";
  const stdfs::path B = stdfs::path(hle::savebackup::backup_root(root));
  const stdfs::path pf = B / "restore.pending";
  auto src = fresh("lx11_src");
  make_save(src, 111);
  sp::Report r; std::string err, made;
  CHECK(sp::import_save(u8(src), root, "", &r, &err));
  CHECK(hle::savebackup::make(root, "launch", &made, &err, 10));   // the backup to restore: the save as of src
  auto newer = fresh("lx11_newer");
  make_save(newer, 112);
  CHECK(sp::import_save(u8(newer), root, "", &r, &err));          // the player played on: this is the save that must not be rolled back by accident
  uint64_t gen = sb_test::cur_gen(uid);
  const int64_t now = (int64_t)std::time(nullptr);
  auto queue_at = [&](int64_t ago_s) { write_request(root, made, ("queued " + std::to_string((long long)(now - ago_s)) + "\n").c_str()); };

  // a request made just now is applied (a "fresh request"), and the request is consumed
  CHECK(hle::savebackup::queue_restore(root, made, &err));
  hle::savebackup::RestoreRequest rq;
  CHECK(hle::savebackup::queued_restore_info(root, &rq) && rq.stamped && !rq.stale && rq.folder == made);
  hle::savebackup::apply_queued_restore();
  CHECK(!stdfs::exists(pf));
  CHECK(sb_test::cur_gen(uid) > gen);
  CHECK(same_save(src, sg::gen_dir(uid, sb_test::cur_gen(uid))));
  // back to the newer save for the rest
  CHECK(sp::import_save(u8(newer), root, "", &r, &err));
  gen = sb_test::cur_gen(uid);

  // the boundary: 23 hours old applies, 25 hours old does not (and nothing about it is deleted)
  queue_at(23 * 3600);
  CHECK(hle::savebackup::queued_restore_info(root, &rq) && !rq.stale);
  queue_at(25 * 3600);
  CHECK(hle::savebackup::queued_restore_info(root, &rq) && rq.stale && rq.age_seconds >= 25 * 3600);
  const std::string req_bytes = get(pf);
  const std::string backups_before = dir_digest(B);
  hle::savebackup::apply_queued_restore();
  CHECK(stdfs::exists(pf) && get(pf) == req_bytes);              // the request is untouched
  CHECK_EQ(sb_test::cur_gen(uid), gen);                          // the newer save was not rolled back
  CHECK(same_save(newer, sg::gen_dir(uid, gen)));
  CHECK(dir_digest(B) == backups_before);                        // no backup was added, removed or changed by looking at it
  hle::savebackup::apply_queued_restore();                       // and the same again at every later start
  CHECK(stdfs::exists(pf) && get(pf) == req_bytes && sb_test::cur_gen(uid) == gen);

  // the player can see it, and what to do
  CHECK_EQ(run({"pending"}), 0);
  CHECK(has(joined(o), made.c_str()) && has(joined(o), "will NOT apply it") && has(joined(o), "pending confirm") && has(joined(o), "pending cancel"));
  CHECK_EQ(run({"pending", "bogus"}), 2);
  CHECK(stdfs::exists(pf) && get(pf) == req_bytes);

  // cancel: the request goes, nothing else does
  CHECK_EQ(run({"pending", "cancel"}), 0);
  CHECK(!stdfs::exists(pf));
  const std::string after_cancel = dir_digest(B);
  CHECK(after_cancel.find("restore.pending") == std::string::npos && after_cancel.find(made) != std::string::npos);
  CHECK_EQ(sb_test::cur_gen(uid), gen);
  CHECK_EQ(run({"pending"}), 0);
  CHECK(has(joined(o), "No restore is queued"));
  CHECK_EQ(run({"pending", "confirm"}), 1);                      // nothing to confirm

  // confirm: the same backup, a new time; the next start applies it and the safety copy is made and kept
  queue_at(48 * 3600);
  CHECK_EQ(run({"pending", "confirm"}), 0);
  CHECK(hle::savebackup::queued_restore_info(root, &rq) && !rq.stale && rq.folder == made);
  hle::savebackup::apply_queued_restore();
  CHECK(!stdfs::exists(pf));
  CHECK(sb_test::cur_gen(uid) > gen && same_save(src, sg::gen_dir(uid, sb_test::cur_gen(uid))));
  int safety = 0;
  for (const auto& e : hle::savebackup::list(root)) if (e.reason == "restore" && e.valid) { ++safety; CHECK(same_save(newer, sg::gen_dir(B / e.folder / "534e4150524543310000000000000001", sb_test::cur_gen(B / e.folder / "534e4150524543310000000000000001")))); }
  CHECK(safety >= 1);                                            // the save the player had is in a restore backup

  // a request written by an older version has no time: its file's date counts
  CHECK(sp::import_save(u8(newer), root, "", &r, &err));
  gen = sb_test::cur_gen(uid);
  write_request(root, made, "", 72);
  CHECK(hle::savebackup::queued_restore_info(root, &rq) && !rq.stamped && rq.stale);
  hle::savebackup::apply_queued_restore();
  CHECK(stdfs::exists(pf) && sb_test::cur_gen(uid) == gen);
  write_request(root, made, "", 0);
  CHECK(hle::savebackup::queued_restore_info(root, &rq) && !rq.stamped && !rq.stale);
  hle::savebackup::apply_queued_restore();
  CHECK(!stdfs::exists(pf) && sb_test::cur_gen(uid) > gen);
  CHECK(sp::import_save(u8(newer), root, "", &r, &err));
  gen = sb_test::cur_gen(uid);

  // the confirmation of a request whose backup is gone is refused
  queue_at(48 * 3600);
  stdfs::rename(B / made, B / "20200101-000000-launch");
  CHECK_EQ(run({"pending", "confirm"}), 1);
  CHECK(has(joined(o), "gone"));
  hle::savebackup::cancel_queued_restore(root);
  unsetenv("SNAP_PROFILES_DIR");
}

// A date that cannot be believed (far ahead of the clock, a number too big for a time, text) must not make a request look young: it is not applied, not deleted,
// and the player is told what to do (audit D2). A little ahead (clock drift) is just "now".
inline void test_untrusted_request_dates() {
  Small sm;
  const stdfs::path base = fresh("lx13_base");
  setenv("SNAP_PROFILES_DIR", u8(base / "profiles").c_str(), 1);
  unsetenv("SNAP_SAVE_DIR"); unsetenv("SNAP_PROFILE"); unsetenv("SNAP_SAVE_BACKUP_KEEP");
  std::vector<std::string> o;
  std::string label;
  const std::string root = hle::tool_save_root("", &label);
  hle::config().save_root = root;
  auto run = [&](const std::vector<std::string>& a) { o.clear(); const int rc = snap_linux::run_restore_backup_command(a, [&](const std::string& l) { o.push_back(l); }); hle::config().save_root = root; return rc; };
  const stdfs::path uid = stdfs::path(root) / "534e4150524543310000000000000001";
  const stdfs::path pf = stdfs::path(hle::savebackup::backup_root(root)) / "restore.pending";
  auto src = fresh("lx13_src"); make_save(src, 131);
  auto newer = fresh("lx13_newer"); make_save(newer, 132);
  sp::Report r; std::string err, made;
  CHECK(sp::import_save(u8(src), root, "", &r, &err));
  CHECK(hle::savebackup::make(root, "launch", &made, &err, 10));
  CHECK(sp::import_save(u8(newer), root, "", &r, &err));
  const long long now = (long long)std::time(nullptr);
  struct Case { std::string line; bool trusted; bool stale; const char* what; };
  const std::vector<Case> cases = {
      {"queued " + std::to_string(now), true, false, "now"},
      {"queued " + std::to_string(now + 3600), true, false, "one hour ahead (clock drift)"},
      {"queued " + std::to_string(now + 23 * 3600), true, false, "23 hours ahead"},
      {"queued " + std::to_string(now + 25 * 3600), false, false, "25 hours ahead"},
      {"queued " + std::to_string(now + 30LL * 86400), false, false, "30 days ahead"},
      {"queued " + std::to_string(now + 5LL * 365 * 86400), false, false, "5 years ahead"},
      {"queued 9223372036854775807", false, false, "the largest 64-bit time"},
      {"queued 99999999999999999999", false, false, "overflows 64 bits"},
      {"queued 0", false, false, "zero"},
      {"queued -5", false, false, "negative"},
      {"queued banana", false, false, "text"},
      {"queued 12abc", false, false, "digits then text"},
      {"queued ", false, false, "empty"},
      {"queued " + std::to_string(now - 25 * 3600), true, true, "25 hours old (the existing rule)"},
  };
  for (const Case& c : cases) {
    { std::ofstream f(pf, std::ios::binary | std::ios::trunc); f << made << "\n" << c.line << "\n"; }
    const std::string bytes = get(pf);
    uint64_t gen = sb_test::cur_gen(uid);
    hle::savebackup::RestoreRequest rq;
    CHECK(hle::savebackup::queued_restore_info(root, &rq));
    if (rq.future == c.trusted || rq.stale != c.stale) std::printf("    case \"%s\": future=%d stale=%d\n", c.what, (int)rq.future, (int)rq.stale);
    CHECK(rq.future == !c.trusted);
    CHECK(rq.stale == c.stale);
    CHECK(rq.future == false || !rq.why.empty());
    hle::savebackup::apply_queued_restore();
    if (c.trusted && !c.stale) {
      CHECK(!stdfs::exists(pf));                                    // believed and young: applied, request consumed
      CHECK(sb_test::cur_gen(uid) > gen);
      CHECK(sp::import_save(u8(newer), root, "", &r, &err));        // back to the newer save for the next case
    } else {
      CHECK(stdfs::exists(pf) && get(pf) == bytes);                 // not applied, not deleted, not rewritten
      CHECK_EQ(sb_test::cur_gen(uid), gen);
      CHECK(same_save(newer, sg::gen_dir(uid, gen)));
      CHECK_EQ(run({"pending"}), 0);                                // inspectable, with what to do
      CHECK(has(joined(o), "NOT apply") && has(joined(o), "pending confirm") && has(joined(o), "pending cancel"));
      CHECK(stdfs::exists(pf) && get(pf) == bytes);
    }
  }
  // an untrusted request is confirmable (stamped now, then applied) and cancellable
  { std::ofstream f(pf, std::ios::binary | std::ios::trunc); f << made << "\nqueued 99999999999999999999\n"; }
  CHECK_EQ(run({"pending", "cancel"}), 0);
  CHECK(!stdfs::exists(pf));
  { std::ofstream f(pf, std::ios::binary | std::ios::trunc); f << made << "\nqueued " << (now + 5LL * 365 * 86400) << "\n"; }
  const uint64_t gen = sb_test::cur_gen(uid);
  CHECK_EQ(run({"pending", "confirm"}), 0);
  hle::savebackup::RestoreRequest rq;
  CHECK(hle::savebackup::queued_restore_info(root, &rq) && !rq.future && !rq.stale);
  hle::savebackup::apply_queued_restore();
  CHECK(!stdfs::exists(pf) && sb_test::cur_gen(uid) > gen && same_save(src, sg::gen_dir(uid, sb_test::cur_gen(uid))));
  unsetenv("SNAP_PROFILES_DIR");
}

// Restoring the oldest of ten safety backups (audit F-B): the safety copy taken first must not retire the backup being restored.
static std::string fb_gen_bytes(const stdfs::path& gen_dir) {
  std::string r;
  for (const auto& f : sp::expected_files()) r += std::string(f.name) + "=" + get(gen_dir / f.name) + "\n";
  return r;
}
static std::string fb_backup_bytes(const stdfs::path& backup) { const stdfs::path uid = backup / sb_test::kUid; return fb_gen_bytes(sg::gen_dir(uid, sb_test::cur_gen(uid))); }
static std::string fb_live_bytes(const stdfs::path& root) { return fb_gen_bytes(sbp_test::live_gen(root)); }
inline std::vector<std::string> fb_ten(const stdfs::path& root, int n = 10) {
  std::vector<std::string> names;
  for (int i = 0; i < n; ++i) names.push_back(sbp_test::backup_aged(root, 900 + i, i, "import", 10));
  sb_test::put_version(root, 950);   // the live save now differs from every backup
  return names;
}
inline int fb_safety(const stdfs::path& root) { return sbp_test::count_kind(root, "import") + sbp_test::count_kind(root, "restore"); }
static stdfs::path g_fb_root;
static void fb_prune_from_another_process(const std::string&) {   // runs inside the safety copy of the restore: another start's retention, in its own process
  std::fflush(nullptr);
  const pid_t pid = fork();
  if (pid == 0) {   // two more safety copies, each followed by the retention that make() runs: with ten kept it wants the two oldest
    sb::set_test_hooks(sb::TestHooks());
    for (int i = 0; i < 2; ++i) { std::string made, e; sb::make(u8(g_fb_root), "import", &made, &e, 10); ::sleep(1); }
    ::_exit(0);
  }
  int st = 0;
  waitpid(pid, &st, 0);
}

inline void test_restore_of_the_oldest_safety_backup() {
  Small sm;
  auto root = sb_test::live_root("fb_old");
  const auto names = fb_ten(root);
  const stdfs::path B = sbp_test::backups_dir(root);
  CHECK_EQ(fb_safety(root), 10);
  const std::string oldest_bytes = fb_backup_bytes(B / names[0]);
  const std::string pre = fb_live_bytes(root);
  CHECK(oldest_bytes != pre);
  sp::Report r; std::string err;
  CHECK(sb::restore(u8(root), names[0], &r, &err));
  CHECK(err.empty());
  CHECK(stdfs::exists(B / names[0]));                          // the backup that was asked for is still there ...
  CHECK(fb_live_bytes(root) == oldest_bytes);                  // ... and it is what the save is now
  CHECK_EQ(sbp_test::count_kind(root, "restore"), 1);          // the safety copy of the save as it was before
  for (const auto& e : sb::list(u8(root))) if (e.reason == "restore") { CHECK(e.valid); CHECK(fb_backup_bytes(B / e.folder) == pre); }
  CHECK_EQ(fb_safety(root), 11);                               // retention did not remove the source
  // retention is back to normal at the next safety copy: ten remain, the oldest two (the source among them) go
  sb_test::put_version(root, 951);
  std::string made;
  CHECK(sb::make(u8(root), "import", &made, &err, 10));
  CHECK(!made.empty());
  CHECK_EQ(fb_safety(root), 10);
  CHECK(!stdfs::exists(B / names[0]));
  for (const auto& e : sb::list(u8(root))) CHECK(e.valid);
}

inline void test_restore_source_failures_change_nothing() {
  Small sm;
  // a damaged source: refused before anything is changed or copied
  {
    auto root = sb_test::live_root("fb_dmg");
    const auto names = fb_ten(root);
    const stdfs::path B = sbp_test::backups_dir(root);
    sbp_test::flip_byte(sbp_test::gen_file(B / names[0], 1));
    const std::string pre = fb_live_bytes(root), src = sbp_test::digest(B / names[0]);
    sp::Report r; std::string err;
    CHECK(!sb::restore(u8(root), names[0], &r, &err));
    CHECK(has(err, "damaged"));
    CHECK(fb_live_bytes(root) == pre && fb_safety(root) == 10 && sbp_test::count_kind(root, "restore") == 0);
    CHECK(stdfs::exists(B / names[0]) && sbp_test::digest(B / names[0]) == src);   // the damaged backup is kept as it is
  }
  // a source that is not there
  {
    auto root = sb_test::live_root("fb_gone");
    const auto names = fb_ten(root);
    const stdfs::path B = sbp_test::backups_dir(root);
    stdfs::remove_all(B / names[0]);
    const std::string pre = fb_live_bytes(root);
    sp::Report r; std::string err;
    CHECK(!sb::restore(u8(root), names[0], &r, &err));
    CHECK(has(err, "gone"));
    CHECK(fb_live_bytes(root) == pre && fb_safety(root) == 9);
  }
  // the safety copy cannot be made: nothing is restored, the source stays
  {
    auto root = sb_test::live_root("fb_nospace");
    const auto names = fb_ten(root);
    const stdfs::path B = sbp_test::backups_dir(root);
    const std::string pre = fb_live_bytes(root), src = sbp_test::digest(B / names[0]);
    sbp_test::HooksGuard g;
    sb::TestHooks h; h.free_space = &sbp_test::fake_free;
    sb::set_test_hooks(h);
    sbp_test::g_free_known = true;
    sbp_test::g_free = 1;
    sp::Report r; std::string err;
    CHECK(!sb::restore(u8(root), names[0], &r, &err));
    CHECK(has(err, "could not be backed up first"));
    CHECK(fb_live_bytes(root) == pre && fb_safety(root) == 10 && sbp_test::count_kind(root, "restore") == 0);
    CHECK(stdfs::exists(B / names[0]) && sbp_test::digest(B / names[0]) == src);
  }
  // the import itself is refused (the game holds the save): the save is as it was, the source survived the safety copy's retention, and a retry works
  {
    auto root = sb_test::live_root("fb_run");
    const auto names = fb_ten(root);
    const stdfs::path B = sbp_test::backups_dir(root);
    const std::string pre = fb_live_bytes(root), src = sbp_test::digest(B / names[0]);
    const uint64_t gen = sb_test::cur_gen(root / sb_test::kUid);
    sp::Report r; std::string err;
    bool running = false;
    {
      GameHoldsSave game(root);
      CHECK(!sb::restore(u8(root), names[0], &r, &err, &running));
      CHECK(running);
    }
    CHECK(fb_live_bytes(root) == pre && sb_test::cur_gen(root / sb_test::kUid) == gen);
    CHECK(stdfs::exists(B / names[0]) && sbp_test::digest(B / names[0]) == src);   // not retired by the safety copy that was taken before the refusal
    CHECK(sbp_test::count_kind(root, "restore") == 1);
    err.clear();
    CHECK(sb::restore(u8(root), names[0], &r, &err));
    CHECK(fb_live_bytes(root) == fb_backup_bytes(B / names[0]));
  }
}

inline void test_restore_source_survives_another_starts_retention() {
  Small sm;
  auto root = sb_test::live_root("fb_conc");
  const auto names = fb_ten(root);
  const stdfs::path B = sbp_test::backups_dir(root);
  const std::string want = fb_backup_bytes(B / names[0]);
  g_fb_root = root;
  sbp_test::HooksGuard g;
  sb::TestHooks h; h.after_copy = &fb_prune_from_another_process;
  sb::set_test_hooks(h);
  sp::Report r; std::string err;
  const bool ok = sb::restore(u8(root), names[0], &r, &err);
  sb::set_test_hooks(sb::TestHooks());
  if (!ok) std::printf("    restore said: %s\n", err.c_str());
  CHECK(ok);
  CHECK(fb_live_bytes(root) == want);
  CHECK(stdfs::exists(B / names[0]));                           // the other process's retention skipped it ...
  CHECK(!stdfs::exists(B / names[1]));                          // ... and removed the one it was allowed to (so the other process's retention did run)
  // with the restore over, the folder is free again: the next retention removes it
  sb::prune_for_test(u8(root), 10, true);
  CHECK(!stdfs::exists(B / names[0]));
  CHECK(fb_safety(root) <= 10);
}

// ---- Queued restore at start-up (audit N1). Everything here goes through sb::startup_backup_and_restore(), the sequence init_linux.cpp runs: hold the source,
// launch backup with its retention (default keep 3), apply the queued restore.
struct Queued { stdfs::path root, B; std::vector<std::string> names; std::string oldest, oldest_bytes, live_before; };
inline Queued qs_setup(const char* name, bool queue = true) {
  Queued q;
  q.root = sb_test::live_root(name);
  unsetenv("SNAP_SAVE_DIR"); unsetenv("SNAP_SAVE_BACKUP_KEEP"); unsetenv("SNAP_SAVE_BACKUP");
  hle::config().save_root = u8(q.root);
  for (int i = 0; i < 3; ++i) q.names.push_back(sbp_test::backup_aged(q.root, 900 + i, 3 - i, "launch", 3));
  q.B = sbp_test::backups_dir(q.root);
  sb_test::put_version(q.root, 950);
  for (const auto& e : sb::list(u8(q.root))) if (e.reason == "launch") q.oldest = e.folder;   // newest first: the last one is the oldest
  q.oldest_bytes = fb_backup_bytes(q.B / q.oldest);
  std::string err;
  if (queue) CHECK(sb::queue_restore(u8(q.root), q.oldest, &err));
  sb_test::put_version(q.root, 960);   // the game saved during the session
  q.live_before = fb_live_bytes(q.root);
  return q;
}
inline int qs_launch(const Queued& q) { return sbp_test::count_kind(q.root, "launch"); }

inline void test_queued_restore_survives_launch_retention() {
  Small sm;
  Queued q = qs_setup("qs_ok");
  CHECK_EQ(qs_launch(q), 3);
  sb::startup_backup_and_restore();
  CHECK(fb_live_bytes(q.root) == q.oldest_bytes);                   // the restore ran, from the backup the player chose
  CHECK(!stdfs::exists(pending_path(q.root)));                      // and consumed the request
  CHECK(stdfs::exists(q.B / q.oldest));                             // the source survived the launch backup's retention (pinned)
  CHECK_EQ(qs_launch(q), 4);                                        // 3 kept + the pinned one, for now
  int safety = 0;   // the save as it was before the restore is kept in a valid backup: the launch backup taken a moment earlier IS that copy (make() adds no second one
  for (const auto& e : sb::list(u8(q.root))) {                      // when the newest backup already equals the live save)
    CHECK(e.valid);                                                 // everything on disk passes its check
    if (fb_backup_bytes(q.B / e.folder) == q.live_before) ++safety;
  }
  CHECK_EQ(safety, 1);
  // retention converges at the next start that has something new to copy: back to 3 launch backups, the old source goes
  ::sleep(1);   // (a backup made in the same second as another of its kind is skipped)
  sb_test::put_version(q.root, 970);
  sb::startup_backup_and_restore();
  CHECK_EQ(qs_launch(q), 3);
  CHECK(!stdfs::exists(q.B / q.oldest));
}

inline void test_queued_restore_refusals_keep_everything() {
  Small sm;
  // damaged source: not restored, not deleted, the save is as it was, the request stays
  {
    Queued q = qs_setup("qs_dmg");
    sbp_test::flip_byte(sbp_test::gen_file(q.B / q.oldest, 1));
    const std::string src = sbp_test::digest(q.B / q.oldest);
    sb::startup_backup_and_restore();
    CHECK(fb_live_bytes(q.root) == q.live_before);
    CHECK(stdfs::exists(pending_path(q.root)) && stdfs::exists(q.B / q.oldest) && sbp_test::digest(q.B / q.oldest) == src);
    CHECK_EQ(sbp_test::count_kind(q.root, "restore"), 0);
  }
  // missing source: the request names a backup that is not there
  {
    Queued q = qs_setup("qs_gone");
    stdfs::remove_all(q.B / q.oldest);
    sb::startup_backup_and_restore();
    CHECK(fb_live_bytes(q.root) == q.live_before);
    CHECK(stdfs::exists(pending_path(q.root)));
  }
  // a request that is too old, and one that is dated far ahead: neither is applied or deleted, and the backup it names is still protected from retention
  for (int future = 0; future < 2; ++future) {
    Queued q = qs_setup(future ? "qs_future" : "qs_old");
    const long long now = (long long)std::time(nullptr);
    std::ofstream(pending_path(q.root), std::ios::binary | std::ios::trunc) << q.oldest << "\nqueued " << (future ? now + 3 * 86400 : now - 3 * 86400) << "\n";
    const std::string req = get(pending_path(q.root));
    sb::startup_backup_and_restore();
    CHECK(fb_live_bytes(q.root) == q.live_before);
    CHECK(get(pending_path(q.root)) == req);
    CHECK(stdfs::exists(q.B / q.oldest));                           // kept by the pin although the launch backup wanted it gone
    CHECK_EQ(sbp_test::count_kind(q.root, "restore"), 0);
  }
  // the safety copy cannot be made (no room): nothing is restored, the source stays
  {
    Queued q = qs_setup("qs_space");
    sbp_test::HooksGuard g;
    sb::TestHooks h; h.free_space = &sbp_test::fake_free;
    sb::set_test_hooks(h);
    sbp_test::g_free_known = true; sbp_test::g_free = 1;
    const std::string src = sbp_test::digest(q.B / q.oldest);
    sb::startup_backup_and_restore();
    CHECK(fb_live_bytes(q.root) == q.live_before);
    CHECK(stdfs::exists(pending_path(q.root)) && stdfs::exists(q.B / q.oldest) && sbp_test::digest(q.B / q.oldest) == src);
  }
  // the import itself is refused (the game still holds the save): the same
  {
    Queued q = qs_setup("qs_run");
    const std::string src = sbp_test::digest(q.B / q.oldest);
    {
      GameHoldsSave game(q.root);
      sb::startup_backup_and_restore();   // waits about 6 s for the game, then gives up
    }
    CHECK(fb_live_bytes(q.root) == q.live_before);
    CHECK(stdfs::exists(pending_path(q.root)) && stdfs::exists(q.B / q.oldest) && sbp_test::digest(q.B / q.oldest) == src);
    sb::apply_queued_restore();         // the game is gone: the same request goes through
    CHECK(fb_live_bytes(q.root) == q.oldest_bytes && !stdfs::exists(pending_path(q.root)));
  }
}

static void qs_other_start(const std::string&) {   // inside this start's copies: another start of the same save runs the launch retention with keep 1
  std::fflush(nullptr);
  const pid_t pid = fork();
  if (pid == 0) {
    sb::set_test_hooks(sb::TestHooks());
    for (int i = 0; i < 3; ++i) sb::prune_for_test(u8(g_fb_root), 1, false);
    ::_exit(0);
  }
  int st = 0;
  waitpid(pid, &st, 0);
}
inline void test_queued_restore_with_concurrent_starts() {
  Small sm;
  Queued q = qs_setup("qs_conc");
  std::string middle;
  for (const auto& e : sb::list(u8(q.root))) if (e.reason == "launch" && e.folder != q.oldest) middle = e.folder;   // the second oldest ends up as the last of these
  g_fb_root = q.root;
  sbp_test::HooksGuard g;
  sb::TestHooks h; h.after_copy = &qs_other_start;
  sb::set_test_hooks(h);
  sb::startup_backup_and_restore();
  sb::set_test_hooks(sb::TestHooks());
  CHECK(fb_live_bytes(q.root) == q.oldest_bytes);          // the restore ran from the chosen backup
  CHECK(!stdfs::exists(pending_path(q.root)));
  CHECK(stdfs::exists(q.B / q.oldest));                    // the other start's keep-1 retention skipped it ...
  CHECK(!stdfs::exists(q.B / middle));                     // ... but did run (it removed the one it was allowed to)
  int safety = 0;
  for (const auto& e : sb::list(u8(q.root))) { CHECK(e.valid); if (fb_backup_bytes(q.B / e.folder) == q.live_before) ++safety; }
  CHECK_EQ(safety, 1);                                     // the save as it was before the restore is in a valid backup
}

// ---- A filesystem that cannot lock a backup folder (audit N4): refused with the real reason, never silently unprotected.
inline void test_folder_lock_errors_are_told_apart() {
  Small sm;
  auto root = sb_test::live_root("n4");
  const auto names = fb_ten(root);
  const stdfs::path B = sbp_test::backups_dir(root);
  const std::string pre = fb_live_bytes(root);
  sp::Report r; std::string err;
  sb::set_test_lock_errno(ENOLCK);
  CHECK(!sb::restore(u8(root), names[3], &r, &err));
  CHECK(has(err, "cannot be locked") && has(err, "flock") && !has(err, "cleaned up"));
  CHECK(fb_live_bytes(root) == pre && sbp_test::count_kind(root, "restore") == 0);
  sb_test::put_version(root, 951);
  std::string made;
  CHECK(sb::make(u8(root), "import", &made, &err, 10));   // the new backup is made; retention cannot lock the oldest, so it removes nothing
  CHECK_EQ(fb_safety(root), 11);
  CHECK(stdfs::exists(B / names[0]));
  sb::set_test_lock_errno(EWOULDBLOCK);                    // plain contention is still "in use"
  err.clear();
  CHECK(!sb::restore(u8(root), names[3], &r, &err));
  CHECK(has(err, "cleaned up") && !has(err, "cannot be locked"));
  sb::set_test_lock_errno(0);
  CHECK(sb::restore(u8(root), names[3], &r, &err));        // and with working locks everything is as before
  sb_test::put_version(root, 952);
  CHECK(sb::make(u8(root), "import", &made, &err, 10));
  CHECK(fb_safety(root) <= 11);
}

// A process that dies inside the real import (the new generation is written and marked, the pointer is not yet published) leaves the save as it was, the
// safety copy in place and the request waiting; the next start finishes the restore.
inline void test_restore_interrupted_in_the_import() {
  Small sm;
  auto root = sb_test::live_root("lx12_q");
  std::string made, err;
  sb_test::put_version(root, 120);
  CHECK(sb::make(u8(root), "launch", &made, &err, 10));
  sb_test::put_version(root, 121);                                // the save the player has now
  const auto uid = root / sb_test::kUid;
  const uint64_t gen = sb_test::cur_gen(uid);
  const std::string live_pointer = get(uid / "CURRENT");
  hle::config().save_root = u8(root);
  CHECK(sb::queue_restore(u8(root), made, &err));
  const std::string pf = pending_path(root);
  fflush(nullptr);
  const pid_t pid = fork();
  if (pid == 0) {
    sp::set_test_hook_before_publish(&die_before_publish);       // the import, not the safety copy before it
    sb::apply_queued_restore();
    ::_exit(0);                                                  // not reached
  }
  int st = 0;
  CHECK(waitpid(pid, &st, 0) == pid);
  CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 42);
  // what the dead process left
  CHECK(stdfs::exists(pf) && sb::queued_restore(u8(root)) == made);   // the request is still there
  CHECK_EQ(sb_test::cur_gen(uid), gen);                          // the pointer was never moved
  CHECK(get(uid / "CURRENT") == live_pointer);
  CHECK(sg::gen_valid(uid, gen));
  int safety = 0;
  for (const auto& e : sb::list(u8(root))) if (e.reason == "restore") { ++safety; CHECK(e.valid); }
  CHECK_EQ(safety, 1);                                           // the safety copy had been made before the import started
  bool unpublished = false;                                      // the half-finished import is a generation nobody points to
  for (stdfs::directory_iterator it(uid / "gens"), end; it != end; ++it) if (it->path().filename() == std::to_string(gen + 1)) unpublished = true;
  CHECK(unpublished);
  // the next start
  sb::apply_queued_restore();
  CHECK(!stdfs::exists(pf));
  CHECK(sb_test::cur_gen(uid) > gen);
  CHECK(sg::gen_valid(uid, sb_test::cur_gen(uid)));
  // the restored save is the backup's
  auto want = fresh("lx12_want");
  make_save(want, 120);
  CHECK(same_save(want, sg::gen_dir(uid, sb_test::cur_gen(uid))));
  int safety2 = 0;
  for (const auto& e : sb::list(u8(root))) if (e.reason == "restore" && e.valid) ++safety2;
  CHECK(safety2 >= 1);                                           // and the safety copy is still there
}

// "latest" is the newest backup that is intact, not the newest folder: damaged copies (cut short, or changed in a way only reading shows) are skipped.
inline void test_restore_latest_skips_damaged_backups() {
  Small sm;
  const stdfs::path base = fresh("lx10_base");
  setenv("SNAP_PROFILES_DIR", u8(base / "profiles").c_str(), 1);
  unsetenv("SNAP_SAVE_DIR"); unsetenv("SNAP_PROFILE"); unsetenv("SNAP_SAVE_BACKUP_KEEP");
  std::vector<std::string> o;
  auto run = [&](const std::vector<std::string>& a) { o.clear(); return snap_linux::run_restore_backup_command(a, [&](const std::string& l) { o.push_back(l); }); };
  std::string label;
  const std::string root = hle::tool_save_root("", &label);
  const stdfs::path B = stdfs::path(hle::savebackup::backup_root(root));
  const stdfs::path uid = stdfs::path(root) / "534e4150524543310000000000000001";
  stdfs::path srcs[4];
  std::string names[4];
  for (int i = 0; i < 4; ++i) {
    srcs[i] = fresh(("lx10_src" + std::to_string(i)).c_str());
    make_save(srcs[i], 100 + i);
    sp::Report r; std::string err, made;
    CHECK(sp::import_save(u8(srcs[i]), root, "", &r, &err));
    CHECK(hle::savebackup::make(root, "launch", &made, &err, 10));
    char nm[48]; std::snprintf(nm, sizeof nm, "2026010%d-120000-launch", i + 1);
    stdfs::rename(B / made, B / nm);
    names[i] = nm;
  }
  // 4 newest: cut short. 3: one byte changed (same size). 2: intact. 1 oldest: intact.
  auto gf = [&](const std::string& n, size_t k = 0) { const stdfs::path u = B / n / "534e4150524543310000000000000001"; return sg::gen_dir(u, sb_test::cur_gen(u)) / sp::expected_files()[k].name; };
  stdfs::resize_file(gf(names[3]), stdfs::file_size(gf(names[3])) - 1);
  { const stdfs::path big = gf(names[2], 1); std::string d = get(big); d[d.size() / 2] ^= 1; std::ofstream(big, std::ios::binary | std::ios::trunc) << d; }   // a large file: the quick check passes it
  CHECK_EQ(run({}), 0);
  CHECK(has(joined(o), "damaged"));                                  // the list says which ones and why
  CHECK_EQ(run({"latest"}), 0);
  CHECK(has(joined(o), "was restored"));
  CHECK(same_save(srcs[1], sg::gen_dir(uid, sb_test::cur_gen(uid))));   // backup number 2 of the four: the newest intact one
  // an explicit pick of a damaged one is refused
  CHECK_EQ(run({"1"}), 1);
  CHECK(has(joined(o), "not restored"));
  // all of them damaged: nothing is restored
  const uint64_t g = sb_test::cur_gen(uid);
  for (const auto& e : hle::savebackup::list(root)) { const stdfs::path u = B / e.folder / "534e4150524543310000000000000001"; if (stdfs::exists(u)) { std::error_code ec; stdfs::remove(sg::gen_ok(u, sb_test::cur_gen(u)), ec); } }
  CHECK_EQ(run({"latest"}), 1);
  CHECK(has(joined(o), "None of the") && has(joined(o), "intact"));
  CHECK_EQ(sb_test::cur_gen(uid), g);
  unsetenv("SNAP_PROFILES_DIR");
}
}  // namespace lx_test

int main() {
  g_tmp = stdfs::temp_directory_path() / ("snap_save_backup_linux_" + std::to_string((unsigned long long)getpid()));
  std::error_code ec;
  stdfs::remove_all(g_tmp, ec);
  stdfs::create_directories(g_tmp, ec);
  // Never touch the real user data: the HLE config derives its data folder from XDG_DATA_HOME / HOME, so point both at the test's own folder first.
  setenv("HOME", (g_tmp / "home").c_str(), 1);
  setenv("XDG_DATA_HOME", (g_tmp / "home" / "data").c_str(), 1);
  setenv("XDG_CONFIG_HOME", (g_tmp / "home" / "config").c_str(), 1);
  hle::load_config("");
  if (hle::config().data_root.compare(0, g_tmp.string().size(), g_tmp.string()) != 0) { std::printf("refusing to run: the data folder %s is not under %s\n", hle::config().data_root.c_str(), g_tmp.c_str()); return 2; }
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
      {"backup_policy.default_three", sbp_test::test_default_retention_is_three},
      {"backup_policy.prune_launch", sbp_test::test_prune_launch_beyond_three},
      {"backup_policy.safety_separate", sbp_test::test_safety_backups_are_separate},
      {"backup_policy.damaged_not_valid", sbp_test::test_damaged_backups_are_not_valid},
      {"backup_policy.verify_before_prune", sbp_test::test_new_backup_is_verified_before_old_ones_go},
      {"backup_policy.failed_copy", sbp_test::test_failed_copy_keeps_the_save_and_the_backups},
      {"backup_policy.not_enough_space", sbp_test::test_not_enough_space_starts_no_copy},
      {"backup_policy.unknown_space", sbp_test::test_unknown_free_space_does_not_block},
      {"backup_policy.launch_failure", sbp_test::test_launch_failure_leaves_the_save_and_does_not_throw},
      {"backup_policy.stale_tmp_owned_only", sbp_test::test_stale_cleanup_only_removes_owned_copies},
      {"backup_policy.concurrent_starts", sbp_test::test_concurrent_starts_do_not_collide},
      {"backup_policy.integrity", sbp_test::test_backup_integrity},
      {"backup_policy.damaged_newer_kept_out", sbp_test::test_damaged_newer_backup_does_not_displace_good_ones},
      {"backup_policy.photos_hd_estimate", sbp_test::test_photos_hd_counts_toward_the_space_estimate},
      {"backup_policy.write_failure_mid_copy", sbp_test::test_write_failure_mid_copy_leaves_nothing},
      {"backup_policy.manifest_tampering", sbp_test::test_manifest_tampering},
      {"backup_policy.links_inside_backup", sbp_test::test_links_inside_a_backup},
      {"backup_policy.quick_valid_rot", sbp_test::test_quick_valid_rot_does_not_displace_good_backups},
      {"backup_policy.legacy_retention", sbp_test::test_retention_with_legacy_backups_and_nothing_to_delete},
      {"syncbackup.settings", sy_test::test_sha_and_settings},
      {"syncbackup.zip", sy_test::test_backup_zip_and_manifest},
      {"syncbackup.zip64", sy_test::test_zip64},
      {"syncbackup.rotation", sy_test::test_rotation},
      {"syncbackup.interrupted", sy_test::test_interrupted_write},
      {"syncbackup.not_ready", sy_test::test_save_not_ready},
      {"syncbackup.restore_new", sy_test::test_restore_new_profile},
      {"syncbackup.restore_replace", sy_test::test_restore_replace_current},
      {"crashresume.marker", cr_test::test_marker_roundtrip},
      {"crashresume.script", cr_test::test_targets_and_script},
      {"crashresume.flagged", cr_test::test_save_flagged},
      {"linux.import_refused_while_running", lx_test::test_import_refused_while_running},
      {"linux.restore_refused_while_running", lx_test::test_restore_refused_while_running},
      {"linux.lock_held_by_another_process", lx_test::test_lock_held_by_another_process},
      {"linux.queued_restore_waits", lx_test::test_queued_restore_waits_for_the_closing_game},
      {"linux.queued_restore_consumed_on_success", lx_test::test_queued_restore_is_consumed_only_on_success},
      {"linux.queued_restore_kept_while_running", lx_test::test_queued_restore_kept_while_game_runs},
      {"linux.backups_command", lx_test::test_backups_command},
      {"linux.session_marker", lx_test::test_session_marker_lifecycle},
      {"linux.session_kill_clean", lx_test::test_session_after_kill_and_clean_exit},
      {"linux.session_one_sigterm_graceful", lx_test::test_session_one_sigterm_is_graceful},
      {"linux.session_second_sigterm_forced", lx_test::test_session_second_sigterm_forces_exit_and_keeps_marker},
      {"linux.session_stale_torn_flagged", lx_test::test_session_stale_pid_torn_marker_and_switch},
      {"linux.restore_backup_command", lx_test::test_restore_backup_command},
      {"linux.restore_latest_skips_damaged", lx_test::test_restore_latest_skips_damaged_backups},
      {"linux.stale_restore_request", lx_test::test_stale_restore_request},
      {"linux.restore_interrupted_in_import", lx_test::test_restore_interrupted_in_the_import},
      {"linux.untrusted_request_dates", lx_test::test_untrusted_request_dates},
      {"linux.restore_oldest_safety_backup", lx_test::test_restore_of_the_oldest_safety_backup},
      {"linux.queued_restore_survives_launch_retention", lx_test::test_queued_restore_survives_launch_retention},
      {"linux.queued_restore_refusals", lx_test::test_queued_restore_refusals_keep_everything},
      {"linux.queued_restore_concurrent_starts", lx_test::test_queued_restore_with_concurrent_starts},
      {"linux.folder_lock_errors", lx_test::test_folder_lock_errors_are_told_apart},
      {"linux.restore_source_failures", lx_test::test_restore_source_failures_change_nothing},
      {"linux.restore_source_pinned_against_other_retention", lx_test::test_restore_source_survives_another_starts_retention},
      {"linux.spawn_after_exit", lx_test::test_spawn_after_exit},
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
