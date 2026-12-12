// SPDX-License-Identifier: MIT
// HTTP through the system `curl` executable (the same approach as the other recomp ports), run directly with an argument vector, never through a shell.
// HTTPS only (and HTTPS-only redirects) unless a test asks for http; a size cap; connection and total timeouts; the output is written to a ".part" file
// and renamed into place only when curl reports success, so an interrupted download never leaves a file under the final name.
#pragma once

#include <cstdint>
#include <string>

namespace snap_update {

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
