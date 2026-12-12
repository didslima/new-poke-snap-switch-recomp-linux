// SPDX-License-Identifier: MIT
// Replacing the AppImage safely, and putting the old one back.
//
// Files beside the AppImage `X.AppImage` (nothing else is ever touched: saves, settings and caches live elsewhere and this code never opens them):
//   X.AppImage.previous   the version that was installed before the last update (kept until the next update replaces it)
//   X.AppImage.pending    present from the install until the new version has run: its content is the new version's tag
//   .X.AppImage.download  the download in progress (removed on every failure)
// The path X.AppImage always holds a complete, working file: the new one arrives by a single rename(2) over it, after the old one was linked or copied
// to .previous. A failure at any step leaves the old file in place and removes what this call made.
#pragma once

#include <string>

namespace snap_update {

enum class InstallStatus {
    Ok,
    NotRegularFile,   // the target is missing, a symlink, or not a regular file
    NotWritable,      // the folder or the file cannot be written
    BadStaged,        // the downloaded file is not an AppImage (type 2 ELF)
    Unconfirmed,      // an earlier update was installed and has not been run yet: refusing to bury its .previous
    Io,               // anything else; `detail` says what
    NoPrevious,       // rollback: there is no .previous
};

struct InstallResult {
    InstallStatus status = InstallStatus::Io;
    std::string detail;
};

// Test hook: fail at the Nth step (1 backup, 2 promote the backup, 3 write the marker, 4 final rename). 0 = never.
struct InstallFaults {
    int fail_step = 0;
};

std::string previous_path(const std::string &target);
std::string pending_path(const std::string &target);
std::string download_path(const std::string &target);

// ELF header and the AppImage type-2 magic ("AI\x02" at offset 8).
bool looks_like_appimage(const std::string &path, std::string *why);

// `running_tag`: the tag of the version running now. An existing .pending naming exactly that tag counts as confirmed (the new version ran) and is cleared;
// one naming another tag blocks the install (Unconfirmed).
InstallResult install_update(const std::string &target, const std::string &staged, const std::string &new_tag, const std::string &running_tag,
                             const InstallFaults &faults = InstallFaults());

// Puts .previous back over the AppImage with one rename; clears .pending.
InstallResult rollback_update(const std::string &target);

struct InstallState {
    bool has_previous = false;
    bool pending = false;
    std::string pending_tag;
};
InstallState read_install_state(const std::string &target);

}  // namespace snap_update
