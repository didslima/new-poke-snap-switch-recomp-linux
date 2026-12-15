// SPDX-License-Identifier: MIT
#include "nso2elf_linux.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <unordered_map>

#include "util/sha256.h"

namespace fs = std::filesystem;

namespace snap_linux {
namespace {

constexpr size_t kNsoHeaderSize = 0x100;
constexpr uint64_t kPageSize = 0x1000;
constexpr uint64_t kMaxNsoFileSize = 256ull << 20;
constexpr uint64_t kMaxSegmentSize = 256ull << 20;
constexpr uint64_t kMaxElfOutputSize = 512ull << 20;
constexpr uint64_t kMaxDynamicEntries = 100000;
constexpr uint64_t kShfWrite = 1;
constexpr uint64_t kShfAlloc = 2;
constexpr uint64_t kShfExec = 4;
constexpr uint32_t kPtLoad = 1;
constexpr uint32_t kPtDynamic = 2;
constexpr uint32_t kPtNote = 4;
constexpr uint32_t kPtGnuEhFrame = 0x6474E550u;
constexpr uint32_t kPtGnuStack = 0x6474E551u;

const char *kSegNames[3] = {"text", "rodata", "data"};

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

bool checked_align_up_u64(uint64_t x, uint64_t a, uint64_t &out) {
    if (a == 0) return false;
    uint64_t t = 0;
    if (!checked_add_u64(x, a - 1, t)) return false;
    out = (t / a) * a;
    return true;
}

bool add_signed_offset_u64(uint64_t base, int32_t delta, uint64_t &out) {
    if (base > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return false;
    const int64_t sum = static_cast<int64_t>(base) + static_cast<int64_t>(delta);
    if (sum < 0) return false;
    out = static_cast<uint64_t>(sum);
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

int32_t rd_i32(const uint8_t *p) {
    int32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

int64_t rd_i64(const uint8_t *p) {
    int64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

uint64_t rd_u64(const uint8_t *p) {
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

void wr_u16(uint8_t *p, uint16_t v) { std::memcpy(p, &v, sizeof(v)); }
void wr_u32(uint8_t *p, uint32_t v) { std::memcpy(p, &v, sizeof(v)); }
void wr_u64(uint8_t *p, uint64_t v) { std::memcpy(p, &v, sizeof(v)); }

std::string hex_upper(const uint8_t *data, size_t n) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.resize(n * 2);
    for (size_t i = 0; i < n; ++i) {
        out[i * 2] = kHex[(data[i] >> 4) & 0xF];
        out[i * 2 + 1] = kHex[data[i] & 0xF];
    }
    return out;
}

bool parse_nso_header_bytes(const uint8_t *head, size_t len, NsoHeader &hdr, NsoErrorInfo &err) {
    if (len < kNsoHeaderSize) {
        err = {"too_small", "the file is only " + std::to_string(len) + " bytes, too small to be an NSO"};
        return false;
    }
    if (std::memcmp(head, "NSO0", 4) != 0) {
        if (len >= 0x204 &&
            (std::memcmp(head + 0x200, "NCA3", 4) == 0 ||
             std::memcmp(head + 0x200, "NCA2", 4) == 0 ||
             std::memcmp(head + 0x200, "NCA0", 4) == 0)) {
            err = {"is_nca", "this is an NCA container, not an NSO: extract the exefs from it and pass the \"main\" or \"sdk\" file inside"};
            return false;
        }
        if (std::memcmp(head, "PFS0", 4) == 0) {
            err = {"is_pfs0", "this is a PFS0 container (an exefs or NSP), not an NSO: extract it and pass the file inside"};
            return false;
        }
        err = {"no_magic", "the file has no NSO0 header, so it is probably still encrypted or not an NSO"};
        return false;
    }

    hdr = NsoHeader{};
    hdr.flags = rd_u32(head + 0x0C);
    hdr.bss_size = rd_u32(head + 0x3C);
    for (int i = 0; i < 3; ++i) {
        const size_t base = 0x10u + 0x10u * static_cast<size_t>(i);
        hdr.segments[i].file_off = rd_u32(head + base + 0);
        hdr.segments[i].mem_off = rd_u32(head + base + 4);
        hdr.segments[i].size = rd_u32(head + base + 8);
        hdr.segments[i].comp_size = rd_u32(head + 0x60u + 4u * static_cast<size_t>(i));
        std::memcpy(hdr.segments[i].hash.data(), head + 0xA0u + 32u * static_cast<size_t>(i), 32);
        if (hdr.segments[i].size > kMaxSegmentSize || hdr.segments[i].comp_size > kMaxSegmentSize) {
            err = {"corrupt", std::string("the ") + kSegNames[i] + " segment size in the NSO header exceeds safe limits"};
            return false;
        }
    }
    if (hdr.bss_size > kMaxSegmentSize) {
        err = {"corrupt", "the NSO bss size exceeds safe limits"};
        return false;
    }
    // Validate monotonic, non-overlapping segment virtual address layout (.text <= .rodata <= .data).
    uint64_t prev_end = 0;
    for (int i = 0; i < 3; ++i) {
        const uint64_t vaddr = hdr.segments[i].mem_off;
        uint64_t vend = 0;
        if (i > 0 && vaddr < prev_end) {
            err = {"corrupt", "NSO segments overlap or are out of virtual address order"};
            return false;
        }
        if (!checked_add_u64(vaddr, hdr.segments[i].size, vend) || vend > kMaxElfOutputSize - kPageSize) {
            err = {"corrupt", "NSO segment virtual address range exceeds safe ELF limits"};
            return false;
        }
        prev_end = vend;
    }
    std::memcpy(hdr.build_id_raw.data(), head + 0x40, 32);
    hdr.build_id_hex = hex_upper(hdr.build_id_raw.data(), 20);
    hdr.dynstr_ro = rd_u32(head + 0x90);
    hdr.dynstr_sz = rd_u32(head + 0x94);
    hdr.dynsym_ro = rd_u32(head + 0x98);
    hdr.dynsym_sz = rd_u32(head + 0x9C);
    return true;
}

struct LoadedSeg {
    const char *name;
    uint64_t vaddr;
    std::vector<uint8_t> data;
};

bool read_mem(const std::array<LoadedSeg, 3> &segs, uint64_t addr, size_t n, std::vector<uint8_t> &out, std::string &err) {
    for (const auto &s : segs) {
        if (s.vaddr <= addr && addr - s.vaddr <= s.data.size() && n <= s.data.size() - (addr - s.vaddr)) {
            const size_t o = static_cast<size_t>(addr - s.vaddr);
            out.assign(s.data.begin() + static_cast<std::ptrdiff_t>(o),
                       s.data.begin() + static_cast<std::ptrdiff_t>(o + n));
            return true;
        }
    }
    char buf[128];
    std::snprintf(buf, sizeof(buf), "address 0x%llx+0x%zx not in a segment",
                  static_cast<unsigned long long>(addr), n);
    err = buf;
    return false;
}

struct SectionSpec {
    std::string name;
    uint64_t addr = 0;
    uint64_t size = 0;
    uint32_t type = 0;
    uint64_t flags = 0;
    uint64_t entsize = 0;
    uint64_t align = 0;
    std::string link;
    uint32_t info = 0;
    uint64_t off = 0;
    uint32_t name_off = 0;
};

struct LoadSeg {
    uint32_t flags = 0;
    uint64_t vaddr = 0;
    uint64_t off = 0;
    uint64_t memsz = 0;
    const std::vector<uint8_t> *data = nullptr;
};

} // namespace

bool lz4_block_decompress(const uint8_t *src, size_t src_len, size_t expected_size,
                          std::vector<uint8_t> &out, std::string &err) {
    out.clear();
    if (expected_size > kMaxSegmentSize) {
        err = "LZ4 uncompressed size exceeds safe limit";
        return false;
    }
    out.reserve(expected_size);
    size_t i = 0;
    while (i < src_len) {
        const uint8_t token = src[i++];
        size_t lit = static_cast<size_t>(token >> 4);
        if (lit == 15) {
            while (true) {
                if (i >= src_len) {
                    err = "truncated LZ4 literal length";
                    return false;
                }
                const uint8_t b = src[i++];
                if (lit > expected_size) {
                    err = "LZ4 literal length overflow";
                    return false;
                }
                lit += b;
                if (b != 255) break;
            }
        }
        if (lit > src_len - i) {
            err = "truncated LZ4 literals";
            return false;
        }
        if (lit > expected_size - out.size()) {
            err = "LZ4 output overflow";
            return false;
        }
        out.insert(out.end(), src + i, src + i + lit);
        i += lit;
        if (i >= src_len) break;

        if (src_len - i < 2) {
            err = "truncated LZ4 offset";
            return false;
        }
        const size_t off = static_cast<size_t>(src[i]) | (static_cast<size_t>(src[i + 1]) << 8);
        i += 2;
        if (off == 0 || off > out.size()) {
            err = "bad LZ4 offset";
            return false;
        }
        size_t ml = static_cast<size_t>(token & 15);
        if (ml == 15) {
            while (true) {
                if (i >= src_len) {
                    err = "truncated LZ4 match length";
                    return false;
                }
                const uint8_t b = src[i++];
                if (ml > expected_size) {
                    err = "LZ4 match length overflow";
                    return false;
                }
                ml += b;
                if (b != 255) break;
            }
        }
        ml += 4;
        if (ml > expected_size - out.size()) {
            err = "LZ4 match overflow";
            return false;
        }
        const size_t start = out.size() - off;
        if (off >= ml) {
            const size_t cur = out.size();
            out.resize(cur + ml);
            std::memcpy(out.data() + cur, out.data() + start, ml);
        } else {
            for (size_t k = 0; k < ml; ++k) {
                out.push_back(out[start + k]);
            }
        }
    }
    if (out.size() != expected_size) {
        err = "LZ4 size mismatch";
        return false;
    }
    return true;
}

bool read_nso_header(const std::string &path, NsoHeader &hdr, NsoErrorInfo &err) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) {
        if (errno == ENOENT) {
            err = {"not_found", "file not found at \"" + path + "\""};
        } else {
            err = {"unreadable", std::string("cannot read the file (") + std::strerror(errno) + ")"};
        }
        return false;
    }
    if (S_ISDIR(st.st_mode)) {
        err = {"is_folder", "this is a folder: pass the NSO file itself, not its folder"};
        return false;
    }
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) {
        err = {"unreadable", std::string("cannot read the file (") + std::strerror(errno) + ")"};
        return false;
    }
    uint8_t head[0x300]{};
    const size_t rd = std::fread(head, 1, sizeof(head), f);
    std::fclose(f);
    return parse_nso_header_bytes(head, rd, hdr, err);
}

bool compute_nso_image_digest(const std::string &path, const NsoHeader &hdr,
                              std::string &sha256_hex_out, NsoErrorInfo &err) {
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) {
        err = {"unreadable", std::string("cannot open NSO file: ") + std::strerror(errno)};
        return false;
    }
    if (std::fseek(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        err = {"unreadable", "cannot seek NSO file"};
        return false;
    }
    const long fsize_l = std::ftell(f);
    if (fsize_l < 0) {
        std::fclose(f);
        err = {"unreadable", "cannot determine NSO file size"};
        return false;
    }
    const uint64_t fsize = static_cast<uint64_t>(fsize_l);
    if (fsize > kMaxNsoFileSize) {
        std::fclose(f);
        err = {"corrupt", "NSO file exceeds maximum supported size"};
        return false;
    }

    snap_util::Sha256 img_hash;
    for (int i = 0; i < 3; ++i) {
        const auto &seg = hdr.segments[i];
        const bool compressed = ((hdr.flags >> i) & 1u) != 0;
        const uint64_t want = compressed ? seg.comp_size : seg.size;
        uint64_t seg_end = 0;
        if (want > kMaxSegmentSize || !checked_add_u64(static_cast<uint64_t>(seg.file_off), want, seg_end) || seg_end > fsize) {
            std::fclose(f);
            err = {"truncated", std::string("the file ends inside the ") + kSegNames[i] + " segment: it is truncated or a partial copy"};
            return false;
        }
        if (std::fseek(f, static_cast<long>(seg.file_off), SEEK_SET) != 0) {
            std::fclose(f);
            err = {"unreadable", "cannot seek to NSO segment"};
            return false;
        }
        std::vector<uint8_t> raw(static_cast<size_t>(want));
        if (want > 0 && std::fread(raw.data(), 1, raw.size(), f) != raw.size()) {
            std::fclose(f);
            err = {"truncated", std::string("short read in ") + kSegNames[i] + " segment"};
            return false;
        }
        std::vector<uint8_t> decomp;
        const std::vector<uint8_t> *buf_ptr = &raw;
        if (compressed) {
            std::string lz_err;
            if (!lz4_block_decompress(raw.data(), raw.size(), seg.size, decomp, lz_err)) {
                std::fclose(f);
                err = {"corrupt", std::string("the ") + kSegNames[i] + " segment does not decompress: the file is damaged"};
                return false;
            }
            buf_ptr = &decomp;
        }
        if (((hdr.flags >> (3 + i)) & 1u) != 0) {
            snap_util::Sha256 sh;
            sh.update(buf_ptr->data(), buf_ptr->size());
            uint8_t got[32]{};
            sh.finish(got);
            if (std::memcmp(got, seg.hash.data(), 32) != 0) {
                std::fclose(f);
                err = {"corrupt", std::string("the ") + kSegNames[i] + " segment does not match its own header hash: the file is damaged"};
                return false;
            }
        }
        img_hash.update(buf_ptr->data(), buf_ptr->size());
    }
    std::fclose(f);
    sha256_hex_out = img_hash.finish_hex();
    return true;
}

bool convert_nso_bytes_to_elf(const std::vector<uint8_t> &nso_bytes,
                              std::vector<uint8_t> &elf_out,
                              std::string &err,
                              std::string *image_sha256_out,
                              std::string *build_id_out) {
    NsoHeader hdr;
    NsoErrorInfo nerr;
    if (!parse_nso_header_bytes(nso_bytes.data(), nso_bytes.size(), hdr, nerr)) {
        err = nerr.message;
        return false;
    }

    std::array<LoadedSeg, 3> segs;
    const char *elf_seg_names[3] = {".text", ".rodata", ".data"};
    snap_util::Sha256 img_hash;
    for (int i = 0; i < 3; ++i) {
        const auto &si = hdr.segments[i];
        const bool compressed = ((hdr.flags >> i) & 1u) != 0;
        const size_t want = compressed ? si.comp_size : si.size;
        if (static_cast<size_t>(si.file_off) > nso_bytes.size() || want > nso_bytes.size() - si.file_off) {
            err = std::string("NSO truncated in ") + elf_seg_names[i];
            return false;
        }
        segs[i].name = elf_seg_names[i];
        segs[i].vaddr = si.mem_off;
        if (compressed) {
            std::string lz_err;
            if (!lz4_block_decompress(nso_bytes.data() + si.file_off, want, si.size, segs[i].data, lz_err)) {
                err = std::string("LZ4 decompress failed for ") + elf_seg_names[i] + ": " + lz_err;
                return false;
            }
        } else {
            segs[i].data.assign(nso_bytes.begin() + static_cast<std::ptrdiff_t>(si.file_off),
                                nso_bytes.begin() + static_cast<std::ptrdiff_t>(si.file_off + want));
        }
        if (segs[i].data.size() != si.size) {
            err = std::string("segment ") + elf_seg_names[i] + " size mismatch";
            return false;
        }
        if (((hdr.flags >> (3 + i)) & 1u) != 0) {
            snap_util::Sha256 sh;
            sh.update(segs[i].data.data(), segs[i].data.size());
            uint8_t got[32]{};
            sh.finish(got);
            if (std::memcmp(got, si.hash.data(), 32) != 0) {
                err = std::string("segment ") + elf_seg_names[i] + " SHA-256 mismatch";
                return false;
            }
        }
        img_hash.update(segs[i].data.data(), segs[i].data.size());
    }
    if (image_sha256_out) *image_sha256_out = img_hash.finish_hex();
    if (build_id_out) *build_id_out = hdr.build_id_hex;

    const auto &text = segs[0];
    const auto &ro = segs[1];
    const auto &data = segs[2];

    // ---- MOD0 ----
    if (text.data.size() < 8) {
        err = "text segment too small for MOD0 pointer";
        return false;
    }
    const uint64_t mod_off = rd_u32(text.data.data() + 4);
    if (mod_off > text.data.size() || text.data.size() - mod_off < 28 ||
        std::memcmp(text.data.data() + mod_off, "MOD0", 4) != 0) {
        err = "MOD0 not found";
        return false;
    }
    const int32_t dyn_o = rd_i32(text.data.data() + mod_off + 4);
    const int32_t bss_s = rd_i32(text.data.data() + mod_off + 8);
    const int32_t ehh_s = rd_i32(text.data.data() + mod_off + 16);
    const int32_t ehh_e = rd_i32(text.data.data() + mod_off + 20);
    uint64_t dynamic = 0;
    uint64_t mod0_bss_start = 0;
    uint64_t mod0_ehh = 0;
    uint64_t mod0_ehh_end = 0;
    if (!add_signed_offset_u64(mod_off, dyn_o, dynamic) ||
        !add_signed_offset_u64(mod_off, bss_s, mod0_bss_start)) {
        err = "MOD0 contains negative or out-of-range dynamic/bss offset";
        return false;
    }
    const bool has_valid_ehh_offsets =
        add_signed_offset_u64(mod_off, ehh_s, mod0_ehh) &&
        add_signed_offset_u64(mod_off, ehh_e, mod0_ehh_end);

    // ---- Dynamic table ----
    std::unordered_map<int64_t, uint64_t> dyn;
    uint64_t a = dynamic;
    std::vector<uint8_t> tmp;
    uint64_t dyn_count = 0;
    while (true) {
        if (++dyn_count > kMaxDynamicEntries) {
            err = "dynamic table exceeds maximum entry count";
            return false;
        }
        if (!read_mem(segs, a, 16, tmp, err)) return false;
        const int64_t tag = rd_i64(tmp.data());
        const uint64_t val = rd_u64(tmp.data() + 8);
        if (!checked_add_u64(a, 16, a)) {
            err = "dynamic table address overflow";
            return false;
        }
        if (tag == 0) break;
        dyn.emplace(tag, val);
    }
    const uint64_t dynamic_size = a - dynamic;

    // ---- Memory layout ----
    uint64_t data_end = 0;
    uint64_t bss_start = 0;
    if (!checked_add_u64(data.vaddr, data.data.size(), data_end) ||
        !checked_align_up_u64(data_end, kPageSize, bss_start)) {
        err = "data segment layout overflow";
        return false;
    }
    if (mod0_bss_start != bss_start) bss_start = mod0_bss_start;
    if (bss_start < data.vaddr) {
        err = "MOD0 bss_start precedes .data segment";
        return false;
    }
    const uint64_t bss_size = hdr.bss_size;
    uint64_t bss_end = 0;
    if (!checked_add_u64(bss_start, bss_size, bss_end)) {
        err = "bss layout overflow";
        return false;
    }
    const uint64_t data_memsz = bss_end - data.vaddr;
    if (data_memsz > kMaxElfOutputSize) {
        err = "data+bss memory size exceeds safe limit";
        return false;
    }

    // ---- Derived sections ----
    std::vector<SectionSpec> der;
    bool der_overflow = false;
    auto add_der = [&](const std::string &name, uint64_t addr, uint64_t size, uint32_t type,
                       uint64_t flags, uint64_t entsize, uint64_t al, const std::string &link = "", uint32_t info = 0) {
        if (size > 0) {
            uint64_t end_a = 0;
            if (!checked_add_u64(addr, size, end_a)) {
                der_overflow = true;
                return;
            }
            SectionSpec s;
            s.name = name;
            s.addr = addr;
            s.size = size;
            s.type = type;
            s.flags = flags;
            s.entsize = entsize;
            s.align = al;
            s.link = link;
            s.info = info;
            der.push_back(std::move(s));
        }
    };

    if (!dyn.count(5) || !dyn.count(6) || !dyn.count(7) || !dyn.count(8) || !dyn.count(10)) {
        err = "dynamic table missing required DT_STRTAB/DT_SYMTAB/DT_RELA/DT_RELASZ/DT_STRSZ";
        return false;
    }

    uint64_t nsym = hdr.dynsym_sz / 24;
    if (dyn.count(4)) {
        if (!read_mem(segs, dyn[4], 8, tmp, err)) return false;
        nsym = rd_u32(tmp.data() + 4);
    }
    uint64_t dynsym_bytes = 0;
    if (!checked_mul_u64(nsym, 24, dynsym_bytes) || dynsym_bytes > kMaxSegmentSize) {
        err = "dynsym size overflow";
        return false;
    }
    add_der(".dynsym", dyn[6], dynsym_bytes, 11, kShfAlloc, 24, 8, ".dynstr", 1);
    add_der(".dynstr", dyn[5], dyn[10], 3, kShfAlloc, 0, 1);
    if (dyn.count(4)) {
        if (!read_mem(segs, dyn[4], 8, tmp, err)) return false;
        const uint64_t nb = rd_u32(tmp.data());
        const uint64_t nc = rd_u32(tmp.data() + 4);
        uint64_t nb_nc = 0, words_b = 0, hash_sz = 0;
        if (!checked_add_u64(nb, nc, nb_nc) ||
            !checked_mul_u64(nb_nc, 4, words_b) ||
            !checked_add_u64(8, words_b, hash_sz) ||
            hash_sz > kMaxSegmentSize) {
            err = "DT_HASH section size overflow";
            return false;
        }
        add_der(".hash", dyn[4], hash_sz, 5, kShfAlloc, 4, 8, ".dynsym");
    }
    if (dyn.count(0x6ffffef5)) {
        if (!read_mem(segs, dyn[0x6ffffef5], 16, tmp, err)) return false;
        const uint64_t nb = rd_u32(tmp.data() + 0);
        const uint64_t so = rd_u32(tmp.data() + 4);
        const uint64_t bs = rd_u32(tmp.data() + 8);
        if (nsym >= so) {
            uint64_t b1 = 0, b2 = 0, b3 = 0, s1 = 0, s2 = 0, s3 = 0, gsz = 0;
            if (!checked_mul_u64(8, bs, b1) ||
                !checked_mul_u64(4, nb, b2) ||
                !checked_mul_u64(4, nsym - so, b3) ||
                !checked_add_u64(16, b1, s1) ||
                !checked_add_u64(s1, b2, s2) ||
                !checked_add_u64(s2, b3, s3) ||
                !checked_align_up_u64(s3, 8, gsz) ||
                gsz > kMaxSegmentSize) {
                err = "DT_GNU_HASH section size overflow";
                return false;
            }
            add_der(".gnu.hash", dyn[0x6ffffef5], gsz, 0x6ffffff6u, kShfAlloc, 0, 8, ".dynsym");
        }
    }
    add_der(".rela.dyn", dyn[7], dyn[8], 4, kShfAlloc, 24, 8, ".dynsym");
    if (dyn.count(23) && dyn.count(2)) {
        add_der(".rela.plt", dyn[23], dyn[2], 4, kShfAlloc, 24, 8, ".dynsym");
    }
    const uint64_t nplt = dyn.count(2) ? (dyn[2] / 24) : 0;
    if (nplt > 0) {
        uint64_t plt_bytes = 0;
        if (!checked_mul_u64(16, nplt, plt_bytes) || text.data.size() < plt_bytes) {
            err = "text segment smaller than PLT heuristic";
            return false;
        }
        add_der(".plt", text.data.size() - plt_bytes, plt_bytes, 1, kShfAlloc | kShfExec, 16, 16);
        if (dyn.count(3)) {
            uint64_t gotplt_slots = 0, gotplt_bytes = 0;
            if (!checked_add_u64(nplt, 3, gotplt_slots) ||
                !checked_mul_u64(8, gotplt_slots, gotplt_bytes)) {
                err = "got.plt size overflow";
                return false;
            }
            add_der(".got.plt", dyn[3], gotplt_bytes, 1, kShfAlloc | kShfWrite, 8, 8);
            if (dyn.count(25)) {
                uint64_t g = 0;
                if (checked_add_u64(dyn[3], gotplt_bytes, g) && dyn[25] > g) {
                    add_der(".got", g, dyn[25] - g, 1, kShfAlloc | kShfWrite, 8, 8);
                }
            }
        }
    }
    add_der(".dynamic", dynamic, dynamic_size, 6, kShfAlloc | kShfWrite, 16, 8, ".dynstr");
    if (dyn.count(25) && dyn.count(27)) {
        add_der(".init_array", dyn[25], dyn[27], 14, kShfAlloc | kShfWrite, 8, 8);
    }
    if (dyn.count(26) && dyn.count(28)) {
        add_der(".fini_array", dyn[26], dyn[28], 15, kShfAlloc | kShfWrite, 8, 8);
    }

    // eh_frame_hdr / eh_frame
    bool has_eh_frame = false;
    if (has_valid_ehh_offsets && mod0_ehh_end > mod0_ehh && read_mem(segs, mod0_ehh, 8, tmp, err)) {
        if (tmp[0] == 1 && tmp[1] == 0x1B) {
            uint64_t ehh_plus4 = 0;
            uint64_t eh_frame = 0;
            const uint64_t ro_end = ro.vaddr + ro.data.size();
            if (!checked_add_u64(mod0_ehh, 4, ehh_plus4) ||
                !add_signed_offset_u64(ehh_plus4, rd_i32(tmp.data() + 4), eh_frame) ||
                eh_frame < ro.vaddr || eh_frame > ro_end) {
                err = "eh_frame address out of .rodata bounds";
                return false;
            }
            add_der(".eh_frame_hdr", mod0_ehh, mod0_ehh_end - mod0_ehh, 1, kShfAlloc, 0, 4);
            uint64_t p = eh_frame;
            while (ro_end - p >= 4) {
                if (!read_mem(segs, p, 4, tmp, err)) return false;
                const uint32_t raw_ln = rd_u32(tmp.data());
                if (raw_ln == 0) {
                    p += 4;
                    break;
                }
                uint64_t step = 0;
                if (raw_ln == 0xFFFFFFFFu) {
                    if (ro_end - p < 12) {
                        err = "truncated 64-bit eh_frame record";
                        return false;
                    }
                    if (!read_mem(segs, p + 4, 8, tmp, err)) return false;
                    const uint64_t ext_ln = rd_u64(tmp.data());
                    if (ext_ln == 0 || ext_ln > ro_end - p - 12) {
                        err = "invalid 64-bit eh_frame record length";
                        return false;
                    }
                    step = ext_ln + 12;
                } else {
                    if (static_cast<uint64_t>(raw_ln) > ro_end - p - 4) {
                        err = "invalid eh_frame record length";
                        return false;
                    }
                    step = static_cast<uint64_t>(raw_ln) + 4;
                }
                p += step;
            }
            add_der(".eh_frame", eh_frame, p - eh_frame, 1, kShfAlloc, 0, 8);
            has_eh_frame = true;
        }
    } else {
        err.clear();
    }
    if (der_overflow) {
        err = "derived section address+size overflow";
        return false;
    }

    std::sort(der.begin(), der.end(), [](const SectionSpec &x, const SectionSpec &y) {
        return x.addr < y.addr;
    });
    for (size_t i = 0; i + 1 < der.size(); ++i) {
        if (der[i].addr + der[i].size > der[i + 1].addr) {
            err = "derived sections overlap: " + der[i].name + " / " + der[i + 1].name;
            return false;
        }
    }

    // ---- Carve segments into non-overlapping sections ----
    std::vector<SectionSpec> sections;
    size_t der_used = 0;
    auto carve = [&](const char *seg_name, uint64_t base, uint64_t size, uint32_t type, uint64_t flags, uint64_t al) {
        uint64_t cur = base;
        for (const auto &s : der) {
            if (s.addr >= base && s.addr < base + size) {
                if (s.addr > cur) {
                    SectionSpec gap;
                    gap.name = seg_name;
                    gap.addr = cur;
                    gap.size = s.addr - cur;
                    gap.type = type;
                    gap.flags = flags;
                    gap.align = al;
                    sections.push_back(std::move(gap));
                }
                sections.push_back(s);
                ++der_used;
                cur = s.addr + s.size;
            }
        }
        if (cur < base + size) {
            SectionSpec tail;
            tail.name = seg_name;
            tail.addr = cur;
            tail.size = base + size - cur;
            tail.type = type;
            tail.flags = flags;
            tail.align = al;
            sections.push_back(std::move(tail));
        }
    };

    carve(".text", text.vaddr, text.data.size(), 1, kShfAlloc | kShfExec, 0x1000);
    carve(".rodata", ro.vaddr, ro.data.size(), 1, kShfAlloc, 0x1000);
    carve(".data", data.vaddr, data.data.size(), 1, kShfAlloc | kShfWrite, 0x1000);
    {
        SectionSpec bss;
        bss.name = ".bss";
        bss.addr = bss_start;
        bss.size = bss_size;
        bss.type = 8; // SHT_NOBITS
        bss.flags = kShfAlloc | kShfWrite;
        bss.align = 0x1000;
        sections.push_back(std::move(bss));
    }
    if (der_used != der.size()) {
        err = "derived section outside segments";
        return false;
    }

    // ---- File layout (file offset = vaddr + PAGE) ----
    std::array<LoadSeg, 3> seg_list = {{
        {5u, text.vaddr, text.vaddr + kPageSize, text.data.size(), &text.data},
        {4u, ro.vaddr, ro.vaddr + kPageSize, ro.data.size(), &ro.data},
        {6u, data.vaddr, data.vaddr + kPageSize, data_memsz, &data.data},
    }};
    const LoadSeg &last = seg_list[2];
    const uint64_t tail_off = last.off + last.data->size();

    for (auto &s : sections) {
        if (s.type == 8) {
            s.off = last.off + (s.addr - last.vaddr);
        } else {
            for (const auto &g : seg_list) {
                if (g.vaddr <= s.addr && s.addr < g.vaddr + g.data->size()) {
                    s.off = g.off + (s.addr - g.vaddr);
                    break;
                }
            }
        }
    }

    // Build-ID note (20-byte build id)
    std::vector<uint8_t> note(16 + 20, 0);
    wr_u32(note.data() + 0, 4);
    wr_u32(note.data() + 4, 20);
    wr_u32(note.data() + 8, 3);
    std::memcpy(note.data() + 12, "GNU\0", 4);
    std::memcpy(note.data() + 16, hdr.build_id_raw.data(), 20);

    uint64_t note_off = 0;
    if (!checked_align_up_u64(tail_off, 4, note_off)) {
        err = "ELF build-id note offset overflow";
        return false;
    }
    SectionSpec note_sec;
    note_sec.name = ".note.gnu.build-id";
    note_sec.size = note.size();
    note_sec.type = 7; // SHT_NOTE
    note_sec.align = 4;
    note_sec.off = note_off;

    SectionSpec shstr_sec;
    shstr_sec.name = ".shstrtab";
    shstr_sec.type = 3; // SHT_STRTAB
    shstr_sec.align = 1;

    std::vector<SectionSpec> all_secs;
    all_secs.reserve(sections.size() + 3);
    all_secs.push_back(SectionSpec{}); // null section 0
    for (auto &s : sections) all_secs.push_back(std::move(s));
    all_secs.push_back(std::move(note_sec));
    all_secs.push_back(std::move(shstr_sec));
    if (all_secs.size() >= 0xFF00u) {
        err = "ELF section count exceeds 16-bit header limit";
        return false;
    }

    std::string names;
    names.push_back('\0');
    for (size_t i = 1; i < all_secs.size(); ++i) {
        all_secs[i].name_off = static_cast<uint32_t>(names.size());
        names += all_secs[i].name;
        names.push_back('\0');
    }
    uint64_t shstr_off = 0, shstr_end = 0, shoff = 0;
    if (!checked_add_u64(note_off, note.size(), shstr_off) ||
        !checked_add_u64(shstr_off, names.size(), shstr_end) ||
        !checked_align_up_u64(shstr_end, 8, shoff)) {
        err = "ELF section header table offset overflow";
        return false;
    }
    all_secs.back().off = shstr_off;
    all_secs.back().size = names.size();

    // Match scripts/nso2elf.py dict comprehension: last occurrence wins per name.
    std::unordered_map<std::string, uint32_t> sec_idx;
    for (size_t i = 0; i < all_secs.size(); ++i) {
        sec_idx[all_secs[i].name] = static_cast<uint32_t>(i);
    }

    struct RawPhdr {
        uint32_t type, flags;
        uint64_t off, vaddr, paddr, filesz, memsz, align;
    };
    std::vector<RawPhdr> phdrs;
    for (const auto &g : seg_list) {
        phdrs.push_back({kPtLoad, g.flags, g.off, g.vaddr, g.vaddr, g.data->size(), g.memsz, kPageSize});
    }
    phdrs.push_back({kPtDynamic, 6, dynamic + kPageSize, dynamic, dynamic, dynamic_size, dynamic_size, 8});
    if (has_eh_frame) {
        phdrs.push_back({kPtGnuEhFrame, 4, mod0_ehh + kPageSize, mod0_ehh, mod0_ehh,
                         mod0_ehh_end - mod0_ehh, mod0_ehh_end - mod0_ehh, 4});
    }
    phdrs.push_back({kPtNote, 4, note_off, 0, 0, note.size(), note.size(), 4});
    phdrs.push_back({kPtGnuStack, 6, 0, 0, 0, 0, 0, 16});

    if (64 + 56 * phdrs.size() > kPageSize) {
        err = "ELF program headers overflow first page";
        return false;
    }

    uint64_t shdr_bytes = 0, total_size = 0;
    if (!checked_mul_u64(64, all_secs.size(), shdr_bytes) ||
        !checked_add_u64(shoff, shdr_bytes, total_size) ||
        total_size > kMaxElfOutputSize) {
        err = "ELF output image size exceeds safe limit";
        return false;
    }
    for (const auto &g : seg_list) {
        uint64_t g_end = 0;
        if (!checked_add_u64(g.off, g.data->size(), g_end) || g_end > note_off || g_end > total_size) {
            err = "ELF segment file range out of output bounds";
            return false;
        }
    }
    elf_out.assign(static_cast<size_t>(total_size), 0);

    // ELF64 header
    elf_out[0] = 0x7F;
    elf_out[1] = 'E';
    elf_out[2] = 'L';
    elf_out[3] = 'F';
    elf_out[4] = 2; // ELFCLASS64
    elf_out[5] = 1; // ELFDATA2LSB
    elf_out[6] = 1; // EV_CURRENT
    elf_out[7] = 0; // ELFOSABI_NONE
    wr_u16(elf_out.data() + 16, 3);   // ET_DYN
    wr_u16(elf_out.data() + 18, 183); // EM_AARCH64
    wr_u32(elf_out.data() + 20, 1);   // EV_CURRENT
    wr_u64(elf_out.data() + 24, 0);   // e_entry
    wr_u64(elf_out.data() + 32, 64);  // e_phoff
    wr_u64(elf_out.data() + 40, shoff);
    wr_u32(elf_out.data() + 48, 0);   // e_flags
    wr_u16(elf_out.data() + 52, 64);  // e_ehsize
    wr_u16(elf_out.data() + 54, 56);  // e_phentsize
    wr_u16(elf_out.data() + 56, static_cast<uint16_t>(phdrs.size()));
    wr_u16(elf_out.data() + 58, 64);  // e_shentsize
    wr_u16(elf_out.data() + 60, static_cast<uint16_t>(all_secs.size()));
    wr_u16(elf_out.data() + 62, static_cast<uint16_t>(sec_idx[".shstrtab"]));

    // Program headers
    for (size_t i = 0; i < phdrs.size(); ++i) {
        uint8_t *p = elf_out.data() + 64 + 56 * i;
        wr_u32(p + 0, phdrs[i].type);
        wr_u32(p + 4, phdrs[i].flags);
        wr_u64(p + 8, phdrs[i].off);
        wr_u64(p + 16, phdrs[i].vaddr);
        wr_u64(p + 24, phdrs[i].paddr);
        wr_u64(p + 32, phdrs[i].filesz);
        wr_u64(p + 40, phdrs[i].memsz);
        wr_u64(p + 48, phdrs[i].align);
    }

    // Segments, build-id note, shstrtab
    for (const auto &g : seg_list) {
        if (!g.data->empty()) {
            std::memcpy(elf_out.data() + g.off, g.data->data(), g.data->size());
        }
    }
    std::memcpy(elf_out.data() + note_off, note.data(), note.size());
    std::memcpy(elf_out.data() + all_secs.back().off, names.data(), names.size());

    // Section headers
    for (size_t i = 0; i < all_secs.size(); ++i) {
        const auto &s = all_secs[i];
        const uint32_t link = s.link.empty() ? 0 : sec_idx[s.link];
        uint8_t *p = elf_out.data() + shoff + 64 * i;
        wr_u32(p + 0, s.name_off);
        wr_u32(p + 4, s.type);
        wr_u64(p + 8, s.flags);
        wr_u64(p + 16, s.addr);
        wr_u64(p + 24, s.off);
        wr_u64(p + 32, s.size);
        wr_u32(p + 40, link);
        wr_u32(p + 44, s.info);
        wr_u64(p + 48, s.align);
        wr_u64(p + 56, s.entsize);
    }

    return true;
}

bool convert_nso_file_to_elf(const std::string &nso_path,
                             const std::string &elf_path,
                             std::string &err,
                             std::string *image_sha256_out,
                             std::string *build_id_out) {
    FILE *in = std::fopen(nso_path.c_str(), "rb");
    if (!in) {
        err = "cannot open NSO \"" + nso_path + "\": " + std::strerror(errno);
        return false;
    }
    if (std::fseek(in, 0, SEEK_END) != 0) {
        std::fclose(in);
        err = "cannot seek NSO \"" + nso_path + "\"";
        return false;
    }
    const long sz = std::ftell(in);
    if (sz < 0 || static_cast<uint64_t>(sz) > kMaxNsoFileSize) {
        std::fclose(in);
        err = "invalid or oversized NSO \"" + nso_path + "\"";
        return false;
    }
    std::rewind(in);
    std::vector<uint8_t> raw(static_cast<size_t>(sz));
    const bool rd_ok = raw.empty() || std::fread(raw.data(), 1, raw.size(), in) == raw.size();
    std::fclose(in);
    if (!rd_ok) {
        err = "short read from NSO \"" + nso_path + "\"";
        return false;
    }

    std::vector<uint8_t> elf;
    if (!convert_nso_bytes_to_elf(raw, elf, err, image_sha256_out, build_id_out)) {
        return false;
    }

    std::error_code ec;
    const fs::path dst(elf_path);
    if (!dst.parent_path().empty()) {
        fs::create_directories(dst.parent_path(), ec);
        if (ec) {
            err = "cannot create directory for \"" + elf_path + "\": " + ec.message();
            return false;
        }
    }
    const fs::path tmp = dst.string() + ".tmp." + std::to_string(static_cast<long>(::getpid()));
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) {
        err = "cannot create temporary ELF \"" + tmp.string() + "\": " + std::strerror(errno);
        return false;
    }
    size_t written = 0;
    bool ok = true;
    while (written < elf.size()) {
        const ssize_t w = ::write(fd, elf.data() + written, elf.size() - written);
        if (w < 0) {
            if (errno == EINTR) continue;
            err = "cannot write ELF \"" + tmp.string() + "\": " + std::strerror(errno);
            ok = false;
            break;
        }
        written += static_cast<size_t>(w);
    }
    if (ok && ::fsync(fd) != 0) {
        err = "cannot fsync ELF \"" + tmp.string() + "\": " + std::strerror(errno);
        ok = false;
    }
    if (::close(fd) != 0 && ok) {
        err = "cannot close ELF \"" + tmp.string() + "\": " + std::strerror(errno);
        ok = false;
    }
    if (!ok) {
        fs::remove(tmp, ec);
        return false;
    }
    fs::rename(tmp, dst, ec);
    if (ec) {
        fs::remove(tmp, ec);
        err = "cannot move ELF into place \"" + elf_path + "\": " + ec.message();
        return false;
    }
    fsync_parent_dir(dst);
    return true;
}

} // namespace snap_linux
