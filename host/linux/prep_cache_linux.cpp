// SPDX-License-Identifier: MIT
#include "prep_cache_linux.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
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

bool dir_has_regular_file(const fs::path &dir) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec) || ec) return false;
    for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_symlink(ec) && it->is_regular_file(ec) && !ec) return true;
    }
    return false;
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
    const fs::path tmp = dst.string() + ".tmp." + std::to_string(static_cast<long>(::getpid()));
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

bool PrepCacheLock::acquire(const std::string &cache_root, std::string &err) {
    release();
    if (!open_prep_cache_root(cache_root, err)) return false;
    const fs::path lock_path = fs::path(cache_root) / "lock";
    const int fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) {
        err = "cannot open cache lock \"" + lock_path.string() + "\": " + std::strerror(errno);
        return false;
    }
    while (::flock(fd, LOCK_EX) != 0) {
        if (errno == EINTR) continue;
        err = "cannot lock preparation cache: " + std::string(std::strerror(errno));
        ::close(fd);
        return false;
    }
    fd_ = fd;
    return true;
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

bool open_prep_cache_root(const std::string &cache_root, std::string &err) {
    if (cache_root.empty()) {
        err = "preparation cache path is empty";
        return false;
    }
    const fs::path root(cache_root);
    if (is_symlink_path(root)) {
        err = "preparation cache root \"" + cache_root + "\" is a symlink; refusing to use it";
        return false;
    }
    std::error_code ec;
    if (fs::exists(root, ec) && !ec) {
        if (!fs::is_directory(root, ec) || ec) {
            err = "preparation cache root \"" + cache_root + "\" is not a directory";
            return false;
        }
        const bool has_marker = fs::is_regular_file(root / kPrepCacheMarker, ec) && !ec;
        const bool non_empty = fs::directory_iterator(root, ec) != fs::directory_iterator();
        if (non_empty && !has_marker) {
            err = "preparation cache root \"" + cache_root + "\" is not empty and lacks " +
                  std::string(kPrepCacheMarker) + "; refusing to use it";
            return false;
        }
    } else {
        fs::create_directories(root, ec);
        if (ec) {
            err = "cannot create preparation cache root \"" + cache_root + "\": " + ec.message();
            return false;
        }
    }
    const fs::path marker = root / kPrepCacheMarker;
    if (!fs::exists(marker, ec)) {
        if (!write_text_atomic(marker, "Snap Recomp Linux preparation cache. Disposable; saves live in XDG_DATA_HOME.\n", err)) {
            return false;
        }
    }
    return true;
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
    if (stage == "extract" || stage == "elf") {
        if (r.files.empty()) return false;
    } else if (stage == "verify") {
        if (r.meta.empty()) return false;
    }

    bool saw_exefs_main = false, saw_exefs_sdk = false;
    bool saw_main_elf = false, saw_sdk_elf = false;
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
    }
    if (stage == "extract") {
        if (!saw_exefs_main || !saw_exefs_sdk) return false;
        const fs::path romfs = dir / "romfs";
        if (is_symlink_path(romfs) || !fs::is_directory(romfs, ec) || ec) return false;
        if (!dir_has_regular_file(romfs)) return false;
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

static CacheVerifyReport verify_cache_impl(const std::string &cache_root, const VersionTable &table, bool full_hash) {
    CacheVerifyReport rep;
    rep.total_cache_bytes = measure_prep_cache_bytes(cache_root);

    std::string err;
    if (!load_active_cache_manifest(cache_root, rep.active, err)) {
        rep.summary = err;
        return rep;
    }
    rep.has_active = true;

    StageReceipt extract_rec;
    const bool has_extract = !rep.active.extract_key.empty();
    if (has_extract && !has_complete_stage(cache_root, "extract", rep.active.extract_key, &extract_rec)) {
        rep.problems.push_back("Cached extraction stage is missing or incomplete.");
    }
    if (!rep.active.verify_key.empty() && !has_complete_stage(cache_root, "verify", rep.active.verify_key)) {
        rep.problems.push_back("Cached verification receipt is missing.");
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
        if (full_hash) {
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

    const RomfsCheckResult rchk = check_romfs_version(rep.active.romfs, table, false, full_hash);
    if (!rchk.ok) {
        for (const auto &p : rchk.problems) rep.problems.push_back(p);
    }

    rep.ok = rep.problems.empty();
    if (rep.ok) {
        rep.summary = std::string("Cache verified (") + rep.active.game_version + ", " +
                      format_bytes_human(rep.total_cache_bytes) + ").";
    } else {
        rep.summary = rep.problems.front();
    }
    return rep;
}

CacheVerifyReport fast_check_active_cache(const std::string &cache_root, const VersionTable &table) {
    return verify_cache_impl(cache_root, table, false);
}

CacheVerifyReport verify_active_cache(const std::string &cache_root, const VersionTable &table) {
    return verify_cache_impl(cache_root, table, true);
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

bool clean_prep_cache(const std::string &cache_root, std::string &err) {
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
    if (!lock.acquire(cache_root, err)) return false;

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
