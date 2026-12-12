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

`tests/ci/known_failures.txt` lists the tests allowed to fail, each with its reason. `scripts/ci_ctest.py` fails the job on any other failure, on a listed test that no longer exists, on a test that did not run, and when fewer than 60 tests ran. A listed test that passes is reported so the line can be removed. A name marked `[ci-only]` (`hle_core_linux`) is exempt from that report, because it fails only on a runner and passes on a real build. Known failures are printed in the log every run.

| Test | Why it fails | Since |
| --- | --- | --- |
| `audio_core_linux` | the muted-tap check at `tests/audio/audio_core_linux_test.cpp:300` | baseline (`release/v1.4.0`); not investigated |
| `launcher_config_linux` | `data_dir` check at line 148; depends on the user's data folder | baseline |
| `source_classification` | `runtime/audio/audio_null.cpp` (`_WIN32`) and `runtime/hle/input_core.cpp` (`#pragma comment`) are classed shared but use Windows-only constructs | baseline |
| `hle_core_linux` | CI only: needs the real `generated/unimplemented.cpp` (more than 50 stubs) | CI placeholder |

## Compiler version: why CI uses clang 20

`tls_host_fibers_plain` and `tls_host_fibers_ssp` (`tests/platform/tls_host_fibers_test.cpp`) run a guest fiber that hops between three host threads and check what it sees after each hop. Results on the unmodified test:

| Compiler | Result | Failing check |
| --- | --- | --- |
| clang 14 (Ubuntu 22.04, the release build image) | fails, 3 of 3 runs | line 198: `g_cached_differs > 0` (0 stale reads) |
| clang 18 (Ubuntu 24.04 default) | fails, 3 of 3 runs | line 200: `g_tlscpu_stale_ok == hops - 1` (199 of 599) |
| clang 20 (Ubuntu 24.04 `clang-20`) | passes | |
| clang 21 (Fedora 43, the development container) | passes | |

Root cause, found by reading the generated code and confirmed by changing one thing at a time in a scratch copy of the test (the repository test is unchanged):

- **clang 18, line 200.** In `fiber_main` the compiler computes the address of `loader::g_tls_cpu` once at function entry (`mov %fs:0x0,%r12; add <gottpoff>,%r12`) and reuses it for every later read, across the `rt_dispatch` call that moves the fiber to another host thread. After a hop the read goes to the previous thread's variable. That is legal for the compiler (a function does not change threads in C++), and clang 20 happens to emit `%fs:`-relative reads each time instead. Making the read opaque (`noinline` accessor) makes clang 18 pass; changing the other check does not.
- **clang 14, line 198.** The test deliberately keeps an address from the `noinline` function `tl_addr()` and later reads through it, to show that a cached thread-local address goes stale. clang 14 sees that `tl_addr()` always returns `&t_val` and recomputes `%fs:t_val` after the hop (return-value propagation), so the read is fresh and the "hazard" it wanted to show never occurs. All the checks about behavior (`g_tls_cpu`, host and guest state after every resume, 0 mismatches) pass. Making the returned pointer opaque (an empty `asm` on it) makes clang 14 pass; changing the other check does not.

So both are **test sensitivity to compiler optimization, not a product bug**: in each case the test's own function is the one that holds or loses the cached address. The production fiber switch does not depend on it. `do_switch` (`runtime/os/os_thread.cpp`), the only caller of `snap_ctx_switch`, contains no thread-local access in its object code with clang 14, 18 or 20 (the whole file has none): it reads the current thread only through the `noinline` `self_fresh()`, before and after the switch. In `loader::call_guest` the one thread-local use is a single direct `%fs:` store of `g_tls_cpu` with all three compilers. That is a check of the fiber-switch path, not an audit of every thread-local in the tree.

What this means for builds:

- CI pins clang 20 because it is the oldest compiler tried here that passes the suite unmodified.
- The release compiler (clang 14) does **not** pass the unmodified `tls_host_fibers_*` tests, on a check that is about the test, not the product. It has not been changed; a different release compiler has implications for the glibc baseline and for what was manually validated, and needs a decision.
- A test change that makes both clang 14 and clang 18 pass (an opaque `g_tls_cpu` read and an opaque `tl_addr()` result) was tried in a scratch copy and is proposed, not applied.
- Three other tests fail on clang 14 only because it lacks `__builtin_elementwise_*`, which `runtime/simd_fp.h` uses: `aot_build_linux` and `preflight_linux` (checked directly) and `prepare_inputs_linux` (same run, cause not checked). They compile lifted C. The AOT libraries of the builds made so far came from the development container's clang 21; only the final link ran on Ubuntu 22.04.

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
