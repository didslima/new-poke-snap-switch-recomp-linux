# Crash resume (Linux)

Date: 2026-12-11. If the game closes without closing properly (a crash, `kill -9`, a power cut), the next start says so and tells you how to get back.
Nothing here changes how the game plays, the game's own save format, or photo scoring. Upstream's design (`host/crash_resume.h`, shared unchanged) has four
answers to an unclean exit; this build has the first three of them as text, and **not** the fourth:

| Upstream answer | Linux |
| --- | --- |
| Tell the player the last session did not close | yes: a log line at the next start (`init_linux: The game closed unexpectedly last time ...`) |
| Open the problem report / crash file | the notice names `<logs>/_crash.txt` when it is newer than the marker (there is no problem-report zip on Linux) |
| Restore a save backup when the save looks damaged | yes: the notice says the save looks damaged and names `--restore-backup` (below); nothing is changed until you run it |
| **Resume where you were** (skip the title and menus) | **no**. It needs the game's current UI scene, which upstream reads from inline hooks (`host/mods/routes.cpp`) that are no-ops in this build, so a script could not tell when a menu opened. `--resume` is not accepted. |

## How it works

While the game runs, `session.marker` sits in the logs folder (`$SNAP_CRASH_DIR`, else `<data folder>/logs`). It holds the owner (pid and the process start
time from `/proc/<pid>/stat`, so a reused pid is not mistaken for the game), the last scene (always empty here) and the time. It is written after the profile is
chosen and the launch backup is made, and removed on every clean exit: closing the window, the game's own quit, and a graceful `SIGINT`/`SIGTERM`/`SIGHUP`
(all go through `snap_fs_drain_for_exit`, which also lets a save commit in flight finish). It is also removed when the process ends in an orderly way without having run the game: `init`, `run` without `--allow-guest-exec`, `run --stop-after-init`, a failed initialization, and a fatal error while `loader::load()` maps the game files (`shutdown_guest_runtime()` and a wrapper around `init_guest_runtime()` in `host/linux/init_linux.cpp` end the session; ending it twice is harmless, only the owner removes it). A crash, `SIGKILL` or a second shutdown signal leaves it.

At the next start: a marker whose owner is gone (or that is torn, as a write cut by the crash can leave it) means the last session did not close; the start
logs one paragraph and removes the marker so you are told once. A marker whose owner is alive (another game running) is left alone and nothing is reported.

The save: it is written in numbered generations with a `CURRENT` pointer, so a kill at any point loses at most the commit in flight. The notice says "intact" or,
when `savebackup::save_flagged` finds a user folder with no loadable generation (or a pointer naming an incomplete one), "looks damaged". A kill mid-commit is not damage.

### Shutdown signals

- **One** `SIGINT`, `SIGTERM` or `SIGHUP` is a request to close, not a kill. The handler (`host/linux/crash_linux.cpp`) only records it; the next frame of the present loop
  (`host/linux/init_linux.cpp`) sees it, logs `exiting present loop on shutdown signal N`, drains pending saves (up to 5 seconds), removes the session marker and exits with
  `128 + N` (143 for `SIGTERM`). The next start reports nothing. Closing the window takes the same drain and marker removal; it exits 0 and also starts the profile backup, which a
  signal exit never does.
- A **second** shutdown signal that arrives after the first was recorded but before the game acted on it (an impatient second Ctrl-C, a service manager repeating `SIGTERM`)
  forces an immediate exit with `128 + N`. The drain does not run, so the session marker stays and the next start reports an unclean session
  ("The game closed unexpectedly last time"). This is deliberate: if nothing is polling for the request, the process must still end.
- The forced exit can skip a save commit that was in flight. The generation scheme above keeps the save loadable, so the cost is at most that commit (the newest photo or
  progress falls back one generation), not a damaged save. Signals that arrive together can merge into one, so two quick `kill` calls do not always count as two requests.
- To stop the game from a script, send one signal and wait for it to exit; use `SIGKILL` only when it does not.

## `--restore-backup`

```
snap_boot_linux --restore-backup            list the whole-save backups of the profile the next start uses, newest first
snap_boot_linux --restore-backup latest     put the newest back (or a number from the list)
```
The current save is backed up first (reason `restore`), the generation that was current stays on disk as an older one, and the command refuses while a game
holds the save folder. Exit code 0 done, 1 not restored, 2 the argument is wrong. The graphical launcher shows a hint when the game it started dies on a signal.

## Settings

| Setting | Effect |
| --- | --- |
| `SNAP_CRASH_PROMPT=0\|1` (default on) | `0` writes no marker and reports nothing. |
| `--crash-prompt on\|off` | the same for this start. |
| `SNAP_CRASH_DIR` | where `session.marker` (and `_crash.txt`, where written) live. |

## Tests

`ctest -R session_lifecycle_linux` runs the real runner against synthetic game files in forked processes and checks the marker afterwards: `init`, `run --stop-after-init`, `run` without `--allow-guest-exec`, a `loader::load()` failure (directly and through the runner), a clean shutdown (twice, and after the present loop's own removal) leave none; a second `SIGTERM` and a process that dies without any shutdown path leave it, and the next start reports it as unclean. (Not covered: `init_guest_runtime()` failing after the marker is written for a reason that cannot be provoked without test-only code in the product.)

`ctest -R save_backup_linux`: upstream's `crashresume.*` (marker text, targets, script, `save_flagged`) and the Linux cases: marker written and removed, a child killed with
`SIGKILL` leaves a marker that the next start reports as unclean (and a live owner's marker is never taken or removed), a clean exit leaves nothing, a reused pid, a torn and an
empty marker, one `SIGTERM` that ends the game with exit 143 and removes the marker, a second `SIGTERM` that forces the exit and leaves the marker (reported at the next
start), the crash file named only when newer, the off switches, a damaged save reported with the way back, and `--restore-backup` (list, bad arguments, refused while the game holds
the save, restores a damaged save into a flagged-then-clean state).
Not run: a real game crashing (the first-run notice path through `init_linux.cpp` was not exercised with the game).
