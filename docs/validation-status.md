# What has been checked, and how

Linux x86_64 only. This page keeps five kinds of evidence apart, because they are not worth the same. It describes the state of `release/v1.4.0` at merge commit `0078076` (including merged [PR #3](https://github.com/didslima/new-poke-snap-switch-recomp-linux/pull/3) upstream v1.5.0 integration `b997441`, [PR #12](https://github.com/didslima/new-poke-snap-switch-recomp-linux/pull/12) O1 Linux performance instrumentation `573971f` / `b9a6fc9`, and [PR #13](https://github.com/didslima/new-poke-snap-switch-recomp-linux/pull/13) O2 Linux Write Watch `0078076` / `16669b4`). No `v1.5.0-linux.1*` release has been published yet; the next planned release candidate is `v1.5.0-linux.1-rc.1`.

| Kind | Meaning |
| --- | --- |
| **Automated CI (GitHub Actions)** | `.github/workflows/ci.yml` running on Ubuntu 24.04 (`clang-20`, Ninja Release, `scripts/ci_ctest.py` judged against `tests/ci/known_failures.txt`) plus the `Scripts and packaging inputs` job. |
| **Unit and integration tests** | Local `ctest` targets run with synthetic inputs or live Linux kernel interfaces (`userfaultfd` / `PAGEMAP_SCAN` on Linux `>= 6.7`) without launching the game. |
| **Manual gameplay validation** | A person launched and played the real game binary/AppImage on Linux hardware with an isolated profile. |
| **Performance measurements** | Frame-time and PoolSync telemetry recorded during real gameplay (`SNAP_PERF` / `SNAP_PACE_LOG`) on one reference machine and configuration; results are hardware-, kernel-, driver-, scene-, and configuration-dependent. |
| **Write Watch correctness verification** | Runtime mirror comparison via `SNAP_POOLSYNC_VERIFY=2` during gameplay; strong empirical evidence with documented sampling limits, **not** an exhaustive proof of every possible memory-write scenario. |

## Automated CI and test evidence

- **Post-merge `release/v1.4.0` CI (run [`49332080560`](https://github.com/didslima/new-poke-snap-switch-recomp-linux/actions/runs/49332080560), commit `0078076`):** 2/2 jobs succeeded (`Linux build and tests (Ubuntu 24.04, clang)` and `Scripts and packaging inputs`); `ci_ctest.py` reported **67/71 CTest passed**, with only the four documented baseline failures (`audio_core_linux`, `hle_core_linux`, `launcher_config_linux`, `source_classification`). `perf_linux`, `write_watch_linux`, `nvn_os_host_linux`, `os_host`, `session_lifecycle_linux`, `os_neutral_interfaces`, and `source_selection` all passed.
- **PR CI runs:** [PR #12](https://github.com/didslima/new-poke-snap-switch-recomp-linux/pull/12) (O1, run [`49242345834`](https://github.com/didslima/new-poke-snap-switch-recomp-linux/actions/runs/49242345834), `b9a6fc9`) passed 2/2 jobs (66/70 CTest + 4 known baseline failures); [PR #13](https://github.com/didslima/new-poke-snap-switch-recomp-linux/pull/13) (O2, run [`49329870079`](https://github.com/didslima/new-poke-snap-switch-recomp-linux/actions/runs/49329870079), `16669b4`) passed 2/2 jobs (67/71 CTest + 4 known baseline failures).
- **Local combined O1 + O2 targeted Linux tests (Bazzite Linux `7.3.6-ogc4.1.fc45.x86_64`, clang 21.1.8, Ninja Release):** **14/14 passed** (`perf_linux`, `nvn_os_host_linux` — 213 checks / 0 failed including live `PAGEMAP_SCAN`, `nvn_renderer_linux`, `window_opts_linux`, `ui_overlay_linux`, `os_host`, `os_host_repeat`, `os_state_off`, `os_scheduler`, `os_scheduler_vamm_fault`, `os_scheduler_sync_full`, `write_watch_linux` — 34 checks / 0 failed including live `WP_ASYNC` + `PAGEMAP_SCAN`, `os_neutral_interfaces`, `source_selection`).

## Manual gameplay validation, performance measurements, and Write Watch verification

Reference hardware and configuration for the O1/O2 gameplay sessions: **Bazzite Linux `7.3.6-ogc4.1.fc45.x86_64`**, AMD Ryzen 7 7800X3D, NVIDIA RTX 5070 Ti 16 GB, **4800×1350 (32:9)**, **120 FPS** target, **ray tracing disabled** (isolated test profile, never primary save). Actual performance gains depend on hardware, kernel, driver, scene, and graphics configuration.

- **Manual gameplay validation & performance measurements (O1 baseline `diag1-o1` vs. O2 clean run `diag3-o2-clean`):**
  - PoolSync p50: `2.987 ms` → `0.339 ms` (active gameplay frames, `draws >= 100`)
  - PoolSync bytes copied p50: `63.428 MB/frame` → `0.157 MB/frame`
  - PoolSync p99: `4.938 ms` → approximately `0.646 ms`
  - 27,407-frame clean gameplay ride window: `99.57%` of frames at or below `8.5 ms`, with `0` frames at or above `50 ms` during that measured ride window; 32:9 ultrawide transitions and post-ride evaluation behaved normally.
- **Write Watch correctness verification (`diag2-o2-verify`, `SNAP_POOLSYNC_VERIFY=2`):**
  - `622,592` verified ranges (`14,624,743,878` bytes), **`0` mismatches**.
  - **Sampling limitation:** `SNAP_POOLSYNC_VERIFY=2` checks ranges larger than `SNAP_POOLSYNC_SMALL` (default 4 KiB) up to 64 KiB on every second eligible sync call (skipping small direct-copy ranges, whole-pool ranges `> 64 KiB`, and every alternating range). It is strong empirical evidence against missed dirty pages on the tested course, not an exhaustive proof of every possible memory-write scenario.

## By area

| Area | Automated CI / tests | Manual (gameplay) | Not covered / limits |
| --- | --- | --- | --- |
| Runtime, HLE, audio, input, launcher command line | yes (`ci.yml` on GitHub Actions, 67/71 passed + 4 known baseline failures) | prior `d35502e` AppImage + O1/O2 diagnostic gameplay binaries played | no GPU, shader, or gameplay checks in CI |
| O1 Linux performance instrumentation (`SNAP_PERF`, `CLOCK_THREAD_CPUTIME_ID`, overlay, focus/pause logs) | yes (`perf_linux`, `nvn_os_host_linux`, `nvn_renderer_linux`, `window_opts_linux`, `ui_overlay_linux` in CI and local) | validated during O1/O2 gameplay sessions (`diag1-o1`–`diag3-o2-clean`) | overlay visuals checked manually, not via GPU screenshot tests |
| O2 Linux Write Watch (`UFFD_FEATURE_WP_ASYNC` + `PAGEMAP_SCAN`) | yes (`write_watch_linux`, `nvn_os_host_linux`, `os_host*` in CI and local; live kernel path exercised on Linux `7.3.6`) | validated in `diag2-o2-verify` (`SNAP_POOLSYNC_VERIFY=2`, 0 mismatches) and `diag3-o2-clean` | requires Linux `>= 6.7` + 4 KiB pages for active tracking; older/restricted kernels fall back to full copies; verification mode is sampled |
| Mouse look | `hid_linux` tests in CI | **validated by hand** on the `d35502e` AppImage | final RC AppImage not replayed yet |
| `prepare-inputs` | yes (synthetic inputs, 10 tests; SHA-256 vectors) in CI | not played | real game dump only checked by a scratch simulation of the launcher |
| RecompLauncher manifest and `AppRun` | yes (manifest checked against the pinned upstream schema in CI) | **not run under the real RecompLauncher** | needs a human with the real launcher |
| Updater (check, verify, apply, rollback) | yes: unit checks and `updater_e2e` with real `curl` and OpenSSL-signed releases in CI | not run against a real GitHub release | no signed release published yet; `runtime/updater/release_keys.h` key slots are **empty** |
| Release signing and verification | yes: RFC 8032 vectors, OpenSSL interoperability, tamper and wrong-tag cases in CI | not run with a production key | production key not generated; GitHub Environments `release-signing` / `release-publish-stable` do not exist yet |
| `release.yml` | structure test (`release_workflow`) + `bash -n` in CI | not executed on GitHub | requires signing setup and rehearsal ([release-signing-setup.md](release-signing-setup.md)) before publishing |
| `ci.yml` | structure test (`ci_workflow`) + executed on GitHub Actions (`49242345834`, `49329870079`, `49332080560`) | n/a | Node.js 20 → 24 runner deprecation warnings on pinned actions remain non-blocking |
| AppImage build | version-name and source-commit guards in CI (`appimage_version`, `source_commit`) | prior local AppImages built | the `v1.5.0-linux.1-rc.1` Ubuntu 22.04 AppImage has not been built from the final release commit or smoke-tested yet |
| Rendering, shaders, saves in a real game | not in CI | partly (prior AppImage + O1/O2 diagnostic sessions) | each release needs the full manual pass in [release-process.md](release-process.md) |

## Known test failures

Four tests fail in CI by design and are listed with their reasons in `tests/ci/known_failures.txt` and [ci.md](ci.md): `audio_core_linux`, `launcher_config_linux`, `source_classification` (all three fail at the baseline) and `hle_core_linux` (CI only; it needs the real generated stub table). `audio_sdl3_linux` was flaky because of a race in the test and is fixed. `tls_host_fibers_plain` and `_ssp` pass across clang 14, 18, 20, and 21 since commit `8461e63` ([ci.md](ci.md)). Note that `session_lifecycle_linux` passed on native GitHub Actions Ubuntu 24.04 runners (`49242345834`, `49329870079`, `49332080560`), though local distrobox container runs can observe a container signal-handling exit-code discrepancy unrelated to O1/O2.
