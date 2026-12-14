// SPDX-License-Identifier: MIT
// End-to-end Linux write-watch (O2) integration tests:
// Exercises osk::host::mem_* + os_memory + nvn::os_host::query_write_watch + nvn::SyncPoolRangeOnce / SyncDirtyPages
// without launching the game or requiring a Vulkan swapchain.
#include "nvn_internal.h"
#include "nvn_os_host.h"
#include "os/os_host.h"
#include "os/perf.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern "C" void rt_dispatch(void*) {
  std::fprintf(stderr, "unexpected rt_dispatch call in write_watch_linux_test\n");
  std::abort();
}

extern "C" int snap_os_write_watch_active();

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

constexpr size_t kPage = 4096;

void init_fake_pool(nvn::PoolImpl* p, void* storage, uint8_t* mirror, size_t size) {
  p->storage = storage;
  p->size = size;
  p->flags = 0;  // CPU-accessible
  p->mapped = mirror;
  // Non-null sentinel so PoolBacked(p) succeeds without allocating a real VkBuffer.
  __atomic_store_n(&p->buffer, reinterpret_cast<VkBuffer>(0x1), __ATOMIC_RELEASE);
  p->ww = 0;
  p->syncEpoch = 0;
  p->synced.clear();
  p->gpuRanges.clear();
  p->wbPool.store(false, std::memory_order_relaxed);
}

void test_sync_dirty_pages_end_to_end() {
  if (!osk::host::write_watch_supported()) {
    std::printf("write_watch_linux_test: kernel lacks WP_ASYNC/PAGEMAP_SCAN; skipping live write-watch tests\n");
    return;
  }
  CHECK(snap_os_write_watch_active() == 1);
  CHECK(nvn::os_host::write_watch_supported());

  constexpr size_t kPoolSize = 16 * kPage;  // 64 KiB (> SNAP_POOLSYNC_SMALL=4096)
  osk::host::MemErr err{};
  uint8_t* storage = static_cast<uint8_t*>(osk::host::mem_reserve(kPoolSize, 64 << 10, true, &err));
  CHECK(storage != nullptr);
  if (!storage) return;
  CHECK(osk::host::mem_commit(storage, kPoolSize, &err));
  std::memset(storage, 0x11, kPoolSize);

  std::vector<uint8_t> mirror(kPoolSize, 0x00);
  nvn::PoolImpl pool;
  init_fake_pool(&pool, storage, mirror.data(), kPoolSize);

  // 1. First sync resets WP and copies full pool once.
  nvn::g_replayEpoch++;
  nvn::SyncPoolRangeOnce(&pool, 0, kPoolSize);
  CHECK(pool.ww == 1);
  CHECK(std::memcmp(mirror.data(), storage, kPoolSize) == 0);

  // 2. Clean resync in a new epoch must copy 0 bytes (sentinel planted in mirror stays intact).
  mirror[4 * kPage + 12] = 0xFE;
  nvn::g_replayEpoch++;
  nvn::SyncPoolRangeOnce(&pool, 0, kPoolSize);
  CHECK(mirror[4 * kPage + 12] == 0xFE);  // page 4 was clean -> NOT recopied

  // 3. Single-byte write to page 5 copies ONLY page 5 (updates mirror[5], leaves clean sentinel on page 4 untouched).
  storage[5 * kPage + 4095] = 0xEE;
  nvn::g_replayEpoch++;
  nvn::SyncPoolRangeOnce(&pool, 0, kPoolSize);
  CHECK(mirror[5 * kPage + 4095] == 0xEE);
  CHECK(mirror[4 * kPage + 12] == 0xFE);
  mirror[4 * kPage + 12] = storage[4 * kPage + 12];
  CHECK(std::memcmp(mirror.data(), storage, kPoolSize) == 0);

  // 4. GPU-owned range exclusion inside a dirty page: CopySkippingGpu must preserve GPU bytes in mirror.
  mirror[7 * kPage + 64] = 0xAA;
  mirror[7 * kPage + 127] = 0xBB;
  nvn::MarkGpuWritten(&pool, 7 * kPage + 64, 64);
  storage[7 * kPage + 0] = 0x71;
  storage[7 * kPage + 64] = 0x00;   // stale CPU bytes inside gpuRange
  storage[7 * kPage + 200] = 0x72;
  nvn::g_replayEpoch++;
  nvn::SyncPoolRangeOnce(&pool, 0, kPoolSize);
  CHECK(mirror[7 * kPage + 0] == 0x71);
  CHECK(mirror[7 * kPage + 64] == 0xAA);
  CHECK(mirror[7 * kPage + 127] == 0xBB);
  CHECK(mirror[7 * kPage + 200] == 0x72);
  pool.gpuRanges.clear();
  std::memcpy(mirror.data() + 7 * kPage + 64, storage + 7 * kPage + 64, 64);

  // 5. mem_decommit() -> mem_commit() preserves write-watch, zero-fills storage, and sync propagates zeroes to mirror.
  osk::host::mem_decommit(storage + 2 * kPage, 4 * kPage);
  CHECK(osk::host::mem_commit(storage + 2 * kPage, 4 * kPage, &err));
  bool all_zero = true;
  for (size_t i = 0; i < 4 * kPage; ++i) {
    if (storage[2 * kPage + i] != 0) all_zero = false;
  }
  CHECK(all_zero);
  nvn::g_replayEpoch++;
  nvn::SyncPoolRangeOnce(&pool, 0, kPoolSize);
  CHECK(pool.ww == 1);  // write-watch was NOT lost across decommit/recommit!
  CHECK(std::memcmp(mirror.data() + 2 * kPage, storage + 2 * kPage, 4 * kPage) == 0);
  CHECK(std::memcmp(mirror.data(), storage, kPoolSize) == 0);
  // Write again into the recommitted region and verify dirty tracking still catches ONLY that page.
  mirror[2 * kPage + 5] = 0xF1;  // sentinel on clean page 2
  storage[3 * kPage + 19] = 0x99;
  nvn::g_replayEpoch++;
  nvn::SyncPoolRangeOnce(&pool, 0, kPoolSize);
  CHECK(mirror[3 * kPage + 19] == 0x99);
  CHECK(mirror[2 * kPage + 5] == 0xF1);  // page 2 stayed clean -> untouched
  mirror[2 * kPage + 5] = storage[2 * kPage + 5];

  // 6. wbPool == true forces full-copy path (photo evaluation pools: overwrites sentinel even on clean page).
  mirror[0] = 0xF2;
  pool.wbPool.store(true, std::memory_order_relaxed);
  nvn::g_replayEpoch++;
  nvn::SyncPoolRangeOnce(&pool, 0, kPoolSize);
  CHECK(mirror[0] == storage[0]);
  pool.wbPool.store(false, std::memory_order_relaxed);

  // 7. Concurrent writer vs SyncPoolRangeOnce race stress test:
  //    Worker writes monotonically increasing uint64_t tags across pages while main thread continuously scans+resets+copies.
  //    After worker joins, one final SyncPoolRangeOnce MUST leave mirror 100% identical to storage (zero missed writes).
  {
    std::atomic<bool> stop{false};
    std::thread writer([&] {
      uint64_t seq = 1;
      while (!stop.load(std::memory_order_relaxed)) {
        const size_t pg = (seq * 7) % 16;
        const size_t off = (seq * 64) % (kPage - sizeof(uint64_t));
        std::memcpy(storage + pg * kPage + off, &seq, sizeof(seq));
        ++seq;
      }
    });
    for (int iter = 0; iter < 300; ++iter) {
      nvn::g_replayEpoch++;
      nvn::SyncPoolRangeOnce(&pool, 0, kPoolSize);
    }
    stop.store(true, std::memory_order_relaxed);
    writer.join();
    nvn::g_replayEpoch++;
    nvn::SyncPoolRangeOnce(&pool, 0, kPoolSize);
    CHECK(pool.ww == 1);
    CHECK(std::memcmp(mirror.data(), storage, kPoolSize) == 0);
  }

  // 8. Pool finalization + VA reuse at the exact same address.
  nvn::Host host{};
  pool.host = &host;
  host.RegisterPool(&pool);
  host.UnregisterPool(&pool);
  osk::host::mem_release(storage, kPoolSize);

  uint8_t* reused = static_cast<uint8_t*>(osk::host::mem_reserve_at(storage, kPoolSize, true));
  CHECK(reused == storage);
  if (reused) {
    CHECK(osk::host::mem_commit(reused, kPoolSize, &err));
    std::memset(reused, 0x3C, kPoolSize);
    std::vector<uint8_t> mirror2(kPoolSize, 0xFF);
    nvn::PoolImpl pool2;
    init_fake_pool(&pool2, reused, mirror2.data(), kPoolSize);
    nvn::g_replayEpoch++;
    nvn::SyncPoolRangeOnce(&pool2, 0, kPoolSize);
    CHECK(pool2.ww == 1);
    CHECK(std::memcmp(mirror2.data(), reused, kPoolSize) == 0);
    reused[9 * kPage + 3] = 0xD4;
    nvn::g_replayEpoch++;
    nvn::SyncPoolRangeOnce(&pool2, 0, kPoolSize);
    CHECK(mirror2[9 * kPage + 3] == 0xD4);
    osk::host::mem_release(reused, kPoolSize);
  }

  // 9. Unregistered storage (e.g. ownPool via aligned_alloc) automatically falls back (ww == -1) and still copies accurately.
  void* raw_mem = nvn::os_host::aligned_alloc(kPage, kPoolSize);
  CHECK(raw_mem != nullptr);
  if (raw_mem) {
    std::memset(raw_mem, 0x6A, kPoolSize);
    std::vector<uint8_t> mirror3(kPoolSize, 0x00);
    nvn::PoolImpl pool3;
    init_fake_pool(&pool3, raw_mem, mirror3.data(), kPoolSize);
    nvn::g_replayEpoch++;
    nvn::SyncPoolRangeOnce(&pool3, 0, kPoolSize);
    CHECK(pool3.ww == -1);
    CHECK(std::memcmp(mirror3.data(), raw_mem, kPoolSize) == 0);
    nvn::os_host::aligned_free(raw_mem);
  }
}

int run_fallback_child() {
  if (snap_os_write_watch_active() != 0) return 10;
  if (nvn::os_host::write_watch_supported()) return 11;

  constexpr size_t kPoolSize = 8 * kPage;
  osk::host::MemErr err{};
  uint8_t* storage = static_cast<uint8_t*>(osk::host::mem_reserve(kPoolSize, 64 << 10, false, &err));
  if (!storage || !osk::host::mem_commit(storage, kPoolSize, &err)) return 12;
  std::memset(storage, 0x7E, kPoolSize);
  std::vector<uint8_t> mirror(kPoolSize, 0x00);
  nvn::PoolImpl pool;
  init_fake_pool(&pool, storage, mirror.data(), kPoolSize);

  nvn::g_replayEpoch++;
  nvn::SyncPoolRangeOnce(&pool, 0, kPoolSize);
  const bool ok = (pool.ww <= 0) && (std::memcmp(mirror.data(), storage, kPoolSize) == 0);
  osk::host::mem_release(storage, kPoolSize);
  return ok ? 0 : 13;
}

int spawn_fallback_check(const char* self_exe, const char* env_key, const char* env_val) {
  const pid_t pid = ::fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    ::unsetenv("SNAP_SYNC_FULL");
    ::unsetenv("SNAP_WRITE_WATCH");
    ::setenv(env_key, env_val, 1);
    ::execl(self_exe, self_exe, "--fallback-child", static_cast<char*>(nullptr));
    ::_exit(127);
  }
  int status = 0;
  if (::waitpid(pid, &status, 0) != pid) return -2;
  return WIFEXITED(status) ? WEXITSTATUS(status) : -3;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 2 && std::strcmp(argv[1], "--fallback-child") == 0) {
    return run_fallback_child();
  }
  test_sync_dirty_pages_end_to_end();
  CHECK(spawn_fallback_check(argv[0], "SNAP_SYNC_FULL", "1") == 0);
  CHECK(spawn_fallback_check(argv[0], "SNAP_WRITE_WATCH", "0") == 0);
  std::printf("write_watch_linux_test: %d checks, %d failed\n", g_checks, g_fails);
  return g_fails == 0 ? 0 : 1;
}
