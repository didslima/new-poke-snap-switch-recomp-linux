// SPDX-License-Identifier: MIT
#include "fetch.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <vector>

extern char **environ;

namespace snap_update {
namespace {

bool is_exec_file(const std::string &p) {
    struct stat st;
    return !p.empty() && ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(p.c_str(), X_OK) == 0;
}

std::string dir_of(const std::string &p) {
    const size_t s = p.rfind('/');
    return s == std::string::npos ? "." : (s == 0 ? "/" : p.substr(0, s));
}

std::string base_of(const std::string &p) {
    const size_t s = p.rfind('/');
    return s == std::string::npos ? p : p.substr(s + 1);
}

std::string env_str(const char *name) {
    const char *v = std::getenv(name);
    return (v && *v) ? std::string(v) : std::string();
}

// Builds a sanitized child environment vector before fork() so execve() is async-signal-safe and host curl does not see AppImage's LD_LIBRARY_PATH.
std::vector<std::string> build_curl_env_strings() {
    const bool has_orig = env_str("SNAP_ORIG_LD_LIBRARY_PATH_SET") == "1";
    const std::string orig_ld = env_str("SNAP_ORIG_LD_LIBRARY_PATH");
    const std::string cur_ld = env_str("LD_LIBRARY_PATH");
    const std::string appdir = env_str("APPDIR");
    const std::string clean_ld = sanitize_ld_library_path(cur_ld, appdir, has_orig, orig_ld);

    std::vector<std::string> out;
    if (environ) {
        for (char **e = environ; *e; ++e) {
            if (std::strncmp(*e, "LD_LIBRARY_PATH=", 16) == 0) continue;
            out.emplace_back(*e);
        }
    }
    if (!clean_ld.empty()) out.push_back("LD_LIBRARY_PATH=" + clean_ld);
    return out;
}

}  // namespace

std::string sanitize_ld_library_path(const std::string &ld_path, const std::string &appdir, bool has_orig, const std::string &orig_ld_path) {
    std::string norm_appdir = appdir;
    while (norm_appdir.size() > 1 && norm_appdir.back() == '/') norm_appdir.pop_back();
    const std::string &src = has_orig ? orig_ld_path : ld_path;
    std::string out;
    size_t pos = 0;
    while (pos <= src.size()) {
        size_t c = src.find(':', pos);
        if (c == std::string::npos) c = src.size();
        std::string seg = src.substr(pos, c - pos);
        pos = c + 1;
        if (seg.empty()) continue;
        std::string norm_seg = seg;
        while (norm_seg.size() > 1 && norm_seg.back() == '/') norm_seg.pop_back();
        if (!norm_appdir.empty() &&
            (norm_seg == norm_appdir ||
             (norm_seg.size() > norm_appdir.size() && norm_seg.compare(0, norm_appdir.size(), norm_appdir) == 0 && norm_seg[norm_appdir.size()] == '/'))) {
            continue;
        }
        if (!out.empty()) out.push_back(':');
        out += seg;
    }
    return out;
}

std::string CurlFetcher::find_curl() {
    if (const char *e = std::getenv("SNAP_CURL_BIN")) {
        if (*e) return is_exec_file(e) ? e : "";   // an explicit choice that does not work is an error, not a reason to look elsewhere
    }
    for (const char *p : {"/usr/bin/curl", "/bin/curl"}) if (is_exec_file(p)) return p;
    if (const char *path = std::getenv("PATH")) {
        std::string s = path;
        size_t pos = 0;
        while (pos <= s.size()) {
            size_t c = s.find(':', pos);
            if (c == std::string::npos) c = s.size();
            const std::string dir = s.substr(pos, c - pos);
            if (!dir.empty() && dir[0] == '/' && is_exec_file(dir + "/curl")) return dir + "/curl";
            pos = c + 1;
        }
    }
    return "";
}

CurlFetcher::CurlFetcher(std::string curl_path, bool allow_http, int total_timeout_s)
    : curl_(curl_path.empty() ? find_curl() : std::move(curl_path)), allow_http_(allow_http), timeout_s_(total_timeout_s) {}

FetchResult CurlFetcher::get(const std::string &url, const std::string &dest, uint64_t max_bytes, bool accept_json) {
    FetchResult r;
    if (curl_.empty() || !is_exec_file(curl_)) { r.status = FetchStatus::NoCurl; r.detail = "curl was not found"; return r; }
    if (dest.empty()) { r.status = FetchStatus::Io; r.detail = "empty destination path"; return r; }

    struct stat dst_st;
    if (::lstat(dest.c_str(), &dst_st) == 0 && !S_ISREG(dst_st.st_mode)) {
        r.status = FetchStatus::Io;
        r.detail = "refusing to overwrite a symlink or non-regular destination";
        return r;
    }

    // Create an exclusive 0600 temporary file via mkstemp() (O_CREAT | O_EXCL, never follows symlinks) and direct curl's stdout to this fd
    // instead of passing a predictable `--output` path.
    std::string tmpl = dir_of(dest) + "/." + base_of(dest) + ".part.XXXXXX";
    std::vector<char> tmpl_buf(tmpl.begin(), tmpl.end());
    tmpl_buf.push_back('\0');
    const int raw_tmp_fd = ::mkstemp(tmpl_buf.data());
    if (raw_tmp_fd < 0) { r.status = FetchStatus::Io; r.detail = std::strerror(errno); return r; }
    const std::string tmp_path(tmpl_buf.data());
    // Ensure tmp_fd >= 3 so dup2(..., 1/2) in the child cannot clobber it if stdio descriptors were closed.
    int tmp_fd = raw_tmp_fd;
    if (tmp_fd <= 2) {
        tmp_fd = ::fcntl(raw_tmp_fd, F_DUPFD_CLOEXEC, 3);
        ::close(raw_tmp_fd);
        if (tmp_fd < 0) {
            ::unlink(tmp_path.c_str());
            r.status = FetchStatus::Io;
            r.detail = std::strerror(errno);
            return r;
        }
    } else {
        (void)::fcntl(tmp_fd, F_SETFD, FD_CLOEXEC);
    }

    struct stat tmp_st;
    if (::fstat(tmp_fd, &tmp_st) != 0 || !S_ISREG(tmp_st.st_mode) || tmp_st.st_uid != ::geteuid()) {
        ::close(tmp_fd);
        ::unlink(tmp_path.c_str());
        r.status = FetchStatus::Io;
        r.detail = "temporary download file failed ownership check";
        return r;
    }

    // `-q` MUST be the first argument so curl never reads user ~/.curlrc / $CURL_HOME/.curlrc.
    std::vector<std::string> a = {curl_, "-q", "--fail", "--silent", "--show-error", "--location", "--max-redirs", "5",
                                  "--proto", allow_http_ ? "=http,https" : "=https", "--proto-redir", allow_http_ ? "=http,https" : "=https",
                                  "--connect-timeout", "20", "--max-time", std::to_string(timeout_s_), "--max-filesize", std::to_string(max_bytes),
                                  "--user-agent", "snap-recomp-linux-updater"};
    if (accept_json) { a.push_back("--header"); a.push_back("Accept: application/vnd.github+json"); }
    a.push_back("--");
    a.push_back(url);
    std::vector<char *> argv;
    for (std::string &s : a) argv.push_back(s.data());
    argv.push_back(nullptr);

    std::vector<std::string> env_strings = build_curl_env_strings();
    std::vector<char *> envp;
    for (std::string &s : env_strings) envp.push_back(s.data());
    envp.push_back(nullptr);

    int errpipe[2];
    if (::pipe2(errpipe, O_CLOEXEC) != 0) {
        ::close(tmp_fd);
        ::unlink(tmp_path.c_str());
        r.status = FetchStatus::Io;
        r.detail = std::strerror(errno);
        return r;
    }
    if (errpipe[1] <= 2) {
        const int moved = ::fcntl(errpipe[1], F_DUPFD_CLOEXEC, 3);
        ::close(errpipe[1]);
        if (moved < 0) {
            ::close(errpipe[0]);
            ::close(tmp_fd);
            ::unlink(tmp_path.c_str());
            r.status = FetchStatus::Io;
            r.detail = std::strerror(errno);
            return r;
        }
        errpipe[1] = moved;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        r.status = FetchStatus::Io;
        r.detail = std::strerror(errno);
        ::close(errpipe[0]);
        ::close(errpipe[1]);
        ::close(tmp_fd);
        ::unlink(tmp_path.c_str());
        return r;
    }
    if (pid == 0) {
        ::dup2(errpipe[1], 2);
        ::dup2(tmp_fd, 1);
        const int nul = ::open("/dev/null", O_RDONLY);
        if (nul >= 0) {
            ::dup2(nul, 0);
            if (nul > 2) ::close(nul);
        }
        ::execve(argv[0], argv.data(), envp.data());
        ::_exit(127);
    }
    ::close(errpipe[1]);
    std::string msg;
    char buf[512];
    ssize_t n;
    while ((n = ::read(errpipe[0], buf, sizeof buf)) > 0) if (msg.size() < 2048) msg.append(buf, (size_t)n);
    ::close(errpipe[0]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r')) msg.pop_back();
    r.detail = msg;
    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (code != 0) {
        ::close(tmp_fd);
        ::unlink(tmp_path.c_str());
        switch (code) {
            case 127: r.status = FetchStatus::NoCurl; break;
            case 22: {   // --fail: "The requested URL returned error: 404"
                r.status = FetchStatus::HttpError;
                const size_t p = msg.find("error: ");
                if (p != std::string::npos) r.http_code = std::atoi(msg.c_str() + p + 7);
                break;
            }
            case 28: r.status = FetchStatus::Timeout; break;
            case 18: case 52: case 56: r.status = FetchStatus::Interrupted; break;
            case 63: r.status = FetchStatus::TooLarge; break;
            case 23: r.status = FetchStatus::Io; break;
            default: r.status = FetchStatus::Network; break;
        }
        return r;
    }
    struct stat st;
    if (::fstat(tmp_fd, &st) != 0) {
        ::close(tmp_fd);
        ::unlink(tmp_path.c_str());
        r.status = FetchStatus::Io;
        r.detail = "curl wrote no file";
        return r;
    }
    if ((uint64_t)st.st_size > max_bytes) {
        ::close(tmp_fd);
        ::unlink(tmp_path.c_str());
        r.status = FetchStatus::TooLarge;
        return r;
    }
    const bool flush_ok = ::fsync(tmp_fd) == 0;
    const bool close_ok = ::close(tmp_fd) == 0;
    if (!flush_ok || !close_ok) {
        r.status = FetchStatus::Io;
        r.detail = std::strerror(errno);
        ::unlink(tmp_path.c_str());
        return r;
    }
    if (::lstat(dest.c_str(), &dst_st) == 0 && !S_ISREG(dst_st.st_mode)) {
        ::unlink(tmp_path.c_str());
        r.status = FetchStatus::Io;
        r.detail = "refusing to overwrite a symlink or non-regular destination";
        return r;
    }
    if (::rename(tmp_path.c_str(), dest.c_str()) != 0) {
        r.status = FetchStatus::Io;
        r.detail = std::strerror(errno);
        ::unlink(tmp_path.c_str());
        return r;
    }
    r.status = FetchStatus::Ok;
    return r;
}

}  // namespace snap_update
