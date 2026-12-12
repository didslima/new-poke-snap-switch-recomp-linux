# Running under RecompLauncher

The Linux AppImage carries a `recomplauncher.json`, so [RecompLauncher](https://github.com/elripalda/RecompLauncher) can install it, set it up and start it. The manifest was written against the launcher's published schema (pinned in CI) and its documented behavior; it was not copied from another project.

**This is the Linux x86_64 port only.** The Windows build has its own setup and is not described here.

## What you need first

The launcher cannot create the game's inputs. The Linux port does not include the Windows-only pipeline that turns a game dump into them (`builder/`, which needs Python 3.14, Ghidra and a JDK). You bring five things, all made from **your own copy** of New Pokémon Snap 2.0.1:

| Setup row | What it is |
| --- | --- |
| RomFS folder | The extracted RomFS (it holds `common`, `nx` and `resource`). About 7 GB. |
| `main.elf` | The game's main module as an ELF (`scripts/nso2elf.py`). |
| `sdk.elf` | The sdk module as an ELF. |
| `libsnap_main.a` | The native library built from `main.elf` (`recomp/snap_build_linux.py`). |
| `libsnap_sdk.a` | The native library built from `sdk.elf`. |

How to make them is in [linux-port.md](linux-port.md). No game file, key or save is shipped with the AppImage or this repository.

## What the setup step does

When you press set up, the launcher runs `AppRun prepare-inputs ...`, which:

1. Runs the same checks as `snap_boot_linux validate` on the four files (AArch64 ELF layout, AOT archive ABI and tables). If one fails nothing is written and the reason is printed.
2. Checks the RomFS folder is a readable, non-empty folder (it warns if `common`, `nx` and `resource` are all absent).
3. Copies the four files into `{data}/game-inputs/` (about 114 MB) while computing their SHA-256.
4. Links the RomFS folder as `{data}/game-inputs/romfs`. It is **linked, not copied**: if you move or delete the original folder, run setup again.
5. Writes `stage.json` (sizes, hashes, the RomFS path) last. The launcher treats its presence as "set up".

The folder is built beside the final one and swapped in by rename, so an interrupted or failed run keeps the previous setup. Running it again is safe. It needs the free space for the four files (plus some slack) and says so if it is not there.

You can run it by hand:

```
snap_boot_linux prepare-inputs --main main.elf --sdk sdk.elf --main-lib libsnap_main.a --sdk-lib libsnap_sdk.a --romfs /path/to/romfs --stage-dir /path/to/game-inputs
```

Exit codes: 0 staged, 2 an input is missing or fails the check (nothing written), 3 staging failed (the previous stage is kept).

## Where things live

The launcher gives the game one data folder, `{install}/recompdata`, in `RECOMPLAUNCHER_DATA`. When that variable is set, `AppRun` points `XDG_DATA_HOME`, `XDG_CONFIG_HOME` and `XDG_CACHE_HOME` into it, so under the launcher everything stays there:

- saves and profiles: `{data}/xdg-data/SnapRecomp/profiles`
- photos: `{data}/xdg-data/SnapRecomp/photos`
- settings: `{data}/xdg-config/`
- shader and driver caches: `{data}/cache/`
- staged inputs: `{data}/game-inputs/`

A standalone AppImage start (no `RECOMPLAUNCHER_DATA`) keeps using your usual `~/.local/share/SnapRecomp` and friends. The two never share state; to carry a save across, use `--import-save` / `--export-save` ([command-line.md](command-line.md)). Set `SNAP_IGNORE_LAUNCHER_DATA=1` to make a launcher-started game use the usual places anyway.

## How the launcher treats an AppImage

On Linux it does not run the `.AppImage` file: it unpacks it into a folder, deletes the file and starts `AppRun` with `APPDIR` set (`APPIMAGE` is not set). That is why the manifest names `AppRun`, and why the in-app updater refuses to run under it: the launcher owns updates for what it installed ([updates.md](updates.md)).

## Requirements and limits

- glibc 2.34 or newer and a Vulkan 1.3 driver (shown on the game's page; the launcher does not enforce them).
- The manifest has no download of game data and no keys step; all five rows are required.
- `tests/platform/recomplauncher_linux_test.py` checks the manifest (against the pinned schema when `RECOMPLAUNCHER_SCHEMA` points at it), the staged names and `AppRun` under the documented launcher environment. It does not run the launcher itself.
