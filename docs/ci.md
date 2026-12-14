# Continuous integration

Linux x86_64 only. This project does not target Windows and nothing here builds or tests Windows code.

`.github/workflows/ci.yml` runs on pull requests, on pushes to `main`, `release/**` and `integration/**`, and by hand. It has read-only access and no secrets. Two jobs:

**linux** (Ubuntu 24.04, clang 20): installs the packages, builds SDL3 and the Vulkan headers from sources pinned by commit (`scripts/ci-build-deps.sh`, cached), makes the generated files a fresh checkout lacks, fetches the pinned RecompLauncher schema (hash-checked), configures, builds, and runs the whole ctest suite through `scripts/ci_ctest.py`.

**scripts**: shell syntax, Python compile, and `SNAP_VERIFY_PIN_ONLY=1 scripts/build-shader-harness.sh`, which fetches the pinned Ryubing/Ryujinx translator commit and checks the git object ids the ShaderHarness build relies on. It needs the network and the third-party host `git.ryujinx.app`; if that host is down the job fails visibly, it is not skipped.

## What CI cannot do

The game's generated code and the AOT libraries come from a game dump and are not in the repository, so CI cannot run the game or build the AppImage. `scripts/ci-prepare-generated.sh` gives a fresh checkout the two generated files CMake lists: `generated/boot/nvn_bridge.cpp` (made from the repository by `host/gen_nvn_bridge.py`) and a `generated/unimplemented.cpp` with an **empty** stub table (the real one lists every `nn::` import of the game binary). Without the AOT libraries `snap_boot_linux` builds as the checker/launcher part only. So CI covers the runtime libraries, HLE, audio, input, the launcher command line, `prepare-inputs`, the RecompLauncher manifest, the updater and the release tooling, with synthetic inputs; it does not cover rendering, shaders or gameplay. Those are checked by hand on the AppImage ([release-process.md](release-process.md)).

## Required dependencies are failures, not skips

The test step sets `REQUIRE_RECOMPLAUNCHER_SCHEMA=1` (the pinned schema must be present and the manifest must validate against it), `SNAP_REQUIRE_OPENSSL=1` (the OpenSSL-signed-release interop tests must run) and `REQUIRE_PYYAML=1` (the workflow structure tests must run). Without those variables the same tests skip when the tool is missing, which is what you get on a machine without it.

## Known failures

`tests/ci/known_failures.txt` lists the tests allowed to fail, each with its reason. `scripts/ci_ctest.py` fails the job on any other failure, on a listed test that no longer exists, on a test that did not run, and when fewer than 60 tests ran. A listed test that passes is reported so the line can be removed. A name marked `[ci-only]` is exempt from that report when a test fails only on a runner and passes on a real build. Known failures are printed in the log every run.

**Current known failures: none (0).** On GitHub Actions (`Ubuntu 24.04`, `clang-20`), the full suite runs **71/71 passing with 0 failures**. The four historical baseline failures were resolved and removed from `tests/ci/known_failures.txt`:

| Former known failure | Resolution |
| --- | --- |
| `audio_core_linux` | PR #6: test updated for the 30 ms `kGainSlewMs` ramp, deterministic counter-based underrun check, and bounds-safe capture analysis |
| `hle_core_linux` | PR #7: `snap_hle_core_linux_test` now links an in-repo 60-entry stub table (`tests/platform/hle_core_stub_table.cpp`) instead of the CI placeholder |
| `launcher_config_linux` | PR #8: clears inherited `XDG_DATA_HOME` before checking the `$HOME/.local/share/SnapRecomp` fallback and explicitly tests exported `XDG_DATA_HOME` |
| `source_classification` | PR #9: added narrow, pinned per-token reviewed-switch entries for `runtime/audio/audio_null.cpp` (`_WIN32`) and `runtime/hle/input_core.cpp` (`pragma comment`) |

## The fiber tests and the compiler version

`tls_host_fibers_plain` and `tls_host_fibers_ssp` (`tests/platform/tls_host_fibers_test.cpp`) run a guest fiber that hops between three host threads and check what it sees after each hop.

### What was wrong (historical: before commit `8461e63`)

Before that commit the tests failed deterministically on two of the four compilers tried:

| Compiler | Result before `8461e63` | Failing check |
| --- | --- | --- |
| clang 14 (Ubuntu 22.04, the release build image) | failed, 3 of 3 runs | line 198: `g_cached_differs > 0` (0 stale reads) |
| clang 18 (Ubuntu 24.04 default) | failed, 3 of 3 runs | line 200: `g_tlscpu_stale_ok == hops - 1` (199 of 599) |
| clang 20 (Ubuntu 24.04 `clang-20`) | passed | |
| clang 21 (Fedora 43, the development container) | passed | |

The cause was found by reading the generated code and confirmed by changing one thing at a time in a scratch copy of the test:

- **clang 18, line 200.** In `fiber_main` the compiler computed the address of `loader::g_tls_cpu` once at function entry (`mov %fs:0x0,%r12; add <gottpoff>,%r12`) and reused it for every later read, across the `rt_dispatch` call that moves the fiber to another host thread, so after a hop the read went to the previous thread's variable. That is legal for the compiler (a function does not change threads in C++); clang 20 happens to emit `%fs:`-relative reads each time instead.
- **clang 14, line 198.** The test keeps an address from the `noinline` function `tl_addr()` and later reads through it, to show that a cached thread-local address goes stale. clang 14 saw that `tl_addr()` always returns `&t_val` and recomputed `%fs:t_val` after the hop (return-value propagation), so the read was fresh and the hazard the test wanted to show never occurred. All the checks about behavior (`g_tls_cpu`, host and guest state after every resume, 0 mismatches) passed.

Both were **test sensitivity to compiler optimization, not a product bug**: in each case the test's own function held or lost the cached address. The production fiber switch does not depend on it: `do_switch` (`runtime/os/os_thread.cpp`), the only caller of `snap_ctx_switch`, contains no thread-local access in its object code with clang 14, 18 or 20 (the whole file has none); it reads the current thread only through the `noinline` `self_fresh()`, before and after the switch. In `loader::call_guest` the one thread-local use is a single direct `%fs:` store of `g_tls_cpu` with all three. That is a check of the fiber-switch path, not an audit of every thread-local in the tree.

### The fix (commit `8461e63`, test file only)

`g_tls_cpu` is read through a `noinline` function (`tls_cpu_now`) and the pointer `tl_addr()` returns passes through an empty `asm`. The checks and their expectations are unchanged; no production code, compiler setting, CI exclusion or known-failure entry changed.

### Validation of the fix (local containers; not GitHub Actions)

Compilers: clang 14.0.0 (Ubuntu 22.04 container), 18.1.3 and 20.1.2 (Ubuntu 24.04 container), 21.1.8 (Fedora 43 container). Each was built in a scratch clone of the branch at `022ee3a` with the hardened test file, Release, Ninja.

- **Both tests alone:** 20 runs each, 0 failures, on all four compilers.
- **Both together:** ten rounds of `ctest -R '^tls_host_fibers_(plain|ssp)$' -j2`, 0 rounds with a failure, on all four. Ten rounds with both binaries as concurrent processes also ran, but their exit codes were not counted, so they add little.
- **The stale-address demonstration fires on all four:** the test prints `599 cached-address reads went stale` out of 600 hops (clang 14 printed 0 before the fix).
- **Mutation testing** (scratch clone only; the repository's product files were not touched and the clone was restored afterwards). Five deliberate thread-local bugs, each run against both tests on all four compilers; every one was detected (20 of 20 compiler/mutation pairs, both tests each time):

  | Mutation | Detected as |
  | --- | --- |
  | the context switch carries the host `%fs` base to the new thread | mismatch recorded, then a hang (120 s timeout used) |
  | the guest TLS pointer is not carried to the fiber's Cpu | mismatch recorded, then a segfault |
  | the thread record from before the switch is reused after it | a hang only, with no assertion message (under `ctest` this is a timeout failure; the test's limit is 300 s) |
  | `g_tls_cpu` is a plain global instead of thread-local | `CHECK FAILED` |
  | `self_fresh()` caches its first answer | mismatch and `CHECK FAILED` |

- **Full suite (`ctest -j4`, in the same scratch clones).** This round did **not** use `scripts/ci_ctest.py`; the failures below were read from the raw `ctest` output.

  | Compiler | Failures | Which |
  | --- | --- | --- |
  | clang 14.0.0 | 7 of 67 | `audio_core_linux`, `launcher_config_linux`, `source_classification` (baseline), `hle_core_linux` (placeholder stub table in the scratch clone), and `aot_build_linux`, `preflight_linux`, `prepare_inputs_linux` (need `__builtin_elementwise_*`, which clang 14 lacks) |
  | clang 18.1.3 | 4 of 64 | the four above (baseline three plus `hle_core_linux`) |
  | clang 20.1.2 | 4 of 64 | the same four |
  | clang 21.1.8 | 4 of 67 | the same four |

  The full suite does **not** pass on clang 14: three tests that compile lifted C fail there. (`aot_build_linux` and `preflight_linux` were checked directly; for `prepare_inputs_linux` the cause was not checked separately.) The totals differ (64 and 67) because three sanitizer tests (`guest_tls_block_sanitized`, `guest_tls_block_tsan`, `guest_tls_sanitized`) are only registered when CMake finds a toolchain that can link the sanitizers (`SNAP_HAVE_ASAN_UBSAN` and its TSan counterpart): they ran, and passed, on clang 14 and clang 21, and were not registered in the Ubuntu 24.04 container, so clang 18 and clang 20 ran 64 tests. The CI recipe run in the Ubuntu 24.04 container had the same 64 tests, so it did not run those three; a GitHub runner may have the sanitizer runtimes and register them.

### What this means for builds

- **CI** still uses Ubuntu 24.04 and clang 20. That is the configuration the whole CI recipe was run with (all required dependencies, the judge script, 64 tests, only the known failures). The fiber tests no longer force that choice: they pass on clang 14 to 21 now. The comment in `.github/workflows/ci.yml` that says clang 18 fails `tls_host_fibers_*` is out of date and was left alone here; it should be corrected with the next change to that file.
- **The release compiler** is still clang 14 on Ubuntu 22.04 and was not changed. It now passes both fiber tests, but it cannot run the whole suite (the three tests above), so "the release toolchain passes the suite" is not claimed. Changing it has implications for the glibc baseline and for what was manually validated, and needs a decision.
- The AOT libraries of the builds made so far came from the development container's clang 21; only the final link ran on Ubuntu 22.04.

## The audio_sdl3_linux race (fixed)

`audio_sdl3_linux` failed about half the runs on a developer machine (21 of 40) and rarely elsewhere. The mixer releases the guest's buffer in the middle of a callback block and writes the capture tap at the end of the block; the test read the tap the moment it saw the release, so it sometimes read an empty tap or the first, still volume-ramping samples. The product behavior is fine (the release is not a promise that the block was finished). The test now polls the tap for up to 2 s. After the change: 0 failures in 200 runs alone and 0 in 240 runs four at a time.

## Running it yourself

```
scripts/ci-build-deps.sh ~/snap-deps                 # once; builds SDL3 and the Vulkan headers
scripts/ci-prepare-generated.sh                      # only in a checkout without generated/
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_PREFIX_PATH=~/snap-deps/sdl3 -DVulkan_INCLUDE_DIR=~/snap-deps/vulkan-headers/include \
  -DCMAKE_C_FLAGS="-isystem ~/snap-deps/vulkan-headers/include" -DCMAKE_CXX_FLAGS="-isystem ~/snap-deps/vulkan-headers/include"
cmake --build build
REQUIRE_PYYAML=1 SNAP_REQUIRE_OPENSSL=1 python3 scripts/ci_ctest.py build
```

`scripts/ci-prepare-generated.sh` refuses to run when `generated/` already has files, so it cannot overwrite a real game build.
