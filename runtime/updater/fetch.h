// SPDX-License-Identifier: MIT
// HTTP through the system `curl` executable (the same approach as the other recomp ports), run directly with an argument vector, never through a shell.
// `-q` disables user `.curlrc` files; AppImage `LD_LIBRARY_PATH` entries are stripped/restored for the child curl process; HTTPS only (and HTTPS-only
// redirects) unless a test asks for http; a size cap; connection and total timeouts; the output is written directly to an exclusive mkstemp(3) file
// descriptor (mode 0600, never following symlinks) and renamed into place only when curl reports success.
#pragma once

#include <cstdint>
#include <string>

namespace snap_update {

// Computes the sanitized LD_LIBRARY_PATH value for a child host tool (such as curl) so AppImage-bundled libraries never interfere with it.
// If `has_orig` is true (saved by scripts/AppRun before prepending $APPDIR/usr/lib), restores `orig_ld_path`; otherwise starts from `ld_path`.
// Any segment equal to or inside `appdir` (and any empty segment) is removed. An empty return string means LD_LIBRARY_PATH should be unset.
std::string sanitize_ld_library_path(const std::string &ld_path, const std::string &appdir, bool has_orig, const std::string &orig_ld_path);

enum class FetchStatus { Ok, NoCurl, Network, Timeout, HttpError, Interrupted, TooLarge, Io };

struct FetchResult {
    FetchStatus status = FetchStatus::Io;
    int http_code = 0;   // when known (HttpError)
    std::string detail;  // curl's own message, for the log
};

class Fetcher {
public:
    virtual ~Fetcher() = default;
    // Downloads `url` to `dest` (replaced atomically), at most `max_bytes`. `accept_json` adds the GitHub API Accept header.
    virtual FetchResult get(const std::string &url, const std::string &dest, uint64_t max_bytes, bool accept_json) = 0;
};

class CurlFetcher : public Fetcher {
public:
    // curl_path empty: find it (find_curl). allow_http: only for tests against a local server.
    explicit CurlFetcher(std::string curl_path = "", bool allow_http = false, int total_timeout_s = 600);
    FetchResult get(const std::string &url, const std::string &dest, uint64_t max_bytes, bool accept_json) override;
    bool available() const { return !curl_.empty(); }
    const std::string &path() const { return curl_; }
    // $SNAP_CURL_BIN, then /usr/bin/curl, /bin/curl, then $PATH. "" when there is none.
    static std::string find_curl();

private:
    std::string curl_;
    bool allow_http_;
    int timeout_s_;
};

}  // namespace snap_update
