# Save backups

Every start copies your save before the game opens it, and every save import or restore copies it first. The copies sit next
to the save and the live save is never deleted or edited by this.

## Where

For a profile, the save is `<profiles>\<id>\save` and the backups are `<profiles>\<id>\backup\`. With no profile the folder is
`<save folder>-backup`. Each backup is a folder named `YYYYMMDD-HHMMSS-<reason>`:

| Reason | Made | Kept |
| --- | --- | --- |
| `launch` | each time the game starts | the newest 3 on Linux, 10 on Windows (see "Disk use") |
| `import` | before a save import (launcher or command line) | the newest 10, counted apart from `launch` |
| `restore` | before a restore | the newest 10, counted with `import` |

Counting the safety copies apart means a run of starts never pushes out the copy taken before an import. A start is skipped when the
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
- **A request older than 24 hours is not applied by itself.** A kept request could otherwise put an old backup over days of progress made since. The request
  records when it was made (`queued <unix seconds>` under the backup's name; a file from an older version has none and its modification time stands in). When a
  start finds one older than 24 hours it applies nothing and deletes nothing (the request, the backup it names, the save and every safety backup stay as they are)
  and the log says what to do: `--restore-backup pending` shows it, `--restore-backup pending confirm` stamps it again so the **next** start applies it (your
  current save is backed up first), `--restore-backup pending cancel` drops it. 24 hours is long enough to quit for the night after queueing and short enough
  that a request forgotten for a weekend is not applied unasked. A date a little ahead of the clock (up to 24 hours: clocks drift) counts as just made. A date **more than 24 hours ahead**, a number too big
  to be a time, or text where the number should be cannot be trusted, because it would make an old request look young: such a request is treated like an old one
  (not applied, not deleted, the log says why and what to do; `pending confirm` stamps it again). A file from an older version, with no date at all, falls back
  to its modification time. Windows has no age rule because it never keeps a request.
- **Durability: what is and is not promised.** Three different things get called "saved", and only the first two are done here.
  *Flushed to the operating system* (the stream is flushed, the bytes are in the kernel's cache): everything that is written. *Atomic rename* (another process
  sees the old name or the new one, never half): a backup is built in a temporary folder and renamed into place; a restore or import publishes by renaming
  `CURRENT.tmp` over `CURRENT`. That protects against a crash of the game; it says nothing about the disk. *Durable after a power loss or a kernel crash*
  (`fsync`): an **import and a restore** try to `fsync` every file they write, the generation marker and `CURRENT.tmp` before the rename. They do **not** `fsync` the
  folder afterwards, so after a power loss the rename itself may not have reached the disk: the save then still points at the generation it had before (that one
  is intact, because the new one was fully written first), and the restore or import is simply not there. A **backup** is not `fsync`ed at all, neither its files, its
  manifest nor the folder after the final rename: after a power loss a backup made just before may be missing, or may exist with files that are shorter than
  recorded or zeroed. The manifest check is what protects you then, not the sync: the next listing marks such a backup damaged and never uses it, and a restore reads
  every byte first (see "What counts as a good backup"). A backup made long before the crash is on disk like any other file. If you need a backup that survives a
  power cut, copy the backup folder yourself and run `sync`. The `fsync` calls of an import and a restore are best effort: their result is not checked, so an `fsync` that fails (an I/O error, a file
  system that does not support it) does not stop the import or restore and is not reported. Nothing here reports a failed `fsync` as a failed backup.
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
- **A restore never retires its own source.** `--restore-backup <name>` checks the chosen backup, then holds a shared lock on its folder until the restore has
  finished; the safety copy it makes first (and any other start's retention running at the same time) skips a folder that is locked. So restoring the oldest of ten
  safety backups works, the backup is still there afterwards, and it is removed by the next retention after the restore is over. If the lock cannot be taken (another
  process is deleting that folder at that moment) the restore stops with "being cleaned up or is in use", changing nothing. The lock is `flock`, held by the process:
  a crash releases it. Between the moment you pick a backup and the moment the lock is taken a retention in another start can still remove it; the restore then says
  "That backup is gone" and changes nothing.
- **A restore queued in the F1 menu is protected the same way across the restart.** At start the runner first holds a shared lock on the backup the request names, then
  takes the launch backup (whose retention would otherwise remove the oldest launch backup, which is the one most likely to have been picked), then applies the
  restore and lets go. So the backup you queued is still there when the restore reads it; afterwards it is removed by the next retention that has something new to
  copy, so for one start there can be one launch backup more than `save_backup_keep`. A request that is too old, dated in the future or damaged still protects its
  backup until the start is over. If the launch backup already equals the save (nothing changed since), no second "restore" safety copy is made: the launch backup
  is that copy.
- **A backup folder that cannot be locked at all** (a file system without `flock` support, or no permission to open the folder) is never removed and never restored
  from: the restore stops with "cannot be locked on this filesystem (...)", and the log says "NOT removed" for retention, so such a backup folder grows until it is
  moved to a file system with `flock` (any ordinary local one). This is told apart from "in use", which only means another process holds the lock right now.
- Only a backup that is intact (below) counts toward the limit and is ever deleted. A folder in the backup folder that is not (cut short, damaged, changed from
  outside) is listed as damaged with the reason, is never counted, is never deleted by the game, and cannot be restored: delete it yourself when you have looked at
  it. `--restore-backup latest` picks the newest backup that passes a full check, so a newer damaged copy never displaces an older good one.
- A new backup is built in a folder of its own, `<time>-<kind>.<token>.tmp`, where the token is random and different for every copy (two starts at once cannot share
  one), checked against the save (every user folder is there; each copied generation has the same files with the same sizes as its source), sealed with its manifest,
  checked again, and only then renamed into place and counted. The older backups that fall outside the limit are removed **after** that, never before. A copy
  that fails any check, or fails to write, is thrown away.
- **Leftover copies.** A start killed in the middle leaves its `.tmp` folder. At the next backup only folders whose whole name is that format, that are real
  folders (never a link), and in which nothing has been written for an hour are removed; a copy that is merely slow keeps writing and is left alone. Any other
  folder or file in the backup folder, including one you named `something.tmp`, is never touched.
- **Free space:** before copying, the start estimates the size (the generations to copy plus `photos_hd`) and asks the file system for the free space of the backup
  folder. If it is less than the estimate plus a margin (the larger of 10% and 16 MB) no copy is started, the log says how much is needed and how much is free,
  and the game starts anyway with its save untouched. Nothing is ever deleted to make room: the limit above is the only thing that removes backups. If the file
  system cannot report its free space, the copy goes ahead; a disk that fills up during the copy fails it, and the half copy is removed.
- A backup that fails for any reason (space, permissions, a failed check) is one log line (`save backup: FAILED ... (the game starts anyway; the save was not changed)`);
  the live save is only ever read. There is no on-screen message yet, so check the log if backups matter to you.
- **Peak use.** Normally a new backup is complete before an old one is removed, so the most you ever hold is the limit plus one copy (4 launch backups with the
  default). That is the normal case, not a guarantee: starts that run at the same time each build their own copy (and each checks the free space for itself, without
  counting the others'), so N simultaneous starts can briefly hold N extra copies; a copy abandoned by a kill stays up to an hour (see above) and counts as one
  more. When they finish, each start prunes down to the limit.

### What counts as a good backup

Every backup made by this version has `BACKUP.manifest`: every file with its size and a checksum, and the generation each user folder committed. A backup is
**intact** when its files are exactly the listed ones with the listed sizes, the generation markers still name the listed generations, and the small metadata files
(`CURRENT`, the `.ok` markers, saves up to 4 KB) still match their checksums. That is the quick check used for the list and when a backup is made. A backup holds only plain folders and plain files: a **link** anywhere in it (to a file or a folder,
dangling or not), a pipe or a device, or a backup folder that is itself a link, makes it damaged, and nothing is ever read through it.
A **deep** check also reads every file and compares its checksum; restore does that before it touches anything, and `--restore-backup latest` uses it to choose.
A backup without a manifest (made by an earlier version) is judged by the importer's own rules: all 15 save files present with the sizes of the current or the
older save layout, not mixed.

**Retention reads before it deletes.** The quick check cannot see a changed byte in a large file, so it must not decide which backup to sacrifice. When a new
backup is made and an old one would be deleted, the backups that are to be **kept** are first read in full (the new one is not: its manifest was just made from a read
of every byte); one that fails is not counted, stays on disk for you to look at, and the next older good backup takes its place. So a damaged newer backup never costs you
a good older one. If nothing is to be deleted, nothing extra is read. The cost is one full read of each older backup that is kept (with the default of 3, two of them), at a
start where the save changed and a new backup was made; for a 1.6 GB save that is about 3.2 GB read (see the measurements in the pull request). A backup that fails the full
check is not deleted automatically while it is among the newest; it ages out like the others once newer good ones fill the limit.

What this catches: a truncated or missing file, a changed marker or pointer, a file added or removed, and (deep) a byte that changed. What it cannot tell you
is whether the game would **load** the data; that needs the game, and nothing here loads it. The checksum is for accidents (a torn write, bit rot), not tampering.

### Upgrading from 10 launch backups to 3

Before this version the Linux default was 10. If you already have more than 3 launch backups, the first start where the save changed makes its new backup and
then removes the oldest intact launch backups until 3 remain: with 10 existing, the 8 oldest are removed (the 3 kept are the new one and the 2 newest before it),
which frees about 8 times the size of one backup. Nothing is removed at a start that finds nothing new to copy. The `import` and `restore` backups are counted
apart and are not touched by launches. To keep more, set `save_backup_keep` (in `hle.json` / `config.json`) or `SNAP_SAVE_BACKUP_KEEP`; a value you already set
stays as you set it, so an explicit `save_backup_keep: 10` in an old config keeps 10. Disk use is about (launch backups kept + 1) times the size of the current
save generation (plus `photos_hd`), plus up to 10 safety backups of the same size.

### Which of this applies on Windows

These changes are in shared code (`runtime/hle/save_backup.cpp`) and apply on every platform, on purpose: the checks only reject bad data or avoid starting a copy
that cannot fit. Windows differs from before in the ways below. It has **not** been built or run for this change (there is no Windows build available here).

| Change | Linux | Windows |
| --- | --- | --- |
| launch backups kept by default | 3 | 10 (unchanged) |
| new backup checked, sealed with a manifest, checked again before it is used | yes | yes (new) |
| free-space check before copying | yes | yes (new) |
| import/restore backups kept | at least 10 | at least 10 (was `save_backup_keep`, so different only if you set it below 10) |
| a damaged backup is not counted, not deleted, not restorable | yes | yes (new; the Windows menus still list it, and picking it is refused with the reason) |
| temporary folders: strict names, unique per copy, stale cleanup | yes | yes (new) |
| a failed or interrupted restore keeps its request; age rule; `--restore-backup pending` | yes | **no**: upstream's single try |
| `--mods` edits `mods.json` as a text edit and refuses what it cannot keep | yes | yes (shared code) |
