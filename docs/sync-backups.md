# Profile backups to a sync folder (Linux)

One zip of your profile, written into a folder you pick. Point it at a Syncthing, Nextcloud, Dropbox or any other synced folder and the copies leave this
PC too. This is separate from the [save backups](save-backups.md) that sit beside the save. It is the same feature, code and zip format as the Windows
build (`runtime/hle/sync_backup.{h,cpp}`), so a zip made on one system restores on the other.

The Linux build has no launcher page for it yet. Everything is done with command-line flags (or the environment), and `--backups config` keeps them.

## Set it up

```
snap_boot_linux --backup on --backup-folder ~/Sync/SnapBackups --backup-keep 5 --backup-include saves,settings,photos --backups config
```

(from an AppImage: `./New-Pokemon-Snap-x86_64.AppImage ...` with the same arguments.) That writes `backup.json` in the config folder
(`$SNAP_CONFIG_DIR`, else the data folder) and prints what it saved. Backups are **off by default**.

| Flag | Environment variable | Meaning |
| --- | --- | --- |
| `--backup on\|off` | `SNAP_SYNC_BACKUP` | Back up when the game closes. |
| `--backup-folder <folder>` | `SNAP_SYNC_BACKUP_FOLDER` | Where the zips go. |
| `--backup-keep <n>` | `SNAP_SYNC_BACKUP_KEEP` | Copies kept per profile, 1 to 100 (default 3). |
| `--backup-include <list>` | `SNAP_SYNC_BACKUP_INCLUDE` | Any of `saves`, `settings`, `photos` (default all three). |

A flag or variable wins for one run and is only written back by `--backups config`. HD packs and shader caches are never included.

## Commands (no window, the game does not start)

| Command | What it does |
| --- | --- |
| `--backups` / `--backups list` | Lists the zips, newest first, with date, size and what is in them. |
| `--backups now` | Makes a backup now, even if nothing changed. |
| `--backups config` | Saves the `--backup*` flags of this command line into `backup.json`. |
| `--backups verify [<n>\|latest]` | Re-reads a zip against its manifest (sizes, SHA-256, CRC-32). Exit 1 if it does not match. |
| `--backups restore <n\|latest>` | Restores into a NEW profile named `<profile> (backup YYYY-MM-DD)`. Nothing existing is touched. |
| `--backups restore <n\|latest> --into-current --yes` | Replaces the current profile's save. Takes a local backup first and writes the zip's save as a new generation, so the old one stays as an older generation. Refused while the game runs. |

Exit codes: 0 done or nothing to do, 1 failed or skipped with a warning, 2 the arguments are wrong. Put the other flags (`--data-dir`, `--profile`) before `--backups`:
it takes everything after it as its own arguments.

## When a backup is made

- When the game closes normally (not after a crash or a signal), with backups on and a folder chosen, the game starts `<this program> --backups auto`
  as a separate detached process (its own session, output discarded; from an AppImage it re-runs the AppImage itself, because the game's mount goes away).
  It waits up to 20 s for the game to release the save folder, then backs up if the save changed since the newest zip.
- With `--backups now`.

A backup is skipped with a message, and recorded in `backup_last.txt`, when the save is in use, mid-write, flagged for recovery, or has a restore queued.
Start the game once and close it, and the next backup goes through. A test run with `SNAP_SAVE_DIR` set never starts the after-exit run unless
`SNAP_SYNC_BACKUP=1`.

## The zip

`<folder>/SnapRecomp-<profile id>-<YYYYMMDD-HHMMSS>.zip`, stored (not compressed), ZIP64 past 4 GB, with a `manifest.json` written last. It is written
as `.zip.part`, re-read against its manifest, then renamed; only afterwards are the oldest zips beyond the keep count removed. A damaged zip is never
counted as a copy and never deleted by the rotation; a leftover `.part` from an interrupted run is deleted at the next run. Everything is fsynced
before the rename, so a sync client never uploads a half-written zip under its final name.

## Differences from the Windows build

- No launcher "Backups" page: use the commands above. (Windows reads its folder choice through the launcher.)
- `--backups` is implemented in `host/linux/backups_linux.cpp`; the Windows launcher's handler of the same name is not part of this fork's Linux build.
- The after-exit run is a `posix_spawn` of the program (or of `$APPIMAGE`) with `POSIX_SPAWN_SETSID`, where Windows uses `CreateProcess` at BelowNormal priority.

Tests: `ctest -R "save_backup_linux|cli_flags_linux"`.
