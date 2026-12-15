// SPDX-License-Identifier: MIT
#include "container_linux.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <set>
#include <vector>

#include "util/sha256.h"

namespace fs = std::filesystem;

namespace snap_linux {
namespace {

constexpr size_t kCopyChunkBytes = 4u << 20; // 4 MiB streaming buffer (responsive to cancel)
constexpr uint64_t kCopySpaceSlack = 256ull << 20;
constexpr size_t kMaxMemberNameLen = 255;

bool checked_add_u64(uint64_t a, uint64_t b, uint64_t &out) {
    if (a > std::numeric_limits<uint64_t>::max() - b) return false;
    out = a + b;
    return true;
}

bool checked_mul_u64(uint64_t a, uint64_t b, uint64_t &out) {
    if (a != 0 && b > std::numeric_limits<uint64_t>::max() / a) return false;
    out = a * b;
    return true;
}

bool fits_off_t(uint64_t v) {
    return v <= static_cast<uint64_t>(std::numeric_limits<off_t>::max());
}

std::string to_lower_copy(const std::string &s) {
    std::string out = s;
    for (char &c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool is_safe_member_name(const std::string &name) {
    if (name.empty() || name.size() > kMaxMemberNameLen) return false;
    if (name == "." || name == "..") return false;
    for (unsigned char c : name) {
        if (c < 0x20 || c == 0x7F || c == '/' || c == '\\') return false;
    }
    return true;
}

bool get_regular_file_size(FILE *f, uint64_t &size_out) {
    struct stat st{};
    if (::fstat(::fileno(f), &st) != 0) return false;
    if (!S_ISREG(st.st_mode) || st.st_size < 0) return false;
    size_out = static_cast<uint64_t>(st.st_size);
    return true;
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

uint32_t rd_u32(const uint8_t *p) {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

uint64_t rd_u64(const uint8_t *p) {
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

std::string lower_ext(const std::string &path) {
    std::string ext = fs::path(path).extension().string();
    for (char &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext;
}

bool read_exact(FILE *f, uint64_t file_size, uint64_t offset, void *dst, size_t n, const char *what, std::string &err) {
    uint64_t end = 0;
    if (!fits_off_t(offset) || !checked_add_u64(offset, static_cast<uint64_t>(n), end) || end > file_size) {
        err = std::string(what) + " is out of bounds or cut short (the file is damaged or only partly copied)";
        return false;
    }
    if (::fseeko(f, static_cast<off_t>(offset), SEEK_SET) != 0) {
        err = std::string(what) + " could not be read (seek failed)";
        return false;
    }
    if (n > 0 && std::fread(dst, 1, n, f) != n) {
        err = std::string(what) + " is cut short (the file is damaged or only partly copied)";
        return false;
    }
    return true;
}

bool parse_table(FILE *f, uint64_t file_size, uint64_t base, const char magic[4], size_t entry_size,
                 std::vector<ContainerMember> &out, std::string &err) {
    out.clear();
    uint8_t head[16]{};
    if (!read_exact(f, file_size, base, head, sizeof(head), "the file table", err)) return false;
    if (std::memcmp(head, magic, 4) != 0) {
        err = std::string("expected a ") + std::string(magic, 4) + " file table; this file may be damaged or not a valid Switch dump";
        return false;
    }
    const uint32_t count = rd_u32(head + 4);
    const uint32_t strsize = rd_u32(head + 8);
    if (count > 100000u || strsize > (64u << 20)) {
        err = "the file table of this dump is not plausible (damaged file?)";
        return false;
    }
    uint64_t ents_off = 0;
    uint64_t ents_bytes = 0;
    uint64_t strs_off = 0;
    uint64_t data0 = 0;
    if (!checked_add_u64(base, 16, ents_off) ||
        !checked_mul_u64(static_cast<uint64_t>(count), static_cast<uint64_t>(entry_size), ents_bytes) ||
        !checked_add_u64(ents_off, ents_bytes, strs_off) ||
        !checked_add_u64(strs_off, static_cast<uint64_t>(strsize), data0) ||
        data0 > file_size) {
        err = "the file table of this dump exceeds the file size (damaged or truncated file)";
        return false;
    }

    std::vector<uint8_t> ents(static_cast<size_t>(ents_bytes));
    std::vector<uint8_t> strings(strsize);
    if (!read_exact(f, file_size, ents_off, ents.data(), ents.size(), "the file table entries", err)) return false;
    if (!read_exact(f, file_size, strs_off, strings.data(), strings.size(), "the file table strings", err)) return false;

    out.reserve(count);
    std::set<std::string> seen_lower;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *e = ents.data() + static_cast<size_t>(i) * entry_size;
        const uint64_t off = rd_u64(e + 0);
        const uint64_t size = rd_u64(e + 8);
        const uint32_t name_off = rd_u32(e + 16);
        if (name_off >= strings.size()) {
            err = "a file name offset inside the dump is out of bounds";
            return false;
        }
        size_t end = name_off;
        while (end < strings.size() && strings[end] != 0) ++end;
        if (end >= strings.size()) {
            err = "a file name inside the dump is not terminated";
            return false;
        }
        ContainerMember m;
        m.name.assign(reinterpret_cast<const char *>(strings.data() + name_off), end - name_off);
        if (!is_safe_member_name(m.name)) {
            err = "a file name inside the dump is invalid or unsafe (contains path separators or traversal components)";
            return false;
        }
        if (!seen_lower.insert(to_lower_copy(m.name)).second) {
            err = "the dump contains duplicate file table entries (\"" + m.name + "\")";
            return false;
        }
        uint64_t abs_off = 0;
        uint64_t abs_end = 0;
        if (!checked_add_u64(data0, off, abs_off) ||
            !fits_off_t(abs_off) ||
            !checked_add_u64(abs_off, size, abs_end) ||
            abs_end > file_size) {
            err = "a file entry inside the dump extends past the end of the file (damaged or truncated dump)";
            return false;
        }
        m.offset = abs_off;
        m.size = size;
        out.push_back(std::move(m));
    }
    return true;
}

} // namespace

bool read_container_members(const std::string &path, ContainerMemberMap &out, std::string &err) {
    out.clear();
    const std::string ext = lower_ext(path);
    if (ext != ".nsp" && ext != ".xci") {
        err = fs::path(path).filename().string() +
              ": only .nsp and .xci files can be read (compressed .nsz/.xcz files must be unpacked first)";
        return false;
    }
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) {
        err = fs::path(path).filename().string() + " cannot be opened (" + std::strerror(errno) + ")";
        return false;
    }
    uint64_t file_size = 0;
    if (!get_regular_file_size(f, file_size)) {
        std::fclose(f);
        err = fs::path(path).filename().string() + " is not a readable regular file";
        return false;
    }

    if (ext == ".nsp") {
        std::vector<ContainerMember> list;
        const bool ok = parse_table(f, file_size, 0, "PFS0", 0x18, list, err);
        std::fclose(f);
        if (!ok) return false;
        for (auto &m : list) {
            m.partition.clear();
            out.emplace(m.name, std::move(m));
        }
        return true;
    }

    // XCI: HEAD magic at 0x100, root HFS0 address at 0x130.
    uint8_t magic[4]{};
    if (!read_exact(f, file_size, 0x100, magic, 4, "the game card header", err)) {
        std::fclose(f);
        return false;
    }
    if (std::memcmp(magic, "HEAD", 4) != 0) {
        std::fclose(f);
        err = "this is not a game card image (XCI): the HEAD header is missing";
        return false;
    }
    uint8_t root_buf[8]{};
    if (!read_exact(f, file_size, 0x130, root_buf, 8, "the game card header", err)) {
        std::fclose(f);
        return false;
    }
    const uint64_t root_off = rd_u64(root_buf);
    std::vector<ContainerMember> parts;
    if (!parse_table(f, file_size, root_off, "HFS0", 0x40, parts, err)) {
        std::fclose(f);
        return false;
    }
    std::set<std::string> seen_across_parts;
    for (const auto &part : parts) {
        if (part.name != "normal" && part.name != "secure") continue;
        std::vector<ContainerMember> inner;
        if (!parse_table(f, file_size, part.offset, "HFS0", 0x40, inner, err)) {
            std::fclose(f);
            return false;
        }
        for (auto &m : inner) {
            if (!seen_across_parts.insert(to_lower_copy(m.name)).second) {
                std::fclose(f);
                err = "the XCI contains duplicate member name \"" + m.name + "\" across partitions";
                return false;
            }
            m.partition = part.name;
            out.emplace(m.name, std::move(m));
        }
    }
    std::fclose(f);
    return true;
}

bool copy_container_member(const std::string &src_path,
                           uint64_t offset,
                           uint64_t size,
                           const std::string &dst_path,
                           std::string &err,
                           bool check_free_space,
                           std::string *sha256_hex_out,
                           const std::function<void(uint64_t done, uint64_t total)> &progress,
                           const std::atomic<bool> *cancel_flag,
                           bool *cancelled_out) {
    if (cancelled_out) *cancelled_out = false;
    uint64_t end_off = 0;
    if (!fits_off_t(offset) || !checked_add_u64(offset, size, end_off)) {
        err = "invalid member offset or size (integer overflow)";
        return false;
    }
    std::error_code ec;
    const fs::path dst(dst_path);
    if (!dst.parent_path().empty()) {
        fs::create_directories(dst.parent_path(), ec);
        if (ec) {
            err = "cannot create folder \"" + dst.parent_path().string() + "\": " + ec.message();
            return false;
        }
    }
    if (check_free_space) {
        uint64_t required_free = 0;
        if (!checked_add_u64(size, kCopySpaceSlack, required_free)) {
            err = "member size is implausibly large (integer overflow in disk space check)";
            return false;
        }
        const fs::space_info sp = fs::space(dst.parent_path().empty() ? fs::path(".") : dst.parent_path(), ec);
        if (!ec && sp.available < required_free) {
            char msg[256];
            std::snprintf(msg, sizeof(msg),
                          "not enough free disk space in %s to copy %.2f GiB (only %.2f GiB free)",
                          dst.parent_path().c_str(),
                          static_cast<double>(size) / static_cast<double>(1ull << 30),
                          static_cast<double>(sp.available) / static_cast<double>(1ull << 30));
            err = msg;
            return false;
        }
    }

    FILE *src = std::fopen(src_path.c_str(), "rb");
    if (!src) {
        err = "cannot open \"" + src_path + "\": " + std::strerror(errno);
        return false;
    }
    uint64_t file_size = 0;
    if (!get_regular_file_size(src, file_size) || end_off > file_size) {
        std::fclose(src);
        err = fs::path(src_path).filename().string() + " is cut short (member extends past end of file)";
        return false;
    }
    if (::fseeko(src, static_cast<off_t>(offset), SEEK_SET) != 0) {
        std::fclose(src);
        err = "cannot seek inside \"" + fs::path(src_path).filename().string() + "\"";
        return false;
    }

    const fs::path tmp = dst.string() + ".part." + std::to_string(static_cast<long>(::getpid()));
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) {
        std::fclose(src);
        err = "cannot create temporary file \"" + tmp.string() + "\": " + std::strerror(errno);
        return false;
    }

    std::vector<uint8_t> buf(kCopyChunkBytes);
    snap_util::Sha256 hasher;
    uint64_t done = 0;
    bool ok = true;
    while (done < size) {
        if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
            if (cancelled_out) *cancelled_out = true;
            err = "cancelled by user";
            ok = false;
            break;
        }
        const size_t want = static_cast<size_t>(std::min<uint64_t>(buf.size(), size - done));
        const size_t rd = std::fread(buf.data(), 1, want, src);
        if (rd == 0) {
            err = fs::path(src_path).filename().string() + " is cut short (the copy of this dump is incomplete)";
            ok = false;
            break;
        }
        if (sha256_hex_out) hasher.update(buf.data(), rd);
        size_t off = 0;
        while (off < rd) {
            const ssize_t w = ::write(fd, buf.data() + off, rd - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                err = "cannot write temporary file: " + std::string(std::strerror(errno));
                ok = false;
                break;
            }
            off += static_cast<size_t>(w);
        }
        if (!ok) break;
        done += rd;
        if (progress) progress(done, size);
    }

    if (ok && ::fsync(fd) != 0) {
        err = "cannot flush extracted file: " + std::string(std::strerror(errno));
        ok = false;
    }
    if (::close(fd) != 0 && ok) {
        err = "cannot close extracted file: " + std::string(std::strerror(errno));
        ok = false;
    }
    std::fclose(src);

    if (!ok) {
        fs::remove(tmp, ec);
        return false;
    }
    fs::rename(tmp, dst, ec);
    if (ec) {
        fs::remove(tmp, ec);
        err = "cannot finalize extracted file \"" + dst.string() + "\": " + ec.message();
        return false;
    }
    fsync_parent_dir(dst);
    if (sha256_hex_out) *sha256_hex_out = hasher.finish_hex();
    return true;
}

} // namespace snap_linux
