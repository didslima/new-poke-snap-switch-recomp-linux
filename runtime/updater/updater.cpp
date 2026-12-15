// SPDX-License-Identifier: MIT
#include "updater.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../util/sha256.h"

namespace snap_update {
namespace {

constexpr uint64_t kMaxListBytes = 4u << 20;

Outcome fail(Code c, const std::string &m) { Outcome o; o.code = c; o.message = m; return o; }

std::string dir_of(const std::string &p) {
    const size_t s = p.rfind('/');
    return s == std::string::npos ? "." : (s == 0 ? "/" : p.substr(0, s));
}

std::string base_of(const std::string &p) {
    const size_t s = p.rfind('/');
    return s == std::string::npos ? p : p.substr(s + 1);
}

bool read_file_at(int dir_fd, const char *name, std::string *out, size_t max) {
    const int fd = ::openat(dir_fd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return false;
    }
    std::string s;
    char b[1 << 14];
    ssize_t n;
    while ((n = ::read(fd, b, sizeof b)) != 0) {
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        s.append(b, (size_t)n);
        if (s.size() > max) {
            ::close(fd);
            return false;
        }
    }
    ::close(fd);
    *out = std::move(s);
    return true;
}

bool sha256_fd(int fd, std::string *hex, uint64_t *size) {
    if (::lseek(fd, 0, SEEK_SET) != 0) return false;
    snap_util::Sha256 h;
    unsigned char buf[1 << 16];
    uint64_t total = 0;
    ssize_t n;
    while ((n = ::read(fd, buf, sizeof buf)) != 0) {
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        h.update(buf, (size_t)n);
        total += (uint64_t)n;
    }
    if (hex) *hex = h.finish_hex();
    if (size) *size = total;
    return true;
}

struct ScopedPrivateDir {
    std::string path;
    int fd = -1;
    int parent = -1;       // set by create_at(): the parent fd (owned by the caller) and our name inside it
    std::string name;

    bool create(const std::string &parent, const std::string &prefix, std::string *err_out) {
        reset();
        std::string tmpl = parent + "/" + prefix + "XXXXXX";
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        if (!::mkdtemp(buf.data())) {
            if (err_out) *err_out = std::strerror(errno);
            return false;
        }
        path.assign(buf.data());
        fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            if (err_out) *err_out = std::strerror(errno);
            remove_temp_dir(path);
            path.clear();
            return false;
        }
        struct stat st;
        if (::fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid() || (st.st_mode & 0077) != 0) {
            if (err_out) *err_out = "private staging directory failed ownership or permission check";
            reset();
            return false;
        }
        return true;
    }

    // Creates the directory with mkdirat(2) relative to an already-open parent fd. `path` then names it through /proc/self/fd (so a later rename of the
    // parent path cannot redirect the download); it falls back to the plain path when /proc is unavailable.
    bool create_at(int parent_fd, const std::string &parent_path, const std::string &prefix, std::string *err_out) {
        reset();
        std::string n;
        if (!make_stage_dir_at(parent_fd, prefix, &n)) {
            if (err_out) *err_out = std::strerror(errno);
            return false;
        }
        parent = parent_fd;
        name = n;
        fd = ::openat(parent_fd, n.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            if (err_out) *err_out = std::strerror(errno);
            reset();
            return false;
        }
        struct stat st;
        if (::fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid() || (st.st_mode & 0077) != 0) {
            if (err_out) *err_out = "private staging directory failed ownership or permission check";
            reset();
            return false;
        }
        const std::string via_fd = "/proc/self/fd/" + std::to_string(fd);
        path = (::access(via_fd.c_str(), F_OK) == 0) ? via_fd : parent_path + "/" + n;
        return true;
    }

    void reset() {
        if (fd >= 0) { ::close(fd); fd = -1; }
        if (parent >= 0) { remove_temp_dir_at(parent, name); parent = -1; name.clear(); path.clear(); }
        else if (!path.empty()) { remove_temp_dir(path); path.clear(); }
    }

    ~ScopedPrivateDir() { reset(); }
};

Outcome fetch_failure(const FetchResult &r, const std::string &what) {
    switch (r.status) {
        case FetchStatus::NoCurl:
            return fail(Code::NoCurl, "Updates need the curl program, and it was not found. Install curl (for example `sudo dnf install curl` or `sudo apt install curl`), or set SNAP_CURL_BIN to its path.");
        case FetchStatus::Timeout: return fail(Code::Network, "Could not reach the update server in time (" + what + "). Nothing was changed.");
        case FetchStatus::HttpError: return fail(Code::Network, "The update server answered with an error (" + std::to_string(r.http_code) + ") for " + what + ". Nothing was changed.");
        case FetchStatus::Interrupted: return fail(Code::DownloadFailed, "The download of " + what + " was interrupted. Nothing was changed.");
        case FetchStatus::TooLarge: return fail(Code::DownloadFailed, what + " is larger than expected, so it was not accepted. Nothing was changed.");
        case FetchStatus::Io: return fail(Code::DownloadFailed, "Could not save " + what + " (" + r.detail + "). Nothing was changed.");
        default: return fail(Code::Network, "Could not reach the update server (" + what + "). Check the network connection. Nothing was changed.");
    }
}

struct Verified {
    Release rel;
    ReleaseSums sums;
};

// Validates preconditions common to check() and apply(), ensures work_dir is private/non-symlink, and locks work_dir if not already locked via `existing_lock`.
bool prepare_work_dir(const Config &cfg, const DirLock *existing_lock, DirLock *work_lock, Outcome *answer) {
    Version cur;
    if (!parse_version(cfg.current_version, &cur)) {
        *answer = fail(Code::BadVersion, "This build's version (\"" + cfg.current_version + "\") is not a release version, so it cannot be updated.");
        return false;
    }
    if (!cfg.keys.any()) {
        *answer = fail(Code::NoKeys, "This build carries no release signing key, so updates cannot be verified and are turned off.");
        return false;
    }
    if (!cfg.fetcher) { *answer = fail(Code::NoCurl, "No way to download is available."); return false; }
    std::string werr;
    if (!ensure_private_dir(cfg.work_dir, &werr)) {
        *answer = fail(Code::DownloadFailed, "Cannot prepare the update work folder (" + werr + ").");
        return false;
    }
    // Avoid self-contention if work_dir resolves to the exact same directory inode already locked by target_lock.
    if (existing_lock && existing_lock->held()) {
        struct stat wst;
        if (::lstat(cfg.work_dir.c_str(), &wst) == 0 && wst.st_dev == existing_lock->dev && wst.st_ino == existing_lock->ino) {
            cleanup_stale_dirs_locked(existing_lock->fd, ".run.", false, -1, ::geteuid());   // we hold this folder's lock: nothing else can be using a .run.* in it
            return true;
        }
    }
    std::string lerr;
    const LockStatus ls = acquire_dir_lock(cfg.work_dir, true, work_lock, &lerr);
    if (ls == LockStatus::Busy) {
        *answer = fail(Code::Busy, "Another update operation is already running. Wait for it to finish and try again.");
        return false;
    }
    if (ls != LockStatus::Ok) {
        *answer = fail(Code::DownloadFailed, "Cannot lock the update work folder (" + lerr + ").");
        return false;
    }
    // The locked fd, not the path, is what is checked from here on: it must be the private folder just ensured.
    struct stat lst;
    if (::fstat(work_lock->fd, &lst) != 0 || !S_ISDIR(lst.st_mode) || lst.st_uid != ::geteuid() || (lst.st_mode & 0077) != 0) {
        work_lock->release();
        *answer = fail(Code::DownloadFailed, "The update work folder is not a private folder owned by you.");
        return false;
    }
    cleanup_stale_dirs_locked(work_lock->fd, ".run.", false, -1, ::geteuid());   // abandoned by a killed run; the lock proves nobody is using them
    return true;
}

// Steps 1-3 inside an already-locked private per-run directory. On success fills `v`; otherwise `answer` holds the Outcome (UpToDate included).
bool find_verified_locked(const Config &cfg, Verified *v, Outcome *answer) {
    Version cur;
    parse_version(cfg.current_version, &cur);

    ScopedPrivateDir run_dir;
    std::string rerr;
    if (!run_dir.create(cfg.work_dir, ".run.", &rerr)) {
        *answer = fail(Code::DownloadFailed, "Cannot create the temporary update folder (" + rerr + ").");
        return false;
    }

    const std::string list_path = run_dir.path + "/releases.json";
    FetchResult fr = cfg.fetcher->get(cfg.api_base + "/repos/" + cfg.repo + "/releases?per_page=30", list_path, kMaxListBytes, true);
    if (fr.status != FetchStatus::Ok) { *answer = fetch_failure(fr, "the list of releases"); return false; }
    std::string text, perr;
    std::vector<Release> rels;
    if (!read_file_at(run_dir.fd, "releases.json", &text, kMaxListBytes) || !parse_releases(text, &rels, nullptr, &perr)) {
        *answer = fail(Code::BadMetadata, "The list of releases could not be read (" + perr + "). Nothing was changed.");
        return false;
    }
    const Release *best = select_update(rels, cur, cfg.channel);
    if (!best) { *answer = fail(Code::UpToDate, "You are up to date (" + cfg.current_version + ")."); return false; }

    const std::string base = cfg.download_base + "/" + cfg.repo + "/releases/download/" + best->tag + "/";
    const std::string sums_path = run_dir.path + "/SHA256SUMS";
    const std::string sig_path = run_dir.path + "/SHA256SUMS.sig";
    fr = cfg.fetcher->get(base + kSumsAsset, sums_path, kMaxSumsBytes, false);
    if (fr.status != FetchStatus::Ok) { *answer = fetch_failure(fr, std::string(kSumsAsset)); return false; }
    fr = cfg.fetcher->get(base + kSigAsset, sig_path, 64, false);
    if (fr.status != FetchStatus::Ok) { *answer = fetch_failure(fr, std::string(kSigAsset)); return false; }
    std::string sums, sig;
    if (!read_file_at(run_dir.fd, "SHA256SUMS", &sums, kMaxSumsBytes) || !read_file_at(run_dir.fd, "SHA256SUMS.sig", &sig, 64)) {
        *answer = fail(Code::BadSums, "The checksum files could not be read.");
        return false;
    }

    const VerifyResult vr = verify_release_sums(cfg.keys, sums, sig, best->tag, best->prerelease, &v->sums);
    switch (vr.status) {
        case VerifyStatus::Ok: break;
        case VerifyStatus::NoKeys: *answer = fail(Code::NoKeys, vr.detail); return false;
        case VerifyStatus::BadSignatureLength:
        case VerifyStatus::BadSignature:
            *answer = fail(Code::BadSignature, "The release " + best->tag + " is not signed by a trusted key (" + vr.detail + "). It was not installed."); return false;
        case VerifyStatus::BadSums: *answer = fail(Code::BadSums, "The signed checksum file of " + best->tag + " is malformed (" + vr.detail + "). It was not installed."); return false;
        case VerifyStatus::TagMismatch: *answer = fail(Code::TagMismatch, "The signed checksum file does not belong to " + best->tag + " (" + vr.detail + "). It was not installed."); return false;
        case VerifyStatus::PrereleaseMismatch: *answer = fail(Code::PrereleaseMismatch, "The release " + best->tag + " is marked differently from its signed checksum file (" + vr.detail + "). It was not installed."); return false;
    }
    v->rel = *best;
    return true;
}

Outcome build_available_outcome(const Config &cfg, const Verified &v) {
    Outcome o;
    o.code = Code::UpdateAvailable;
    o.tag = v.rel.tag;
    o.prerelease = v.rel.prerelease;
    o.asset = appimage_asset_name(v.rel.tag);
    const SumsEntry *e = v.sums.find(o.asset);
    if (!e) return fail(Code::BadSums, "The signed checksum file of " + v.rel.tag + " does not list the AppImage. It was not installed.");
    o.sha256 = e->sha256;
    if (const Asset *a = v.rel.find(o.asset)) o.size = a->size;   // informational only; apply() never trusts API size for caps or validation
    o.message = "Version " + v.rel.tag + (v.rel.prerelease ? " (release candidate)" : "") + " is available; you have " + cfg.current_version + ".";
    return o;
}

}  // namespace

std::string disabled_reason(const std::function<const char *(const char *)> &g) {
    auto set = [&](const char *n) { const char *v = g(n); return v && *v; };
    if (set("RECOMPLAUNCHER") || set("RECOMPLAUNCHER_DATA")) return "Updates are managed by RecompLauncher for this install.";
    if (const char *d = g("SNAP_UPDATE_DISABLE")) if (*d && std::strcmp(d, "0") != 0) return "Updates are turned off (SNAP_UPDATE_DISABLE).";
    return "";
}

Outcome check(const Config &cfg) {
    DirLock work_lock;
    Outcome o;
    if (!prepare_work_dir(cfg, nullptr, &work_lock, &o)) return o;
    Verified v;
    if (!find_verified_locked(cfg, &v, &o)) return o;
    return build_available_outcome(cfg, v);
}

Outcome apply(const Config &cfg) {
    struct stat st;
    if (cfg.appimage_path.empty() || ::lstat(cfg.appimage_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        return fail(Code::NotInstallable, "This copy of the game is not running from an AppImage file that can be replaced (APPIMAGE is not set to a regular file), so it cannot update itself.");
    }
    const std::string target_dir = dir_of(cfg.appimage_path);
    DirLock target_lock;
    std::string lerr;
    const LockStatus tls = acquire_dir_lock(target_dir, false, &target_lock, &lerr);
    if (tls == LockStatus::Busy) {
        return fail(Code::Busy, "Another update operation is already running. Wait for it to finish and try again.");
    }
    if (tls != LockStatus::Ok) {
        return fail(Code::NotInstallable, "Cannot access the AppImage folder (" + lerr + "). Nothing was changed.");
    }
    const uid_t euid = cfg.faults.euid_override == (uid_t)-1 ? ::geteuid() : cfg.faults.euid_override;
    const std::string target_base = base_of(cfg.appimage_path);
    {
        // Decisions are made on the locked fd (fstat/fstatat), never on the path again.
        std::string why;
        if (!install_dir_is_safe(target_lock.fd, euid, &why)) {
            return fail(Code::NotInstallable, "The folder " + target_dir + " is not safe to update in: " + why + ". Nothing was changed.");
        }
        struct stat tst;
        if (::fstatat(target_lock.fd, target_base.c_str(), &tst, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(tst.st_mode)) {
            return fail(Code::NotInstallable, cfg.appimage_path + " is not a regular file. Nothing was changed.");
        }
        if (!owned_file_is_safe(tst, euid, &why)) {
            return fail(Code::NotInstallable, cfg.appimage_path + " " + why + ", so it is not updated. Nothing was changed.");
        }
        if (::faccessat(target_lock.fd, ".", W_OK | X_OK, AT_EACCESS) != 0) {
            return fail(Code::NotInstallable, "cannot write to " + target_dir + ". Nothing was changed.");
        }
        // Finish or undo an update that a crash or power loss interrupted, THEN remove abandoned staging folders.
        const InstallResult rr = recover_and_cleanup_locked(target_lock.fd, target_base, euid);
        if (rr.status != InstallStatus::Ok) {
            return fail(Code::InstallFailed, "An earlier update was interrupted and could not be sorted out automatically: " + rr.detail);
        }
    }

    DirLock work_lock;
    Outcome o;
    if (!prepare_work_dir(cfg, &target_lock, &work_lock, &o)) return o;

    Verified v;
    if (!find_verified_locked(cfg, &v, &o)) return o;
    o = build_available_outcome(cfg, v);
    if (o.code != Code::UpdateAvailable) return o;

    Version cur;
    parse_version(cfg.current_version, &cur);

    // Stage the downloaded AppImage inside a private mode-0700 directory on the target's filesystem so renameat(2) is atomic and
    // untrusted local users cannot swap or tamper with the file between verification and installation.
    ScopedPrivateDir stage_dir;
    std::string serr;
    if (!stage_dir.create_at(target_lock.fd, target_dir, "." + base_of(cfg.appimage_path) + ".stage.", &serr)) {
        return fail(Code::InstallFailed, "Cannot create the staging folder (" + serr + "). Nothing was changed.");
    }
    if (cfg.faults.crash_at == 1) ::raise(SIGKILL);   // tests only: killed right after the staging folder was created

    const std::string staged_path = stage_dir.path + "/appimage";
    // Always use the strict hard maximum kMaxAppImageBytes instead of trusting the unsigned GitHub API `size` field.
    const FetchResult fr = cfg.fetcher->get(cfg.download_base + "/" + cfg.repo + "/releases/download/" + o.tag + "/" + o.asset, staged_path, kMaxAppImageBytes, false);
    if (fr.status != FetchStatus::Ok) return fetch_failure(fr, o.asset);

    // Open the staged artifact ONCE with O_NOFOLLOW; verify SHA-256, ELF/AppImage magic, fchmod, and fsync on this exact fd.
    const int staged_fd = ::openat(stage_dir.fd, "appimage", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (staged_fd < 0) {
        return fail(Code::DownloadFailed, "The downloaded file could not be read back. Nothing was changed.");
    }
    struct FdGuard {
        int fd;
        ~FdGuard() { if (fd >= 0) ::close(fd); }
    } fd_guard{staged_fd};

    struct stat sst;
    if (::fstat(staged_fd, &sst) != 0 || !S_ISREG(sst.st_mode) || sst.st_uid != ::geteuid()) {
        return fail(Code::DownloadFailed, "The downloaded file failed safety checks. Nothing was changed.");
    }

    std::string hex;
    uint64_t size = 0;
    if (!sha256_fd(staged_fd, &hex, &size)) {
        return fail(Code::DownloadFailed, "The downloaded file could not be read back. Nothing was changed.");
    }
    if (size == 0 || size > kMaxAppImageBytes) {
        return fail(Code::DownloadFailed, "The downloaded AppImage has an unusable size, so it was not installed. Nothing was changed.");
    }
    if (hex != o.sha256) {
        return fail(Code::ChecksumMismatch, "The downloaded AppImage does not match its signed checksum, so it was not installed. Nothing was changed.");
    }

    const InstallResult ir = install_update_from_stage(cfg.appimage_path, target_lock.fd, stage_dir.fd, "appimage", staged_fd, o.tag, version_tag(cur), cfg.faults);
    switch (ir.status) {
        case InstallStatus::Ok:
            o.code = Code::Installed;
            o.size = size;
            o.message = "Updated to " + o.tag + ". The previous version is kept as " + previous_path(cfg.appimage_path) + "; `update-rollback` puts it back. Restart the game to use the new version. Saves and settings were not touched.";
            return o;
        case InstallStatus::Unconfirmed: return fail(Code::Unconfirmed, ir.detail);
        case InstallStatus::Busy: return fail(Code::Busy, "Another update operation is already running. Wait for it to finish and try again.");
        case InstallStatus::NotWritable:
        case InstallStatus::UnsafeLocation:
        case InstallStatus::NotRegularFile: return fail(Code::NotInstallable, ir.detail + ". Nothing was changed.");
        case InstallStatus::NeedsRecovery: return fail(Code::InstallFailed, "An earlier update was interrupted and could not be sorted out automatically: " + ir.detail);
        case InstallStatus::PostSwap:
            return fail(Code::InstallFailed, "The new version may already be installed, but the update could not be fully confirmed (" + ir.detail +
                                             "). The next `update-apply` or `update-rollback` completes the recovery automatically; `update-rollback` returns to the previous version.");
        default: return fail(Code::InstallFailed, "The update could not be installed (" + ir.detail + "). The installed version was left as it was.");
    }
}

Outcome rollback(const Config &cfg) {
    if (cfg.appimage_path.empty()) return fail(Code::NotInstallable, "This copy of the game is not running from an AppImage file, so there is nothing to roll back.");
    const InstallResult ir = rollback_update(cfg.appimage_path, cfg.faults);
    if (ir.status == InstallStatus::Ok) { Outcome o; o.code = Code::RolledBack; o.message = "Went back to the previous version. Restart the game to use it."; return o; }
    if (ir.status == InstallStatus::NoPrevious) return fail(Code::NoPrevious, ir.detail + ".");
    if (ir.status == InstallStatus::Busy) return fail(Code::Busy, "Another update operation is already running. Wait for it to finish and try again.");
    if (ir.status == InstallStatus::NotWritable || ir.status == InstallStatus::NotRegularFile || ir.status == InstallStatus::UnsafeLocation) return fail(Code::NotInstallable, ir.detail + ".");
    if (ir.status == InstallStatus::NeedsRecovery) return fail(Code::InstallFailed, "An earlier update was interrupted and could not be sorted out automatically: " + ir.detail);
    if (ir.status == InstallStatus::PostSwap)
        return fail(Code::InstallFailed, "The previous version may already be back in place, but the rollback could not be fully confirmed (" + ir.detail +
                                         "). The next `update-rollback` or `update-apply` completes the recovery automatically.");
    return fail(Code::InstallFailed, "Could not go back (" + ir.detail + "). The installed version was left as it was.");
}

}  // namespace snap_update
