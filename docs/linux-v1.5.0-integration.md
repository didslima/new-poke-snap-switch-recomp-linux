# Upstream v1.5.0 on Linux (changelog)

The upstream Snap Recomp v1.5.0 Linux port (originally developed on `integration/upstream-v1.5.0`) is **merged** into `release/v1.4.0` ([PR #3](https://github.com/didslima/new-poke-snap-switch-recomp-linux/pull/3), merge `b997441`), followed by Linux performance instrumentation ([PR #12](https://github.com/didslima/new-poke-snap-switch-recomp-linux/pull/12), merge `573971f`, commit `b9a6fc9`) and Linux dirty-page Write Watch ([PR #13](https://github.com/didslima/new-poke-snap-switch-recomp-linux/pull/13), merge `0078076`, commit `16669b4`). It is a manual port, not a merge:
every Linux feature (Vulkan/SDL3, AppImage, graphical launcher, glibc 2.35 baseline, XDG paths) is unchanged. Excluded on purpose: level editor and tooling, `snapctl`, the dev bridge,
NTFS compression of HD packs, and the Windows-only frame-generation fixes (upstream code this Linux-only fork does not carry). What each item below does on Linux, and what it does not, is in the linked page.

## Merged integration milestones on `release/v1.4.0` (completed)

| PR | Status | Merge / Commit SHA | Summary |
| --- | --- | --- | --- |
| [PR #3](https://github.com/didslima/new-poke-snap-switch-recomp-linux/pull/3) | **Merged** | `b997441` | Upstream v1.5.0 Linux port, RecompLauncher manifest, updater, CI and release workflow |
| [PR #12](https://github.com/didslima/new-poke-snap-switch-recomp-linux/pull/12) (O1) | **Merged** | `573971f` (`b9a6fc9`) | Fix `SNAP_PERF` deadlock, add Linux `CLOCK_THREAD_CPUTIME_ID` CPU timing, honest overlay formatting, focus/pause transition logs |
| [PR #13](https://github.com/didslima/new-poke-snap-switch-recomp-linux/pull/13) (O2) | **Merged** | `0078076` (`16669b4`) | Linux dirty-page Write Watch (`UFFD_FEATURE_WP_ASYNC` + `UFFD_FEATURE_WP_UNPOPULATED` + `PAGEMAP_SCAN`), watched `mem_decommit()`, automatic fallback |

## Added / changed

| Area | Change | Details |
| --- | --- | --- |
| Pipelines | A draw whose pipeline is still compiling is only skipped when it is blended and writes no depth; others wait. A held frame instead of a skipped draw. Retry once on a failed pipeline. `SNAP_PIPELINE_SKIP_ALL`, `SNAP_PIPELINE_HOLD`, `SNAP_PIPELINE_DELAY_MS` | `runtime/nvn/nvn_pipe_policy.h` |
| Shadows | Row help text updated; shadow ranges stay wider than upstream | [hd-shadows.md](hd-shadows.md) |
| Lighting / Look | Help text no longer claims photo scoring is untouched (it was not measured) | [hd-shadows.md](hd-shadows.md) |
| HD photos | An allocation failure while exporting a photo is caught instead of ending the game | `host/mods/photoexport.cpp` |
| HDR photos | `<photo>.hdr.png` (16-bit PQ / BT.2020) next to the exported PNG; `--hdr-photos`, Photos row | [hdr-photos.md](hdr-photos.md) |
| Save backups | The save is copied at every start on Linux (it was not before; 3 kept, a free-space check first, see "Disk use" in save-backups.md); import and restore take the same `flock` as the game, fsync, and refuse while the game runs | [save-backups.md](save-backups.md) |
| Profile backups | zip of the profile to a sync folder after the game closes: `--backup*`, `--backups list/now/config/verify/restore` | [sync-backups.md](sync-backups.md) |
| Mod packs | `--mods` order and conflict command (this build does not apply packs) | [mods.md](mods.md) |
| Crash recovery | A notice at the next start after an unclean exit, the damaged-save check, `--restore-backup`, `--crash-prompt` | [crash-resume.md](crash-resume.md) |
| Flags | `--vsync`, `--aniso`, `--hdr-photos`, `--shiny`, `--crash-prompt`, `--backup*`, `--backups`, `--mods`, `--restore-backup` | [command-line.md](command-line.md) |
| Vsync | The Vsync row says when the driver lacks the chosen present mode | |
| Options | Nothing retired; old and newer settings files load without loss | [option-audit-linux.md](option-audit-linux.md) |

## Release engineering added on this branch

| Area | What | Details |
| --- | --- | --- |
| Input preparation | `prepare-inputs`: copies and checks the five prebuilt inputs a launcher hands over | [command-line.md](command-line.md) |
| RecompLauncher | `recomplauncher.json` and `AppRun`; the AppImage runs under the launcher without changing the standalone AppImage | [recomplauncher.md](recomplauncher.md) |
| Updater | `update-status`, `update-check`, `update-apply`, `update-rollback`; Ed25519 signature, SHA-256, atomic replace, rollback. The embedded key slots are empty until the maintainer sets them | [updates.md](updates.md) |
| CI | `.github/workflows/ci.yml`, Linux only; running and green on GitHub Actions (post-merge run [`49332080560`](https://github.com/didslima/new-poke-snap-switch-recomp-linux/actions/runs/49332080560) on `0078076`) | [ci.md](ci.md) |
| Release workflow | `.github/workflows/release.yml`: collect, sign, publish; workflow file is on `main`, signing environments and keys not configured yet | [release-process.md](release-process.md), [release-signing-setup.md](release-signing-setup.md) |
| What was checked | Automated GitHub Actions CI, local unit/integration tests, manual gameplay and Write Watch verification | [validation-status.md](validation-status.md) |

## Fixed on the way

- `runtime/hle/zip_read.cpp` read one element past the end of a vector when the last zip directory entry had no extra field: an abort under libstdc++ assertions (hardened distro builds) that also hit the save importer.
- Builds on current toolchains (missing `<algorithm>` / `<cstdint>` includes with Fedora 43 / clang 21).
- `nvn_renderer_linux` and `window_sdl3_linux` wrote to the real `~/.local/share/SnapRecomp` and `~/.cache/SnapRecomp` on every `ctest` run; they use folders in the build tree now.

## Not ported, and why

| Upstream | Reason |
| --- | --- |
| Background shader translation pool (`--shader-workers`) | Changes the renderer's contract (a program exists after `ProgramSetShaders` returns) and cannot be validated without the game and the translator; see the integration report. |
| Resume past the title and menus after a crash | Needs the game's current UI scene from inline hooks that are no-ops here. |
| Launcher pages for backups, "Which pack wins", crash dialog | The Linux graphical launcher is a separate program; the same functions are command-line commands. |
| Pipeline libraries (`gfx_gpl`), smooth camera, distant scenery | Outside the approved scope; no consumer in this fork. |

## Tests

`ctest` in Linux CI and local containers: the v1.5.0 targets are `pipe_policy`, `hdrphoto_linux`, `save_backup_linux`, `mods_linux`, `mods_cli_linux`, `cli_flags_linux`, `cli_precedence_linux`, `config_compat_linux`
(and `hooks_linux` extended), joined by O1/O2 tests (`perf_linux`, `write_watch_linux`, plus extensions to `nvn_os_host_linux`, `nvn_renderer_linux`, `ui_overlay_linux`, `window_opts_linux`, and `os_host`). Four documented baseline/CI-only failures are listed in `tests/ci/known_failures.txt`: `audio_core_linux` (a mute-ramp check), `hle_core_linux` (needs the real generated stub table in CI), `launcher_config_linux`, and `source_classification` (two pre-existing `_WIN32` mentions in shared files). `audio_sdl3_linux` was flaky because of a race in the test and is fixed ([ci.md](ci.md)).
`.github/workflows/ci.yml` runs the suite on GitHub Actions (Ubuntu 24.04, Linux only) and judges it against `tests/ci/known_failures.txt`; post-merge run [`49332080560`](https://github.com/didslima/new-poke-snap-switch-recomp-linux/actions/runs/49332080560) on `release/v1.4.0` (`0078076`) passed 2/2 jobs (67/71 CTest passed, only the four documented baseline failures).

## Building on the Ubuntu 22.04 baseline

Checked in an `ubuntu:22.04` image (glibc 2.35, clang 14, cmake 3.22, SDL3 3.4.20 built from source): the whole tree compiles. The test suite does **not** pass there: clang 14 lacks `__builtin_elementwise_*`, so three tests that compile lifted C fail ([ci.md](ci.md) has the results). `tls_host_fibers_plain` and `_ssp` also failed there until commit `8461e63` (a problem in the test, not the product) and pass now. CI uses Ubuntu 24.04 with clang 20. Two things the stock packages do not give you:
`runtime/nvn/upscale/upscale.cpp` needs Vulkan headers newer than Ubuntu's `libvulkan-dev` (1.3.204; Vulkan-Headers 1.3.280 was used), and SDL3 is not packaged (build it, `-DSDL_X11_XTEST=OFF` if `libxtst-dev` is missing).
A runner linked there needs at most GLIBC 2.34, GLIBCXX 3.4.30 and CXXABI 1.3.7, so the documented baseline (glibc 2.35) is not raised.
