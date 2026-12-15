// SPDX-License-Identifier: MIT
// Replacing the AppImage safely, and putting the old one back.
//
// Files beside the AppImage `X.AppImage` (nothing else is ever touched: saves, settings and caches live elsewhere and this code never opens them):
//   X.AppImage.previous   the version that was installed before the last update (kept until the next update succeeds)
//   X.AppImage.pending    present from the install until the new version has run: its content is the new version's tag
//   .<base>.stage.XXXXXX  private mode-0700 staging directory on the same filesystem during an update (removed on every exit path)
// The path X.AppImage always holds a complete, working file: the new one arrives by a single renameat(2) over it from the private staging directory.
// Any pre-existing .previous backup is preserved untouched unless the entire installation commits; a failure at any step restores X.AppImage if needed,
// preserves any existing .previous, and removes the temporary staging directory.
#pragma once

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
};

struct InstallResult {
    InstallStatus status = InstallStatus::Io;
    std::string detail;
};

// Test hook: fail at the Nth step (1 prepare backup in stage, 2 prepare .pending in stage, 3 atomic swap target,
// 4 promote .pending (recovers target), 5 promote .previous (recovers target and removes new .pending)). 0 = never.
struct InstallFaults {
    int fail_step = 0;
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
InstallResult rollback_update(const std::string &target);

struct InstallState {
    bool has_previous = false;
    bool pending = false;
    bool pending_unsafe = false;   // true if .pending exists as a symlink or non-regular file
    std::string pending_tag;
};
InstallState read_install_state(const std::string &target);

}  // namespace snap_update
