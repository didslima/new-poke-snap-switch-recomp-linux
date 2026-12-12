# Mods: loose-file DRP entry replacement

A mod replaces single entries inside the game's DRP archives (textures, models, FlatBuffers registries, Lua, UI, text) by
dropping the decompressed file into a pack folder. No archive is repacked. Everything is local: the repo holds the loader,
never game data or mod payloads made from it.

## Folder layout

Mods root: `%APPDATA%\SnapRecomp\mods\`, or the folder named by the `SNAP_MODS_DIR` environment variable.

```
mods\
  mods.json                      priority order and enabled flags (optional)
  my-hd-pack\
    pack.json                    name, version, author, description
    common\UI\master\Foo.drp\    <- the archive path, exactly as under rom:/ (the folder name ends in .drp)
      icon_a.nutexb              <- one decompressed entry, named like the extracted file
    romfs\                       <- optional: whole files laid over rom:/ by path
  ui-tweaks.zip                  a pack can also be a .zip (see "Zip packs")
  .unpacked\                     the loader's copies of enabled zips; safe to delete
```

The path below the pack folder is `<archive path>/<entry file>`, the same layout as
`extracted\drp-v262144\` (written by `scripts\drp_unpack.py`). The first folder whose name ends in `.drp` is the
archive; the file inside it is the entry. Files elsewhere in a pack (`pack.json`, readme, screenshots) are ignored.

How an entry is matched (case-insensitive):

- **Archive**: the path up to and including the `.drp` folder.
- **Name**: the file name without its last extension (`icon_a`). A name the game stores with its extension
  (`foo.nutexb`) is matched either way.
- **Type**: the extension, mapped to the game's extension id (crc32 of the lowercase extension; `nutexb` -> `5C156DBC`).
  An 8-digit hex extension (the unpacker's name for types it does not know, e.g. `DC4A8177`) is used as the id directly.

Limit: the unpacker names an entry whose name repeats inside one archive `name__<index>.ext`. The loader cannot tell such
entries apart, so that file overrides every entry with the same name and type in that archive.

## pack.json

```json
{ "name": "Magenta UI test", "version": "1.0.0", "author": "you", "description": "What it changes." }
```

All fields are optional text. The folder name (or the zip name without `.zip`) is the pack id used in `mods.json`, in the
launcher and in the log.

## Zip packs

A pack can be a single `<id>.zip` in the mods root instead of a folder. Inside the zip, `pack.json` sits either at the top or
in one top folder (a zipped pack folder works as is). Stored and deflate zips are read, zip64 included.

- The zip is never changed. When the pack is on, the loader unpacks it once to `mods\.unpacked\<id>\` and serves files
  from there. A `<id>.stamp` file next to the copy holds the zip's size and time; when the zip changes, the copy is made
  again at the next start. Deleting `.unpacked` is always safe.
- A file whose path would land outside the pack (`../`, a drive letter, an absolute path) makes the loader refuse the
  whole zip and turn the pack off for that start, with a warning in the log.
- A pack that is off is not unpacked. Its `pack.json` is still read so the launcher can show its name.
- A folder and a zip with the same id are one pack; the folder is used.

## mods.json and priority

```json
{ "packs": [
    { "id": "my-hd-pack", "enabled": true },
    { "id": "ui-tweaks",  "enabled": false },
    "older-pack"
] }
```

- The list is in priority order: the first pack wins when two packs replace the same entry. The loser is named in the log
  (`[mods] conflict: ...`).
- A plain string means enabled. A pack that is listed but missing, or on disk but not listed, is skipped (a warning is
  logged for the first case).
- Without a `mods.json`, no pack is on except `native-options` (the PC tabs of the options menu), which is on unless
  `mods.json` lists it as disabled.
- On Windows, changes apply at the next game start. There is no hot reload. Nothing in the game files is modified, so turning a pack
  off is the whole rollback. On Linux see the next section.

## Linux

The Linux build has the `--mods` command (`list`, `conflicts`, `order`, `move`, `enable`, `disable`) and nothing else of this system: it reads the packs
and edits `mods.json`, but **does not load or apply packs when the game runs** yet. What the command prints is the order a build that loads packs would use.

- The mods folder is `$SNAP_MODS_DIR`, else `$XDG_DATA_HOME/SnapRecomp/mods` (`~/.local/share/SnapRecomp/mods`). `--data-dir` does not move it.
- **What an edit changes:** only the bytes of the top-level `"packs"` value. Every other key, `//` comment, number (`0.123456789`, `12345678901234567890`),
  `\uXXXX` escape (surrogate pairs included), raw byte and space of the file stays exactly as written. If `"packs"` is not there yet it is added after the last
  key. The list itself is rewritten as `{"id": ..., "enabled": ...}` entries, one per line.
- **What it refuses (nothing is written, the file keeps its bytes, the exit status is 1, the message names the file and the reason):**
  - a file that is not valid JSON (a trailing comma, a missing bracket; the offset is given), is not an object, or starts with a byte order mark;
  - a `mods.json` that is a symbolic link (also a dangling one) or not a regular file. Edit the file the link points to, or replace the link with a file;
  - `"packs"` twice at the top level (which one counts is unclear);
  - a `"packs"` list that would lose something when written again: a `//` comment inside it, an entry with keys other than `id`/`folder`/`enabled`, an
    `enabled` that is not true/false, an id that is not text, an id written as a surrogate-pair escape, or `"packs"` that is not a list;
  - two packs whose ids differ only in capitals (`foo` and `Foo`): ids are matched without case, as on Windows, so the command names both and changes nothing.
    Rename one of them. `--mods list` still works and warns.
- **One edit at a time:** `enable`, `disable`, `order` and `move` each take an exclusive `flock` on a separate file, `mods.json.lock`, next to `mods.json`, **before they
  read the current order**, and keep it until the new file has replaced the old one. (`mods.json` itself cannot carry the lock: it is replaced by a rename.) So when
  several commands run at once they take turns, each one starts from what the one before it wrote, and none of their changes is lost. A command that finds the
  lock taken waits up to 30 seconds, then stops with "another --mods command has held ..." and writes nothing (run it again). The lock goes away with the process,
  however it ends. `mods.json.lock` is opened without following links and must be a plain file; a link or a folder with that name is refused and nothing it points
  at is touched. It is created with mode 0600 and stays in the folder (it is empty; deleting it is harmless). The lock is advisory: it holds back other `--mods`
  commands and the in-game Mods tab (next item), not an editor or a script that writes `mods.json` without it: such a write can still be lost if it lands between a
  command's last check and its rename, or it can overwrite a command's result; neither side is told. A `mods.json.lock` that is a pipe, a link or a folder is refused at
  once (exit 1 and an error), it never waits. A mistyped command (missing or extra arguments, or a direction other than `up`, `down`, `top`, `bottom` or a number)
  exits with 2 and a usage line **before** anything is created: no `mods` folder, no lock file, no temporary file, and `mods.json` is not read.
- **The in-game Mods tab uses the same writer.** Its arrows and on/off boxes call the same function as `--mods` (`mods::save_order`): it takes `mods.json.lock` before it
  reads the file, replaces only the `"packs"` value, so comments, other keys and numbers stay byte for byte, refuses a link and a file it cannot keep intact, uses a
  unique exclusive temporary file and removes it on failure. The tab also remembers which `mods.json` it showed (size, time, inode): when something else has changed the
  file since, the save is refused with the file untouched, the tab says "mods.json was changed by something else since this list was read, so your change was not saved"
  and shows the file as it is now, so a list on screen cannot silently undo a newer `--mods` change; make the change again. If the lock stays held for over 30 seconds,
  or the file is a link or not valid JSON, the tab shows "Could not save mods.json: ..." and nothing is written. The tab waits for the lock on the game's UI thread, so
  a lock held by a stuck command freezes the menu for up to 30 seconds. The stamp the tab keeps after its own save is read by the writer while it still holds the lock
  (`save_order` returns it), so a command that writes right after the tab's save is refused at the tab's next change, not adopted. After a refusal the tab reloads the list
  and the stamp itself; the next change works without a restart or Rescan, and a second change right after a save needs no reload either. The tests drive these
  transitions through the tab's own save and reload functions; drawing the ImGui widgets and mouse or controller input are not covered by an automated test. Limits are the
  same as above: an editor that does not use the lock is not held back.
- **How it is written:** the new file is created next to `mods.json` under a name nobody else has (exclusive create, no links followed), flushed, checked to read
  back as the old file with only `"packs"` changed, and renamed over `mods.json` only if `mods.json` is still the file that was read (same inode, size and time).
  That last check is what protects against a hand edit made while the command runs: if the file changed, the command says so and writes nothing; run it again.
  The mode of the file is kept. On any failure the temporary file is removed.
  Limits: a hand edit that lands in the few microseconds between that last check and the rename is not detected (nothing but a lock every editor honours could),
  and the folder is `fsync`ed after the rename but a power loss can still leave the previous `mods.json`.

## Conflicts

Two enabled packs conflict when both replace the same DRP entry, or both carry the same `romfs/` path. The pack higher in
the list wins. The loader logs each one at startup:

```
[mods] conflict: common/UI/master/Foo.drp/icon_a.nutexb: my-hd-pack beats ui-tweaks
```

The launcher's Mods page lists the same conflicts (it runs the same loader code): every path two enabled packs both
change, and which pack wins. Move a pack up to make it win.

### Seeing and changing the order

One loader, one `mods.json`: every way below reads and writes the same file and shows the same conflicts.

- **Launcher, Mods page.** The packs in priority order, with the arrows (or Q and E) beside each one to move it, and a count of shared
  files per pack. **Compare conflicts** (or X) opens **Which pack wins**: every shared file, textures first. Pick one to see both
  packs' versions side by side (the winner on the left, the hidden one on the right). A `.nutexb` is shown as a thumbnail (BC1 to BC5,
  BC7 and RGBA8, any size; the picture is read from your own files, only for the screen, nothing is saved or sent); other files show
  their sizes. **Enter** puts the losing pack just above the winner and saves `mods.json`. A zip pack is unpacked into
  `.unpacked` on the first preview, as the game would at its start.
- **In game, F1 menu, Mods tab.** The same order, arrows and on/off boxes, plus a Conflicts list (pairs of packs and how many files
  they share, and every file under "Every file"). Order changes need a restart.
- **Command line, no window** (the game does not start; `--data-dir` and other player flags go before it):

  ```
  SnapRecomp.exe --mods list                      order, on/off, names
  SnapRecomp.exe --mods conflicts [--files] [id]  pairs and counts; --files lists every file and the winner; id limits to one pack
  SnapRecomp.exe --mods order a b c               put these packs on top in this order (the rest follow)
  SnapRecomp.exe --mods move id up|down|top|bottom|<position>
  SnapRecomp.exe --mods enable id [id ...]        (and disable)
  ```

  Exit code 0 is done, 1 a failed write, 2 a bad argument. Packs that are on disk but not in `mods.json` are listed as off and are
  written into it on the first change. `native-options` and entries whose folder is missing are kept as they are.
- **Overlap report for a whole mods folder.** `python -I scripts\mods\overlap_report.py [--identical]` counts, for every pair of
  enabled packs, the files both change and which wins, and writes `analysis\modorder\overlap.md` (read only).

**On Linux.** Only the command line is available: `snap_boot_linux --mods list|conflicts|order|move|enable|disable` (or the same arguments after the
AppImage), with the same output and exit codes. There is no launcher page, no Which pack wins preview and no F1 conflict list in this build. The
mods folder is `$SNAP_MODS_DIR`, else `<data folder>/mods` (`$XDG_DATA_HOME/SnapRecomp/mods`; on Windows `--data-dir` moves it, on Linux it does not). Ids are compared without case, as
on Windows, so on a case-sensitive file system two folders that differ only in capitals (`Foo` and `foo`) count as one pack: the first is ordered and the
command prints a warning that the other is not listed. **The Linux build does not apply DRP entry packs yet** (the `rt_mod_entry` hook is a no-op in
`host/linux/hooks_mods_stub.cpp`), so on Linux this command orders and checks `mods.json` for packs that you also use elsewhere, and it does not change
what the game loads. Tests: `ctest -R "mods_linux|mods_cli_linux"`.

All HD packs (`hd-auto`, `hd-florio`, `hd-pokemon`, `hd_pikachu`, HD shadows and the rest) are ordinary packs: they load through
`mods.json` like any other, so the same order and conflict list cover them. The only texture path outside `mods.json` is the shiny
twin folder (`SNAP_SHINY_DIR`, `docs/shiny-mod-plan.md`), which the game reads separately and which is not ordered here.

## The HD texture pack

The builder's AI texture upscaler (`builder\HD-TEXTURES.md`) writes an ordinary folder pack, `hd-ai-textures`, and adds
it to the end of `mods.json`. So any pack you list above it wins where both change a texture, and the conflict list shows
where that happens. The pack is made from your own game files; do not share it.

## Making an override

1. Find the entry under `extracted\drp-v262144\` (the manifest `analysis\romfs\drp_unpacked.tsv` lists every entry).
2. Make your replacement in the same format as the original. For a texture, a `nutexb` with the same BC/ASTC format, or
   any new size you like (below).
3. Place it:

   ```
   python -I scripts\mods\make_override.py extracted\drp-v262144\common\UI\master\Foo.drp\icon_a.nutexb my_icon.nutexb --pack my-hd-pack
   ```

   This writes `%APPDATA%\SnapRecomp\mods\my-hd-pack\common\UI\master\Foo.drp\icon_a.nutexb` (and a starter `pack.json`).
   `--mods-root` and `--dry-run` are available.
4. Start the game and read the log (stderr, or the trace of `host\run_boot.ps1`).

Log lines:

```
[mods] root C:\Users\...\SnapRecomp\mods: 1 overrides
[mods] common/ui/master/foo.drp/icon_a <- my-hd-pack            (every override, once, at startup)
[mods] hit common/ui/master/foo.drp/icon_a <- my-hd-pack (4096 bytes)   (first load of each entry)
[mods] summary: 1 replacements served, 0 failed, 1 overrides installed  (at exit)
```

## Larger or smaller replacements

The replacement may be any size. The loader's output buffer is allocated from the entry's size field after the hook runs,
and the game then checks the data against a CRC32 that the hook recomputes, so an HD texture 4x the original just
allocates 4x the memory. Whether the rest of the game copes is a content question: a `nutexb` carries its own width,
height and mip sizes, so a self-consistent bigger texture works. Data whose size is fixed elsewhere (tables that other
code indexes by the original length) must keep its size.

## How it works (for developers)

- `recomp/snap_gen.py` `MAIN_INLINE_HOOKS` makes the generated code call `rt_mod_entry(Cpu*)` just before `main+0x5e3a58`,
  inside the DRP entry worker (`main+0x5e38b0`, the only caller of `OodleLZ_Decompress`). Regenerating `main` is needed
  once after pulling this change (`recomp/snap_gen.py --module main`, then `recomp/snap_build.py`).
- The hook (`runtime/mods/mods.cpp`) finds the archive and entry name, looks them up in a hash set built at startup
  (`runtime/mods/mods_core.cpp`), and on a hit points the worker at a host-built chunk: the original header with csize =
  dsize = file size, the file's CRC32, and the file as an uncompressed payload. With no packs installed the hook is one
  atomic load and a return.
- Zips are read by `runtime/hle/zip_read.cpp` (no third-party code; the save importer uses it too).
- Tests: `tests\mods\run_tests.ps1` (path mapping, index priority, size override, zip packs, conflicts) and
  `python -I tests\mods\test_make_override.py`. The same C++ test covers the `--mods` command (`mods::cli`) and the thumbnail
  reader (`runtime/mods/mods_thumb.cpp`).

## Code hooks

Packs replace data only. Host code that runs before or after a named game function (for example to log UI page changes or read the ride camera) is a separate, off-by-default mechanism with its own manifest, `<mods root>\hooks.json`: see `docs/mod-hooks.md`.

## Ideas from RT64 texture packs (not built yet)

RT64's `TEXTURE-PACKS.md` (MIT) describes N64 texture packs. Its packs are keyed by texture hash because N64 textures
have no names; ours are keyed by DRP path, which is stable and readable, so we keep paths. One thing we already match:
RT64 ships BC7 DDS with a full mip chain, and our builder writes BC7 `nutexb` with mips. Two ideas worth taking later:

- A low-mip cache: one small file holding the lowest mips of every replacement, loaded at startup, so a texture shows
  at low detail at once while the full one loads.
- zstd inside the zip: RT64 packs (`.rtz`) are zips compressed with zstd by default. Our zip reader takes stored and
  deflate only; zstd would make big packs smaller and faster to unpack.
