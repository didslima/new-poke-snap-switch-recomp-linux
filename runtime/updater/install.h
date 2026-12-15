// SPDX-License-Identifier: MIT
// Replacing the AppImage safely, and putting the old one back.
//
// Files beside the AppImage `X.AppImage` (nothing else is ever touched: saves, settings and caches live elsewhere and this code never opens them):
//   X.AppImage.previous   the version that was installed before the last update (kept until the next update succeeds)
//   X.AppImage.pending    present from the install until the new version has run: its content is the new version's tag
//   X.AppImage.txn        journal of an update in progress (tag + inodes); removed last. X.AppImage.saved: the version being replaced, until it becomes .previous
//   .<base>.stage.XXXXXX  private mode-0700 staging directory on the same filesystem during an update (removed on every exit path)
// The path X.AppImage always holds a complete, working file: the new one arrives by a single renameat(2) over it from the private staging directory.
// Any pre-existing .previous backup is preserved untouched unless the entire installation commits; a failure at any step restores X.AppImage if needed,
// preserves any existing .previous, and removes the temporary staging directory.
#pragma once

#include <sys/stat.h>
#include <sys/types.h>

#include <string>

namespace snap_update {

enum class InstallStatus {
    Ok,
    NotRegularFile,   // the target is missing, a symlink, or not a regular file
    NotWritable,      // the folder or the file cannot be written
    BadStaged,        // the downloaded file is not an AppImage (type 2 ELF)
    Unconfirmed,      // an earlier update was installed and has not been run yet: refusing to bury its .previous
    Busy,             // another update or rollback holds the advisory flock on the directory
    Io,               // anything else; `detail` says what
    NoPrevious,       // rollback: there is no .previous
    UnsafeLocation,   // the AppImage folder, the AppImage, .previous or .pending is writable by, or owned by, someone else; or .previous is a hard link to the AppImage
    NeedsRecovery,    // an interrupted update left state that cannot be resolved automatically; nothing was changed (docs/updates.md, "Manual recovery")
    PostSwap,         // the AppImage was already replaced (or the rollback already restored the older one) but a later durability step failed: the new state is on
                      // disk, the transaction is left for the next recovery (`detail` says which step). Never reported as "left as it was".
};

struct InstallResult {
    InstallStatus status = InstallStatus::Io;
    std::string detail;
};

// Test hook: fail at the Nth step (1 prepare backup in stage, 2 prepare .pending in stage, 3 atomic swap target,
// 4 promote .pending (recovers target), 5 promote .previous (recovers target and removes new .pending)). 0 = never.
// `crash_at` (tests only) raises SIGKILL right after transaction point N:
//   update:   2 previous saved in staging, 3 journal published, 4 saved copy published, 5 target swapped,
//             6 .pending promoted, 7 .previous promoted, 8 journal removed,
//             9 inside abort_txn after restoring target (before removing .pending), 10 inside abort_txn after removing .pending (before removing .txn).
//   rollback: 1 before journal creation, 2 after journal creation, 3 after preserving current in .saved,
//             4 after replacing target (before dir fsync), 5 after dir fsync, 6 after .pending removal,
//             7 before journal removal, 8 after journal removal (before final dir fsync).
// `euid_override` (tests only) makes the ownership policy see a different effective uid.
// `fail_fsync_at` (tests only) makes fsync fail with EIO at point N (1 journal file, 2 dir after journal rename,
// 3 dir after .saved rename / before target swap, 4 dir after target swap, 5 dir after .pending promotion/removal,
// 6 dir after .previous promotion / .saved removal, 7 dir after .txn unlink). 0 = never.
struct InstallFaults {
    int fail_step = 0;
    int crash_at = 0;
    uid_t euid_override = (uid_t)-1;
    int fail_fsync_at = 0;
};

// Non-blocking advisory flock(2) on a directory fd. Automatically released by the kernel on close, exit, or crash.
struct DirLock {
    int fd = -1;
    dev_t dev = 0;
    ino_t ino = 0;
    DirLock() = default;
    DirLock(const DirLock &) = delete;
    DirLock &operator=(const DirLock &) = delete;
    DirLock(DirLock &&o) noexcept;
    DirLock &operator=(DirLock &&o) noexcept;
    ~DirLock();
    void release();
    bool held() const { return fd >= 0; }
};

enum class LockStatus { Ok, Busy, Error };
LockStatus acquire_dir_lock(const std::string &dir, bool nofollow, DirLock *out, std::string *err);

// Ensures `dir` exists as a real directory (never a symlink) owned by geteuid() with mode 0700.
bool ensure_private_dir(const std::string &dir, std::string *err);

// Removes regular files directly inside a private temp directory and rmdirs it (never follows symlinks).
void remove_temp_dir(const std::string &dir);

// Install-location policy. The folder must belong to the user (or root) and must not be writable by group/others unless it is sticky (and the group
// is not the user's private group). Files must be regular, owned by `euid`, and not writable by others. `why` is a user-facing reason.
bool install_dir_is_safe(int dir_fd, uid_t euid, std::string *why);
bool owned_file_is_safe(const struct stat &st, uid_t euid, std::string *why);

enum class GroupLookupStatus { Found, NotFound, Error };
struct GroupInfo {
    GroupLookupStatus status = GroupLookupStatus::Error;
    bool has_other_members = true;
};
// Evaluates whether a group is the user's private group. Fails closed on NotFound/Error.
bool group_is_private_eval(gid_t gid, gid_t egid, uid_t euid, const GroupInfo &info);

// Creates `<prefix>XXXXXX` (mode 0700) with mkdirat(2) relative to dir_fd; removes a directory and its regular files relative to its parent fd.
bool make_stage_dir_at(int dir_fd, const std::string &prefix, std::string *name);
void remove_temp_dir_at(int parent_fd, const std::string &name);

std::string previous_path(const std::string &target);
std::string pending_path(const std::string &target);
std::string download_path(const std::string &target);

// ELF header and the AppImage type-2 magic ("AI\x02" at offset 8), checked on an open fd or via O_NOFOLLOW path.
bool looks_like_appimage_fd(int fd, std::string *why);
bool looks_like_appimage(const std::string &path, std::string *why);

// Installs from an already-verified open file descriptor inside a private mode-0700 staging directory while `target_dir_fd` is locked.
InstallResult install_update_from_stage(const std::string &target, int target_dir_fd, int stage_dir_fd, const std::string &staged_name, int staged_fd,
                                        const std::string &new_tag, const std::string &running_tag, const InstallFaults &faults = InstallFaults());

// `running_tag`: the tag of the version running now. An existing .pending naming exactly that tag counts as confirmed (the new version ran);
// one naming another tag blocks the install (Unconfirmed).
InstallResult install_update(const std::string &target, const std::string &staged, const std::string &new_tag, const std::string &running_tag,
                             const InstallFaults &faults = InstallFaults());

// Puts .previous back over the AppImage with one atomic rename; clears .pending. Also supports invoking rollback from `X.AppImage.previous`.
InstallResult rollback_update(const std::string &target, const InstallFaults &faults = InstallFaults());

// Crash recovery. All of these REQUIRE the caller to hold the DirLock of `dir_fd` (the folder of the AppImage; or the work folder for run dirs).
// An interrupted update is recognised by `X.AppImage.txn` (journal) and the inode behind X.AppImage; see docs/updates.md.
enum class RecoveryAction { None, RolledBack, RolledForward };
InstallResult recover_install_locked(int dir_fd, const std::string &base, uid_t euid, RecoveryAction *action);
// Removes abandoned `<prefix>XXXXXX` directories directly inside dir_fd (exact name, real directory, owned by euid, mode 0700, only known file names;
// a staged `previous` is deleted only when it is a redundant copy of the installed file, identified through target_fd). Returns how many were removed.
int cleanup_stale_dirs_locked(int dir_fd, const std::string &prefix, bool is_stage, int target_fd, uid_t euid);
// recover_install_locked, then (only if that succeeded) cleanup of `.X.stage.*` directories.
InstallResult recover_and_cleanup_locked(int dir_fd, const std::string &base, uid_t euid);
// Takes the folder lock and runs recover_and_cleanup_locked (used by tests and by manual recovery).
InstallResult recover_install(const std::string &target, const InstallFaults &faults = InstallFaults());

struct InstallState {
    bool has_previous = false;
    bool pending = false;
    bool pending_unsafe = false;   // .pending exists as a symlink, non-regular file, foreign-owned, writable by others, or with malformed contents
    std::string pending_tag;
};
// Reads .previous/.pending relative to an already-open (and locked) folder fd, with O_NOFOLLOW; nothing is resolved by path again.
InstallState read_install_state_at(int dir_fd, const std::string &base, uid_t euid);
// Convenience for read-only status output: opens the folder once and delegates to read_install_state_at.
InstallState read_install_state(const std::string &target);

}  // namespace snap_update
