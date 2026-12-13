// SPDX-License-Identifier: MIT
// The session marker (docs/crash-resume.md) across the whole lifecycle of the runner: a marker must exist only while a session is genuinely open.
// A start that is refused, or any clean exit, must not leave a marker that makes the next launch say "the game closed unexpectedly"; a forced
// second shutdown signal (the process is gone without a clean close) must keep it.
// Not covered here: init_guest_runtime() returning false AFTER the marker is written (a shutdown request noticed after loader::load(), a later stage's
// invariant). No fault can be injected there deterministically without test-only code in the product; the wrapper that removes the marker on any
// failed return is three lines (host/linux/init_linux.cpp) and the runner's shutdown guard removes it again on that path. Each scenario runs in its own forked process (the loader and the
// runtime are process-global) and the parent inspects the marker file afterwards.
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "cpu.h"
#include "linux/crash_linux.h"
#include "linux/init_linux.h"
#include "linux/runner_linux.h"
#include "linux/session_linux.h"
#include "loader.h"
#include "os/os.h"

static_assert(SNAP_RUNTIME_ABI == 3, "tests/platform/session_abi_*.c reference snap_runtime_abi_3");

extern "C" {
extern const uint64_t main_fn_addrs[1] = {0};
extern const GuestFn main_fn_ptrs[1] = {nullptr};
extern const uint64_t main_fn_count = 0;
extern const char *const main_import_names[1] = {""};
extern const uint64_t main_import_stub_addrs[1] = {0};
extern const uint64_t main_import_count = 0;
extern const uint64_t sdk_fn_addrs[1] = {0};
extern const GuestFn sdk_fn_ptrs[1] = {nullptr};
extern const uint64_t sdk_fn_count = 0;
}

static std::atomic<int> g_fail{0}, g_checks{0};
#define CHECK(cond) do { g_checks++; if (!(cond)) { std::fprintf(stderr, "CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); g_fail++; } } while (0)

#include "synthetic_elf.h"

namespace fs = std::filesystem;

static std::string g_main_a, g_sdk_a;   // archives made by CMake

// What a child reports: its exit status. Marker state is read by the parent from the shared folder.
struct Scenario {
    const char *name;
    std::function<int(const std::string &dir)> body;   // returns the process exit code
    int want_rc;                                        // -1: do not check
    bool marker_after;                                  // is a marker still there once the process is gone
};

static std::string marker_in(const std::string &dir) {
    setenv("SNAP_CRASH_DIR", dir.c_str(), 1);
    return snap_linux::session_marker_path();
}

static void common_env(const std::string &base, const std::string &crash_dir) {
    setenv("HOME", (base + "/home").c_str(), 1);
    setenv("XDG_CONFIG_HOME", (base + "/xdg_cfg").c_str(), 1);
    setenv("XDG_DATA_HOME", (base + "/xdg_data").c_str(), 1);
    setenv("SNAP_HLE_CONFIG", (base + "/hle.json").c_str(), 1);
    setenv("SNAP_ROMFS", (base + "/romfs").c_str(), 1);
    setenv("SNAP_SAVE_DIR", (base + "/save").c_str(), 1);
    setenv("SNAP_SAVE_ROOT", (base + "/save").c_str(), 1);
    setenv("SNAP_CRASH_DIR", crash_dir.c_str(), 1);
    unsetenv("SNAP_CRASH_PROMPT");
}

static snap_linux::BootOpts opts_for(const std::string &base, const char *cmd) {
    snap_linux::BootOpts o;
    o.main_elf = base + "/main.elf";
    o.sdk_elf = base + "/sdk.elf";
    o.main_lib = g_main_a;
    o.sdk_lib = g_sdk_a;
    o.cmd = cmd;
    return o;
}

static int run_cli(const std::string &base, std::vector<std::string> args) {
    std::vector<std::string> full = {"snap_boot_linux"};
    for (auto &a : args) full.push_back(a);
    full.insert(full.end(), {"--main", base + "/main.elf", "--sdk", base + "/sdk.elf", "--main-lib", g_main_a, "--sdk-lib", g_sdk_a});
    std::vector<char *> argv;
    for (auto &s : full) argv.push_back(s.data());
    argv.push_back(nullptr);
    return snap_linux::bootstrap_main((int)full.size(), argv.data());
}

static bool exists(const std::string &p) { std::error_code ec; return fs::exists(p, ec); }

int main(int argc, char **argv) {
    if (argc != 3) { std::fprintf(stderr, "usage: %s main.a sdk.a\n", argv[0]); return 2; }
    g_main_a = argv[1];
    g_sdk_a = argv[2];
    char tmpl[] = "/tmp/snap_session_test_XXXXXX";
    const char *d = mkdtemp(tmpl);
    CHECK(d != nullptr);
    if (!d) return 1;
    const std::string base(d);
    CHECK(write_test_elf(base + "/main.elf", false) && write_test_elf(base + "/sdk.elf", true));

    const std::vector<Scenario> scenarios = {
        {"init_then_clean_shutdown",
         [&](const std::string &dir) {
             common_env(base, dir);
             snap_linux::InitResult res;
             const auto o = opts_for(base, "init");
             if (!snap_linux::init_guest_runtime(o, true, res)) return 10;
             if (!exists(snap_linux::session_marker_path())) return 11;            // the session is open while the runtime is up
             snap_linux::shutdown_guest_runtime();
             if (exists(snap_linux::session_marker_path())) return 12;             // a clean shutdown closes it
             snap_linux::shutdown_guest_runtime();                                 // and doing it twice is harmless
             return exists(snap_linux::session_marker_path()) ? 13 : 0;
         }, 0, false},
        {"run_stop_after_init",
         [&](const std::string &dir) { common_env(base, dir); return run_cli(base, {"run", "--stop-after-init"}); }, 0, false},
        {"run_without_allow_guest_exec",
         [&](const std::string &dir) { common_env(base, dir); return run_cli(base, {"run"}); }, 2, false},
        {"init_command",
         [&](const std::string &dir) { common_env(base, dir); return run_cli(base, {"init"}); }, 0, false},
        {"loader_load_failure",
         [&](const std::string &dir) {
             common_env(base, dir);
             // occupy the address the main module is mapped at, so loader::load() cannot map it
             void *p = mmap(reinterpret_cast<void *>(0x7100000000ull), 0x10000000ull, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
             if (p == MAP_FAILED) return 20;
             snap_linux::InitResult res;
             const auto o = opts_for(base, "init");
             snap_linux::init_guest_runtime(o, true, res);                           // loader::load() ends the process: exit(2) after its own message
             return 21;                                                              // not reached
         }, 2, false},                                                               // exit code 2, and no marker is left behind
        {"loader_load_failure_through_the_runner",
         [&](const std::string &dir) {
             common_env(base, dir);
             void *p = mmap(reinterpret_cast<void *>(0x7100000000ull), 0x10000000ull, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
             if (p == MAP_FAILED) return 20;
             return run_cli(base, {"run", "--stop-after-init"});
         }, 2, false},
        {"normal_gameplay_shutdown",
         [&](const std::string &dir) {
             common_env(base, dir);
             snap_linux::InitResult res;
             const auto o = opts_for(base, "init");
             if (!snap_linux::init_guest_runtime(o, true, res)) return 40;
             if (!exists(snap_linux::session_marker_path())) return 41;
             snap_session_end();                                                     // what the present loop's exit path does (snap_fs_drain_for_exit)
             if (exists(snap_linux::session_marker_path())) return 42;
             snap_linux::shutdown_guest_runtime();                                   // and the guard afterwards must neither fail nor bring it back
             return exists(snap_linux::session_marker_path()) ? 43 : 0;
         }, 0, false},
        {"forced_second_signal_keeps_the_marker",
         [&](const std::string &dir) {
             common_env(base, dir);
             snap_linux::InitResult res;
             const auto o = opts_for(base, "init");
             if (!snap_linux::init_guest_runtime(o, true, res)) return 50;
             if (!snap_linux::install_signal_handlers(false)) return 51;
             std::raise(SIGTERM);                                                    // first: graceful request, polled by the present loop, nothing removed yet
             if (!snap_linux::shutdown_requested() || !exists(snap_linux::session_marker_path())) return 52;
             std::raise(SIGTERM);                                                    // second, still unanswered: _exit(128 + SIGTERM) from the handler
             return 53;                                                              // not reached
         }, 128 + SIGTERM, true},
        {"crash_keeps_the_marker",
         [&](const std::string &dir) {
             common_env(base, dir);
             snap_linux::InitResult res;
             const auto o = opts_for(base, "init");
             if (!snap_linux::init_guest_runtime(o, true, res)) return 60;
             ::_exit(77);                                                            // dies without any shutdown path
         }, 77, true},
    };

    for (const auto &s : scenarios) {
        const std::string dir = base + "/crash_" + s.name;
        fs::create_directories(dir);
        const std::string marker = marker_in(dir);
        std::fflush(nullptr);
        const pid_t pid = fork();
        if (pid == 0) {
            const int rc = s.body(dir);
            std::fflush(nullptr);
            ::_exit(rc);
        }
        int st = 0;
        waitpid(pid, &st, 0);
        const int rc = WIFEXITED(st) ? WEXITSTATUS(st) : 1000 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
        std::fprintf(stderr, "session_lifecycle_linux_test: %-42s rc=%d marker_after=%d\n", s.name, rc, exists(marker) ? 1 : 0);
        if (s.want_rc >= 0 && rc != s.want_rc) std::fprintf(stderr, "  scenario %s: exit code %d, wanted %d\n", s.name, rc, s.want_rc);
        CHECK(s.want_rc < 0 || rc == s.want_rc);
        CHECK(exists(marker) == s.marker_after);
        if (s.marker_after) {   // the survivor is what the next start reports as an unclean session
            setenv("SNAP_CRASH_DIR", dir.c_str(), 1);
            const auto prev = snap_linux::session_previous("");
            CHECK(prev.found && prev.unclean && !prev.running);
        }
    }
    std::error_code ec;
    fs::remove_all(base, ec);
    std::printf("session_lifecycle_linux_test: %d checks, %d failures\n", g_checks.load(), g_fail.load());
    return g_fail.load() ? 1 : 0;
}
