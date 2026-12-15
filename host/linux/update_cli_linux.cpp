// SPDX-License-Identifier: MIT
#include "update_cli_linux.h"

#include <unistd.h>

#include <cstdlib>
#include <cstring>

#include "../../runtime/updater/updater.h"

namespace snap_linux {
namespace {

std::string env_or(const char *n, const std::string &def = "") { const char *v = std::getenv(n); return v && *v ? v : def; }

const char *running_version() {
#ifdef SNAP_LINUX_PORT_VERSION
    return SNAP_LINUX_PORT_VERSION;
#else
    return "";
#endif
}

// $XDG_CACHE_HOME/SnapRecomp/update (a cache: it holds nothing that matters between runs)
std::string work_dir() {
    std::string base = env_or("XDG_CACHE_HOME");
    if (base.empty()) {
        const std::string home = env_or("HOME");
        if (home.empty()) return "";
        base = home + "/.cache";
    }
    return base + "/SnapRecomp/update";
}

}  // namespace

bool is_update_command(const std::string &c) { return c == "update-check" || c == "update-apply" || c == "update-rollback" || c == "update-status"; }

int run_update_command(const std::string &cmd, std::FILE *out, std::FILE *err) {
    using namespace snap_update;
    const std::string why_off = disabled_reason([](const char *n) { return std::getenv(n); });
    snap_update::Config cfg;
    cfg.keys = embedded_keys();
    cfg.current_version = running_version();
    cfg.channel = env_or("SNAP_UPDATE_CHANNEL", "stable") == "testing" ? Channel::Testing : Channel::Stable;
    cfg.appimage_path = env_or("APPIMAGE");
    cfg.work_dir = work_dir();

    if (cmd == "update-status") {
        CurlFetcher probe;
        std::fprintf(out, "version:      %s\n", cfg.current_version.empty() ? "(development build)" : cfg.current_version.c_str());
        std::fprintf(out, "channel:      %s\n", cfg.channel == Channel::Testing ? "testing (release candidates included)" : "stable");
        std::fprintf(out, "appimage:     %s\n", cfg.appimage_path.empty() ? "(not running from an AppImage)" : cfg.appimage_path.c_str());
        std::fprintf(out, "curl:         %s\n", probe.available() ? probe.path().c_str() : "not found (updates need it)");
        std::fprintf(out, "signing keys: %s\n", cfg.keys.any() ? (cfg.keys.set[0] && cfg.keys.set[1] ? "current and next" : "one key") : "none in this build (updates are off)");
        std::fprintf(out, "managed:      %s\n", why_off.empty() ? "no" : why_off.c_str());
        if (!cfg.appimage_path.empty()) {
            const InstallState s = read_install_state(cfg.appimage_path);
            std::fprintf(out, "previous:     %s\n", s.has_previous ? previous_path(cfg.appimage_path).c_str() : "none");
            if (s.pending) std::fprintf(out, "pending:      update to %s installed, not run yet\n", s.pending_tag.c_str());
            else if (s.pending_unsafe) std::fprintf(out, "pending:      unsafe (symlink, other owner, writable by others, or damaged; updates blocked)\n");
        }
        return 0;
    }
    if (!why_off.empty()) { std::fprintf(err, "update: %s\n", why_off.c_str()); return 3; }

    if (cmd == "update-rollback") {
        const Outcome o = rollback(cfg);
        std::fprintf(o.ok() ? out : err, "update: %s\n", o.message.c_str());
        return o.ok() ? 0 : 1;
    }

    CurlFetcher fetcher;
    cfg.fetcher = &fetcher;
    const Outcome o = cmd == "update-apply" ? apply(cfg) : check(cfg);
    std::fprintf(o.ok() ? out : err, "update: %s\n", o.message.c_str());
    if (o.code == Code::BadVersion || o.code == Code::NoKeys || o.code == Code::NotInstallable) return 3;
    if (!o.ok()) return 1;
    return o.code == Code::UpdateAvailable ? 10 : 0;
}

}  // namespace snap_linux
