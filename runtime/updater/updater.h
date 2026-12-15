// SPDX-License-Identifier: MIT
// The updater's flow: ask which release is newest on the channel, verify it, download the AppImage, verify it, replace the installed file.
// docs/updates.md describes the trust model; the order here is what makes it hold:
//   1. release list (an untrusted hint)   2. SHA256SUMS and SHA256SUMS.sig from URLs this code builds (never a URL taken from the metadata)
//   3. signature under an embedded key, then the signed header against the tag and prerelease flag
//   4. the AppImage downloaded into a private 0700 staging dir (capped at kMaxAppImageBytes, never trusting the API size), whose SHA-256 on the open fd
//      must match the signed hash   5. install_update_from_stage (atomic renameat, preserves .previous until commit).
// Nothing from a release is run, and nothing is installed before step 4 passed. Nothing here starts by itself: the caller runs it on the user's request.
#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "fetch.h"
#include "install.h"
#include "release.h"
#include "verify.h"

namespace snap_update {

// Strict hard maximum AppImage download size (1 GiB), independent of untrusted GitHub API metadata.
inline constexpr uint64_t kMaxAppImageBytes = 1ull << 30;

struct Config {
    std::string repo = "didslima/new-poke-snap-switch-recomp-linux";
    std::string api_base = "https://api.github.com";
    std::string download_base = "https://github.com";
    KeySet keys;                   // embedded_keys() in production, disposable keys in tests
    std::string current_version;   // SNAP_LINUX_PORT_VERSION, e.g. 1.5.0-linux.1
    Channel channel = Channel::Stable;
    std::string appimage_path;     // $APPIMAGE: the file apply() replaces
    std::string work_dir;          // where the release list, SHA256SUMS and its signature go (created if missing, must be private 0700 non-symlink)
    Fetcher *fetcher = nullptr;
    InstallFaults faults;          // tests only
};

enum class Code {
    UpToDate, UpdateAvailable, Installed, RolledBack,
    BadVersion,          // this build's version is not a release version (a development build)
    NoKeys, NoCurl, Network, BadMetadata,
    BadSignature, BadSums, TagMismatch, PrereleaseMismatch,
    DownloadFailed, SizeMismatch, ChecksumMismatch,
    NotInstallable,      // no usable AppImage path, or it is not writable
    Unconfirmed, Busy, InstallFailed, NoPrevious,
};

struct Outcome {
    Code code = Code::Network;
    std::string message;           // one or two plain sentences for the user
    std::string tag;               // the release concerned
    bool prerelease = false;
    std::string asset;
    std::string sha256;            // the signed hash of the AppImage
    uint64_t size = 0;
    bool ok() const { return code == Code::UpToDate || code == Code::UpdateAvailable || code == Code::Installed || code == Code::RolledBack; }
};

// "" when the updater may run; otherwise why not: under RecompLauncher (it owns the install), SNAP_UPDATE_DISABLE=1.
std::string disabled_reason(const std::function<const char *(const char *)> &getenv_fn);

// Steps 1 to 3: the newest verified release on the channel that is newer than the running version, or UpToDate.
Outcome check(const Config &cfg);
// Steps 1 to 5.
Outcome apply(const Config &cfg);
// Puts the previous version back.
Outcome rollback(const Config &cfg);

}  // namespace snap_update
