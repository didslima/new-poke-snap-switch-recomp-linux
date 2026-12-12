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

`tests/ci/known_failures.txt` lists the tests allowed to fail, each with its reason. `scripts/ci_ctest.py` fails the job on any other failure, on a listed test that no longer exists, on a test that did not run, and when fewer than 60 tests ran. A listed test that passes is reported so the line can be removed. Known failures are printed in the log every run.

| Test | Why it fails | Since |
| --- | --- | --- |
| `audio_core_linux` | the muted-tap check at `tests/audio/audio_core_linux_test.cpp:300` | baseline (`release/v1.4.0`); not investigated |
| `launcher_config_linux` | `data_dir` check at line 148; depends on the user's data folder | baseline |
| `source_classification` | `runtime/audio/audio_null.cpp` (`_WIN32`) and `runtime/hle/input_core.cpp` (`#pragma comment`) are classed shared but use Windows-only constructs | baseline |
| `hle_core_linux` | CI only: needs the real `generated/unimplemented.cpp` (more than 50 stubs) | CI placeholder |

## Compiler version matters (clang 18 fails tls_host_fibers_*)

`tls_host_fibers_plain` and `_ssp` check that a fiber hopping between host threads sees the right thread-local state. They pass with clang 20 (Ubuntu 24.04 package `clang-20`) and with Fedora's clang 21, and **fail deterministically with clang 18**, the Ubuntu 24.04 default (the "right after a resume g_tls_cpu still names the resumer's Cpu" count is 199 of 599). CI therefore pins clang-20. The cause was not investigated; it looks like a compiler that reuses a thread-local address across the fiber switch. Release AppImages should be built with a compiler that passes these tests (see [release-process.md](release-process.md)). Ubuntu 22.04 (clang 14) cannot build the test suite at all (no `__builtin_elementwise_*`).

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
