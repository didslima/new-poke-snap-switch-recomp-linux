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

namespace snap_update {
namespace {

bool is_exec_file(const std::string &p) {
    struct stat st;
    return !p.empty() && ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(p.c_str(), X_OK) == 0;
}

}  // namespace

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
    const std::string part = dest + ".part";
    ::unlink(part.c_str());
    std::vector<std::string> a = {curl_, "--fail", "--silent", "--show-error", "--location", "--max-redirs", "5",
                                  "--proto", allow_http_ ? "=http,https" : "=https", "--proto-redir", allow_http_ ? "=http,https" : "=https",
                                  "--connect-timeout", "20", "--max-time", std::to_string(timeout_s_), "--max-filesize", std::to_string(max_bytes),
                                  "--user-agent", "snap-recomp-linux-updater", "--output", part};
    if (accept_json) { a.push_back("--header"); a.push_back("Accept: application/vnd.github+json"); }
    a.push_back("--");
    a.push_back(url);
    std::vector<char *> argv;
    for (std::string &s : a) argv.push_back(s.data());
    argv.push_back(nullptr);

    int errpipe[2];
    if (::pipe2(errpipe, O_CLOEXEC) != 0) { r.status = FetchStatus::Io; r.detail = std::strerror(errno); return r; }
    const pid_t pid = ::fork();
    if (pid < 0) { r.status = FetchStatus::Io; r.detail = std::strerror(errno); ::close(errpipe[0]); ::close(errpipe[1]); return r; }
    if (pid == 0) {
        ::dup2(errpipe[1], 2);
        const int nul = ::open("/dev/null", O_RDWR);
        if (nul >= 0) { ::dup2(nul, 0); ::dup2(nul, 1); }
        ::execv(argv[0], argv.data());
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
        ::unlink(part.c_str());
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
    if (::stat(part.c_str(), &st) != 0) { r.status = FetchStatus::Io; r.detail = "curl wrote no file"; return r; }
    if ((uint64_t)st.st_size > max_bytes) { ::unlink(part.c_str()); r.status = FetchStatus::TooLarge; return r; }
    const int fd = ::open(part.c_str(), O_RDONLY);
    if (fd >= 0) { ::fsync(fd); ::close(fd); }
    if (::rename(part.c_str(), dest.c_str()) != 0) { r.status = FetchStatus::Io; r.detail = std::strerror(errno); ::unlink(part.c_str()); return r; }
    r.status = FetchStatus::Ok;
    return r;
}

}  // namespace snap_update
