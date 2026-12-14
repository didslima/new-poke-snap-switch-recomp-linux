# Making a release (maintainer)

Linux x86_64 only. The complete AppImage is **built on your machine** from your own game files; GitHub only checks, checksums, signs and publishes it ([release-signing-setup.md](release-signing-setup.md) for the one-time key and environment setup, [updates.md](updates.md) for what users' updaters verify).

Versions: `v1.5.0-linux.1-rc.1`, `-rc.2`, then `v1.5.0-linux.1`. A release candidate is a GitHub prerelease; a stable release is not.

## 1. Before building

- The branch to release (`release/…`) is reviewed and merged; CI is green on it ([ci.md](ci.md)); the known-failure list is unchanged or explained.
- `.github/workflows/release.yml`, `scripts/release_source_check.sh` and `.github/release-source-branches` are on `main` (GitHub starts a `workflow_dispatch` workflow only from the default branch's file), the three environments exist, and the rehearsal in [release-signing-setup.md](release-signing-setup.md#part-3-rehearsal-with-a-disposable-key-and-a-throw-away-tag) went as described. Until then no real release can be published.
- `runtime/updater/release_keys.h` holds the production public key(s) (otherwise users' updaters cannot verify the release).
- Pick the version string, for example `VER=1.5.0-linux.1-rc.1`. `scripts/build-appimage.sh` refuses anything that is not a release version unless `SNAP_DEV_BUILD=1`, which is for test builds only.

## 2. Build the AppImage locally

In a clean worktree of the exact commit (the commit the workflow will run on), with the game-derived inputs copied in:

1. `generated/` and the AOT libraries `build/linux-aot-abi3/{main,sdk}/lib/lib*.a` built from your own game dump (see [linux-port.md](linux-port.md)).
2. Build the ShaderHarness: `./scripts/build-shader-harness.sh` (needs the .NET 10 SDK; it checks the pinned translator source).
3. Configure and build in an Ubuntu 22.04 environment so the binary needs no newer glibc than Ubuntu 22.04's 2.35 (measure it, step 4: the number that counts is the highest `GLIBC_` version the binary and the bundled libraries actually reference, and it goes in the release notes). The compiler there is clang 14. Since commit `8461e63` it passes `tls_host_fibers_*` (before, they failed on a check about the test, not the product); it still does not pass the whole suite, because three tests that compile lifted C need `__builtin_elementwise_*` ([ci.md](ci.md) has the analysis and the results). CI uses Ubuntu 24.04 with clang 20. Do not switch the release compiler without deciding what it does to the glibc baseline and to the manual validation of the AppImage:

```
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DSNAP_RELEASE_BUILD=ON -DCMAKE_EXE_LINKER_FLAGS=-no-pie -DSNAP_VERSION=1.5.0 -DSNAP_LINUX_PORT_VERSION=$VER \
  -DCMAKE_PREFIX_PATH=<sdl3 prefix>
cmake --build build/release --target snap_boot_linux
SNAP_LINUX_PORT_VERSION=$VER SNAP_BUILD_DIR=$PWD/build/release SNAP_SDL3_PATH=<libSDL3.so.0> SNAP_DIST_DIR=$PWD/dist bash scripts/build-appimage.sh
```

   `scripts/build-appimage.sh` runs the pinned appimagetool 1.9.1 (SHA-256 `ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0`, cached in `~/.cache/snap-appimage/`, verified before it is ever run). It refuses a different or mutable build (the `continuous` one) unless you pass `APPIMAGETOOL=` yourself, which is then used as given and is your responsibility. The ShaderHarness folder it bundles must be the self-contained one from step 2 (it checks for `ShaderHarness.exe`, `ShaderHarness.dll` and `libcoreclr.so`, and that the executable is a Linux x86-64 ELF).

4. Check what you built: `sha256sum dist/New-Pokemon-Snap-Linux-v$VER-x86_64.AppImage`; confirm the file name is exactly that; confirm it contains `recomplauncher.json` and `AppRun` (`--appimage-extract`); confirm no diagnostic strings or game files are inside. Also record: the embedded commit (`snap-source-commit`, must equal `SRC` below), the version string (`1.5.0-linux.1` for the stable release), the size, and the highest glibc symbol version, for example `objdump -T <each ELF in the extracted tree> | grep -o 'GLIBC_[0-9.]*' | sort -Vu | tail -1` (an ELF is anything `file` calls one; check `usr/bin/snap_boot_linux`, `usr/lib/libSDL3.so.0` and the harness `.so` files). No `.pdb`, `.dbg` or other development files may be in the extracted tree.

## 3. Validate by hand (CI cannot)

On a machine with the isolated test environment (never your primary save):

- starts, main menu, a full ride; the mouse look (also while the NEO-ONE is blocked, and after the course ends); photos and the Photodex;
- `update-status` shows the right version and `managed: no`; with `SNAP_UPDATE_DISABLE=1` or `RECOMPLAUNCHER_DATA` set the update commands refuse;
- the AppImage under RecompLauncher: setup with the five inputs, play, close, saves under the launcher's data folder only;
- save compatibility with the previous release (import/export).

Record what you ran and on which GPU/driver in the release notes. Anything not run is listed as untested.

## 4. Draft release and workflow

0. Build from a **clean checkout of the release commit**: `scripts/build-appimage.sh` refuses modified tracked files and a project nested inside another git repository (untracked files such as `test-environment/` are ignored) and records the full commit SHA inside the AppImage (`snap-source-commit`). That commit must already be pushed and be on a branch listed in `.github/release-source-branches`. Note it: `SRC=$(git rev-parse HEAD)`.
1. Create a **draft** release holding only the AppImage. It needs no tag and no commit target: the publish job creates the tag at `$SRC`:
   `gh release create v$VER --draft --prerelease --title "…" --notes-file notes.md dist/New-Pokemon-Snap-Linux-v$VER-x86_64.AppImage`
   (omit `--prerelease` only for a stable release; the workflow checks the flag against the tag).
2. Actions → **Release** → Run workflow on the default branch `main` (the only branch it can run from) with `tag=v$VER`, `source_commit=$SRC` and `dry_run` **on**. The `collect` job prints `SHA256SUMS`; compare it with your own `sha256sum` **before** approving signing.
3. Approve the `release-signing` environment. The `sign` job signs, then verifies with the app's own verifier. Read its log.
4. Run it again with `dry_run` **off**. A release candidate publishes after the signing approval; a **stable** release also waits for the separate `release-publish-stable` approval. `make_latest` stays off unless you choose it for a stable release; a release candidate can never be Latest.
5. Afterwards, from an older install, `update-check --update-channel testing` should offer it (a stable release is offered on the default channel).

If anything looks wrong at any step, delete the draft; nothing is public until the publish job runs.

**If the publish job fails part way** it has done, in this order: uploaded `SHA256SUMS` and `SHA256SUMS.sig` to the draft; created the tag at the source commit; turned the draft into a public release; checked the tag. Look at what exists before doing anything (`gh release view TAG --json isDraft,assets`; `gh api repos/OWNER/REPO/git/ref/tags/TAG`), then:

- **Still a draft, no tag:** delete `SHA256SUMS` and `SHA256SUMS.sig` from the draft (`collect` refuses a draft holding anything but the AppImage) and run the workflow again.
- **Still a draft, tag exists** (the failure came after the tag was created): do both of the above and also delete the tag, `gh api -X DELETE repos/OWNER/REPO/git/refs/tags/TAG`. `collect` and `publish` refuse a tag that already exists, so the re-run cannot start until it is gone. Check first that the tag really is the one this workflow made (it points at your `source_commit`).
- **Already public:** do not re-run and do not delete the tag. If the tag-target check reported a wrong target, treat it as a bad release: take the release back to a draft and tell the maintainers, then repair it with a new tag number rather than moving a published tag.

Never publish the draft by hand.
