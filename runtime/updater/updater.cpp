// SPDX-License-Identifier: MIT
#include "updater.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

#include "../util/sha256.h"

namespace snap_update {
namespace {

constexpr uint64_t kMaxListBytes = 4u << 20;
constexpr uint64_t kMaxAppImageBytes = 1ull << 30;

Outcome fail(Code c, const std::string &m) { Outcome o; o.code = c; o.message = m; return o; }

bool read_file(const std::string &p, std::string *out, size_t max) {
    std::FILE *f = std::fopen(p.c_str(), "rb");
    if (!f) return false;
    std::string s;
    char b[1 << 14];
    size_t n;
    while ((n = std::fread(b, 1, sizeof b, f)) > 0) { s.append(b, n); if (s.size() > max) { std::fclose(f); return false; } }
    const bool ok = !std::ferror(f);
    std::fclose(f);
    if (ok) *out = std::move(s);
    return ok;
}

bool make_dirs(const std::string &d) {
    for (size_t i = 1; i <= d.size(); i++) {
        if (i == d.size() || d[i] == '/') {
            const std::string p = d.substr(0, i);
            if (::mkdir(p.c_str(), 0700) != 0 && errno != EEXIST) return false;
        }
    }
    return true;
}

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

// Steps 1-3. On success fills `v`; otherwise the returned Outcome is the answer (UpToDate included).
bool find_verified(const Config &cfg, Verified *v, Outcome *answer) {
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
    if (cfg.work_dir.empty() || !make_dirs(cfg.work_dir)) { *answer = fail(Code::DownloadFailed, "Cannot create the update work folder."); return false; }

    const std::string list_path = cfg.work_dir + "/releases.json";
    ::unlink(list_path.c_str());
    FetchResult fr = cfg.fetcher->get(cfg.api_base + "/repos/" + cfg.repo + "/releases?per_page=30", list_path, kMaxListBytes, true);
    if (fr.status != FetchStatus::Ok) { *answer = fetch_failure(fr, "the list of releases"); return false; }
    std::string text, perr;
    std::vector<Release> rels;
    if (!read_file(list_path, &text, kMaxListBytes) || !parse_releases(text, &rels, nullptr, &perr)) {
        *answer = fail(Code::BadMetadata, "The list of releases could not be read (" + perr + "). Nothing was changed.");
        return false;
    }
    const Release *best = select_update(rels, cur, cfg.channel);
    if (!best) { *answer = fail(Code::UpToDate, "You are up to date (" + cfg.current_version + ")."); return false; }

    const std::string base = cfg.download_base + "/" + cfg.repo + "/releases/download/" + best->tag + "/";
    const std::string sums_path = cfg.work_dir + "/SHA256SUMS", sig_path = cfg.work_dir + "/SHA256SUMS.sig";
    ::unlink(sums_path.c_str());
    ::unlink(sig_path.c_str());
    fr = cfg.fetcher->get(base + kSumsAsset, sums_path, kMaxSumsBytes, false);
    if (fr.status != FetchStatus::Ok) { *answer = fetch_failure(fr, std::string(kSumsAsset)); return false; }
    fr = cfg.fetcher->get(base + kSigAsset, sig_path, 64, false);
    if (fr.status != FetchStatus::Ok) { *answer = fetch_failure(fr, std::string(kSigAsset)); return false; }
    std::string sums, sig;
    if (!read_file(sums_path, &sums, kMaxSumsBytes) || !read_file(sig_path, &sig, 64)) { *answer = fail(Code::BadSums, "The checksum files could not be read."); return false; }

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

}  // namespace

std::string disabled_reason(const std::function<const char *(const char *)> &g) {
    auto set = [&](const char *n) { const char *v = g(n); return v && *v; };
    if (set("RECOMPLAUNCHER") || set("RECOMPLAUNCHER_DATA")) return "Updates are managed by RecompLauncher for this install.";
    if (const char *d = g("SNAP_UPDATE_DISABLE")) if (*d && std::strcmp(d, "0") != 0) return "Updates are turned off (SNAP_UPDATE_DISABLE).";
    return "";
}

Outcome check(const Config &cfg) {
    Verified v;
    Outcome o;
    if (!find_verified(cfg, &v, &o)) return o;
    o.code = Code::UpdateAvailable;
    o.tag = v.rel.tag;
    o.prerelease = v.rel.prerelease;
    o.asset = appimage_asset_name(v.rel.tag);
    const SumsEntry *e = v.sums.find(o.asset);
    if (!e) return fail(Code::BadSums, "The signed checksum file of " + v.rel.tag + " does not list the AppImage. It was not installed.");
    o.sha256 = e->sha256;
    o.size = v.rel.find(o.asset)->size;
    o.message = "Version " + v.rel.tag + (v.rel.prerelease ? " (release candidate)" : "") + " is available; you have " + cfg.current_version + ".";
    return o;
}

Outcome apply(const Config &cfg) {
    struct stat st;
    if (cfg.appimage_path.empty() || ::lstat(cfg.appimage_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        return fail(Code::NotInstallable, "This copy of the game is not running from an AppImage file that can be replaced (APPIMAGE is not set to a regular file), so it cannot update itself.");
    }
    Outcome o = check(cfg);
    if (o.code != Code::UpdateAvailable) return o;
    if (o.size == 0 || o.size > kMaxAppImageBytes) return fail(Code::BadMetadata, "The release lists an unusable size for the AppImage. Nothing was changed.");

    Version cur;
    parse_version(cfg.current_version, &cur);
    const std::string staged = download_path(cfg.appimage_path);
    ::unlink(staged.c_str());
    const FetchResult fr = cfg.fetcher->get(cfg.download_base + "/" + cfg.repo + "/releases/download/" + o.tag + "/" + o.asset, staged, o.size, false);
    if (fr.status != FetchStatus::Ok) { ::unlink(staged.c_str()); return fetch_failure(fr, o.asset); }

    std::string hex;
    uint64_t size = 0;
    if (!snap_util::sha256_file(staged, &hex, &size)) { ::unlink(staged.c_str()); return fail(Code::DownloadFailed, "The downloaded file could not be read back. Nothing was changed."); }
    if (size != o.size) { ::unlink(staged.c_str()); return fail(Code::SizeMismatch, "The downloaded AppImage has the wrong size, so it was not installed. Nothing was changed."); }
    if (hex != o.sha256) { ::unlink(staged.c_str()); return fail(Code::ChecksumMismatch, "The downloaded AppImage does not match its signed checksum, so it was not installed. Nothing was changed."); }

    const InstallResult ir = install_update(cfg.appimage_path, staged, o.tag, version_tag(cur), cfg.faults);
    switch (ir.status) {
        case InstallStatus::Ok:
            o.code = Code::Installed;
            o.message = "Updated to " + o.tag + ". The previous version is kept as " + previous_path(cfg.appimage_path) + "; `--update-rollback` puts it back. Restart the game to use the new version. Saves and settings were not touched.";
            return o;
        case InstallStatus::Unconfirmed: return fail(Code::Unconfirmed, ir.detail);
        case InstallStatus::NotWritable:
        case InstallStatus::NotRegularFile: return fail(Code::NotInstallable, ir.detail + ". Nothing was changed.");
        default: return fail(Code::InstallFailed, "The update could not be installed (" + ir.detail + "). The installed version was left as it was.");
    }
}

Outcome rollback(const Config &cfg) {
    if (cfg.appimage_path.empty()) return fail(Code::NotInstallable, "This copy of the game is not running from an AppImage file, so there is nothing to roll back.");
    const InstallResult ir = rollback_update(cfg.appimage_path);
    if (ir.status == InstallStatus::Ok) { Outcome o; o.code = Code::RolledBack; o.message = "Went back to the previous version. Restart the game to use it."; return o; }
    if (ir.status == InstallStatus::NoPrevious) return fail(Code::NoPrevious, ir.detail + ".");
    return fail(Code::InstallFailed, "Could not go back (" + ir.detail + "). The installed version was left as it was.");
}

}  // namespace snap_update
