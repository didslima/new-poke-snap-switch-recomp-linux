// SPDX-License-Identifier: MIT
// Stage 6E-A Groups 2A, 2B & 2C: Linux unit tests for nvn::os_host.
#include "nvn_os_host.h"
#include "nvn_os_host_vk.h"
#include "nvn_btnicon.h"
#include "nvn_framegen.h"
#include "nvn_freecam.h"
#include "nvn_hdphoto.h"
#include "nvn_hdr.h"
#include "nvn_shot.h"
#include "ui/ui_present.h"
#include "upscale/upscaler.h"
#include "upscale/framegen.h"

#ifdef HLE_WITH_SDL3
#include <SDL3/SDL.h>
#endif

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace nvn::os_host::detail {
bool query_thread_cpu_time_ns(int (*gettime_fn)(clockid_t, struct timespec*), uint64_t* out_ns);
}

namespace {

int g_checks = 0;
int g_fails = 0;

void check(bool ok, const char* msg, int line) {
  ++g_checks;
  if (!ok) {
    ++g_fails;
    std::fprintf(stderr, "FAIL line %d: %s\n", line, msg);
  }
}

#define CHECK(cond) check((cond), #cond, __LINE__)

void test_aligned_alloc_free() {
  void* p1 = nvn::os_host::aligned_alloc(0x1000, 100);  // size not a multiple of alignment
  CHECK(p1 != nullptr);
  CHECK((reinterpret_cast<uintptr_t>(p1) & 0xFFFull) == 0);
  std::memset(p1, 0xAB, 100);
  nvn::os_host::aligned_free(p1);

  void* p2 = nvn::os_host::aligned_alloc(64, 4096);
  CHECK(p2 != nullptr);
  CHECK((reinterpret_cast<uintptr_t>(p2) & 63ull) == 0);
  nvn::os_host::aligned_free(p2);

  nvn::os_host::aligned_free(nullptr);
}

void test_ids_and_priorities() {
  const uint64_t pid = nvn::os_host::current_process_id();
  const uint64_t main_tid = nvn::os_host::current_thread_id();
  CHECK(pid != 0);
  CHECK(main_tid != 0);

  const int main_prio_before = ::getpriority(PRIO_PROCESS, 0);
  uint64_t worker_tid = 0;
  std::thread th([&] {
    worker_tid = nvn::os_host::current_thread_id();
    // Must never crash even when unprivileged (set_current_thread_above_normal typically returns false).
    (void)nvn::os_host::set_current_thread_below_normal();
    (void)nvn::os_host::set_current_thread_above_normal();
  });
  th.join();
  CHECK(::getpriority(PRIO_PROCESS, 0) == main_prio_before);
  CHECK(worker_tid != 0);
  CHECK(worker_tid != main_tid);
}

void test_monotonic_and_rdtsc() {
  const uint64_t ns0 = nvn::os_host::monotonic_ns();
  const uint64_t ms0 = nvn::os_host::monotonic_ms();
  const uint64_t tsc0 = nvn::os_host::rdtsc();

  std::this_thread::sleep_for(std::chrono::milliseconds(2));

  const uint64_t ns1 = nvn::os_host::monotonic_ns();
  const uint64_t ms1 = nvn::os_host::monotonic_ms();
  const uint64_t tsc1 = nvn::os_host::rdtsc();

  CHECK(ns1 > ns0);
  CHECK(ms1 >= ms0);
  CHECK(tsc1 != tsc0);

  uint64_t cyc = 12345;
  CHECK(!nvn::os_host::thread_cycle_time(&cyc));
  CHECK(cyc == 0);
}

void test_thread_cpu_time_ns() {
  CHECK(!nvn::os_host::thread_cpu_time_ns(nullptr));

  uint64_t t0 = 0, t1 = 0, t2 = 0;
  CHECK(nvn::os_host::thread_cpu_time_ns(&t0));
  CHECK(t0 > 0);

  // Burn real CPU work on this thread and verify monotonic increase.
  volatile uint64_t acc = 0;
  const uint64_t burn_start = nvn::os_host::monotonic_ns();
  while (nvn::os_host::monotonic_ns() - burn_start < 5000000ull) {
    for (int i = 0; i < 4096; ++i) acc += static_cast<uint64_t>(i);
  }
  CHECK(nvn::os_host::thread_cpu_time_ns(&t1));
  CHECK(t1 > t0);
  CHECK((t1 - t0) >= 500000ull);  // at least 0.5 ms of thread CPU time

  // Sleeping should advance wall clock far more than thread CPU time.
  const uint64_t wall0 = nvn::os_host::monotonic_ns();
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  const uint64_t wall1 = nvn::os_host::monotonic_ns();
  CHECK(nvn::os_host::thread_cpu_time_ns(&t2));
  CHECK(t2 >= t1);
  CHECK((wall1 - wall0) >= 15000000ull);
  CHECK((t2 - t1) < 10000000ull);  // sleeping thread should consume < 10 ms CPU during a 20 ms sleep

  // Clock failure and invalid timespec handling.
  uint64_t out = 0xdeadbeefull;
  CHECK(!nvn::os_host::detail::query_thread_cpu_time_ns(nullptr, &out));
  CHECK(out == 0);

  auto fail_clock = [](clockid_t, struct timespec*) -> int { return -1; };
  out = 0xdeadbeefull;
  CHECK(!nvn::os_host::detail::query_thread_cpu_time_ns(fail_clock, &out));
  CHECK(out == 0);

  auto neg_sec_clock = [](clockid_t, struct timespec* ts) -> int {
    ts->tv_sec = -1;
    ts->tv_nsec = 0;
    return 0;
  };
  out = 0xdeadbeefull;
  CHECK(!nvn::os_host::detail::query_thread_cpu_time_ns(neg_sec_clock, &out));
  CHECK(out == 0);

  auto bad_nsec_clock = [](clockid_t, struct timespec* ts) -> int {
    ts->tv_sec = 1;
    ts->tv_nsec = 1000000000L;
    return 0;
  };
  out = 0xdeadbeefull;
  CHECK(!nvn::os_host::detail::query_thread_cpu_time_ns(bad_nsec_clock, &out));
  CHECK(out == 0);

  auto fixed_clock = [](clockid_t clk, struct timespec* ts) -> int {
    if (clk != CLOCK_THREAD_CPUTIME_ID) return -1;
    ts->tv_sec = 2;
    ts->tv_nsec = 500000000L;
    return 0;
  };
  CHECK(nvn::os_host::detail::query_thread_cpu_time_ns(fixed_clock, &out));
  CHECK(out == 2500000000ull);
}

void test_ascii_ieq() {
  CHECK(nvn::os_host::ascii_ieq("enhanced", "ENHANCED"));
  CHECK(nvn::os_host::ascii_ieq("On", "oN"));
  CHECK(!nvn::os_host::ascii_ieq("high", "low"));
  CHECK(!nvn::os_host::ascii_ieq("high", "high2"));
  CHECK(nvn::os_host::ascii_ieq(nullptr, nullptr));
  CHECK(!nvn::os_host::ascii_ieq(nullptr, "a"));
}

void test_yield_and_readable() {
  nvn::os_host::cpu_yield();
  const uint64_t val = 0x123456789abcdef0ull;
  CHECK(nvn::os_host::readable_addr(&val, sizeof(val)));
  CHECK(nvn::os_host::readable_addr(nullptr, 0));
  CHECK(!nvn::os_host::readable_addr(nullptr, 8));
  CHECK(!nvn::os_host::readable_addr(reinterpret_cast<const void*>(0x1000), 8));
}

std::string to_hex(const uint8_t d[32]) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out(64, '0');
  for (int i = 0; i < 32; ++i) {
    out[i * 2] = kHex[d[i] >> 4];
    out[i * 2 + 1] = kHex[d[i] & 0xF];
  }
  return out;
}

void test_sha256_vectors() {
  uint8_t digest[32]{};

  // FIPS 180-4 empty message
  nvn::os_host::sha256("", 0, digest);
  CHECK(to_hex(digest) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

  // FIPS 180-4 "abc"
  nvn::os_host::sha256("abc", 3, digest);
  CHECK(to_hex(digest) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

  // FIPS 180-4 448-bit (multi-block after padding)
  const char* mb = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
  nvn::os_host::sha256(mb, std::strlen(mb), digest);
  CHECK(to_hex(digest) == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

  // Binary buffer containing NUL bytes + sha256_2 equivalence
  const uint8_t bin1[] = {0x00, 0x01, 0x00, 0xff, 0x10};
  const uint8_t bin2[] = {0x00, 0x20, 0x30, 0x00};
  std::vector<uint8_t> combined;
  combined.insert(combined.end(), std::begin(bin1), std::end(bin1));
  combined.insert(combined.end(), std::begin(bin2), std::end(bin2));

  uint8_t d_single[32]{}, d_two[32]{};
  nvn::os_host::sha256(combined.data(), combined.size(), d_single);
  nvn::os_host::sha256_2(bin1, sizeof(bin1), bin2, sizeof(bin2), d_two);
  CHECK(std::memcmp(d_single, d_two, 32) == 0);
}

void test_cache_dir_xdg() {
  const char* old_xdg = std::getenv("XDG_CACHE_HOME");
  const char* old_home = std::getenv("HOME");
  const std::string saved_xdg = old_xdg ? old_xdg : "";
  const std::string saved_home = old_home ? old_home : "";

  ::setenv("HOME", "/tmp/snap_test_home", 1);
  ::setenv("XDG_CACHE_HOME", "/tmp/snap_test_xdg", 1);
  CHECK(nvn::os_host::cache_dir() == "/tmp/snap_test_xdg/SnapRecomp");

  ::unsetenv("XDG_CACHE_HOME");
  CHECK(nvn::os_host::cache_dir() == "/tmp/snap_test_home/.cache/SnapRecomp");

  ::setenv("XDG_CACHE_HOME", "", 1);
  CHECK(nvn::os_host::cache_dir() == "/tmp/snap_test_home/.cache/SnapRecomp");

  if (old_xdg) ::setenv("XDG_CACHE_HOME", saved_xdg.c_str(), 1);
  else ::unsetenv("XDG_CACHE_HOME");
  if (old_home) ::setenv("HOME", saved_home.c_str(), 1);
  else ::unsetenv("HOME");
}

void test_filesystem_and_harness() {
  CHECK(nvn::os_host::path_sep() == '/');
  CHECK(!nvn::os_host::temp_dir().empty());
  CHECK(!nvn::os_host::exe_dir().empty());

  const std::string base = nvn::os_host::temp_dir() + "/snap_nvn_test_" + std::to_string(nvn::os_host::current_process_id());
  std::error_code ec;
  std::filesystem::remove_all(base, ec);

  const std::string nested = base + "/a/b/c";
  CHECK(nvn::os_host::ensure_dir(nested));
  CHECK(std::filesystem::is_directory(nested, ec));

  const std::string f1 = nested + "/deadbeef1234.spv";
  const std::string f2 = nested + "/deadbeef9999.spv";
  const std::string f3 = nested + "/other.json";
  const uint8_t payload1[] = {0x03, 0x02, 0x23, 0x07, 0x00, 0x01};
  const uint8_t payload2[] = {0xaa, 0xbb, 0xcc};

  CHECK(nvn::os_host::write_file_bytes(f1, payload1, sizeof(payload1)));
  CHECK(nvn::os_host::write_file_bytes(f2, payload2, sizeof(payload2)));
  CHECK(nvn::os_host::write_file_bytes(f3, "{}", 2));

  CHECK(nvn::os_host::file_exists(f1));
  CHECK(!nvn::os_host::file_exists(nested));  // directory is not a regular file

  int64_t mtime = 0;
  CHECK(nvn::os_host::file_mtime_ns(f1, &mtime));
  CHECK(mtime > 0);

  std::vector<uint8_t> read_back;
  CHECK(nvn::os_host::read_file_bytes(f1, &read_back));
  CHECK(read_back.size() == sizeof(payload1));
  CHECK(std::memcmp(read_back.data(), payload1, sizeof(payload1)) == 0);

  const auto spv_matches = nvn::os_host::list_files(nested, "deadbeef", ".spv");
  CHECK(spv_matches.size() == 2);
  const auto json_matches = nvn::os_host::list_files(nested, nullptr, ".json");
  CHECK(json_matches.size() == 1 && json_matches[0] == "other.json");

  // Atomic replace overwrites destination
  const std::string tmp_ok = nested + "/f1.tmp";
  CHECK(nvn::os_host::write_file_bytes(tmp_ok, payload2, sizeof(payload2)));
  CHECK(nvn::os_host::atomic_replace(tmp_ok, f1));
  CHECK(!nvn::os_host::file_exists(tmp_ok));
  CHECK(nvn::os_host::read_file_bytes(f1, &read_back));
  CHECK(read_back.size() == sizeof(payload2));
  CHECK(std::memcmp(read_back.data(), payload2, sizeof(payload2)) == 0);

  // Failed atomic replace preserves prior destination file
  CHECK(!nvn::os_host::atomic_replace(nested + "/missing.tmp", f1));
  CHECK(nvn::os_host::read_file_bytes(f1, &read_back));
  CHECK(read_back.size() == sizeof(payload2));

  CHECK(nvn::os_host::remove_file(f1));
  CHECK(!nvn::os_host::file_exists(f1));

  // Explicit false on Linux for ShaderHarness
  CHECK(!nvn::os_host::run_shader_harness("ShaderHarness.exe", f3));

  std::filesystem::remove_all(base, ec);
}

void test_writeback_watch() {
  uint8_t buf[4096]{};
  int present_count = 7;
  CHECK(!nvn::os_host::watch_writeback_page(nullptr, 0, nullptr));
  CHECK(!nvn::os_host::watch_writeback_page(buf, sizeof(buf), &present_count));
  // Buffer must remain safely readable and writable without any SIGSEGV/PAGE_GUARD side effects.
  buf[0] = 0x5A;
  buf[sizeof(buf) - 1] = 0xA5;
  CHECK(buf[0] == 0x5A && buf[sizeof(buf) - 1] == 0xA5);
}

void test_pacing_helpers() {
  // Past target returns immediately without stalling.
  const int64_t t_now = static_cast<int64_t>(nvn::os_host::monotonic_ns());
  nvn::os_host::sleep_until_steady_ns(t_now - 1000000, 0);

  // Future target sleeps at least until target_ns on the same CLOCK_MONOTONIC epoch.
  const int64_t t_start = static_cast<int64_t>(nvn::os_host::monotonic_ns());
  const int64_t t_target = t_start + 3000000;  // +3 ms
  nvn::os_host::sleep_until_steady_ns(t_target, 300000);
  const int64_t t_end = static_cast<int64_t>(nvn::os_host::monotonic_ns());
  CHECK(t_end >= t_target);

  // VBlank wait is explicitly unsupported on Linux (steady-clock fallback).
  CHECK(!nvn::os_host::pace_vblank_supported());
  CHECK(nvn::os_host::pace_vblank_open("HDMI-A-1") == nullptr);
  int st = 0;
  CHECK(!nvn::os_host::pace_vblank_wait(nullptr, &st));
  CHECK(st == -1);
  nvn::os_host::pace_vblank_close(nullptr);

  // Headless/uninitialized display query falls back cleanly without crashing.
  nvn::os_host::PaceDisplayInfo info{};
  info.refresh_hz = 999.0;
  CHECK(!nvn::os_host::pace_query_display(nullptr, 0, &info));
  CHECK(info.refresh_hz == 0.0);
  CHECK(!nvn::os_host::pace_query_display(nullptr, 0, nullptr));
}

extern "C" {
void os_host_block_begin(void);
void os_host_block_end(void);
bool snap_ui_start_pending();
void snap_ui_first_picture();
void snap_look_present(const SnapUiFrame*);
int snap_window_frame_cap();
void snap_fs_drain_for_exit(int ms);
void snap_crashlog_fatal(const char*, const char*);
}

void test_vulkan_surface_and_upscale_stubs() {
  // 1. Unregistered VMA (stack buffer) is rejected cleanly by query_write_watch so callers fall back to full copy.
  std::vector<void*> dirty;
  uint32_t ww_err = 0;
  alignas(4096) uint8_t dummy_page[4096]{};
  CHECK(!nvn::os_host::query_write_watch(dummy_page, sizeof(dummy_page), true, &dirty, &ww_err));
  CHECK(dirty.empty());
  CHECK(ww_err != 0);
  CHECK(!nvn::os_host::query_write_watch(nullptr, 4096, true, &dirty, &ww_err));
  CHECK(!nvn::os_host::query_write_watch(dummy_page, 0, true, &dirty, &ww_err));
  CHECK(!nvn::os_host::query_write_watch(dummy_page, 4096, true, nullptr, &ww_err));

  // 2. Weak optional host/UI/OS symbols link and execute safely.
  os_host_block_begin();
  os_host_block_end();
  snap_ui_present(nullptr);
  CHECK(!snap_ui_start_pending());
  snap_ui_first_picture();
  snap_look_present(nullptr);
  CHECK(snap_window_frame_cap() == 0);
  snap_fs_drain_for_exit(0);
  snap_crashlog_fatal("test", "noop");

  // 3. Upscaler & optional Windows-only feature stubs report unsupported explicitly.
  CHECK(!snap_upscale::xess::Load());
  CHECK(!snap_framegen::Wanted());
  CHECK(!nvn::FgWanted());
  CHECK(!nvn::FgActive());
  CHECK(nvn::FgRecordGenerate(nullptr, VK_NULL_HANDLE, nullptr) == VK_NULL_HANDLE);
  CHECK(!nvn::BtnIconActive());
  CHECK(!nvn::HdPhotoOn());
  CHECK(!nvn::ShotWritePng("/tmp/unused.png", nullptr, 0, 0, false));
  nvnHostFreecamShot();

  // 4. Neutral Vulkan surface guards.
  std::vector<const char*> exts;
  nvn::os_host::append_vulkan_surface_instance_extensions(exts);
  bool has_khr_surface = false;
  for (const char* e : exts) {
    if (e && std::strcmp(e, VK_KHR_SURFACE_EXTENSION_NAME) == 0) has_khr_surface = true;
  }
  CHECK(has_khr_surface);

  VkSurfaceKHR surf = reinterpret_cast<VkSurfaceKHR>(0x1);
  CHECK(!nvn::os_host::create_vulkan_surface(VK_NULL_HANDLE, nullptr, nullptr, &surf));
  CHECK(surf == VK_NULL_HANDLE);
  CHECK(!nvn::os_host::create_vulkan_surface(VK_NULL_HANDLE, reinterpret_cast<void*>(0x1234), nullptr, nullptr));
  CHECK(!nvn::os_host::physical_device_presentation_support(VK_NULL_HANDLE, VK_NULL_HANDLE, 0));

#if defined(SNAP_HAVE_VULKAN) && defined(HLE_WITH_SDL3)
  if (SDL_Init(SDL_INIT_VIDEO)) {
    std::vector<const char*> sdl_exts;
    nvn::os_host::append_vulkan_surface_instance_extensions(sdl_exts);
    CHECK(!sdl_exts.empty());

    VkApplicationInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.pApplicationName = "nvn_os_host_linux_test";
    ai.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = static_cast<uint32_t>(sdl_exts.size());
    ici.ppEnabledExtensionNames = sdl_exts.data();
    VkInstance inst = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, nullptr, &inst) == VK_SUCCESS && inst != VK_NULL_HANDLE) {
      SDL_Window* win = SDL_CreateWindow("nvn_vk_surface_test", 64, 64, SDL_WINDOW_VULKAN | SDL_WINDOW_HIDDEN);
      if (win) {
        VkSurfaceKHR win_surf = VK_NULL_HANDLE;
        CHECK(nvn::os_host::create_vulkan_surface(inst, win, nullptr, &win_surf));
        CHECK(win_surf != VK_NULL_HANDLE);
        if (win_surf != VK_NULL_HANDLE) {
          vkDestroySurfaceKHR(inst, win_surf, nullptr);
        }
        SDL_DestroyWindow(win);
      }
      vkDestroyInstance(inst, nullptr);
    }
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
  }
#endif
}

void test_shader_harness_posix() {
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path base = fs::path(nvn::os_host::temp_dir()) / "snap_harness_test";
  fs::remove_all(base, ec);
  const fs::path spaced_dir = base / "dir with spaces";
  fs::create_directories(spaced_dir, ec);
  CHECK(fs::exists(spaced_dir));

  const fs::path ok_script = spaced_dir / "mock harness.py";
  const fs::path out_json = spaced_dir / "out shader.json";
  {
    const std::string body =
        "#!/usr/bin/env python3\n"
        "import os, signal, sys, time\n"
        "mode = sys.argv[1]\n"
        "out = sys.argv[2]\n"
        "if mode == 'ok':\n"
        "    open(out, 'w').write('{\"ok\":true}\\n')\n"
        "    sys.exit(0)\n"
        "elif mode == 'empty':\n"
        "    open(out, 'w').write('')\n"
        "    sys.exit(0)\n"
        "elif mode == 'noout':\n"
        "    sys.exit(0)\n"
        "elif mode == 'fail':\n"
        "    sys.stderr.write('synthetic failure\\n')\n"
        "    sys.exit(3)\n"
        "elif mode == 'sleep':\n"
        "    time.sleep(2.0)\n"
        "    sys.exit(0)\n"
        "elif mode == 'sig':\n"
        "    signal.signal(signal.SIGTERM, signal.SIG_DFL)\n"
        "    os.kill(os.getpid(), signal.SIGTERM)\n";
    CHECK(nvn::os_host::write_file_bytes(ok_script.string(), body.data(), body.size()));
    fs::permissions(ok_script,
                    fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                    fs::perm_options::replace, ec);
    CHECK(!ec);
  }

  // 1. Success with spaces in both executable path and output json path.
  CHECK(nvn::os_host::run_shader_harness("\"" + ok_script.string() + "\" ok \"" + out_json.string() + "\"",
                                        out_json.string()));
  CHECK(nvn::os_host::file_exists(out_json.string()));

  // 2. Missing executable / missing dll.
  CHECK(!nvn::os_host::run_shader_harness("\"" + (spaced_dir / "missing_harness").string() + "\"", out_json.string()));
  CHECK(!nvn::os_host::run_shader_harness("dotnet \"" + (spaced_dir / "missing.dll").string() + "\"", out_json.string()));

  // 3. Nonzero exit code.
  fs::remove(out_json, ec);
  CHECK(!nvn::os_host::run_shader_harness("\"" + ok_script.string() + "\" fail \"" + out_json.string() + "\"",
                                         out_json.string()));

  // 4. Exit 0 but missing output artifact.
  fs::remove(out_json, ec);
  CHECK(!nvn::os_host::run_shader_harness("\"" + ok_script.string() + "\" noout \"" + out_json.string() + "\"",
                                         out_json.string()));

  // 5. Exit 0 but empty output artifact.
  CHECK(!nvn::os_host::run_shader_harness("\"" + ok_script.string() + "\" empty \"" + out_json.string() + "\"",
                                         out_json.string()));

  // 6. Timeout handling.
  ::setenv("SNAP_HARNESS_TIMEOUT_MS", "100", 1);
  CHECK(!nvn::os_host::run_shader_harness("\"" + ok_script.string() + "\" sleep \"" + out_json.string() + "\"",
                                         out_json.string()));
  ::unsetenv("SNAP_HARNESS_TIMEOUT_MS");

  // 7. Abnormal termination by POSIX signal (SIGTERM) logs signal number, description, and runtime/target.
  {
    std::fflush(stderr);
    int cap_fds[2] = {-1, -1};
    CHECK(::pipe(cap_fds) == 0);
    const int saved_stderr = ::dup(STDERR_FILENO);
    CHECK(saved_stderr >= 0);
    CHECK(::dup2(cap_fds[1], STDERR_FILENO) >= 0);
    ::close(cap_fds[1]);

    CHECK(!nvn::os_host::run_shader_harness("\"" + ok_script.string() + "\" sig \"" + out_json.string() + "\"",
                                           out_json.string()));
    std::fflush(stderr);
    ::dup2(saved_stderr, STDERR_FILENO);
    ::close(saved_stderr);

    std::string diag;
    char buf[512];
    for (;;) {
      const ssize_t n = ::read(cap_fds[0], buf, sizeof(buf));
      if (n > 0) diag.append(buf, static_cast<size_t>(n));
      else break;
    }
    ::close(cap_fds[0]);
    std::fwrite(diag.data(), 1, diag.size(), stderr);

    const std::string expected_sig = "sig=" + std::to_string(SIGTERM) + " (";
    CHECK(diag.find("[nvn][harness] child terminated by signal:") != std::string::npos);
    const size_t sig_pos = diag.find(expected_sig);
    CHECK(sig_pos != std::string::npos);
    if (sig_pos != std::string::npos) {
      const size_t close_paren = diag.find(')', sig_pos + expected_sig.size());
      CHECK(close_paren != std::string::npos && close_paren > sig_pos + expected_sig.size());
    }
    CHECK(diag.find("runtime=") != std::string::npos);
    CHECK(diag.find("target=sig") != std::string::npos);
  }

  fs::remove_all(base, ec);
}

void test_shader_harness_server_posix() {
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path base = fs::temp_directory_path() / ("snap_harness_srv_test_" + std::to_string(::getpid()));
  fs::remove_all(base, ec);
  CHECK(fs::create_directories(base, ec));

  const fs::path pid_file = base / "srv.pid";
  const fs::path req_log = base / "requests.log";
  const fs::path mock_srv = base / "mock_harness.sh";
  {
    std::ofstream f(mock_srv, std::ios::binary | std::ios::trunc);
    f << "#!/usr/bin/env bash\n"
      << "if [[ \"${1:-}\" != \"--nvn-serve\" ]]; then exit 1; fi\n"
      << "echo \"$$\" >> \"" << pid_file.string() << "\"\n"
      << "while IFS=$'\\t' read -r bin spv js st co code; do\n"
      << "  echo \"$bin|$st|$co|$code\" >> \"" << req_log.string() << "\"\n"
      << "  if [[ \"$bin\" == *reject* ]]; then\n"
      << "    echo -e \"err\\tsynthetic reject\"\n"
      << "  elif [[ \"$bin\" == *crash* ]]; then\n"
      << "    exit 1\n"
      << "  else\n"
      << "    echo \"spv\" > \"$spv\"\n"
      << "    echo '{\"stage\":0}' > \"$js\"\n"
      << "    echo \"ok\"\n"
      << "  fi\n"
      << "done\n";
    CHECK(static_cast<bool>(f));
  }
  CHECK(::chmod(mock_srv.c_str(), 0755) == 0);

  const std::string launch = "\"" + mock_srv.string() + "\"";
  const fs::path bin1 = base / "s1.bin";
  const fs::path spv1 = base / "s1.spv";
  const fs::path js1 = base / "s1.json";
  const fs::path bin2 = base / "s2.bin";
  const fs::path spv2 = base / "s2.spv";
  const fs::path js2 = base / "s2.json";
  CHECK(nvn::os_host::write_file_bytes(bin1.string(), "abc", 3));
  CHECK(nvn::os_host::write_file_bytes(bin2.string(), "def", 3));

  // 1-2. Start persistent server and translate two consecutive shaders in the same session.
  bool ok = false;
  CHECK(nvn::os_host::run_shader_harness_server(launch, bin1.string(), spv1.string(), js1.string(), 0, 128, 0, &ok));
  CHECK(ok);
  ok = false;
  CHECK(nvn::os_host::run_shader_harness_server(launch, bin2.string(), spv2.string(), js2.string(), 1, 256, 48, &ok));
  CHECK(ok);

  // Verify only ONE server PID was spawned for both requests.
  std::vector<uint8_t> pid_bytes;
  CHECK(nvn::os_host::read_file_bytes(pid_file.string(), &pid_bytes));
  const std::string pid_str(pid_bytes.begin(), pid_bytes.end());
  int pid_lines = 0;
  for (char c : pid_str) if (c == '\n') ++pid_lines;
  CHECK(pid_lines == 1);
  const pid_t first_pid = static_cast<pid_t>(std::atoi(pid_str.c_str()));
  CHECK(first_pid > 0);

  // 3. Explicit shader rejection returns handled=true, out_ok=false without killing the server.
  const fs::path rej_bin = base / "reject.bin";
  const fs::path rej_spv = base / "reject.spv";
  const fs::path rej_js = base / "reject.json";
  CHECK(nvn::os_host::write_file_bytes(rej_bin.string(), "x", 1));
  ok = true;
  CHECK(nvn::os_host::run_shader_harness_server(launch, rej_bin.string(), rej_spv.string(), rej_js.string(), 0, 0, 0, &ok));
  CHECK(!ok);

  // 4. Crash recovery: server exits unexpectedly -> returns false (Unavailable) so caller falls back; next request restarts server.
  const fs::path crash_bin = base / "crash.bin";
  const fs::path crash_spv = base / "crash.spv";
  const fs::path crash_js = base / "crash.json";
  CHECK(nvn::os_host::write_file_bytes(crash_bin.string(), "y", 1));
  ok = true;
  CHECK(!nvn::os_host::run_shader_harness_server(launch, crash_bin.string(), crash_spv.string(), crash_js.string(), 0, 0, 0, &ok));
  CHECK(!ok);

  ok = false;
  CHECK(nvn::os_host::run_shader_harness_server(launch, bin1.string(), spv1.string(), js1.string(), 0, 128, 0, &ok));
  CHECK(ok);

  // 5. Missing/non-server binary falls back cleanly (handled=false, out_ok=false) and stops prior server cleanly (no orphan).
  const std::string missing_launch = "\"" + (base / "does_not_exist").string() + "\"";
  ok = true;
  CHECK(!nvn::os_host::run_shader_harness_server(missing_launch, bin1.string(), spv1.string(), js1.string(), 0, 0, 0, &ok));
  CHECK(!ok);

  // Wait briefly and verify prior server PIDs are gone.
  for (int i = 0; i < 50; ++i) {
    if (::kill(first_pid, 0) != 0 && errno == ESRCH) break;
    struct timespec ts{0, 10 * 1000 * 1000};
    ::nanosleep(&ts, nullptr);
  }
  CHECK(::kill(first_pid, 0) != 0 && errno == ESRCH);

  fs::remove_all(base, ec);
}

void test_linux_write_watch_pagemap_scan() {
  if (!nvn::os_host::write_watch_supported()) {
    std::printf("nvn_os_host_linux_test: kernel lacks WP_ASYNC/PAGEMAP_SCAN; skipping live write-watch checks\n");
    return;
  }

  struct TestUffdioApi { uint64_t api, features, ioctls; };
  struct TestUffdioReg { uint64_t start, len, mode, ioctls; };
  constexpr unsigned long kUffdioApi = _IOWR(0xAA, 0x3F, TestUffdioApi);
  constexpr unsigned long kUffdioReg = _IOWR(0xAA, 0x00, TestUffdioReg);
  constexpr uint64_t kWpAsync = 1ull << 15;
  constexpr uint64_t kWpUnpop = 1ull << 13;
  constexpr uint64_t kRegWp = 1ull << 1;
#if defined(__NR_userfaultfd)
  const int ufd = static_cast<int>(::syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK | 1));
#else
  const int ufd = static_cast<int>(::syscall(323, O_CLOEXEC | O_NONBLOCK | 1));
#endif
  CHECK(ufd >= 0);
  if (ufd < 0) return;
  TestUffdioApi api{0xAA, kWpAsync | kWpUnpop, 0};
  CHECK(::ioctl(ufd, kUffdioApi, &api) == 0);

  constexpr size_t kPage = 4096;
  constexpr size_t kPages = 620;  // enough for >256 non-contiguous dirty regions (walk_end overflow test)
  const size_t total_bytes = kPages * kPage;
  uint8_t* base = static_cast<uint8_t*>(::mmap(nullptr, total_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
  CHECK(base != MAP_FAILED);
  if (base == MAP_FAILED) { ::close(ufd); return; }

  TestUffdioReg reg{reinterpret_cast<uintptr_t>(base), total_bytes, kRegWp, 0};
  CHECK(::ioctl(ufd, kUffdioReg, &reg) == 0);
  CHECK(::mprotect(base, total_bytes, PROT_READ | PROT_WRITE) == 0);

  std::vector<void*> dirty;
  uint32_t err = 999;

  // Initial reset scan arms WP; immediate rescan must be clean.
  CHECK(nvn::os_host::query_write_watch(base, 16 * kPage, true, &dirty, &err));
  CHECK(err == 0);
  CHECK(nvn::os_host::query_write_watch(base, 16 * kPage, true, &dirty, &err));
  CHECK(dirty.empty() && err == 0);

  // User-mode write detection + single-byte boundary writes (offset 0 and offset 4095).
  base[2 * kPage + 0] = 0x11;
  base[5 * kPage + 4095] = 0x22;
  CHECK(nvn::os_host::query_write_watch(base, 16 * kPage, true, &dirty, &err));
  CHECK(dirty.size() == 2);
  if (dirty.size() == 2) {
    CHECK(dirty[0] == base + 2 * kPage);
    CHECK(dirty[1] == base + 5 * kPage);
  }
  CHECK(nvn::os_host::query_write_watch(base, 16 * kPage, true, &dirty, &err));
  CHECK(dirty.empty());

  // Read-only access must NOT mark pages dirty.
  volatile uint8_t sink = 0;
  for (size_t p = 0; p < 16; ++p) sink ^= base[p * kPage + 123];
  (void)sink;
  CHECK(nvn::os_host::query_write_watch(base, 16 * kPage, true, &dirty, &err));
  CHECK(dirty.empty());

  // Non-reset scan preserves dirty state; reset scan clears it.
  base[3 * kPage + 7] = 0x33;
  CHECK(nvn::os_host::query_write_watch(base, 16 * kPage, false, &dirty, &err));
  CHECK(dirty.size() == 1 && dirty[0] == base + 3 * kPage);
  CHECK(nvn::os_host::query_write_watch(base, 16 * kPage, false, &dirty, &err));
  CHECK(dirty.size() == 1 && dirty[0] == base + 3 * kPage);
  CHECK(nvn::os_host::query_write_watch(base, 16 * kPage, true, &dirty, &err));
  CHECK(dirty.size() == 1 && dirty[0] == base + 3 * kPage);
  CHECK(nvn::os_host::query_write_watch(base, 16 * kPage, true, &dirty, &err));
  CHECK(dirty.empty());

  // Partial-range scan [0..8) does NOT clear dirty page 14 in [8..16).
  base[1 * kPage] = 0x44;
  base[14 * kPage] = 0x55;
  CHECK(nvn::os_host::query_write_watch(base, 8 * kPage, true, &dirty, &err));
  CHECK(dirty.size() == 1 && dirty[0] == base + 1 * kPage);
  CHECK(nvn::os_host::query_write_watch(base + 8 * kPage, 8 * kPage, true, &dirty, &err));
  CHECK(dirty.size() == 1 && dirty[0] == base + 14 * kPage);

  // Multiple threads writing concurrently to distinct pages AND to the same shared page.
  {
    std::vector<std::thread> ths;
    for (int t = 0; t < 4; ++t) {
      ths.emplace_back([base, t] {
        for (int i = 0; i < 64; ++i) {
          base[(8 + t) * kPage + i] = static_cast<uint8_t>(t + 1);
          base[12 * kPage + t * 16 + (i & 15)] = static_cast<uint8_t>(i);
        }
      });
    }
    for (auto& th : ths) th.join();
    CHECK(nvn::os_host::query_write_watch(base, 16 * kPage, true, &dirty, &err));
    CHECK(dirty.size() == 5);
    if (dirty.size() == 5) {
      for (size_t i = 0; i < 5; ++i) CHECK(dirty[i] == base + (8 + i) * kPage);
    }
  }

  // pread() from a real file into registered WP-armed memory marks page dirty.
  {
    const std::string fpath = nvn::os_host::temp_dir() + "/snap_ww_pread_" + std::to_string(::getpid()) + ".bin";
    const char payload[] = "snap-pread-write-watch-test-payload";
    CHECK(nvn::os_host::write_file_bytes(fpath, payload, sizeof(payload)));
    const int rfd = ::open(fpath.c_str(), O_RDONLY);
    CHECK(rfd >= 0);
    if (rfd >= 0) {
      CHECK(::pread(rfd, base + 6 * kPage, sizeof(payload), 0) == static_cast<ssize_t>(sizeof(payload)));
      ::close(rfd);
    }
    nvn::os_host::remove_file(fpath);
    CHECK(nvn::os_host::query_write_watch(base, 16 * kPage, true, &dirty, &err));
    CHECK(dirty.size() == 1 && dirty[0] == base + 6 * kPage);
    CHECK(std::memcmp(base + 6 * kPage, payload, sizeof(payload)) == 0);
  }

  // Overflow continuation (>256 non-contiguous dirty regions via arg.walk_end).
  CHECK(nvn::os_host::query_write_watch(base, total_bytes, true, &dirty, &err));
  constexpr size_t kDirtyCount = 300;
  for (size_t i = 0; i < kDirtyCount; ++i) base[(i * 2) * kPage] = static_cast<uint8_t>(i & 0xFF);
  CHECK(nvn::os_host::query_write_watch(base, total_bytes, true, &dirty, &err));
  CHECK(dirty.size() == kDirtyCount);
  bool order_ok = (dirty.size() == kDirtyCount);
  for (size_t i = 0; i < dirty.size() && order_ok; ++i) {
    if (dirty[i] != base + (i * 2) * kPage) order_ok = false;
  }
  CHECK(order_ok);
  CHECK(nvn::os_host::query_write_watch(base, total_bytes, true, &dirty, &err));
  CHECK(dirty.empty());

  // fork() safety (ShaderHarness spawn): parent write-watch stays intact after child exits.
  const pid_t cpid = ::fork();
  if (cpid == 0) ::_exit(0);
  CHECK(cpid > 0);
  int cstatus = -1;
  CHECK(::waitpid(cpid, &cstatus, 0) == cpid && WIFEXITED(cstatus) && WEXITSTATUS(cstatus) == 0);
  base[7 * kPage] = 0x77;
  CHECK(nvn::os_host::query_write_watch(base, 16 * kPage, true, &dirty, &err));
  CHECK(dirty.size() == 1 && dirty[0] == base + 7 * kPage);

  // Unregistered anonymous VMA is cleanly rejected with EPERM.
  void* unreg = ::mmap(nullptr, 2 * kPage, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(unreg != MAP_FAILED);
  if (unreg != MAP_FAILED) {
    err = 0;
    CHECK(!nvn::os_host::query_write_watch(unreg, 2 * kPage, true, &dirty, &err));
    CHECK(dirty.empty() && err == EPERM);
    ::munmap(unreg, 2 * kPage);
  }

  ::munmap(base, total_bytes);
  ::close(ufd);
}

}  // namespace

int main() {
  test_aligned_alloc_free();
  test_ids_and_priorities();
  test_monotonic_and_rdtsc();
  test_thread_cpu_time_ns();
  test_ascii_ieq();
  test_yield_and_readable();
  test_sha256_vectors();
  test_cache_dir_xdg();
  test_filesystem_and_harness();
  test_writeback_watch();
  test_pacing_helpers();
  test_vulkan_surface_and_upscale_stubs();
  test_shader_harness_posix();
  test_shader_harness_server_posix();
  test_linux_write_watch_pagemap_scan();
  std::printf("nvn_os_host_linux_test: %d checks, %d failed\n", g_checks, g_fails);
  return g_fails == 0 ? 0 : 1;
}
