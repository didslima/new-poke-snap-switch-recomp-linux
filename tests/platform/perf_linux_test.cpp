// SPDX-License-Identifier: MIT
// Unit tests for SNAP_PERF profiler (runtime/os/perf.cpp):
// - Verifies frame_mark() does not deadlock on the first or subsequent frames.
// - Verifies concurrent event() + frame_mark() + sampler() thread safety in both async ring and sync modes.
// - Verifies frames, events, threads, and waits CSV files are populated without corruption.
#include "os.h"
#include "perf.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern "C" void os_get_stats(OsStats* out) {
  if (out) std::memset(out, 0, sizeof(*out));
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

std::vector<std::string> read_lines(const std::filesystem::path& p) {
  std::vector<std::string> lines;
  std::ifstream in(p);
  std::string line;
  while (std::getline(in, line)) lines.push_back(line);
  return lines;
}

int run_worker(const char* mode) {
  // Hard deadline inside child so any regression to a deadlock terminates promptly.
  ::alarm(15);
  if (!snap_perf::on) {
    std::fprintf(stderr, "perf_linux_test worker (%s): snap_perf::on is false\n", mode);
    return 2;
  }

  // First frame must complete immediately without deadlocking on g_ev_mu.
  snap_perf::frame_mark(1, 3.25, 3.50, 4);

  constexpr int kThreads = 4;
  constexpr int kEventsPerThread = 200;
  std::atomic<bool> start{false};
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([t, &start] {
      while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
      for (int i = 0; i < kEventsPerThread; ++i) {
        char det[64];
        std::snprintf(det, sizeof(det), "t%d_i%d", t, i);
        snap_perf::event("worker_ev", 1.25, det);
        if ((i & 15) == 0) std::this_thread::yield();
      }
    });
  }

  start.store(true, std::memory_order_release);
  for (uint64_t f = 2; f <= 120; ++f) {
    snap_perf::frame_mark(f, 3.0 + static_cast<double>(f % 5) * 0.1, 3.8, 3);
    if (f % 30 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  for (auto& th : workers) th.join();

  // One final flush frame (multiple of 120) after all worker threads finish so all remaining ring events drain.
  snap_perf::frame_mark(240, 3.1, 3.4, 2);

  // Let the detached sampler thread complete at least one 1 s tick (exercises concurrent g_ev_mu + threads/events flush).
  std::this_thread::sleep_for(std::chrono::milliseconds(1150));
  snap_perf::frame_mark(360, 3.2, 3.5, 2);
  return 0;
}

int spawn_and_wait(const char* self_exe, const char* flag, const std::string& prefix, bool sync_mode) {
  const pid_t pid = ::fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    ::setenv("SNAP_PERF", prefix.c_str(), 1);
    if (sync_mode) ::setenv("SNAP_PERF_EVENT_SYNC", "1", 1);
    else ::unsetenv("SNAP_PERF_EVENT_SYNC");
    ::execl(self_exe, self_exe, flag, static_cast<char*>(nullptr));
    ::_exit(127);
  }
  int status = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  for (;;) {
    const pid_t r = ::waitpid(pid, &status, WNOHANG);
    if (r == pid) {
      if (WIFEXITED(status)) return WEXITSTATUS(status);
      return -2;
    }
    if (r < 0) return -3;
    if (std::chrono::steady_clock::now() >= deadline) {
      ::kill(pid, SIGKILL);
      ::waitpid(pid, &status, 0);
      return -4;  // timed out (deadlock)
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

void verify_outputs(const std::filesystem::path& prefix, bool sync_mode) {
  const auto frames = read_lines(prefix.string() + "_frames.csv");
  const auto events = read_lines(prefix.string() + "_events.csv");
  const auto threads = read_lines(prefix.string() + "_threads.csv");
  const auto waits = read_lines(prefix.string() + "_waits.csv");

  CHECK(!frames.empty() && frames[0].rfind("frame,t_s,dt_ms,tid,cpu_mcycles,gpu_busy_ms,", 0) == 0);
  CHECK(frames.size() == 123);  // header + frames 1..120 + 240 + 360
  if (frames.size() >= 2) CHECK(frames[1].rfind("1,", 0) == 0);
  if (frames.size() >= 123) CHECK(frames[122].rfind("360,", 0) == 0);

  CHECK(!events.empty() && events[0] == "t_s,kind,ms,detail");
  uint64_t worker_rows = 0;
  uint64_t dropped_rows = 0;
  for (size_t i = 1; i < events.size(); ++i) {
    const std::string& row = events[i];
    // Each row must have 3 commas: t_s,kind,ms,detail
    int commas = 0;
    for (char c : row) if (c == ',') ++commas;
    CHECK(commas == 3);
    if (row.find(",worker_ev,") != std::string::npos) {
      ++worker_rows;
    } else if (row.find(",events_dropped,") != std::string::npos) {
      const size_t last_comma = row.rfind(',');
      if (last_comma != std::string::npos) {
        dropped_rows += std::strtoull(row.c_str() + last_comma + 1, nullptr, 10);
      }
    }
  }
  CHECK(worker_rows > 0);
  if (sync_mode) {
    CHECK(worker_rows == 800);
    CHECK(dropped_rows == 0);
  } else {
    CHECK(worker_rows + dropped_rows == 800);
  }

  CHECK(!threads.empty() && threads[0] == "t_s,tid,name,cpu_ms,wall_ms");
  CHECK(!waits.empty() && waits[0].rfind("t_s,tid,name,", 0) == 0);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 2 && std::strcmp(argv[1], "--worker-async") == 0) return run_worker("async");
  if (argc >= 2 && std::strcmp(argv[1], "--worker-sync") == 0) return run_worker("sync");

  namespace fs = std::filesystem;
  const fs::path tmp = fs::temp_directory_path() / ("snap_perf_linux_test_" + std::to_string(::getpid()));
  std::error_code ec;
  fs::remove_all(tmp, ec);
  CHECK(fs::create_directories(tmp, ec));

  const fs::path async_prefix = tmp / "async";
  const int rc_async = spawn_and_wait(argv[0], "--worker-async", async_prefix.string(), false);
  CHECK(rc_async == 0);
  if (rc_async == 0) verify_outputs(async_prefix, false);

  const fs::path sync_prefix = tmp / "sync";
  const int rc_sync = spawn_and_wait(argv[0], "--worker-sync", sync_prefix.string(), true);
  CHECK(rc_sync == 0);
  if (rc_sync == 0) verify_outputs(sync_prefix, true);

  fs::remove_all(tmp, ec);
  std::printf("perf_linux_test: %d checks, %d failed\n", g_checks, g_fails);
  return g_fails == 0 ? 0 : 1;
}
