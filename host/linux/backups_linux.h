// SPDX-License-Identifier: MIT
// The profile backups to a sync folder on Linux (docs/sync-backups.md): the `--backups` command and the run after the game closes.
// The library is runtime/hle/sync_backup.{h,cpp}; this is only the command line and the process handling around it.
#pragma once
#include <functional>
#include <string>
#include <vector>

namespace snap_linux {

// --backups [list | now | auto | config | verify [<n>] | restore <n|latest> [--into-current --yes]], without a window.
// Exit code: 0 done (or nothing to do), 1 failed or skipped with a warning, 2 the arguments are wrong.
// `auto` is what the game starts after it closes: nothing happens unless backups are on, it waits (bounded) for the game to let go of the save folder,
// and it skips the run when nothing changed since the newest copy.
int run_backups_command(const std::vector<std::string>& args, const std::function<void(const std::string&)>& say);

// --restore-backup [latest | <n>]: lists the whole-save backups of the profile the next start uses (docs/save-backups.md), newest first, or puts one back.
// The current save is backed up first, the game must not be running (it holds the save folder), and the generation that was current stays as an older one.
// Exit code 0 done, 1 not restored, 2 the argument is wrong.
int run_restore_backup_command(const std::vector<std::string>& args, const std::function<void(const std::string&)>& say);

// Called on the way out of a game that ended normally (never after a crash): starts `<this program> --backups auto` as a separate, detached process
// so the zip is written after the game has let go of its files and the window is gone. Does nothing unless backups are on and a folder is chosen,
// and never starts one for a test run that has its own folders (SNAP_SAVE_DIR set) unless SNAP_SYNC_BACKUP=1. Best effort; returns whether one started.
bool spawn_backup_after_exit();

}  // namespace snap_linux
