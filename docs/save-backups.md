# Save backups

Every start copies your save before the game opens it, and every save import or restore copies it first. The copies sit next
to the save and the live save is never deleted or edited by this.

## Where

For a profile, the save is `<profiles>\<id>\save` and the backups are `<profiles>\<id>\backup\`. With no profile the folder is
`<save folder>-backup`. Each backup is a folder named `YYYYMMDD-HHMMSS-<reason>`:

| Reason | Made | Kept |
| --- | --- | --- |
| `launch` | each time the game starts | the newest 10 |
| `import` | before a save import (launcher or command line) | the newest 10, counted apart from `launch` |
| `restore` | before a restore | the newest 10, counted with `import` |

Counting the safety copies apart means ten starts never push out the copy taken before an import. A start is skipped when the
newest backup already holds the same save generations, so launching a game you did not play does not add a copy.

A backup holds one consistent generation per user (the same copy the profile and export code make), so it is itself a valid
save folder.

## Settings

| Setting | Effect |
| --- | --- |
| `save_backup_keep` in the HLE config (`hle.json`, or `config.json` next to a release exe), or `SNAP_SAVE_BACKUP_KEEP` | how many launch backups to keep, default **3 on Linux** and 10 on Windows; 0 turns backups off. Import and restore backups keep at least 10 (see "Disk use") |
| `SNAP_SAVE_BACKUP_KEEP=<n>` | the same, from the environment (wins over the config file) |
| `SNAP_SAVE_BACKUP=1` | back up even when `SNAP_SAVE_DIR` is set (test runs skip it otherwise) |

The start log has one line: `save backup: <name> (N kept, newest K per kind)`, `save backup: nothing new to copy`, or
`save backup: FAILED ... (the game starts anyway)`. A failed backup never stops the game.

## Restore

Launcher, Saves card, **Restore a backup...** lists the newest eight with date, time and reason. Picking one asks to confirm,
backs up the current save as a `restore` copy, then writes the chosen backup back as a new generation. The generation that was
current stays on disk as an older generation, so the restore itself can be undone. A running game holds the save folder and
the restore is refused with a message; close the game first.

In the game, F1 > Saves > **Restore a backup** shows the same list for the running profile. The running game holds the save folder, so the pick is queued (`restore.pending` in the backup folder) and applied at the next start, before the game opens the save; **Restart now** does that at once. The queued request can be cancelled from the same list.

Code: `runtime/hle/save_backup.{h,cpp}`. Tests: `savebackup.*` in `tests/hle/hle_tests.cpp`
(`tests/hle/save_backup_tests.h`).

## On Linux

The Linux build makes the same `launch` backups and applies a queued restore, in the same place in the start: right after the profile is chosen, before
the game opens the save (`host/linux/init_linux.cpp`). Before this was ported the Linux start made no backup at all, so **a save is now copied at every
start where it changed** (default 3 kept on Linux; `save_backup_keep = 0` or `SNAP_SAVE_BACKUP_KEEP=0` turns it off).

- The "is the game running" check is the same `flock` on `<save folder>/.snap.lock` the game takes (`hle_host_posix.cpp`). An import or restore refuses
  while any process holds it, and the lock goes away when that process dies, so a crashed game never blocks a restore.
- A queued restore waits up to a few seconds for a game that is still closing, then gives up. **On Linux the request (`restore.pending`) is removed only after the
  restore succeeded:** if it fails, or the process dies in the middle, the request stays and is tried again at the next start (the save is not changed by a failed
  attempt; a restore publishes a new generation in one step and takes a restore backup first). The log says so and names the file; delete it, or press Cancel in
  F1 > Saves, to drop a request that can never work (for example, its backup folder was deleted). The Windows build keeps upstream's single try: it removes the
  request before the attempt.
- Everything written (the backup, an import, a restore) is fsynced before it is reported as done.
- Save paths are the ones the Linux build already used (`$XDG_DATA_HOME/SnapRecomp` unless `--data-dir` / `SNAP_SAVE_ROOT` say otherwise).
  The profile folders above are `profiles/<id>/save` and `profiles/<id>/backup` under it.
- Finding an emulator's save to import (Ryujinx, yuzu) is not done on Linux: pass the folder or zip yourself.

Tests: `ctest -R save_backup_linux` (upstream's `savebackup.*`, `saveport.*` bodies plus the "game holds the save" cases, in this process and from another one).

### Disk use

Each backup is a full copy of the **current generation** of every user folder (plus `photos_hd`), not of all the old generations. For a save that has been
played for a long time that is large: one audited save had a 1.6 GB current generation. Ten of those, plus the safety copies, would be tens of gigabytes, which
is why the Linux default is **3** launch backups (Windows keeps its 10).

- **Launch backups** (`<time>-launch`): the newest `save_backup_keep` (default 3). Set a bigger number in `hle.json` / `config.json`, or `SNAP_SAVE_BACKUP_KEEP=<n>`
  for one run, if you have the room. A start with nothing new to copy makes no backup.
- **Safety backups** (`<time>-import`, `<time>-restore`): taken before an import or a restore replaces the save. The newest **10** are kept (or `save_backup_keep`,
  if that is more), whatever the launch default is, and a launch backup never removes one. They are rare, so they cost little, and they are the copy you go back to
  if the restore was a mistake.
- Only a backup that holds a loadable save counts and is ever deleted. A folder in the backup folder that holds none (cut short, or damaged from outside) is
  listed as damaged, is never counted toward the limit, is never deleted by the game, and cannot be restored: delete it yourself when you have looked at it.
  `--restore-backup latest` picks the newest loadable one.
- A new backup is built as `<time>-<kind>.tmp`, checked against the save (every user folder is there, every copied generation has the size of its source), and only
  then renamed and counted. The older backups that fall outside the limit are removed **after** that, never before. A copy that fails the check is thrown away.
  Unfinished `.tmp` copies older than an hour (a killed start) are removed at the next backup.
- **Free space:** before copying, the start estimates the size (the generations to copy plus `photos_hd`) and asks the file system for the free space of the backup
  folder. If it is less than the estimate plus a margin (the larger of 10% and 16 MB) no copy is started, the log says how much is needed and how much is free,
  and the game starts anyway with its save untouched. Nothing is ever deleted to make room: the limit above is the only thing that removes backups. If the file
  system cannot report its free space, the copy goes ahead; a disk that fills up during the copy fails it, and the half copy is removed.
- A backup that fails for any reason (space, permissions, a failed check) is one log line (`save backup: FAILED ... (the game starts anyway; the save was not changed)`);
  the live save is only ever read. There is no on-screen message yet, so check the log if backups matter to you.
- While a new backup is made the old ones still exist, so the peak is one more copy than the limit (4 launch copies with the default).
