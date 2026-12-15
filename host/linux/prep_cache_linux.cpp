// SPDX-License-Identifier: MIT
#include "prep_cache_linux.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1u << 0)
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>

#include "hle/json_lite.h"
#include "util/sha256.h"

namespace fs = std::filesystem;

namespace snap_linux {
namespace {

constexpr uint64_t kMiB = 1ull << 20;
constexpr uint64_t kGiB = 1ull << 30;

bool is_safe_single_component(const std::string &s) {
    if (s.empty() || s == "." || s == ".." || s.size() > 255) return false;
    for (unsigned char c : s) {
        if (c < 0x20 || c == 0x7F || c == '/' || c == '\\') return false;
    }
    return true;
}

bool is_safe_rel_path(const std::string &rel) {
    if (rel.empty() || rel[0] == '/' || rel[0] == '\\') return false;
    size_t pos = 0;
    while (pos < rel.size()) {
        size_t slash = rel.find('/', pos);
        const std::string seg = (slash == std::string::npos) ? rel.substr(pos) : rel.substr(pos, slash - pos);
        if (!is_safe_single_component(seg)) return false;
        if (slash == std::string::npos) break;
        pos = slash + 1;
        if (pos == rel.size()) return false; // trailing slash
    }
    return true;
}

bool is_valid_sha256_hex(const std::string &s) {
    if (s.size() != 64) return false;
    for (unsigned char c : s) {
        if (!std::isxdigit(c)) return false;
    }
    return true;
}

bool parse_nonneg_u64(const hle::Json *v, uint64_t &out) {
    if (!v || v->type != hle::Json::Num) return false;
    const double d = v->num(-1.0);
    if (!std::isfinite(d) || d < 0.0 || d > static_cast<double>(std::numeric_limits<uint64_t>::max())) {
        return false;
    }
    out = static_cast<uint64_t>(d);
    return true;
}

bool parse_decimal_u64(const std::string &s, uint64_t &out) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if (!std::isdigit(c)) return false;
    }
    errno = 0;
    char *endp = nullptr;
    const unsigned long long v = std::strtoull(s.c_str(), &endp, 10);
    if (errno != 0 || !endp || *endp != '\0') return false;
    out = static_cast<uint64_t>(v);
    return true;
}

bool count_regular_files_strict(const fs::path &dir, uint64_t &count_out) {
    count_out = 0;
    std::error_code ec;
    if (!fs::is_directory(dir, ec) || ec) return false;
    for (auto it = fs::recursive_directory_iterator(dir, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const fs::file_status st = it->symlink_status(ec);
        if (ec) return false;
        if (fs::is_symlink(st)) return false;
        if (fs::is_regular_file(st)) ++count_out;
    }
    return !ec;
}

bool is_valid_aarch64_elf_header(const fs::path &p) {
    FILE *f = std::fopen(p.c_str(), "rb");
    if (!f) return false;
    uint8_t h[64]{};
    const size_t rd = std::fread(h, 1, sizeof(h), f);
    std::fclose(f);
    if (rd < sizeof(h)) return false;
    if (h[0] != 0x7F || h[1] != 'E' || h[2] != 'L' || h[3] != 'F') return false;
    if (h[4] != 2 || h[5] != 1) return false; // ELFCLASS64, ELFDATA2LSB
    uint16_t e_type = 0, e_machine = 0;
    std::memcpy(&e_type, h + 16, 2);
    std::memcpy(&e_machine, h + 18, 2);
    return (e_type == 3 || e_type == 2) && e_machine == 183; // ET_DYN/ET_EXEC, EM_AARCH64
}

void fsync_parent_dir(const fs::path &p) {
    const fs::path parent = p.parent_path();
    if (parent.empty()) return;
    const int dfd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        ::fsync(dfd);
        ::close(dfd);
    }
}

bool is_symlink_path(const fs::path &p) {
    struct stat st{};
    if (::lstat(p.c_str(), &st) != 0) return false;
    return S_ISLNK(st.st_mode);
}

bool tree_contains_symlink(const fs::path &root) {
    if (is_symlink_path(root)) return true;
    std::error_code ec;
    if (!fs::is_directory(root, ec) || ec) return false;
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->is_symlink(ec)) return true;
    }
    return false;
}

bool path_strictly_inside(const fs::path &child, const fs::path &root) {
    std::error_code ec;
    const fs::path c = fs::weakly_canonical(child, ec);
    if (ec) return false;
    const fs::path r = fs::weakly_canonical(root, ec);
    if (ec) return false;
    auto ci = c.begin();
    auto ri = r.begin();
    for (; ri != r.end(); ++ri, ++ci) {
        if (ci == c.end() || *ci != *ri) return false;
    }
    return ci != c.end();
}

bool write_text_atomic(const fs::path &dst, const std::string &content, std::string &err) {
    std::error_code ec;
    if (!dst.parent_path().empty()) {
        fs::create_directories(dst.parent_path(), ec);
        if (ec) {
            err = "cannot create directory \"" + dst.parent_path().string() + "\": " + ec.message();
            return false;
        }
    }
    static std::atomic<uint64_t> tmp_seq{0};
    const uint64_t seq = tmp_seq.fetch_add(1, std::memory_order_relaxed);
    const fs::path tmp = dst.string() + ".tmp." + std::to_string(static_cast<long>(::getpid())) + "." + std::to_string(seq);
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) {
        err = "cannot create \"" + tmp.string() + "\": " + std::strerror(errno);
        return false;
    }
    size_t off = 0;
    bool ok = true;
    while (off < content.size()) {
        const ssize_t w = ::write(fd, content.data() + off, content.size() - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            err = "cannot write \"" + tmp.string() + "\": " + std::strerror(errno);
            ok = false;
            break;
        }
        off += static_cast<size_t>(w);
    }
    if (ok && ::fsync(fd) != 0) {
        err = "cannot fsync \"" + tmp.string() + "\": " + std::strerror(errno);
        ok = false;
    }
    if (::close(fd) != 0 && ok) {
        err = "cannot close \"" + tmp.string() + "\": " + std::strerror(errno);
        ok = false;
    }
    if (!ok) {
        fs::remove(tmp, ec);
        return false;
    }
    fs::rename(tmp, dst, ec);
    if (ec) {
        fs::remove(tmp, ec);
        err = "cannot finalize \"" + dst.string() + "\": " + ec.message();
        return false;
    }
    fsync_parent_dir(dst);
    return true;
}

bool read_text_file(const fs::path &p, std::string &out, std::string &err) {
    std::ifstream in(p, std::ios::binary);
    if (!in.is_open()) {
        err = "cannot open \"" + p.string() + "\"";
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) {
        err = "error reading \"" + p.string() + "\"";
        return false;
    }
    out = ss.str();
    return true;
}

std::string serialize_receipt(const StageReceipt &r) {
    hle::Json j = hle::Json::object();
    j.set("pipeline_version", hle::Json::number(static_cast<double>(r.pipeline_version)));
    j.set("stage", hle::Json::string(r.stage));
    j.set("key", hle::Json::string(r.key));
    j.set("completed_at", hle::Json::number(static_cast<double>(r.completed_at ? r.completed_at : std::time(nullptr))));
    hle::Json arr = hle::Json::array();
    for (const auto &f : r.files) {
        hle::Json fj = hle::Json::object();
        fj.set("rel_path", hle::Json::string(f.rel_path));
        fj.set("size", hle::Json::number(static_cast<double>(f.size)));
        fj.set("sha256", hle::Json::string(f.sha256));
        arr.a.push_back(std::move(fj));
    }
    j.set("files", std::move(arr));
    hle::Json meta = hle::Json::object();
    std::vector<std::string> keys;
    keys.reserve(r.meta.size());
    for (const auto &kv : r.meta) keys.push_back(kv.first);
    std::sort(keys.begin(), keys.end());
    for (const auto &k : keys) meta.set(k, hle::Json::string(r.meta.at(k)));
    j.set("meta", std::move(meta));
    std::string dumped;
    hle::json_dump(j, dumped, 0);
    dumped.push_back('\n');
    return dumped;
}

bool parse_receipt(const std::string &text, StageReceipt &r, std::string &err) {
    hle::Json j;
    hle::JsonParser parser(text);
    if (!parser.parse(j, err) || j.type != hle::Json::Obj) {
        if (err.empty()) err = "stage receipt is not a JSON object";
        return false;
    }
    r = StageReceipt{};
    if (const auto *v = j.get("pipeline_version")) r.pipeline_version = static_cast<int>(v->num(0));
    if (const auto *v = j.get("stage")) r.stage = v->str();
    if (const auto *v = j.get("key")) r.key = v->str();
    if (const auto *v = j.get("completed_at")) r.completed_at = static_cast<int64_t>(v->num(0));
    if (const auto *files = j.get("files"); files && files->type == hle::Json::Arr) {
        for (const auto &item : files->a) {
            if (item.type != hle::Json::Obj) return false;
            StageFileRecord fr;
            if (const auto *p = item.get("rel_path")) fr.rel_path = p->str();
            if (!is_safe_rel_path(fr.rel_path)) return false;
            if (!parse_nonneg_u64(item.get("size"), fr.size) || fr.size == 0) return false;
            if (const auto *h = item.get("sha256")) fr.sha256 = h->str();
            if (!is_valid_sha256_hex(fr.sha256)) return false;
            r.files.push_back(std::move(fr));
        }
    }
    if (const auto *meta = j.get("meta"); meta && meta->type == hle::Json::Obj) {
        for (const auto &kv : meta->o) {
            r.meta[kv.first] = kv.second.str();
        }
    }
    return r.pipeline_version == kPrepPipelineVersion &&
           is_safe_single_component(r.stage) &&
           is_safe_single_component(r.key);
}

void safe_remove_inside_cache(const fs::path &cache_root, const fs::path &target) {
    std::error_code ec;
    if (is_symlink_path(cache_root) || !fs::exists(cache_root / kPrepCacheMarker, ec)) return;
    if (!fs::exists(target, ec) && !is_symlink_path(target)) return;
    if (is_symlink_path(target)) return;
    if (!path_strictly_inside(target, cache_root)) return;
    if (tree_contains_symlink(target)) return;
    fs::remove_all(target, ec);
}

void evict_old_stage_snapshots(const fs::path &cache_root, const std::string &stage, const std::string &keep_key) {
    std::error_code ec;
    const fs::path stage_parent = cache_root / "stages" / stage;
    if (!fs::is_directory(stage_parent, ec) || ec) return;
    struct Snap {
        fs::path path;
        std::string name;
        fs::file_time_type mtime{};
    };
    std::vector<Snap> snaps;
    for (const auto &entry : fs::directory_iterator(stage_parent, ec)) {
        if (ec) break;
        if (entry.is_symlink(ec) || !entry.is_directory(ec)) continue;
        const fs::path receipt = entry.path() / "stage.json";
        if (!fs::is_regular_file(receipt, ec)) continue;
        const auto mt = fs::last_write_time(receipt, ec);
        snaps.push_back({entry.path(), entry.path().filename().string(), mt});
    }
    std::sort(snaps.begin(), snaps.end(), [](const Snap &a, const Snap &b) {
        return a.mtime > b.mtime;
    });
    for (size_t i = kMaxSnapshotsPerStage; i < snaps.size(); ++i) {
        if (snaps[i].name != keep_key) {
            safe_remove_inside_cache(cache_root, snaps[i].path);
        }
    }
}

uint64_t sum_dir_bytes(const fs::path &dir) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec) || ec) return 0;
    uint64_t total = 0;
    for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->is_regular_file(ec) && !ec) {
            const uint64_t sz = it->file_size(ec);
            if (!ec) total += sz;
        }
    }
    return total;
}

} // namespace

PrepCacheLock::~PrepCacheLock() {
    release();
}

PrepCacheLock::PrepCacheLock(PrepCacheLock &&other) noexcept : fd_(other.fd_) {
    other.fd_ = -1;
}

PrepCacheLock &PrepCacheLock::operator=(PrepCacheLock &&other) noexcept {
    if (this != &other) {
        release();
        fd_ = other.fd_;
        other.fd_ = -1;
    }
    return *this;
}

CacheLockResult PrepCacheLock::acquire_cancellable(const std::string &cache_root,
                                                   std::string &err,
                                                   const std::atomic<bool> *cancel_flag,
                                                   int poll_interval_ms) {
    release();
    err.clear();
    if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
        err = "Cancelled while waiting for preparation cache lock.";
        return CacheLockResult::Cancelled;
    }
    if (!open_prep_cache_root(cache_root, err)) return CacheLockResult::Error;
    const fs::path lock_path = fs::path(cache_root) / "lock";
    const int fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) {
        err = "cannot open cache lock \"" + lock_path.string() + "\": " + std::strerror(errno);
        return CacheLockResult::Error;
    }

    const int interval_ms = std::clamp(poll_interval_ms, 5, 250);
    for (;;) {
        if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
            ::close(fd);
            err = "Cancelled while waiting for preparation cache lock.";
            return CacheLockResult::Cancelled;
        }
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
            fd_ = fd;
            return CacheLockResult::Acquired;
        }
        const int e = errno;
        if (e == EINTR) {
            continue;
        }
        if (e == EWOULDBLOCK || e == EAGAIN) {
            struct timespec ts{};
            ts.tv_sec = interval_ms / 1000;
            ts.tv_nsec = static_cast<long>(interval_ms % 1000) * 1000000L;
            (void)::nanosleep(&ts, nullptr);
            continue;
        }
        err = "cannot lock preparation cache: " + std::string(std::strerror(e));
        ::close(fd);
        return CacheLockResult::Error;
    }
}

bool PrepCacheLock::acquire(const std::string &cache_root,
                            std::string &err,
                            const std::atomic<bool> *cancel_flag,
                            bool *cancelled_out) {
    if (cancelled_out) *cancelled_out = false;
    const CacheLockResult res = acquire_cancellable(cache_root, err, cancel_flag);
    if (cancelled_out) *cancelled_out = (res == CacheLockResult::Cancelled);
    return res == CacheLockResult::Acquired;
}

void PrepCacheLock::release() {
    if (fd_ >= 0) {
        ::flock(fd_, LOCK_UN);
        ::close(fd_);
        fd_ = -1;
    }
}

std::string compute_stage_key(const std::vector<std::string> &parts) {
    snap_util::Sha256 h;
    for (const auto &p : parts) {
        h.update(p.data(), p.size());
        const uint8_t nul = 0;
        h.update(&nul, 1);
    }
    return h.finish_hex();
}

namespace {

constexpr const char *kPrepCacheMarkerText =
    "Snap Recomp Linux preparation cache. Disposable; saves live in XDG_DATA_HOME.\n";

int rename_noreplace(const fs::path &src, const fs::path &dst) {
#ifdef SYS_renameat2
    const long r = ::syscall(SYS_renameat2, AT_FDCWD, src.c_str(), AT_FDCWD, dst.c_str(), RENAME_NOREPLACE);
    if (r == 0) return 0;
    if (errno != ENOSYS && errno != EINVAL) return -1;
#endif
    struct stat st{};
    if (::lstat(dst.c_str(), &st) == 0) {
        errno = EEXIST;
        return -1;
    }
    return ::rename(src.c_str(), dst.c_str());
}

bool write_marker_fd_exact(int fd, const fs::path &path_for_err, std::string &err) {
    const size_t len = std::strlen(kPrepCacheMarkerText);
    size_t off = 0;
    while (off < len) {
        const ssize_t w = ::write(fd, kPrepCacheMarkerText + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            err = "cannot write \"" + path_for_err.string() + "\": " + std::strerror(errno);
            return false;
        }
        off += static_cast<size_t>(w);
    }
    if (::fsync(fd) != 0) {
        err = "cannot fsync \"" + path_for_err.string() + "\": " + std::strerror(errno);
        return false;
    }
    return true;
}

bool publish_marker_into_empty_dir(const fs::path &root, std::string &err) {
    const fs::path marker = root / kPrepCacheMarker;
    const fs::path parent = root.parent_path();

    // Prefer staging the marker outside `root` so concurrent callers never observe a
    // temporary non-marker file inside `root`.
    if (!parent.empty()) {
        std::string tmpl = (parent / ".snap_prep_marker.XXXXXX").string();
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        const int fd = ::mkostemp(buf.data(), O_CLOEXEC);
        if (fd >= 0) {
            const fs::path tmp_file(buf.data());
            const bool wrote = write_marker_fd_exact(fd, tmp_file, err);
            const bool closed = (::close(fd) == 0);
            if (!wrote || !closed) {
                if (wrote && !closed) err = "cannot close \"" + tmp_file.string() + "\": " + std::strerror(errno);
                ::unlink(tmp_file.c_str());
                return false;
            }
            (void)::chmod(tmp_file.c_str(), 0644);
            if (rename_noreplace(tmp_file, marker) == 0) {
                fsync_parent_dir(marker);
                return true;
            }
            const int re = errno;
            ::unlink(tmp_file.c_str());
            if (re == EEXIST) {
                struct stat mst{};
                if (::lstat(marker.c_str(), &mst) == 0 && S_ISREG(mst.st_mode)) {
                    return true;
                }
                err = "preparation cache marker \"" + marker.string() + "\" is not a regular file";
                return false;
            }
            err = "cannot finalize cache marker \"" + marker.string() + "\": " + std::strerror(re);
            return false;
        }
    }

    // Fallback when parent directory is not writable (only pre-created `root` is writable):
    // O_CREAT | O_EXCL | O_NOFOLLOW creates the marker directly without leaving a non-marker temp file.
    const int fd = ::open(marker.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) {
        if (errno == EEXIST) {
            struct stat mst{};
            if (::lstat(marker.c_str(), &mst) == 0 && S_ISREG(mst.st_mode)) {
                return true;
            }
            err = "preparation cache marker \"" + marker.string() + "\" is not a regular file";
            return false;
        }
        err = "cannot create cache marker \"" + marker.string() + "\": " + std::strerror(errno);
        return false;
    }
    const bool wrote = write_marker_fd_exact(fd, marker, err);
    const bool closed = (::close(fd) == 0);
    if (!wrote || !closed) {
        if (wrote && !closed) err = "cannot close \"" + marker.string() + "\": " + std::strerror(errno);
        ::unlink(marker.c_str());
        return false;
    }
    fsync_parent_dir(marker);
    return true;
}

} // namespace

bool open_prep_cache_root(const std::string &cache_root, std::string &err) {
    err.clear();
    if (cache_root.empty()) {
        err = "preparation cache path is empty";
        return false;
    }

    // Strip trailing slashes cleanly so parent_path() / filename() are well-defined.
    std::string trimmed = cache_root;
    while (trimmed.size() > 1 && trimmed.back() == '/') trimmed.pop_back();
    if (trimmed == "/") {
        err = "refusing to use filesystem root \"/\" as preparation cache root";
        return false;
    }
    const fs::path root(trimmed);

    for (int attempt = 0; attempt < 4; ++attempt) {
        struct stat st{};
        if (::lstat(root.c_str(), &st) == 0) {
            if (S_ISLNK(st.st_mode)) {
                err = "preparation cache root \"" + cache_root + "\" is a symlink; refusing to use it";
                return false;
            }
            if (!S_ISDIR(st.st_mode)) {
                err = "preparation cache root \"" + cache_root + "\" is not a directory";
                return false;
            }
            const fs::path marker = root / kPrepCacheMarker;
            struct stat mst{};
            if (::lstat(marker.c_str(), &mst) == 0) {
                if (S_ISLNK(mst.st_mode) || !S_ISREG(mst.st_mode)) {
                    err = "preparation cache marker \"" + marker.string() + "\" is a symlink or not a regular file";
                    return false;
                }
                return true;
            }
            std::error_code ec;
            auto it = fs::directory_iterator(root, ec);
            if (ec) {
                err = "cannot inspect preparation cache root \"" + cache_root + "\": " + ec.message();
                return false;
            }
            if (it != fs::directory_iterator()) {
                // Re-check marker once in case another process created it concurrently between lstat and readdir.
                if (::lstat(marker.c_str(), &mst) == 0 && S_ISREG(mst.st_mode)) {
                    return true;
                }
                err = "preparation cache root \"" + cache_root + "\" is not empty and lacks " +
                      std::string(kPrepCacheMarker) + "; refusing to use it";
                return false;
            }
            return publish_marker_into_empty_dir(root, err);
        }

        if (errno != ENOENT) {
            err = "cannot inspect preparation cache root \"" + cache_root + "\": " + std::strerror(errno);
            return false;
        }

        // Nonexistent cache root: stage a private mode-0700 sibling directory already containing
        // the fsync'd marker, then publish it atomically via RENAME_NOREPLACE so concurrent
        // processes can never observe an unmarked directory or partial temp file inside `root`.
        const fs::path parent = root.parent_path().empty() ? fs::path(".") : root.parent_path();
        std::error_code ec;
        fs::create_directories(parent, ec);
        if (ec) {
            err = "cannot create parent directory for preparation cache \"" + parent.string() + "\": " + ec.message();
            return false;
        }

        std::string tmpl = (parent / ".snap_prep_init.XXXXXX").string();
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        char *created = ::mkdtemp(buf.data());
        if (!created) {
            err = "cannot stage preparation cache root in \"" + parent.string() + "\": " + std::strerror(errno);
            return false;
        }
        const fs::path staging(created);
        struct StagingCleanup {
            fs::path p;
            bool active = true;
            ~StagingCleanup() {
                if (active) {
                    std::error_code e;
                    fs::remove_all(p, e);
                }
            }
        } cleanup{staging, true};

        const fs::path staged_marker = staging / kPrepCacheMarker;
        const int mfd = ::open(staged_marker.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (mfd < 0) {
            err = "cannot create staged cache marker: " + std::string(std::strerror(errno));
            return false;
        }
        const bool wrote = write_marker_fd_exact(mfd, staged_marker, err);
        const bool closed = (::close(mfd) == 0);
        if (!wrote || !closed) {
            if (wrote && !closed) err = "cannot close staged cache marker: " + std::string(std::strerror(errno));
            return false;
        }
        fsync_parent_dir(staged_marker);

        if (rename_noreplace(staging, root) == 0) {
            cleanup.active = false;
            fsync_parent_dir(root);
            return true;
        }
        const int re = errno;
        if (re == EEXIST || re == ENOTEMPTY) {
            // Another process published `root` concurrently; cleanup removes our staging dir and
            // the next iteration validates the winner's directory.
            continue;
        }
        err = "cannot publish preparation cache root \"" + cache_root + "\": " + std::strerror(re);
        return false;
    }

    err = "preparation cache root \"" + cache_root + "\" could not be initialized after concurrent retries";
    return false;
}

void sweep_stale_prep_staging(const std::string &cache_root) {
    std::error_code ec;
    const fs::path root(cache_root);
    if (is_symlink_path(root) || !fs::is_regular_file(root / kPrepCacheMarker, ec)) return;

    // Sweep top-level _scratch.* folders.
    for (const auto &entry : fs::directory_iterator(root, ec)) {
        if (ec) break;
        const std::string nm = entry.path().filename().string();
        if (nm.rfind("_scratch.", 0) == 0 || nm.rfind(".tmp.", 0) == 0) {
            safe_remove_inside_cache(root, entry.path());
        }
    }

    // Sweep stages/<kind>/*.staging.* and *.old.* folders.
    const fs::path stages = root / "stages";
    if (!fs::is_directory(stages, ec) || ec) return;
    for (const auto &kind_entry : fs::directory_iterator(stages, ec)) {
        if (ec) break;
        if (!kind_entry.is_directory(ec) || kind_entry.is_symlink(ec)) continue;
        std::error_code ec2;
        for (const auto &item : fs::directory_iterator(kind_entry.path(), ec2)) {
            if (ec2) break;
            const std::string nm = item.path().filename().string();
            if (nm.find(".staging.") != std::string::npos || nm.find(".old.") != std::string::npos) {
                safe_remove_inside_cache(root, item.path());
            }
        }
    }
}

std::string prep_stage_dir(const std::string &cache_root, const std::string &stage, const std::string &key) {
    return (fs::path(cache_root) / "stages" / stage / key).string();
}

bool has_complete_stage(const std::string &cache_root, const std::string &stage, const std::string &key,
                        StageReceipt *receipt_out) {
    if (!is_safe_single_component(stage) || !is_safe_single_component(key)) return false;
    std::error_code ec;
    const fs::path root(cache_root);
    if (is_symlink_path(root) || !fs::is_regular_file(root / kPrepCacheMarker, ec)) return false;
    const fs::path dir = fs::path(prep_stage_dir(cache_root, stage, key));
    if (is_symlink_path(dir) || !fs::is_directory(dir, ec) || !path_strictly_inside(dir, root)) return false;
    const fs::path rf = dir / "stage.json";
    if (is_symlink_path(rf) || !fs::is_regular_file(rf, ec)) return false;

    std::string raw, err;
    if (!read_text_file(rf, raw, err)) return false;
    StageReceipt r;
    if (!parse_receipt(raw, r, err)) return false;
    if (r.stage != stage || r.key != key) return false;

    // Require expected artifacts per stage kind so empty/truncated receipts cannot pass.
    if (stage == "extract" || stage == "elf" || stage == "verify") {
        if (r.files.empty()) return false;
    }

    bool saw_exefs_main = false, saw_exefs_sdk = false;
    bool saw_main_elf = false, saw_sdk_elf = false;
    const StageFileRecord *verify_manifest_rec = nullptr;
    for (const auto &f : r.files) {
        if (!is_safe_rel_path(f.rel_path) || f.size == 0 || !is_valid_sha256_hex(f.sha256)) return false;
        const fs::path fp = dir / f.rel_path;
        if (is_symlink_path(fp) || !fs::is_regular_file(fp, ec) || ec) return false;
        if (!path_strictly_inside(fp, dir)) return false;
        const uint64_t sz = fs::file_size(fp, ec);
        if (ec || sz != f.size) return false;
        if (f.rel_path == "exefs/main") saw_exefs_main = true;
        if (f.rel_path == "exefs/sdk") saw_exefs_sdk = true;
        if (f.rel_path == "main.elf") saw_main_elf = true;
        if (f.rel_path == "sdk.elf") saw_sdk_elf = true;
        if (f.rel_path == kRomfsManifestFilename) verify_manifest_rec = &f;
    }
    if (stage == "extract") {
        if (!saw_exefs_main || !saw_exefs_sdk) return false;
        const fs::path romfs = dir / "romfs";
        if (is_symlink_path(romfs) || !fs::is_directory(romfs, ec) || ec) return false;
        auto it_cnt = r.meta.find("romfs_file_count");
        uint64_t want_cnt = 0;
        if (it_cnt == r.meta.end() || !parse_decimal_u64(it_cnt->second, want_cnt) || want_cnt == 0) {
            return false;
        }
        uint64_t actual_cnt = 0;
        if (!count_regular_files_strict(romfs, actual_cnt) || actual_cnt != want_cnt) {
            return false;
        }
    } else if (stage == "verify") {
        if (!verify_manifest_rec) return false;
        auto it_cnt = r.meta.find("romfs_file_count");
        auto it_lsha = r.meta.find("romfs_listing_sha256");
        auto it_csha = r.meta.find("romfs_content_sha256");
        uint64_t want_cnt = 0;
        if (it_cnt == r.meta.end() || !parse_decimal_u64(it_cnt->second, want_cnt) || want_cnt == 0) return false;
        if (it_lsha == r.meta.end() || !is_valid_sha256_hex(it_lsha->second)) return false;
        if (it_csha == r.meta.end() || !is_valid_sha256_hex(it_csha->second)) return false;
        if (it_csha->second != verify_manifest_rec->sha256) return false;
    } else if (stage == "elf") {
        if (!saw_main_elf || !saw_sdk_elf) return false;
    }
    if (receipt_out) *receipt_out = std::move(r);
    return true;
}

bool create_stage_staging_dir(const std::string &cache_root, const std::string &stage, const std::string &key,
                              std::string &staging_dir_out, std::string &err) {
    if (!open_prep_cache_root(cache_root, err)) return false;
    const fs::path parent = fs::path(cache_root) / "stages" / stage;
    std::error_code ec;
    fs::create_directories(parent, ec);
    if (ec) {
        err = "cannot create stage directory \"" + parent.string() + "\": " + ec.message();
        return false;
    }
    const fs::path staging = parent / (key + ".staging." + std::to_string(static_cast<long>(::getpid())));
    safe_remove_inside_cache(fs::path(cache_root), staging);
    fs::create_directories(staging, ec);
    if (ec) {
        err = "cannot create staging directory \"" + staging.string() + "\": " + ec.message();
        return false;
    }
    staging_dir_out = staging.string();
    return true;
}

bool commit_stage_dir(const std::string &cache_root, const std::string &staging_dir,
                      const StageReceipt &receipt, std::string &final_dir_out, std::string &err) {
    if (!open_prep_cache_root(cache_root, err)) return false;
    const fs::path root(cache_root);
    const fs::path staging(staging_dir);
    if (!path_strictly_inside(staging, root) || tree_contains_symlink(staging)) {
        err = "refusing to commit staging directory outside cache root or containing symlinks";
        return false;
    }

    StageReceipt final_r = receipt;
    if (final_r.completed_at == 0) final_r.completed_at = static_cast<int64_t>(std::time(nullptr));
    if (!write_text_atomic(staging / "stage.json", serialize_receipt(final_r), err)) {
        return false;
    }

    std::error_code ec;
    const fs::path dst = fs::path(prep_stage_dir(cache_root, final_r.stage, final_r.key));
    const fs::path old = dst.parent_path() / (final_r.key + ".old." + std::to_string(static_cast<long>(::getpid())));
    safe_remove_inside_cache(root, old);

    const bool had_dst = fs::exists(dst, ec);
    if (had_dst) {
        fs::rename(dst, old, ec);
        if (ec) {
            err = "cannot replace previous cached stage \"" + dst.string() + "\": " + ec.message();
            return false;
        }
    }
    fs::rename(staging, dst, ec);
    if (ec) {
        const std::string why = ec.message();
        std::error_code ec2;
        if (had_dst) fs::rename(old, dst, ec2);
        err = "cannot promote staged cache \"" + dst.string() + "\": " + why;
        return false;
    }
    if (had_dst) {
        safe_remove_inside_cache(root, old);
    }
    fsync_parent_dir(dst);
    evict_old_stage_snapshots(root, final_r.stage, final_r.key);
    final_dir_out = dst.string();
    return true;
}

void remove_staging_dir(const std::string &cache_root, const std::string &dir_path) {
    if (cache_root.empty() || dir_path.empty()) return;
    safe_remove_inside_cache(fs::path(cache_root), fs::path(dir_path));
}

bool write_stage_file_atomic(const std::string &dst_path, const std::string &content, std::string &err) {
    return write_text_atomic(fs::path(dst_path), content, err);
}

bool write_active_cache_manifest(const std::string &cache_root, const ActiveCacheManifest &m, std::string &err) {
    if (!open_prep_cache_root(cache_root, err)) return false;
    hle::Json j = hle::Json::object();
    j.set("pipeline_version", hle::Json::number(static_cast<double>(m.pipeline_version)));
    j.set("game_version", hle::Json::string(m.game_version));
    j.set("source_kind", hle::Json::string(m.source_kind));
    j.set("source_dir", hle::Json::string(m.source_dir));
    j.set("extract_key", hle::Json::string(m.extract_key));
    j.set("verify_key", hle::Json::string(m.verify_key));
    j.set("elf_key", hle::Json::string(m.elf_key));
    j.set("main_elf", hle::Json::string(m.main_elf));
    j.set("sdk_elf", hle::Json::string(m.sdk_elf));
    j.set("romfs", hle::Json::string(m.romfs));
    j.set("main_elf_sha256", hle::Json::string(m.main_elf_sha256));
    j.set("sdk_elf_sha256", hle::Json::string(m.sdk_elf_sha256));
    j.set("main_elf_size", hle::Json::number(static_cast<double>(m.main_elf_size)));
    j.set("sdk_elf_size", hle::Json::number(static_cast<double>(m.sdk_elf_size)));
    j.set("romfs_file_count", hle::Json::number(static_cast<double>(m.romfs_file_count)));
    j.set("romfs_total_bytes", hle::Json::number(static_cast<double>(m.romfs_total_bytes)));
    j.set("romfs_listing_sha256", hle::Json::string(m.romfs_listing_sha256));
    j.set("romfs_content_sha256", hle::Json::string(m.romfs_content_sha256));
    j.set("cached_bytes", hle::Json::number(static_cast<double>(m.cached_bytes)));
    j.set("verified_at", hle::Json::number(static_cast<double>(m.verified_at ? m.verified_at : std::time(nullptr))));
    std::string dumped;
    hle::json_dump(j, dumped, 0);
    dumped.push_back('\n');
    return write_text_atomic(fs::path(cache_root) / "active.json", dumped, err);
}

bool load_active_cache_manifest(const std::string &cache_root, ActiveCacheManifest &m, std::string &err) {
    m = ActiveCacheManifest{};
    std::error_code ec;
    const fs::path p = fs::path(cache_root) / "active.json";
    if (!fs::is_regular_file(p, ec) || ec) {
        err = "no active preparation cache found";
        return false;
    }
    std::string raw;
    if (!read_text_file(p, raw, err)) return false;
    hle::Json j;
    hle::JsonParser parser(raw);
    if (!parser.parse(j, err) || j.type != hle::Json::Obj) {
        if (err.empty()) err = "active cache manifest is invalid JSON";
        return false;
    }
    if (const auto *v = j.get("pipeline_version")) m.pipeline_version = static_cast<int>(v->num(0));
    if (const auto *v = j.get("game_version")) m.game_version = v->str();
    if (const auto *v = j.get("source_kind")) m.source_kind = v->str();
    if (const auto *v = j.get("source_dir")) m.source_dir = v->str();
    if (const auto *v = j.get("extract_key")) m.extract_key = v->str();
    if (const auto *v = j.get("verify_key")) m.verify_key = v->str();
    if (const auto *v = j.get("elf_key")) m.elf_key = v->str();
    if (const auto *v = j.get("main_elf")) m.main_elf = v->str();
    if (const auto *v = j.get("sdk_elf")) m.sdk_elf = v->str();
    if (const auto *v = j.get("romfs")) m.romfs = v->str();
    if (const auto *v = j.get("main_elf_sha256")) m.main_elf_sha256 = v->str();
    if (const auto *v = j.get("sdk_elf_sha256")) m.sdk_elf_sha256 = v->str();
    if (const auto *v = j.get("main_elf_size")) {
        if (!parse_nonneg_u64(v, m.main_elf_size)) {
            err = "active cache manifest has invalid main_elf_size";
            return false;
        }
    }
    if (const auto *v = j.get("sdk_elf_size")) {
        if (!parse_nonneg_u64(v, m.sdk_elf_size)) {
            err = "active cache manifest has invalid sdk_elf_size";
            return false;
        }
    }
    if (const auto *v = j.get("romfs_file_count")) {
        if (!parse_nonneg_u64(v, m.romfs_file_count)) {
            err = "active cache manifest has invalid romfs_file_count";
            return false;
        }
    }
    if (const auto *v = j.get("romfs_total_bytes")) {
        if (!parse_nonneg_u64(v, m.romfs_total_bytes)) {
            err = "active cache manifest has invalid romfs_total_bytes";
            return false;
        }
    }
    if (const auto *v = j.get("romfs_listing_sha256")) m.romfs_listing_sha256 = v->str();
    if (const auto *v = j.get("romfs_content_sha256")) m.romfs_content_sha256 = v->str();
    if (const auto *v = j.get("cached_bytes")) {
        if (!parse_nonneg_u64(v, m.cached_bytes)) {
            err = "active cache manifest has invalid cached_bytes";
            return false;
        }
    }
    if (const auto *v = j.get("verified_at")) {
        uint64_t ts = 0;
        if (parse_nonneg_u64(v, ts)) m.verified_at = static_cast<int64_t>(ts);
    }

    if (m.pipeline_version != kPrepPipelineVersion) {
        err = "cached artifacts were built by an older preparation pipeline version and need to be refreshed";
        return false;
    }
    return true;
}

enum class CacheVerifyDepth {
    FastMetadata = 0,
    PreLaunch,
    FullContent,
};

static CacheVerifyReport verify_cache_impl(const std::string &cache_root,
                                           const VersionTable &table,
                                           CacheVerifyDepth depth,
                                           const std::atomic<bool> *cancel_flag) {
    CacheVerifyReport rep;
    rep.total_cache_bytes = measure_prep_cache_bytes(cache_root);

    std::string err;
    if (!load_active_cache_manifest(cache_root, rep.active, err)) {
        rep.summary = err;
        return rep;
    }
    rep.has_active = true;

    const bool hash_small_artifacts = (depth == CacheVerifyDepth::PreLaunch || depth == CacheVerifyDepth::FullContent);
    const bool hash_romfs_contents = (depth == CacheVerifyDepth::FullContent);

    StageReceipt extract_rec;
    const bool has_extract = !rep.active.extract_key.empty();
    const bool extract_stage_ok = !has_extract || has_complete_stage(cache_root, "extract", rep.active.extract_key, &extract_rec);
    if (has_extract && !extract_stage_ok) {
        rep.problems.push_back("Cached extraction stage is missing or incomplete.");
    }

    StageReceipt verify_rec;
    const bool verify_stage_ok = !rep.active.verify_key.empty() &&
                                 has_complete_stage(cache_root, "verify", rep.active.verify_key, &verify_rec);
    if (!verify_stage_ok) {
        rep.problems.push_back("Cached verification stage or RomFS content manifest is missing or incomplete.");
    }

    StageReceipt elf_rec;
    const bool elf_stage_ok = !rep.active.elf_key.empty() &&
                              has_complete_stage(cache_root, "elf", rep.active.elf_key, &elf_rec);
    if (!elf_stage_ok) {
        rep.problems.push_back("Cached ELF conversion stage is missing or incomplete.");
    }

    const fs::path expected_elf_dir = elf_stage_ok
                                          ? fs::path(prep_stage_dir(cache_root, "elf", rep.active.elf_key))
                                          : fs::path();
    auto find_stage_file = [](const StageReceipt &rec, const char *rel) -> const StageFileRecord * {
        for (const auto &f : rec.files) {
            if (f.rel_path == rel) return &f;
        }
        return nullptr;
    };

    auto check_elf = [&](const char *label, const std::string &path, uint64_t want_sz, const std::string &want_sha) {
        std::error_code ec;
        const fs::path p(path);
        if (path.empty() || is_symlink_path(p) || !fs::is_regular_file(p, ec) || ec) {
            rep.problems.push_back(std::string("Cached ") + label + " is missing.");
            return;
        }
        if (want_sz == 0 || !is_valid_sha256_hex(want_sha)) {
            rep.problems.push_back(std::string("Active cache manifest is missing size or SHA-256 for ") + label + ".");
            return;
        }
        if (elf_stage_ok) {
            const fs::path want_p = fs::weakly_canonical(expected_elf_dir / label, ec);
            const fs::path got_p = fs::weakly_canonical(p, ec);
            if (ec || want_p != got_p) {
                rep.problems.push_back(std::string("Cached ") + label + " path does not match active ELF stage directory.");
                return;
            }
            const StageFileRecord *sfr = find_stage_file(elf_rec, label);
            if (!sfr || sfr->size != want_sz || sfr->sha256 != want_sha) {
                rep.problems.push_back(std::string("Active cache manifest disagrees with ELF stage receipt for ") + label + ".");
                return;
            }
        }
        const uint64_t sz = fs::file_size(p, ec);
        if (ec || sz != want_sz) {
            rep.problems.push_back(std::string("Cached ") + label + " size mismatch.");
            return;
        }
        if (!is_valid_aarch64_elf_header(p)) {
            rep.problems.push_back(std::string("Cached ") + label + " is not a valid AArch64 ELF64 binary.");
            return;
        }
        if (hash_small_artifacts) {
            std::string got_hex;
            uint64_t hashed_sz = 0;
            if (!snap_util::sha256_file(path, &got_hex, &hashed_sz) || hashed_sz != want_sz || got_hex != want_sha) {
                rep.problems.push_back(std::string("Cached ") + label + " failed SHA-256 integrity verification.");
            }
        }
    };

    check_elf("main.elf", rep.active.main_elf, rep.active.main_elf_size, rep.active.main_elf_sha256);
    check_elf("sdk.elf", rep.active.sdk_elf, rep.active.sdk_elf_size, rep.active.sdk_elf_sha256);

    if (has_extract) {
        std::error_code ec;
        const fs::path want_romfs = fs::weakly_canonical(fs::path(prep_stage_dir(cache_root, "extract", rep.active.extract_key)) / "romfs", ec);
        const fs::path got_romfs = fs::weakly_canonical(fs::path(rep.active.romfs), ec);
        if (ec || want_romfs != got_romfs) {
            rep.problems.push_back("Active cache RomFS path does not match active extraction stage directory.");
        }
    }

    // Validate RomFS manifest metadata and cross-check file counts across active.json, verify, extract, and version table.
    if (rep.active.romfs_file_count == 0 ||
        !is_valid_sha256_hex(rep.active.romfs_listing_sha256) ||
        !is_valid_sha256_hex(rep.active.romfs_content_sha256)) {
        rep.problems.push_back("Active cache manifest is missing RomFS content-integrity metadata.");
    }
    if (table.romfs_file_count > 0 && rep.active.romfs_file_count != table.romfs_file_count) {
        rep.problems.push_back("Active cache RomFS file count (" + std::to_string(rep.active.romfs_file_count) +
                               ") disagrees with expected game version (" + std::to_string(table.romfs_file_count) + ").");
    }
    if (has_extract && extract_stage_ok) {
        uint64_t ext_cnt = 0;
        auto it = extract_rec.meta.find("romfs_file_count");
        if (it == extract_rec.meta.end() || !parse_decimal_u64(it->second, ext_cnt) ||
            ext_cnt != rep.active.romfs_file_count) {
            rep.problems.push_back("Extraction stage romfs_file_count disagrees with active cache manifest.");
        }
    }
    if (verify_stage_ok) {
        uint64_t ver_cnt = 0;
        auto it_cnt = verify_rec.meta.find("romfs_file_count");
        auto it_lsha = verify_rec.meta.find("romfs_listing_sha256");
        auto it_csha = verify_rec.meta.find("romfs_content_sha256");
        if (it_cnt == verify_rec.meta.end() || !parse_decimal_u64(it_cnt->second, ver_cnt) ||
            ver_cnt != rep.active.romfs_file_count) {
            rep.problems.push_back("Verification receipt romfs_file_count disagrees with active cache manifest.");
        }
        if (it_lsha == verify_rec.meta.end() || it_lsha->second != rep.active.romfs_listing_sha256) {
            rep.problems.push_back("Verification receipt RomFS listing hash disagrees with active cache manifest.");
        }
        if (it_csha == verify_rec.meta.end() || it_csha->second != rep.active.romfs_content_sha256) {
            rep.problems.push_back("Verification receipt RomFS content hash disagrees with active cache manifest.");
        }
    }

    // Fast listing/sentinel/count check (~29 ms on 3,310 files; zero file data reads)
    const RomfsCheckResult rchk = check_romfs_version(rep.active.romfs, table, false, true);
    if (!rchk.ok) {
        for (const auto &p : rchk.problems) rep.problems.push_back(p);
    } else {
        if (rep.active.romfs_file_count > 0 && rchk.file_count != rep.active.romfs_file_count) {
            rep.problems.push_back("RomFS file count changed (" + std::to_string(rchk.file_count) +
                                   " found, " + std::to_string(rep.active.romfs_file_count) + " expected).");
        }
        if (!rep.active.romfs_listing_sha256.empty() && rchk.listing_sha256 != rep.active.romfs_listing_sha256) {
            rep.problems.push_back("RomFS file listing changed since cache preparation (missing, extra, or resized files).");
        }
    }

    // Check cached romfs_manifest.tsv integrity (and hash every RomFS file in FullContent mode).
    if (verify_stage_ok && hash_small_artifacts) {
        const fs::path manifest_path = fs::path(prep_stage_dir(cache_root, "verify", rep.active.verify_key)) / kRomfsManifestFilename;
        std::string manifest_raw, rerr;
        if (!read_text_file(manifest_path, manifest_raw, rerr)) {
            rep.problems.push_back("Cached RomFS content manifest cannot be read: " + rerr);
        } else {
            std::vector<RomfsContentEntry> expected_entries;
            std::string parsed_sha, perr;
            if (!parse_romfs_content_manifest(manifest_raw, expected_entries, parsed_sha, perr)) {
                rep.problems.push_back("Cached RomFS content manifest is corrupted: " + perr);
            } else if (parsed_sha != rep.active.romfs_content_sha256) {
                rep.problems.push_back("Cached RomFS content manifest failed SHA-256 verification.");
            } else if (expected_entries.size() != rep.active.romfs_file_count) {
                rep.problems.push_back("Cached RomFS content manifest entry count (" +
                                       std::to_string(expected_entries.size()) + ") disagrees with expected count (" +
                                       std::to_string(rep.active.romfs_file_count) + ").");
            } else if (hash_romfs_contents) {
                const RomfsContentManifestResult cres = verify_romfs_content_manifest(
                    rep.active.romfs, expected_entries, rep.active.romfs_content_sha256, cancel_flag);
                if (cres.cancelled) {
                    rep.cancelled = true;
                    rep.problems.push_back("Full cache integrity verification was cancelled.");
                } else if (!cres.ok) {
                    for (const auto &p : cres.problems) rep.problems.push_back(p);
                }
            }
        }
    }

    rep.ok = rep.problems.empty();
    rep.full_content_verified = rep.ok && hash_romfs_contents;
    if (rep.ok) {
        if (hash_romfs_contents) {
            rep.summary = std::string("Full content integrity verified (") + rep.active.game_version + ", " +
                          std::to_string(rep.active.romfs_file_count) + " RomFS files hashed, " +
                          format_bytes_human(rep.total_cache_bytes) + ").";
        } else {
            rep.summary = std::string("Quick metadata check passed (") + rep.active.game_version + ", " +
                          std::to_string(rep.active.romfs_file_count) + " files listed, " +
                          format_bytes_human(rep.total_cache_bytes) + ").";
        }
    } else {
        rep.summary = rep.problems.front();
    }
    return rep;
}

CacheVerifyReport fast_check_active_cache(const std::string &cache_root, const VersionTable &table) {
    return verify_cache_impl(cache_root, table, CacheVerifyDepth::FastMetadata, nullptr);
}

CacheVerifyReport prelaunch_check_active_cache(const std::string &cache_root, const VersionTable &table) {
    return verify_cache_impl(cache_root, table, CacheVerifyDepth::PreLaunch, nullptr);
}

CacheVerifyReport verify_active_cache(const std::string &cache_root, const VersionTable &table,
                                      const std::atomic<bool> *cancel_flag) {
    return verify_cache_impl(cache_root, table, CacheVerifyDepth::FullContent, cancel_flag);
}

uint64_t measure_prep_cache_bytes(const std::string &cache_root) {
    if (cache_root.empty()) return 0;
    return sum_dir_bytes(fs::path(cache_root));
}

PrepDiskEstimate estimate_prep_disk_space(const std::string &cache_root,
                                          const std::string &source_kind,
                                          bool extract_cached,
                                          bool elf_cached) {
    PrepDiskEstimate est;
    est.target_dir = cache_root;

    const bool is_dump = (source_kind == "dump");
    const uint64_t elf_final = elf_cached ? 0 : (28ull * kMiB);
    const uint64_t elf_peak = elf_cached ? 0 : (64ull * kMiB);

    if (is_dump) {
        // Measured on 2.0.1: update NCA ~1.5 GiB + base NCA ~7.5 GiB in _scratch + patched RomFS ~6.81 GiB.
        const uint64_t ext_final = extract_cached ? 0 : static_cast<uint64_t>(6.9 * static_cast<double>(kGiB));
        const uint64_t ext_peak = extract_cached ? 0 : static_cast<uint64_t>(15.8 * static_cast<double>(kGiB));
        est.final_bytes = ext_final + elf_final;
        est.peak_bytes = std::max(ext_peak, ext_final + elf_peak);
        const uint64_t margin = extract_cached ? (256ull * kMiB) : (1ull * kGiB);
        est.required_free_bytes = est.peak_bytes + margin;
        est.note = extract_cached
                       ? "Extracted game data is already cached; only small converted binaries will be prepared."
                       : "Temporary NCA copies (~9.0 GiB) are automatically deleted right after extraction; ~6.9 GiB remains cached. Your original dump files are never modified.";
    } else {
        est.final_bytes = elf_final;
        est.peak_bytes = elf_peak;
        est.required_free_bytes = est.peak_bytes + (192ull * kMiB);
        est.note = "Your extracted RomFS folder is used in place without copying (~6.9 GiB saved). Only main.elf and sdk.elf (~26 MiB) are cached.";
    }

    std::error_code ec;
    fs::path probe(cache_root);
    while (!probe.empty() && !fs::exists(probe, ec) && probe != probe.parent_path()) {
        probe = probe.parent_path();
    }
    const fs::space_info sp = fs::space(probe.empty() ? fs::path("/") : probe, ec);
    if (!ec) {
        est.free_bytes = sp.available;
        est.sufficient = (sp.available >= est.required_free_bytes);
    } else {
        est.free_bytes = 0;
        est.sufficient = false;
    }
    return est;
}

bool clean_prep_cache(const std::string &cache_root, std::string &err,
                      const std::atomic<bool> *cancel_flag) {
    if (cache_root.empty()) {
        err = "preparation cache path is empty";
        return false;
    }
    const fs::path root(cache_root);
    if (is_symlink_path(root)) {
        err = "refusing to clean cache root because it is a symlink";
        return false;
    }
    std::error_code ec;
    if (!fs::exists(root, ec) || ec) {
        return true; // Already clean.
    }
    if (!fs::is_regular_file(root / kPrepCacheMarker, ec) || ec) {
        err = "refusing to clean \"" + cache_root + "\": missing " + std::string(kPrepCacheMarker) + " safety marker";
        return false;
    }

    PrepCacheLock lock;
    if (!lock.acquire(cache_root, err, cancel_flag)) return false;

    if (tree_contains_symlink(root)) {
        err = "refusing to clean \"" + cache_root + "\": unexpected symlink found inside cache";
        return false;
    }

    for (const auto &entry : fs::directory_iterator(root, ec)) {
        if (ec) {
            err = "failed to iterate cache root: " + ec.message();
            return false;
        }
        const std::string nm = entry.path().filename().string();
        if (nm == kPrepCacheMarker || nm == "lock") continue;
        fs::remove_all(entry.path(), ec);
        if (ec) {
            err = "failed to remove \"" + entry.path().string() + "\": " + ec.message();
            return false;
        }
    }
    return true;
}

std::string format_bytes_human(uint64_t bytes) {
    char buf[64];
    if (bytes >= kGiB) {
        std::snprintf(buf, sizeof(buf), "%.2f GiB", static_cast<double>(bytes) / static_cast<double>(kGiB));
    } else if (bytes >= kMiB) {
        std::snprintf(buf, sizeof(buf), "%.1f MiB", static_cast<double>(bytes) / static_cast<double>(kMiB));
    } else if (bytes >= 1024ull) {
        std::snprintf(buf, sizeof(buf), "%.1f KiB", static_cast<double>(bytes) / 1024.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    }
    return buf;
}

} // namespace snap_linux
