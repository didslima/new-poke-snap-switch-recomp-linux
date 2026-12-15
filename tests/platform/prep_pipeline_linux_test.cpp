// SPDX-License-Identifier: MIT
// Comprehensive automated tests for the Linux preparation & persistent cache pipeline:
//  1. Native NSO0 -> ELF64 conversion (uncompressed + LZ4-compressed, byte-identical vs scripts/nso2elf.py)
//  2. Native v2.0.1 version verification (Build IDs, segment SHA-256, RomFS sentinels & listing SHA-256)
//  3. Persistent stage cache (atomic commit, reuse, stale sweep, eviction, symlink refusal, saves-untouched clean)
//  4. PFS0 (.nsp) & nested HFS0 (.xci) container parsing & streaming copy
//  5. prod.keys hygiene (names-only inspection, secret scrubbing) & mock nstool end-to-end extraction + cancel/resume
#include "linux/container_linux.h"
#include "linux/dump_extract_linux.h"
#include "linux/nso2elf_linux.h"
#include "linux/prep_cache_linux.h"
#include "linux/prep_controller_linux.h"
#include "linux/version_check_linux.h"
#include "util/sha256.h"

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::atomic<int> g_checks{0};
std::atomic<int> g_fail{0};

#define CHECK(expr)                                                                      \
    do {                                                                                 \
        g_checks.fetch_add(1);                                                           \
        if (!(expr)) {                                                                   \
            g_fail.fetch_add(1);                                                         \
            std::fprintf(stderr, "CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        }                                                                                \
    } while (0)

void wr32(std::vector<uint8_t> &b, size_t off, uint32_t v) { std::memcpy(b.data() + off, &v, 4); }
uint32_t rd32_host(const std::vector<uint8_t> &b, size_t off) { uint32_t v = 0; std::memcpy(&v, b.data() + off, 4); return v; }
void wr64(std::vector<uint8_t> &b, size_t off, uint64_t v) { std::memcpy(b.data() + off, &v, 8); }
void wri32(std::vector<uint8_t> &b, size_t off, int32_t v) { std::memcpy(b.data() + off, &v, 4); }
void wri64(std::vector<uint8_t> &b, size_t off, int64_t v) { std::memcpy(b.data() + off, &v, 8); }

void write_bytes(const fs::path &p, const std::vector<uint8_t> &data) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
}

void write_text(const fs::path &p, const std::string &txt) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << txt;
}

// Builds a structurally valid synthetic Switch NSO0 with MOD0 + dynamic table + dynsym/dynstr/hash/rela.
std::vector<uint8_t> make_synthetic_nso(const uint8_t build_id[20], bool compress_text_lz4, uint8_t salt) {
    // .text: 0x1000 bytes; offset 4 -> mod_off = 0x100; MOD0 at 0x100
    std::vector<uint8_t> text(0x1000, 0);
    wr32(text, 0x00, 0x14000001u); // dummy b
    wr32(text, 0x04, 0x100u);      // mod_off
    std::memcpy(text.data() + 0x100, "MOD0", 4);
    // dynamic at 0x2000 (inside .data, relative to mod_off=0x100 -> +0x1F00)
    wri32(text, 0x104, 0x1F00);    // dyn_o -> 0x2000
    wri32(text, 0x108, 0x2F00);    // bss_s -> 0x3000
    wri32(text, 0x10C, 0x3F00);    // bss_e -> 0x4000
    wri32(text, 0x110, 0);         // ehh_s
    wri32(text, 0x114, 0);         // ehh_e
    wri32(text, 0x118, 0x2F00);    // runtime_module
    for (size_t i = 0x200; i < 0x400; ++i) text[i] = static_cast<uint8_t>((i + salt) & 0xFFu);

    // .rodata at vaddr 0x1000, size 0x1000:
    //   0x1000: .dynstr ("\0foo\0", len 5)
    //   0x1100: .dynsym (2 entries x 24 = 48 bytes)
    //   0x1200: .hash   (nbucket=1, nchain=2, 1+2 words = 20 bytes)
    //   0x1300: .rela.dyn (1 entry x 24 = 24 bytes)
    std::vector<uint8_t> ro(0x1000, 0);
    ro[0] = 0; ro[1] = 'f'; ro[2] = 'o'; ro[3] = 'o'; ro[4] = 0;
    // sym[1]: st_name=1, st_info=0x12 (STB_GLOBAL|STT_FUNC), st_shndx=1, st_value=0x200, st_size=0x10
    wr32(ro, 0x100 + 24 + 0, 1);
    ro[0x100 + 24 + 4] = 0x12;
    ro[0x100 + 24 + 6] = 1;
    wr64(ro, 0x100 + 24 + 8, 0x200);
    wr64(ro, 0x100 + 24 + 16, 0x10);
    // hash: nbucket=1, nchain=2
    wr32(ro, 0x200, 1);
    wr32(ro, 0x204, 2);
    // rela.dyn: r_offset=0x2200, r_info=1027 (R_AARCH64_RELATIVE), r_addend=0x200
    wr64(ro, 0x300, 0x2200);
    wr64(ro, 0x308, 1027);
    wr64(ro, 0x310, 0x200);

    // .data at vaddr 0x2000, size 0x1000:
    //   0x2000: .dynamic
    std::vector<uint8_t> data(0x1000, 0);
    size_t d = 0;
    auto push_dyn = [&](int64_t tag, uint64_t val) {
        wri64(data, d, tag);
        wr64(data, d + 8, val);
        d += 16;
    };
    push_dyn(4, 0x1200);  // DT_HASH
    push_dyn(5, 0x1000);  // DT_STRTAB
    push_dyn(6, 0x1100);  // DT_SYMTAB
    push_dyn(7, 0x1300);  // DT_RELA
    push_dyn(8, 24);      // DT_RELASZ
    push_dyn(10, 5);      // DT_STRSZ
    push_dyn(0, 0);
    data[0x500] = salt;

    // Optional LZ4 literal-only encoding of text (valid raw LZ4 block)
    std::vector<uint8_t> text_stored = text;
    uint32_t flags = (1u << 3) | (1u << 4) | (1u << 5); // check all 3 segment SHA-256 hashes
    if (compress_text_lz4) {
        flags |= 1u; // text compressed
        text_stored.clear();
        // Token: 15 literals + extended length (text.size() - 15) as 255 chunks + remainder, no match.
        text_stored.push_back(0xF0u);
        size_t rem = text.size() - 15;
        while (rem >= 255) {
            text_stored.push_back(255u);
            rem -= 255;
        }
        text_stored.push_back(static_cast<uint8_t>(rem));
        text_stored.insert(text_stored.end(), text.begin(), text.end());
    }

    const uint32_t off_text = 0x100;
    const uint32_t off_ro = off_text + static_cast<uint32_t>(text_stored.size());
    const uint32_t off_data = off_ro + static_cast<uint32_t>(ro.size());
    std::vector<uint8_t> nso(off_data + data.size(), 0);

    std::memcpy(nso.data(), "NSO0", 4);
    wr32(nso, 0x0C, flags);
    // text header
    wr32(nso, 0x10, off_text); wr32(nso, 0x14, 0x0000); wr32(nso, 0x18, static_cast<uint32_t>(text.size()));
    // rodata header
    wr32(nso, 0x20, off_ro);   wr32(nso, 0x24, 0x1000); wr32(nso, 0x28, static_cast<uint32_t>(ro.size()));
    // data header
    wr32(nso, 0x30, off_data); wr32(nso, 0x34, 0x2000); wr32(nso, 0x38, static_cast<uint32_t>(data.size()));
    wr32(nso, 0x3C, 0x1000); // bss_size
    std::memcpy(nso.data() + 0x40, build_id, 20);
    wr32(nso, 0x60, static_cast<uint32_t>(text_stored.size()));
    wr32(nso, 0x64, static_cast<uint32_t>(ro.size()));
    wr32(nso, 0x68, static_cast<uint32_t>(data.size()));
    wr32(nso, 0x90, 0x0); wr32(nso, 0x94, 5);
    wr32(nso, 0x98, 0x100); wr32(nso, 0x9C, 48);

    // Segment hashes at 0xA0, 0xC0, 0xE0
    auto put_sha = [&](size_t dst_off, const std::vector<uint8_t> &seg) {
        snap_util::Sha256 h;
        h.update(seg.data(), seg.size());
        h.finish(nso.data() + dst_off);
    };
    put_sha(0xA0, text);
    put_sha(0xC0, ro);
    put_sha(0xE0, data);

    std::memcpy(nso.data() + off_text, text_stored.data(), text_stored.size());
    std::memcpy(nso.data() + off_ro, ro.data(), ro.size());
    std::memcpy(nso.data() + off_data, data.data(), data.size());
    return nso;
}

// Builds a synthetic PFS0 (.nsp) containing named byte payloads.
std::vector<uint8_t> make_pfs0(const std::vector<std::pair<std::string, std::vector<uint8_t>>> &files) {
    std::string strs;
    std::vector<uint32_t> name_offs;
    for (const auto &kv : files) {
        name_offs.push_back(static_cast<uint32_t>(strs.size()));
        strs += kv.first;
        strs.push_back('\0');
    }
    while (strs.size() % 16 != 0) strs.push_back('\0');
    const size_t data0 = 16 + files.size() * 0x18 + strs.size();
    uint64_t cur = 0;
    std::vector<uint8_t> out(data0, 0);
    std::memcpy(out.data(), "PFS0", 4);
    wr32(out, 4, static_cast<uint32_t>(files.size()));
    wr32(out, 8, static_cast<uint32_t>(strs.size()));
    for (size_t i = 0; i < files.size(); ++i) {
        const size_t eo = 16 + i * 0x18;
        wr64(out, eo + 0, cur);
        wr64(out, eo + 8, files[i].second.size());
        wr32(out, eo + 16, name_offs[i]);
        cur += files[i].second.size();
    }
    std::memcpy(out.data() + 16 + files.size() * 0x18, strs.data(), strs.size());
    for (const auto &kv : files) {
        out.insert(out.end(), kv.second.begin(), kv.second.end());
    }
    return out;
}

std::vector<uint8_t> make_hfs0(const std::vector<std::pair<std::string, std::vector<uint8_t>>> &files) {
    std::string strs;
    std::vector<uint32_t> name_offs;
    for (const auto &kv : files) {
        name_offs.push_back(static_cast<uint32_t>(strs.size()));
        strs += kv.first;
        strs.push_back('\0');
    }
    while (strs.size() % 16 != 0) strs.push_back('\0');
    const size_t data0 = 16 + files.size() * 0x40 + strs.size();
    uint64_t cur = 0;
    std::vector<uint8_t> out(data0, 0);
    std::memcpy(out.data(), "HFS0", 4);
    wr32(out, 4, static_cast<uint32_t>(files.size()));
    wr32(out, 8, static_cast<uint32_t>(strs.size()));
    for (size_t i = 0; i < files.size(); ++i) {
        const size_t eo = 16 + i * 0x40;
        wr64(out, eo + 0, cur);
        wr64(out, eo + 8, files[i].second.size());
        wr32(out, eo + 16, name_offs[i]);
        cur += files[i].second.size();
    }
    std::memcpy(out.data() + 16 + files.size() * 0x40, strs.data(), strs.size());
    for (const auto &kv : files) {
        out.insert(out.end(), kv.second.begin(), kv.second.end());
    }
    return out;
}

std::vector<uint8_t> make_xci(const std::vector<std::pair<std::string, std::vector<uint8_t>>> &secure_files,
                              const std::vector<std::pair<std::string, std::vector<uint8_t>>> &update_files) {
    const auto sec_hfs = make_hfs0(secure_files);
    const auto upd_hfs = make_hfs0(update_files);
    const auto root_hfs = make_hfs0({{"update", upd_hfs}, {"secure", sec_hfs}});
    const uint64_t root_off = 0x1000;
    std::vector<uint8_t> xci(root_off + root_hfs.size(), 0);
    std::memcpy(xci.data() + 0x100, "HEAD", 4);
    wr64(xci, 0x130, root_off);
    wr64(xci, 0x138, root_hfs.size());
    std::memcpy(xci.data() + root_off, root_hfs.data(), root_hfs.size());
    return xci;
}

// Builds a synthetic VersionTable matching our test NSOs and synthetic RomFS tree.
snap_linux::VersionTable build_test_version_table(const fs::path &main_nso, const fs::path &sdk_nso,
                                                  const fs::path &romfs_dir) {
    snap_linux::VersionTable t;
    t.game_version = "2.0.1 (v262144)";
    snap_linux::NsoHeader mh, sh;
    snap_linux::NsoErrorInfo ne;
    CHECK(snap_linux::read_nso_header(main_nso.string(), mh, ne));
    CHECK(snap_linux::read_nso_header(sdk_nso.string(), sh, ne));
    std::string md, sd;
    CHECK(snap_linux::compute_nso_image_digest(main_nso.string(), mh, md, ne));
    CHECK(snap_linux::compute_nso_image_digest(sdk_nso.string(), sh, sd, ne));
    t.main_nso = {mh.build_id_hex, md};
    t.sdk_nso = {sh.build_id_hex, sd};
    t.known_versions = {
        {"1.0.0 (v0)", "1111111111111111111111111111111111111111", sh.build_id_hex},
        {"2.0.0 (v196608)", mh.build_id_hex, sh.build_id_hex},
        {"2.0.1 (v262144)", mh.build_id_hex, sh.build_id_hex},
    };
    t.romfs_file_count = 2;
    t.romfs_sentinels = {
        {snap_linux::romfs_path_key("common/a.bin"), 4},
        {snap_linux::romfs_path_key("nx/b.bin"), 6},
    };
    const auto rchk = snap_linux::check_romfs_version(romfs_dir.string(), t, false, true);
    t.romfs_listing_sha256 = rchk.listing_sha256;
    return t;
}

} // namespace

int main() {
    const fs::path base = fs::temp_directory_path() / ("snap_prep_test_" + std::to_string(static_cast<long>(::getpid())));
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base, ec);

    const uint8_t kMainBid[20] = {0xDD, 0xB9, 0x00, 0xFF, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    const uint8_t kSdkBid[20]  = {0x06, 0x17, 0xF6, 0x69, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 17};
    const uint8_t kOldBid[20]  = {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11,
                                  0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11};

    // -------------------------------------------------------------------------
    // 1. NSO0 -> ELF64 native conversion (uncompressed + LZ4) + byte-identical vs scripts/nso2elf.py
    // -------------------------------------------------------------------------
    const fs::path ext_dir = base / "extracted_game";
    const fs::path main_nso = ext_dir / "exefs" / "main";
    const fs::path sdk_nso = ext_dir / "exefs" / "sdk";
    const fs::path romfs_dir = ext_dir / "romfs";
    const auto main_nso_bytes = make_synthetic_nso(kMainBid, false, 0x11);
    const auto main_nso_lz4 = make_synthetic_nso(kMainBid, true, 0x11);
    const auto sdk_nso_bytes = make_synthetic_nso(kSdkBid, false, 0x22);
    write_bytes(main_nso, main_nso_bytes);
    write_bytes(ext_dir / "exefs" / "main_lz4", main_nso_lz4);
    write_bytes(sdk_nso, sdk_nso_bytes);
    write_text(romfs_dir / "common" / "a.bin", "1234");
    write_text(romfs_dir / "nx" / "b.bin", "567890");

    {
        std::vector<uint8_t> elf_plain, elf_lz4;
        std::string err, sha_plain, sha_lz4;
        CHECK(snap_linux::convert_nso_bytes_to_elf(main_nso_bytes, elf_plain, err, &sha_plain));
        CHECK(err.empty());
        CHECK(snap_linux::convert_nso_bytes_to_elf(main_nso_lz4, elf_lz4, err, &sha_lz4));
        CHECK(err.empty());
        CHECK(sha_plain == sha_lz4);
        CHECK(elf_plain == elf_lz4);

        const fs::path cpp_elf = base / "cpp_main.elf";
        CHECK(snap_linux::convert_nso_file_to_elf(main_nso.string(), cpp_elf.string(), err));

        // Compare byte-for-byte with scripts/nso2elf.py if SNAP_REPO_ROOT is provided.
        const char *repo_env = std::getenv("SNAP_REPO_ROOT");
        if (repo_env && *repo_env) {
            const fs::path py_script = fs::path(repo_env) / "scripts" / "nso2elf.py";
            const fs::path py_elf = base / "py_main.elf";
            if (fs::is_regular_file(py_script, ec)) {
                const pid_t pid = ::fork();
                if (pid == 0) {
                    ::execlp("python3", "python3", "-I", py_script.c_str(), main_nso.c_str(), py_elf.c_str(), nullptr);
                    _exit(127);
                }
                int st = 0;
                ::waitpid(pid, &st, 0);
                CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
                std::string h_cpp, h_py;
                uint64_t sz_cpp = 0, sz_py = 0;
                CHECK(snap_util::sha256_file(cpp_elf.string(), &h_cpp, &sz_cpp));
                CHECK(snap_util::sha256_file(py_elf.string(), &h_py, &sz_py));
                CHECK(sz_cpp == sz_py);
                CHECK(h_cpp == h_py);
            }
        }
    }

    // -------------------------------------------------------------------------
    // 2. Version checking (valid 2.0.1, old version 1.0.0, tampered NSO, bad RomFS)
    // -------------------------------------------------------------------------
    const auto vtable = build_test_version_table(main_nso, sdk_nso, romfs_dir);
    {
        const auto ok_res = snap_linux::check_game_version_all(main_nso.string(), sdk_nso.string(), romfs_dir.string(), vtable);
        CHECK(ok_res.ok);
        CHECK(ok_res.problems.empty());

        // 1.0.0 build ID must be explicitly recognized as 1.0.0
        const fs::path old_nso = base / "old_main";
        write_bytes(old_nso, make_synthetic_nso(kOldBid, false, 0x33));
        const auto old_res = snap_linux::check_nso_version(old_nso.string(), "main", vtable);
        CHECK(!old_res.ok);
        CHECK(!old_res.problems.empty() && old_res.problems[0].find("1.0.0") != std::string::npos);

        // Tampered data with valid 2.0.1 build ID fails hash verification
        auto tampered = main_nso_bytes;
        tampered.back() ^= 0xFFu;
        const fs::path bad_nso = base / "tampered_main";
        write_bytes(bad_nso, tampered);
        const auto bad_res = snap_linux::check_nso_version(bad_nso.string(), "main", vtable);
        CHECK(!bad_res.ok);

        // Built-in v2.0.1 table sanity (matches builder/versions.json)
        const auto &def_t = snap_linux::default_v201_version_table();
        CHECK(def_t.romfs_file_count == 3310);
        CHECK(def_t.romfs_sentinels.size() == 32);
        CHECK(def_t.main_nso.build_id == "DDB900FF04A912ED42430508389853CFAF1ACCCE");
    }

    // -------------------------------------------------------------------------
    // 3. Persistent cache: Extracted folder flow + reuse + tamper detect + safe clean
    // -------------------------------------------------------------------------
    const fs::path cache_root = base / "xdg_cache" / "SnapRecomp" / "prep";
    const fs::path saves_dir = base / "xdg_data" / "SnapRecomp" / "profiles" / "p1";
    write_text(saves_dir / "save.dat", "PLAYER_SAVE_DO_NOT_TOUCH");

    {
        // Refuse unmarked non-empty directory
        const fs::path unmarked = base / "unmarked_dir";
        write_text(unmarked / "user.txt", "keep");
        std::string err;
        CHECK(!snap_linux::open_prep_cache_root(unmarked.string(), err));
        CHECK(!snap_linux::clean_prep_cache(unmarked.string(), err));
        CHECK(fs::exists(unmarked / "user.txt"));

        // Validate + prepare extracted folder
        auto val = snap_linux::validate_game_source_sync(ext_dir.string(), "", cache_root.string(), "", vtable);
        CHECK(val.ok);
        CHECK(val.source_kind == "extracted");
        CHECK(!val.elf_already_cached);
        CHECK(val.disk.sufficient);

        // Pre-plant a stale staging dir to ensure sweep cleans it up
        CHECK(snap_linux::open_prep_cache_root(cache_root.string(), err));
        write_text(cache_root / "_scratch.999999" / "leftover", "stale");
        write_text(cache_root / "stages" / "elf" / "deadbeef.staging.999999" / "partial", "stale");

        snap_linux::PrepRunRequest req;
        req.cache_root = cache_root.string();
        req.validated = val;
        req.version_table = vtable;
        snap_linux::PrepProgressSnapshot snap1;
        CHECK(snap_linux::run_game_preparation_sync(req, snap1));
        CHECK(snap1.state == snap_linux::PrepJobState::Succeeded);
        CHECK(!fs::exists(cache_root / "_scratch.999999"));
        CHECK(!fs::exists(cache_root / "stages" / "elf" / "deadbeef.staging.999999"));

        // Verify active cache fast + full
        auto fast = snap_linux::fast_check_active_cache(cache_root.string(), vtable);
        CHECK(fast.ok && fast.has_active);
        auto full = snap_linux::verify_active_cache(cache_root.string(), vtable);
        CHECK(full.ok);

        // Second validation & run must hit cached ELF stage
        auto val2 = snap_linux::validate_game_source_sync(ext_dir.string(), "", cache_root.string(), "", vtable);
        CHECK(val2.ok && val2.elf_already_cached);
        req.validated = val2;
        snap_linux::PrepProgressSnapshot snap2;
        CHECK(snap_linux::run_game_preparation_sync(req, snap2));
        bool elf_was_cached = false;
        for (const auto &sr : snap2.stages) {
            if (sr.id == "elf" && sr.status == snap_linux::PrepStageStatus::Cached) elf_was_cached = true;
        }
        CHECK(elf_was_cached);

        // Tampering cached main.elf must be caught by full verify_active_cache()
        {
            std::ofstream f(full.active.main_elf, std::ios::binary | std::ios::in | std::ios::out);
            f.seekp(0);
            f.put('X');
        }
        auto tampered_ver = snap_linux::verify_active_cache(cache_root.string(), vtable);
        CHECK(!tampered_ver.ok);

        // Clean cache removes stages & active.json, NEVER touches saves or original extracted folder!
        CHECK(snap_linux::clean_prep_cache(cache_root.string(), err));
        CHECK(!fs::exists(cache_root / "active.json"));
        CHECK(fs::exists(saves_dir / "save.dat"));
        CHECK(fs::exists(main_nso));
        CHECK(fs::exists(romfs_dir / "common" / "a.bin"));
    }

    // -------------------------------------------------------------------------
    // 4. Container parsing (PFS0 .nsp + nested HFS0 .xci) & prod.keys hygiene
    // -------------------------------------------------------------------------
    {
        const fs::path test_nsp = base / "test.nsp";
        write_bytes(test_nsp, make_pfs0({{"foo.nca", {'A', 'B', 'C'}}, {"bar.tik", {'T', 'I', 'K'}}}));
        snap_linux::ContainerMemberMap mem;
        std::string err;
        CHECK(snap_linux::read_container_members(test_nsp.string(), mem, err));
        CHECK(mem.size() == 2);
        CHECK(mem.count("foo.nca") == 1 && mem["foo.nca"].size == 3);

        // XCI must expose secure partition and ignore firmware update partition
        const fs::path test_xci = base / "test.xci";
        write_bytes(test_xci, make_xci({{"game.nca", {'G', 'A', 'M', 'E'}}}, {{"fw.nca", {'F', 'W'}}}));
        CHECK(snap_linux::read_container_members(test_xci.string(), mem, err));
        CHECK(mem.count("game.nca") == 1 && mem["game.nca"].partition == "secure");
        CHECK(mem.count("fw.nca") == 0);

        // Compressed .nsz rejected cleanly during folder scan
        const fs::path nsz_dir = base / "nsz_only";
        write_text(nsz_dir / "snap.nsz", "compressed");
        snap_linux::GameSourceScan nsz_scan;
        CHECK(snap_linux::scan_game_source_folder(nsz_dir.string(), nsz_scan, err));
        CHECK(nsz_scan.kind.empty());
        CHECK(nsz_scan.unsupported_compressed.size() == 1);

        // prod.keys inspection & secret scrubbing
        const std::string fake_secret = "deadbeef0123456789abcdef0123456789abcdef0123456789abcdef01234567";
        const fs::path keys_ok = base / "prod.keys";
        write_text(keys_ok, "header_key = " + fake_secret + "\nmaster_key_00 = 0123456789abcdef0123456789abcdef\n");
        const auto ki = snap_linux::inspect_prod_keys(keys_ok.string());
        CHECK(ki.ok());
        CHECK(ki.has_header_key());
        CHECK(ki.summary().find(fake_secret) == std::string::npos);

        const std::string scrubbed = snap_linux::scrub_tool_output("ERROR key=" + fake_secret + " path=/home/user/test");
        CHECK(scrubbed.find(fake_secret) == std::string::npos);
        CHECK(scrubbed.find("<hex>") != std::string::npos);

        // title.keys rejected with clear message
        const fs::path title_keys = base / "title.keys";
        write_text(title_keys, "0100f4300bf2c0000000000000000000 = 0123456789abcdef0123456789abcdef\n");
        const auto tk = snap_linux::inspect_prod_keys(title_keys.string());
        CHECK(!tk.ok() && tk.code == "keys_not_keys");
    }

    // -------------------------------------------------------------------------
    // 5. End-to-end mock nstool dump extraction + cancellation + resume from cache + F1 integrity checks
    // -------------------------------------------------------------------------
    {
        const fs::path dump_dir = base / "dump_folder";
        const std::vector<uint8_t> base_nca_bytes(4096, 0x42);
        const std::vector<uint8_t> patch_nca_bytes(2048, 0x55);
        const std::string base_nca_sha = snap_util::sha256_hex(base_nca_bytes.data(), base_nca_bytes.size());
        const std::string patch_nca_sha = snap_util::sha256_hex(patch_nca_bytes.data(), patch_nca_bytes.size());
        const std::string base_id = base_nca_sha.substr(0, 32);
        const std::string patch_id = patch_nca_sha.substr(0, 32);
        write_bytes(dump_dir / "base.xci", make_xci({
            {"base.cnmt.nca", {'B', 'C', 'N', 'M', 'T'}},
            {base_id + ".nca", base_nca_bytes},
        }, {}));
        write_bytes(dump_dir / "update_201.nsp", make_pfs0({
            {"patch.cnmt.nca", {'P', 'C', 'N', 'M', 'T'}},
            {patch_id + ".nca", patch_nca_bytes},
            {"0100f4300bf2c800.tik", {'T', 'I', 'K'}},
        }));
        write_text(dump_dir / "prod.keys",
                   "header_key = 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n"
                   "master_key_00 = 0123456789abcdef0123456789abcdef\n");

        // Create mock nstool script that speaks nstool's CLI for CNMT, --verify, --part0, and --basenca/--part1
        const fs::path mock_nstool = base / "mock_nstool.sh";
        const fs::path verify_marker = base / "nstool_saw_verify.txt";
        std::string script = "#!/usr/bin/env bash\nset -euo pipefail\n";
        script += "MAIN_SRC='" + main_nso.string() + "'\n";
        script += "SDK_SRC='" + sdk_nso.string() + "'\n";
        script += "ROMFS_SRC='" + romfs_dir.string() + "'\n";
        script += "BASE_ID='" + base_id + "'\n";
        script += "BASE_SHA='" + base_nca_sha + "'\n";
        script += "PATCH_ID='" + patch_id + "'\n";
        script += "PATCH_SHA='" + patch_nca_sha + "'\n";
        script += "VERIFY_MARKER='" + verify_marker.string() + "'\n";
        script += R"(
PART0=""
PART1=""
TYPE=""
BASENCA=""
INPUT=""
SAW_VERIFY=0
while [[ $# -gt 0 ]]; do
  case "$1" in
    -y|--verify) SAW_VERIFY=1; shift ;;
    -k|--tik) shift 2 ;;
    --part0) PART0="$2"; shift 2 ;;
    --part1) PART1="$2"; shift 2 ;;
    --basenca) BASENCA="$2"; shift 2 ;;
    -t) TYPE="$2"; shift 2 ;;
    *) INPUT="$1"; shift ;;
  esac
done
if [[ "$SAW_VERIFY" == "1" ]]; then
  echo "verified" >> "$VERIFY_MARKER"
fi
if [[ "$TYPE" == "cnmt" ]]; then
  cat "$INPUT"
  exit 0
fi
if [[ -n "$PART0" ]]; then
  mkdir -p "$PART0"
  if [[ "$INPUT" == *"base.cnmt.nca" ]]; then
    cat > "$PART0/base.cnmt" <<EOF
TitleId: 0x0100f4300bf2c000
Version: 1.0.0 (v0)
Type: Application (128)
  Attributes: 0
Type: Program (1)
  Id: ${BASE_ID}
  Size: 0x1000
  Hash: ${BASE_SHA}
EOF
    exit 0
  elif [[ "$INPUT" == *"patch.cnmt.nca" ]]; then
    cat > "$PART0/patch.cnmt" <<EOF
TitleId: 0x0100f4300bf2c800
Version: 2.0.1 (v262144)
Type: Patch (129)
  Attributes: 0
Type: Program (1)
  Id: ${PATCH_ID}
  Size: 0x800
  Hash: ${PATCH_SHA}
EOF
    exit 0
  else
    cp "$MAIN_SRC" "$PART0/main"
    cp "$SDK_SRC" "$PART0/sdk"
    exit 0
  fi
fi
if [[ -n "$PART1" && -n "$BASENCA" ]]; then
  mkdir -p "$PART1"
  cp -a "$ROMFS_SRC/." "$PART1/"
  exit 0
fi
exit 1
)";
        write_text(mock_nstool, script);
        ::chmod(mock_nstool.c_str(), 0755);
        setenv("SNAP_NSTOOL", mock_nstool.c_str(), 1);

        const fs::path dump_cache = base / "dump_cache";
        auto val = snap_linux::validate_game_source_sync(dump_dir.string(), "", dump_cache.string(), "", vtable);
        CHECK(val.ok);
        CHECK(val.source_kind == "dump");
        CHECK(val.has_dump_plan);
        CHECK(val.base_dump_name == "base.xci");
        CHECK(val.patch_dump_name == "update_201.nsp");
        CHECK(fs::exists(verify_marker));

        // Cancel immediately before starting -> must fail cleanly as Cancelled and NOT create active.json
        std::atomic<bool> cancel_now{true};
        snap_linux::PrepRunRequest req;
        req.cache_root = dump_cache.string();
        req.validated = val;
        req.version_table = vtable;
        snap_linux::PrepProgressSnapshot csnap;
        CHECK(!snap_linux::run_game_preparation_sync(req, csnap, nullptr, &cancel_now));
        CHECK(csnap.state == snap_linux::PrepJobState::Cancelled);
        CHECK(!fs::exists(dump_cache / "active.json"));

        // Resume without cancel -> runs extract, verify, elf and commits active.json
        snap_linux::PrepProgressSnapshot ok_snap;
        CHECK(snap_linux::run_game_preparation_sync(req, ok_snap));
        CHECK(ok_snap.state == snap_linux::PrepJobState::Succeeded);
        CHECK(fs::exists(dump_cache / "active.json"));

        // Re-running must hit cached extract & elf stages!
        auto val_cached = snap_linux::validate_game_source_sync(dump_dir.string(), "", dump_cache.string(), "", vtable);
        CHECK(val_cached.ok && val_cached.extract_already_cached && val_cached.elf_already_cached);

        // M5: Uppercase NCA filenames inside NSP/XCI must still resolve cleanly (case-insensitive NCA lookup)
        {
            const fs::path upper_dir = base / "dump_upper";
            std::string up_base = base_id;
            std::string up_patch = patch_id;
            for (char &c : up_base) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            for (char &c : up_patch) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            write_bytes(upper_dir / "base.xci", make_xci({
                {"BASE.CNMT.NCA", {'B', 'C', 'N', 'M', 'T'}},
                {up_base + ".NCA", base_nca_bytes},
            }, {}));
            write_bytes(upper_dir / "update_201.nsp", make_pfs0({
                {"PATCH.CNMT.NCA", {'P', 'C', 'N', 'M', 'T'}},
                {up_patch + ".NCA", patch_nca_bytes},
                {"0100F4300BF2C800.TIK", {'T', 'I', 'K'}},
            }));
            write_text(upper_dir / "prod.keys",
                       "header_key = 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n"
                       "master_key_00 = 0123456789abcdef0123456789abcdef\n");
            // Extend mock_nstool to handle uppercase cnmt filenames too
            const fs::path mock_ci = base / "mock_nstool_ci.sh";
            std::string ci_script = script;
            auto rep_all = [&](const std::string &from, const std::string &to) {
                size_t p = 0;
                while ((p = ci_script.find(from, p)) != std::string::npos) {
                    ci_script.replace(p, from.size(), to);
                    p += to.size();
                }
            };
            rep_all("*\"base.cnmt.nca\"", "*\"BASE.CNMT.NCA\"");
            rep_all("*\"patch.cnmt.nca\"", "*\"PATCH.CNMT.NCA\"");
            write_text(mock_ci, ci_script);
            ::chmod(mock_ci.c_str(), 0755);
            setenv("SNAP_NSTOOL", mock_ci.c_str(), 1);

            const fs::path upper_cache = base / "upper_cache";
            auto uval = snap_linux::validate_game_source_sync(upper_dir.string(), "", upper_cache.string(), "", vtable);
            CHECK(uval.ok && uval.has_dump_plan);
            snap_linux::PrepRunRequest ureq;
            ureq.cache_root = upper_cache.string();
            ureq.validated = uval;
            ureq.version_table = vtable;
            snap_linux::PrepProgressSnapshot usnap;
            CHECK(snap_linux::run_game_preparation_sync(ureq, usnap));
            CHECK(usnap.state == snap_linux::PrepJobState::Succeeded);
            setenv("SNAP_NSTOOL", mock_nstool.c_str(), 1);
        }

        // M4: Cancelling a slow nstool subprocess must terminate it promptly without hanging
        {
            const fs::path slow_tool = base / "slow_nstool.sh";
            write_text(slow_tool, "#!/usr/bin/env bash\nsleep 30\n");
            ::chmod(slow_tool.c_str(), 0755);
            std::atomic<bool> cancel_flag{false};
            std::thread killer([&]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                cancel_flag.store(true, std::memory_order_release);
            });
            auto t0 = std::chrono::steady_clock::now();
            int rc = 0;
            std::string out_s, err_s;
            bool was_cancelled = false;
            const bool ok = snap_linux::run_nstool_cancellable(
                slow_tool.string(), "", {}, rc, out_s, err_s, &cancel_flag, &was_cancelled);
            killer.join();
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
            CHECK(!ok && was_cancelled);
            CHECK(ms < 5000);
        }

        // M3/M7: AsyncValidationWorker & AsyncCacheVerifyWorker complete cleanly off-thread
        {
            snap_linux::AsyncValidationWorker vw;
            vw.start(ext_dir.string(), "", cache_root.string(), "", "extracted", vtable);
            snap_linux::SourceValidationReport vrep;
            for (int tries = 0; tries < 200 && !vw.take_completed(vrep); ++tries) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            CHECK(!vw.is_running());
            CHECK(vrep.ok && vrep.source_kind == "extracted");

            snap_linux::AsyncCacheVerifyWorker cw;
            cw.start(dump_cache.string(), true, vtable);
            snap_linux::CacheVerifyReport crep;
            for (int tries = 0; tries < 200 && !cw.take_completed(crep); ++tries) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            CHECK(!cw.is_running());
            CHECK(crep.ok);
        }

        unsetenv("SNAP_NSTOOL");
    }

    // -------------------------------------------------------------------------
    // 6. Security & Memory-Safety Regression Tests (C1, C2, C3, M1, M2)
    // -------------------------------------------------------------------------
    {
        snap_linux::ContainerMemberMap mem;
        std::string err;

        // C1: Unsafe PFS0 member names (absolute paths, traversal, separators, empty, duplicates)
        for (const std::string &bad_name : {"/tmp/abs.cnmt.nca", "../../escape.tik", "sub/file.nca",
                                            "sub\\file.nca", ".", "..", ""}) {
            const fs::path p = base / "bad_name.nsp";
            write_bytes(p, make_pfs0({{bad_name, {'A', 'B'}}}));
            CHECK(!snap_linux::read_container_members(p.string(), mem, err));
        }
        // C1: Duplicate member names (exact and case-insensitive) rejected
        {
            const fs::path p = base / "dup.nsp";
            write_bytes(p, make_pfs0({{"foo.nca", {'A'}}, {"FOO.NCA", {'B'}}}));
            CHECK(!snap_linux::read_container_members(p.string(), mem, err));
        }
        // C2: Member offset/size overflow & out-of-bounds rejected
        {
            auto nsp = make_pfs0({{"valid.nca", {'A', 'B', 'C', 'D'}}});
            // Corrupt entry 0 offset to UINT64_MAX - 2
            wr64(nsp, 16 + 0, std::numeric_limits<uint64_t>::max() - 2);
            const fs::path p = base / "ovf_off.nsp";
            write_bytes(p, nsp);
            CHECK(!snap_linux::read_container_members(p.string(), mem, err));

            // Member extends past EOF
            auto nsp2 = make_pfs0({{"valid.nca", {'A', 'B'}}});
            wr64(nsp2, 16 + 8, 999999999ull);
            const fs::path p2 = base / "oob_sz.nsp";
            write_bytes(p2, nsp2);
            CHECK(!snap_linux::read_container_members(p2.string(), mem, err));

            // copy_container_member overflow guard (size + slack overflow and off_t overflow)
            const fs::path ok_nsp = base / "small.nsp";
            write_bytes(ok_nsp, make_pfs0({{"x.bin", {'1', '2'}}}));
            CHECK(!snap_linux::copy_container_member(
                ok_nsp.string(), 0, std::numeric_limits<uint64_t>::max() - 16, (base / "out1.bin").string(), err, true));
            CHECK(!snap_linux::copy_container_member(
                ok_nsp.string(), static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 100ull, 1,
                (base / "out2.bin").string(), err, false));
        }

        // C3: Malformed NSOs (reversed segments, huge size, LZ4 huge reserve, negative MOD0 bss, eh_frame loop)
        {
            std::vector<uint8_t> elf_out;
            // Reversed segment vaddrs (text.mem_off > data.mem_off) must be rejected before memcpy
            auto bad_ord = main_nso_bytes;
            wr32(bad_ord, 0x14, 0x4000u); // text mem_off > ro (0x1000) and data (0x2000)
            CHECK(!snap_linux::convert_nso_bytes_to_elf(bad_ord, elf_out, err));

            // Huge uncompressed segment size in header rejected before allocation
            auto bad_sz = main_nso_bytes;
            wr32(bad_sz, 0x18, 0xFFFFFFFFu);
            CHECK(!snap_linux::convert_nso_bytes_to_elf(bad_sz, elf_out, err));

            // LZ4 direct huge expected_size cap
            std::vector<uint8_t> lz_out;
            const uint8_t dummy_lz[4] = {0x10, 'A', 0, 0};
            CHECK(!snap_linux::lz4_block_decompress(dummy_lz, sizeof(dummy_lz), 1ull << 30, lz_out, err));

            // Negative MOD0 bss offset placing bss_start before .data rejected
            auto bad_bss = main_nso_bytes;
            // Clear segment hashes so we reach MOD0 parsing
            wr32(bad_bss, 0x0C, 0u);
            // MOD0 is at file_off(0x100) + 0x100 = 0x200; bss_s is at +8
            wri32(bad_bss, 0x200 + 8, -0x80);
            CHECK(!snap_linux::convert_nso_bytes_to_elf(bad_bss, elf_out, err));

            // Crafted eh_frame with 64-bit length 0xFFFFFFFFFFFFFFF4 (would wrap ln+12 -> 0 infinite loop)
            auto bad_eh = main_nso_bytes;
            wr32(bad_eh, 0x0C, 0u);
            // Point ehh_s/ehh_e into .rodata at 0x1400 (relative to mod_off=0x100 -> +0x1300)
            wri32(bad_eh, 0x200 + 16, 0x1300);
            wri32(bad_eh, 0x200 + 20, 0x1310);
            const size_t ro_file = rd32_host(bad_eh, 0x20);
            bad_eh[ro_file + 0x400 + 0] = 1;
            bad_eh[ro_file + 0x400 + 1] = 0x1B;
            wri32(bad_eh, ro_file + 0x400 + 4, 0x1C); // eh_frame at 0x1420 (ro + 0x420)
            wr32(bad_eh, ro_file + 0x420 + 0, 0xFFFFFFFFu);
            wr64(bad_eh, ro_file + 0x420 + 4, 0xFFFFFFFFFFFFFFF4ull);
            CHECK(!snap_linux::convert_nso_bytes_to_elf(bad_eh, elf_out, err));
        }

        // M1: extract stage without romfs/ MUST NOT pass has_complete_stage()
        {
            const fs::path poison = base / "poison_cache";
            std::string perr, stg, fdir;
            CHECK(snap_linux::open_prep_cache_root(poison.string(), perr));
            CHECK(snap_linux::create_stage_staging_dir(poison.string(), "extract", "k_missing_romfs", stg, perr));
            write_text(fs::path(stg) / "exefs" / "main", "MAIN");
            write_text(fs::path(stg) / "exefs" / "sdk", "SDK");
            std::string mh, sh;
            uint64_t msz = 0, ssz = 0;
            CHECK(snap_util::sha256_file((fs::path(stg) / "exefs" / "main").string(), &mh, &msz));
            CHECK(snap_util::sha256_file((fs::path(stg) / "exefs" / "sdk").string(), &sh, &ssz));
            snap_linux::StageReceipt rec;
            rec.stage = "extract";
            rec.key = "k_missing_romfs";
            rec.files.push_back({"exefs/main", msz, mh});
            rec.files.push_back({"exefs/sdk", ssz, sh});
            CHECK(snap_linux::commit_stage_dir(poison.string(), stg, rec, fdir, perr));
            CHECK(!snap_linux::has_complete_stage(poison.string(), "extract", "k_missing_romfs"));

            // Empty files list for elf stage must be rejected
            CHECK(snap_linux::create_stage_staging_dir(poison.string(), "elf", "k_empty_elf", stg, perr));
            snap_linux::StageReceipt erec;
            erec.stage = "elf";
            erec.key = "k_empty_elf";
            CHECK(snap_linux::commit_stage_dir(poison.string(), stg, erec, fdir, perr));
            CHECK(!snap_linux::has_complete_stage(poison.string(), "elf", "k_empty_elf"));
        }

        // M2: active.json cross-check against elf stage.json & zero-size/empty-hash rejection
        {
            const fs::path m2_cache = base / "m2_cache";
            auto val = snap_linux::validate_game_source_sync(ext_dir.string(), "", m2_cache.string(), "", vtable);
            CHECK(val.ok);
            snap_linux::PrepRunRequest req;
            req.cache_root = m2_cache.string();
            req.validated = val;
            req.version_table = vtable;
            snap_linux::PrepProgressSnapshot snap;
            CHECK(snap_linux::run_game_preparation_sync(req, snap));
            CHECK(snap_linux::verify_active_cache(m2_cache.string(), vtable).ok);

            // Poison active.json with empty main_elf_sha256 and zero size -> MUST fail fast & full checks
            auto bad_m = snap.result_manifest;
            bad_m.main_elf_sha256.clear();
            bad_m.main_elf_size = 0;
            std::string werr;
            CHECK(snap_linux::write_active_cache_manifest(m2_cache.string(), bad_m, werr));
            CHECK(!snap_linux::fast_check_active_cache(m2_cache.string(), vtable).ok);
            CHECK(!snap_linux::verify_active_cache(m2_cache.string(), vtable).ok);

            // Poison active.json pointing main_elf to a valid ELF outside stages/elf/<elf_key>/ -> MUST fail
            const fs::path rogue_elf = base / "rogue_main.elf";
            fs::copy_file(snap.result_manifest.main_elf, rogue_elf, fs::copy_options::overwrite_existing);
            auto bad_path_m = snap.result_manifest;
            bad_path_m.main_elf = rogue_elf.string();
            CHECK(snap_linux::write_active_cache_manifest(m2_cache.string(), bad_path_m, werr));
            CHECK(!snap_linux::fast_check_active_cache(m2_cache.string(), vtable).ok);
        }
    }

    // -------------------------------------------------------------------------
    // 7. Audit Remediation Regression Tests (F1, F2, F4)
    // -------------------------------------------------------------------------

    // F1: CNMT/NCA hash & ID prefix verification, TOCTOU container replacement, RomFS same-size & missing/extra checks
    {
        const std::vector<uint8_t> base_nca(4096, 0x42);
        const std::vector<uint8_t> patch_nca(2048, 0x55);
        const std::string base_sha = snap_util::sha256_hex(base_nca.data(), base_nca.size());
        const std::string patch_sha = snap_util::sha256_hex(patch_nca.data(), patch_nca.size());
        const std::string base_id = base_sha.substr(0, 32);
        const std::string patch_id = patch_sha.substr(0, 32);

        auto write_mock_nstool = [&](const fs::path &p, const std::string &cnmt_base_id, const std::string &cnmt_base_sha,
                                     const std::string &cnmt_patch_id, const std::string &cnmt_patch_sha) {
            std::string s = "#!/usr/bin/env bash\nset -euo pipefail\n";
            s += "MAIN_SRC='" + main_nso.string() + "'\n";
            s += "SDK_SRC='" + sdk_nso.string() + "'\n";
            s += "ROMFS_SRC='" + romfs_dir.string() + "'\n";
            s += "B_ID='" + cnmt_base_id + "'\nB_SHA='" + cnmt_base_sha + "'\n";
            s += "P_ID='" + cnmt_patch_id + "'\nP_SHA='" + cnmt_patch_sha + "'\n";
            s += R"(
PART0=""; PART1=""; TYPE=""; BASENCA=""; INPUT=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    -y|--verify) shift ;;
    -k|--tik) shift 2 ;;
    --part0) PART0="$2"; shift 2 ;;
    --part1) PART1="$2"; shift 2 ;;
    --basenca) BASENCA="$2"; shift 2 ;;
    -t) TYPE="$2"; shift 2 ;;
    *) INPUT="$1"; shift ;;
  esac
done
if [[ "$TYPE" == "cnmt" ]]; then cat "$INPUT"; exit 0; fi
if [[ -n "$PART0" ]]; then
  mkdir -p "$PART0"
  if [[ "$INPUT" == *"base.cnmt.nca" ]]; then
    printf 'TitleId: 0x0100f4300bf2c000\nVersion: 1.0.0 (v0)\nType: Application (128)\n  Attributes: 0\nType: Program (1)\n  Id: %s\n  Size: 0x1000\n  Hash: %s\n' "$B_ID" "$B_SHA" > "$PART0/base.cnmt"
    exit 0
  elif [[ "$INPUT" == *"patch.cnmt.nca" ]]; then
    printf 'TitleId: 0x0100f4300bf2c800\nVersion: 2.0.1 (v262144)\nType: Patch (129)\n  Attributes: 0\nType: Program (1)\n  Id: %s\n  Size: 0x800\n  Hash: %s\n' "$P_ID" "$P_SHA" > "$PART0/patch.cnmt"
    exit 0
  else
    cp "$MAIN_SRC" "$PART0/main"; cp "$SDK_SRC" "$PART0/sdk"; exit 0
  fi
fi
if [[ -n "$PART1" && -n "$BASENCA" ]]; then mkdir -p "$PART1"; cp -a "$ROMFS_SRC/." "$PART1/"; exit 0; fi
exit 1
)";
            write_text(p, s);
            ::chmod(p.c_str(), 0755);
        };

        // F1a: Incorrect NCA ID / CNMT hash prefix relationship MUST fail validation & extraction
        {
            const fs::path bad_id_dir = base / "f1_bad_id";
            write_bytes(bad_id_dir / "base.xci", make_xci({{"base.cnmt.nca", {'B'}}, {base_id + ".nca", base_nca}}, {}));
            write_bytes(bad_id_dir / "update.nsp", make_pfs0({{"patch.cnmt.nca", {'P'}}, {patch_id + ".nca", patch_nca}}));
            write_text(bad_id_dir / "prod.keys", "header_key = 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n");
            const fs::path mock_bad_id = base / "f1_mock_bad_id.sh";
            // Hash does NOT start with patch_id!
            std::string mismatched_sha = patch_sha;
            mismatched_sha[0] = (mismatched_sha[0] == 'a') ? 'b' : 'a';
            write_mock_nstool(mock_bad_id, base_id, base_sha, patch_id, mismatched_sha);
            setenv("SNAP_NSTOOL", mock_bad_id.c_str(), 1);
            auto v = snap_linux::validate_game_source_sync(bad_id_dir.string(), "", (base / "f1_c1").string(), "", vtable);
            CHECK(!v.ok);
            CHECK(v.error_code == "damaged");
        }

        // F1b: Incorrect Program NCA bytes vs CNMT-declared SHA-256 MUST fail extraction
        {
            const fs::path bad_hash_dir = base / "f1_bad_hash";
            std::vector<uint8_t> corrupted_patch = patch_nca;
            corrupted_patch[17] ^= 0xFFu; // same size, different content!
            write_bytes(bad_hash_dir / "base.xci", make_xci({{"base.cnmt.nca", {'B'}}, {base_id + ".nca", base_nca}}, {}));
            write_bytes(bad_hash_dir / "update.nsp", make_pfs0({{"patch.cnmt.nca", {'P'}}, {patch_id + ".nca", corrupted_patch}}));
            write_text(bad_hash_dir / "prod.keys", "header_key = 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n");
            const fs::path mock_ok = base / "f1_mock_ok.sh";
            write_mock_nstool(mock_ok, base_id, base_sha, patch_id, patch_sha);
            setenv("SNAP_NSTOOL", mock_ok.c_str(), 1);

            const fs::path c2 = base / "f1_c2";
            auto v = snap_linux::validate_game_source_sync(bad_hash_dir.string(), "", c2.string(), "", vtable);
            CHECK(v.ok);
            snap_linux::PrepRunRequest req;
            req.cache_root = c2.string();
            req.validated = v;
            req.version_table = vtable;
            snap_linux::PrepProgressSnapshot snap;
            CHECK(!snap_linux::run_game_preparation_sync(req, snap));
            CHECK(snap.state == snap_linux::PrepJobState::Failed);
            CHECK(snap.error_message.find("SHA-256") != std::string::npos);
            CHECK(!fs::exists(c2 / "active.json"));

            // Base Program NCA hash mismatch MUST also fail extraction
            const fs::path bad_base_dir = base / "f1_bad_base_hash";
            std::vector<uint8_t> corrupted_base = base_nca;
            corrupted_base[31] ^= 0xFFu;
            write_bytes(bad_base_dir / "base.xci", make_xci({{"base.cnmt.nca", {'B'}}, {base_id + ".nca", corrupted_base}}, {}));
            write_bytes(bad_base_dir / "update.nsp", make_pfs0({{"patch.cnmt.nca", {'P'}}, {patch_id + ".nca", patch_nca}}));
            write_text(bad_base_dir / "prod.keys", "header_key = 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n");
            const fs::path c2b = base / "f1_c2b";
            auto vb = snap_linux::validate_game_source_sync(bad_base_dir.string(), "", c2b.string(), "", vtable);
            CHECK(vb.ok);
            snap_linux::PrepRunRequest reqb;
            reqb.cache_root = c2b.string();
            reqb.validated = vb;
            reqb.version_table = vtable;
            snap_linux::PrepProgressSnapshot snapb;
            CHECK(!snap_linux::run_game_preparation_sync(reqb, snapb));
            CHECK(snapb.state == snap_linux::PrepJobState::Failed);
            CHECK(snapb.error_message.find("SHA-256") != std::string::npos);
            CHECK(!fs::exists(c2b / "active.json"));
        }

        // F1c: Replacing/modifying source container after validation MUST fail (never use stale offsets)
        {
            const fs::path toctou_dir = base / "f1_toctou";
            write_bytes(toctou_dir / "base.xci", make_xci({{"base.cnmt.nca", {'B'}}, {base_id + ".nca", base_nca}}, {}));
            write_bytes(toctou_dir / "update.nsp", make_pfs0({{"patch.cnmt.nca", {'P'}}, {patch_id + ".nca", patch_nca}}));
            write_text(toctou_dir / "prod.keys", "header_key = 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n");
            const fs::path mock_ok = base / "f1_mock_ok.sh";
            setenv("SNAP_NSTOOL", mock_ok.c_str(), 1);

            const fs::path c3 = base / "f1_c3";
            auto v = snap_linux::validate_game_source_sync(toctou_dir.string(), "", c3.string(), "", vtable);
            CHECK(v.ok && v.has_dump_plan);

            // Replace update.nsp with a differently-ordered PFS0 (shifting NCA offset!) via rename (new inode + offsets)
            const fs::path replacement = toctou_dir / "update.nsp.new";
            write_bytes(replacement, make_pfs0({{"padding.bin", std::vector<uint8_t>(512, 0xAA)},
                                                {"patch.cnmt.nca", {'P'}},
                                                {patch_id + ".nca", patch_nca}}));
            fs::rename(replacement, toctou_dir / "update.nsp");

            snap_linux::PrepRunRequest req;
            req.cache_root = c3.string();
            req.validated = v;
            req.version_table = vtable;
            snap_linux::PrepProgressSnapshot snap;
            CHECK(!snap_linux::run_game_preparation_sync(req, snap));
            CHECK(snap.state == snap_linux::PrepJobState::Failed);
            CHECK(!fs::exists(c3 / "active.json"));
        }

        // F1d: Same-size RomFS content modification, missing file, extra file, and corrupted manifest checks
        {
            const fs::path f1_ext = base / "f1_romfs_ext";
            write_bytes(f1_ext / "exefs" / "main", main_nso_bytes);
            write_bytes(f1_ext / "exefs" / "sdk", sdk_nso_bytes);
            write_text(f1_ext / "romfs" / "common" / "a.bin", "1234");
            write_text(f1_ext / "romfs" / "nx" / "b.bin", "567890");
            const fs::path c4 = base / "f1_c4";

            auto v = snap_linux::validate_game_source_sync(f1_ext.string(), "", c4.string(), "", vtable);
            CHECK(v.ok);
            snap_linux::PrepRunRequest req;
            req.cache_root = c4.string();
            req.validated = v;
            req.version_table = vtable;
            snap_linux::PrepProgressSnapshot snap;
            CHECK(snap_linux::run_game_preparation_sync(req, snap));

            // Fast vs Full distinction
            auto fast_ok = snap_linux::fast_check_active_cache(c4.string(), vtable);
            CHECK(fast_ok.ok && !fast_ok.full_content_verified);
            auto pre_ok = snap_linux::prelaunch_check_active_cache(c4.string(), vtable);
            CHECK(pre_ok.ok && !pre_ok.full_content_verified);
            auto full_ok = snap_linux::verify_active_cache(c4.string(), vtable);
            CHECK(full_ok.ok && full_ok.full_content_verified);
            CHECK(full_ok.active.romfs_file_count == 2);
            CHECK(full_ok.active.romfs_content_sha256.size() == 64);

            // Same-size modification of RomFS file ("1234" -> "9876"): MUST FAIL full verify_active_cache()!
            write_text(f1_ext / "romfs" / "common" / "a.bin", "9876");
            auto full_same_sz = snap_linux::verify_active_cache(c4.string(), vtable);
            CHECK(!full_same_sz.ok);
            CHECK(!full_same_sz.full_content_verified);
            CHECK(!full_same_sz.problems.empty());

            // Restore original content -> full verification passes again
            write_text(f1_ext / "romfs" / "common" / "a.bin", "1234");
            CHECK(snap_linux::verify_active_cache(c4.string(), vtable).ok);

            // Extra file added to RomFS -> both fast & full MUST fail!
            write_text(f1_ext / "romfs" / "nx" / "extra.bin", "EXTRA");
            CHECK(!snap_linux::fast_check_active_cache(c4.string(), vtable).ok);
            CHECK(!snap_linux::verify_active_cache(c4.string(), vtable).ok);
            fs::remove(f1_ext / "romfs" / "nx" / "extra.bin");

            // Missing file in RomFS -> both fast & full MUST fail!
            fs::remove(f1_ext / "romfs" / "nx" / "b.bin");
            CHECK(!snap_linux::fast_check_active_cache(c4.string(), vtable).ok);
            CHECK(!snap_linux::verify_active_cache(c4.string(), vtable).ok);
            write_text(f1_ext / "romfs" / "nx" / "b.bin", "567890");
            CHECK(snap_linux::verify_active_cache(c4.string(), vtable).ok);

            // Corrupted romfs_manifest.tsv -> prelaunch & full MUST fail!
            const fs::path man_path = fs::path(snap_linux::prep_stage_dir(c4.string(), "verify", full_ok.active.verify_key)) /
                                      snap_linux::kRomfsManifestFilename;
            {
                std::ofstream mf(man_path, std::ios::binary | std::ios::in | std::ios::out);
                mf.seekp(0);
                mf.put('Z');
            }
            CHECK(!snap_linux::prelaunch_check_active_cache(c4.string(), vtable).ok);
            CHECK(!snap_linux::verify_active_cache(c4.string(), vtable).ok);
        }
        unsetenv("SNAP_NSTOOL");
    }

    // F2: Malformed prod.keys parser hardening (no std::regex stack overflow / SIGSEGV)
    {
        // 1. ~80,000-char alphanumeric line (tested on a worker thread as well as main thread)
        const fs::path long_line_keys = base / "f2_long_line.keys";
        write_text(long_line_keys, std::string(80000, 'A') + "\n");
        std::atomic<bool> thread_done{false};
        snap_linux::KeysInspection thread_res;
        std::thread worker([&]() {
            thread_res = snap_linux::inspect_prod_keys(long_line_keys.string());
            thread_done.store(true, std::memory_order_release);
        });
        worker.join();
        CHECK(thread_done.load());
        CHECK(!thread_res.ok());
        CHECK(thread_res.code == "keys_bad_line");

        // 2a. Multi-megabyte file without newlines (2 MiB, under 4 MiB file-size cap)
        const fs::path mb2_keys = base / "f2_2mb_nonl.keys";
        write_text(mb2_keys, std::string(2u << 20, 'a'));
        const auto r_2mb = snap_linux::inspect_prod_keys(mb2_keys.string());
        CHECK(!r_2mb.ok());
        CHECK(r_2mb.code == "keys_bad_line");

        // 2b. Multi-megabyte file without newlines (5 MiB, above 4 MiB file-size cap)
        const fs::path mb5_keys = base / "f2_5mb_nonl.keys";
        write_text(mb5_keys, std::string(5u << 20, 'b'));
        const auto r_5mb = snap_linux::inspect_prod_keys(mb5_keys.string());
        CHECK(!r_5mb.ok());
        CHECK(r_5mb.code == "keys_not_keys");

        // 3. Empty file
        const fs::path empty_keys = base / "f2_empty.keys";
        write_text(empty_keys, "");
        const auto r_empty = snap_linux::inspect_prod_keys(empty_keys.string());
        CHECK(!r_empty.ok());
        CHECK(r_empty.code == "keys_not_keys");

        // 4. Invalid characters (embedded NUL + non-hex values + control bytes)
        const fs::path nul_keys = base / "f2_nul.keys";
        {
            std::string bin = "header_key = 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n";
            bin.push_back('\0');
            bin += "master_key_00 = 0123456789abcdef0123456789abcdef\n";
            write_text(nul_keys, bin);
        }
        const auto r_nul = snap_linux::inspect_prod_keys(nul_keys.string());
        CHECK(!r_nul.ok());
        CHECK(r_nul.code == "keys_bad_line");

        const fs::path nonhex_keys = base / "f2_nonhex.keys";
        write_text(nonhex_keys, "header_key = NOT_HEX_ZZZZ\n");
        const auto r_nonhex = snap_linux::inspect_prod_keys(nonhex_keys.string());
        CHECK(!r_nonhex.ok());
        CHECK(r_nonhex.code == "keys_bad_line");

        // 5. Valid keys files (UTF-8 with comments/blanks + UTF-8 BOM + UTF-16LE BOM)
        const std::string secret_val = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        const fs::path valid_utf8 = base / "f2_valid.keys";
        write_text(valid_utf8,
                   "\xEF\xBB\xBF# comment line\n\n"
                   "header_key = " + secret_val + "\r\n"
                   "; semicolon comment\n"
                   "master_key_00 = 0123456789abcdef0123456789abcdef\n");
        const auto r_valid = snap_linux::inspect_prod_keys(valid_utf8.string());
        CHECK(r_valid.ok());
        CHECK(r_valid.has_header_key());
        CHECK(r_valid.has("master_key_00"));
        CHECK(r_valid.summary().find(secret_val) == std::string::npos);

        const fs::path valid_utf16 = base / "f2_valid_utf16.keys";
        {
            const std::string ascii = "header_key = " + secret_val + "\n";
            std::vector<uint8_t> u16 = {0xFF, 0xFE};
            for (char c : ascii) {
                u16.push_back(static_cast<uint8_t>(c));
                u16.push_back(0);
            }
            write_bytes(valid_utf16, u16);
        }
        const auto r_u16 = snap_linux::inspect_prod_keys(valid_utf16.string());
        CHECK(r_u16.ok());
        CHECK(r_u16.has_header_key());

        // 6. Mixed valid and invalid lines -> MUST fail safely and never leak key values
        const fs::path mixed_keys = base / "f2_mixed.keys";
        write_text(mixed_keys,
                   "header_key = " + secret_val + "\n"
                   "bad line without equals @@@\n");
        const auto r_mixed = snap_linux::inspect_prod_keys(mixed_keys.string());
        CHECK(!r_mixed.ok());
        CHECK(r_mixed.code == "keys_bad_line");
        CHECK(r_mixed.problem.find(secret_val) == std::string::npos);
        CHECK(r_mixed.summary().find(secret_val) == std::string::npos);

        // N2: Compatibility with legitimate Lockpick_RCM / nstool prod.keys entries + strict hardening
        // 7a. Long legitimate hex values (RSA-2048 512-hex, RSA-4096 1024-hex, 4096-hex auxiliary blob),
        //     unknown keys, nca_header_key alias, and valid non-ASCII UTF-8 in '#' and inline ';' comments
        {
            const std::string rsa2048(512, 'a');
            const std::string rsa4096(1024, 'b');
            const std::string aux4096(4096, 'c');
            const std::string mk0(32, '1');
            const fs::path n2_compat = base / "n2_compat.keys";
            write_text(n2_compat,
                       "# \xE9\x8D\xB5\xE3\x83\x95\xE3\x82\xA1\xE3\x82\xA4\xE3\x83\xAB \xE2\x80\x94 espa\xC3\xB1ol caf\xC3\xA9\n"
                       "; Lockpick_RCM dump comment (\xF0\x9F\x94\x91)\n"
                       "nca_header_key = " + secret_val + " ; inline \xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E comment\n"
                       "ticket_commonkey_00 = " + mk0 + "\n"
                       "nca_key_area_key_application_00 = " + mk0 + "\n"
                       "pki_root_sign_key_modulus = " + rsa4096 + "\n"
                       "custom_rsa2048_key = " + rsa2048 + "\n"
                       "lockpick_aux_keypair_blob = " + aux4096 + "\n");
            const auto r_compat = snap_linux::inspect_prod_keys(n2_compat.string());
            CHECK(r_compat.ok());
            CHECK(r_compat.has_header_key());
            CHECK(r_compat.has_generation(0, true));
            CHECK(r_compat.has_generation(0, false));
            CHECK(r_compat.key_hex_lengths.at("pki_root_sign_key_modulus") == 1024);
            CHECK(r_compat.key_hex_lengths.at("custom_rsa2048_key") == 512);
            CHECK(r_compat.key_hex_lengths.at("lockpick_aux_keypair_blob") == 4096);
            CHECK(r_compat.summary().find(secret_val) == std::string::npos);
            CHECK(r_compat.summary().find(rsa4096) == std::string::npos);
        }

        // 7b. UTF-16LE with non-ASCII BMP + surrogate-pair comment -> PASSES
        {
            const fs::path n2_u16_utf = base / "n2_u16_comment.keys";
            std::vector<uint8_t> u16 = {0xFF, 0xFE};
            auto push_u16 = [&](uint16_t u) {
                u16.push_back(static_cast<uint8_t>(u & 0xFFu));
                u16.push_back(static_cast<uint8_t>((u >> 8) & 0xFFu));
            };
            push_u16('#'); push_u16(' ');
            push_u16(0x9375); // U+9375
            push_u16(' ');
            push_u16(0xD83D); push_u16(0xDD11); // U+1F511
            push_u16('\n');
            const std::string body = "header_key = " + secret_val + "\n";
            for (char c : body) push_u16(static_cast<unsigned char>(c));
            write_bytes(n2_u16_utf, u16);
            const auto r_u16_utf = snap_linux::inspect_prod_keys(n2_u16_utf.string());
            CHECK(r_u16_utf.ok());
            CHECK(r_u16_utf.has_header_key());
        }

        // 7c. Value exceeding bounded 4096-hex cap (4097 hex chars) -> FAILS safely
        {
            const fs::path n2_over_hex = base / "n2_over_hex.keys";
            write_text(n2_over_hex,
                       "header_key = " + secret_val + "\n"
                       "too_long_aux = " + std::string(4097, 'd') + "\n");
            const auto r_over = snap_linux::inspect_prod_keys(n2_over_hex.string());
            CHECK(!r_over.ok());
            CHECK(r_over.code == "keys_bad_line");
        }

        // 7d. Oversized line (> 8192 bytes) -> FAILS safely
        {
            const fs::path n2_over_line = base / "n2_over_line.keys";
            write_text(n2_over_line,
                       "# " + std::string(8200, 'x') + "\n"
                       "header_key = " + secret_val + "\n");
            const auto r_over_line = snap_linux::inspect_prod_keys(n2_over_line.string());
            CHECK(!r_over_line.ok());
            CHECK(r_over_line.code == "keys_bad_line");
        }

        // 7e. Invalid UTF-8 sequences in comments (overlong, truncated, lone continuation, surrogate) -> FAIL safely
        const std::vector<std::string> bad_utf8_samples = {
            std::string("# overlong \xC0\xAF\nheader_key = ") + secret_val + "\n",
            std::string("# truncated \xE2\x82\nheader_key = ") + secret_val + "\n",
            std::string("# lone cont \x80\nheader_key = ") + secret_val + "\n",
            std::string("# surrogate \xED\xA0\x80\nheader_key = ") + secret_val + "\n",
        };
        for (size_t idx = 0; idx < bad_utf8_samples.size(); ++idx) {
            const fs::path p = base / ("n2_bad_utf8_" + std::to_string(idx) + ".keys");
            write_text(p, bad_utf8_samples[idx]);
            const auto r = snap_linux::inspect_prod_keys(p.string());
            CHECK(!r.ok());
            CHECK(r.code == "keys_bad_line");
            CHECK(r.problem.find(secret_val) == std::string::npos);
        }

        // 7f. UTF-16LE embedded NUL and lone surrogate -> FAIL safely
        {
            const fs::path p_nul16 = base / "n2_u16_nul.keys";
            write_bytes(p_nul16, {0xFF, 0xFE, '#', 0x00, 0x00, 0x00, '\n', 0x00});
            const auto r_nul16 = snap_linux::inspect_prod_keys(p_nul16.string());
            CHECK(!r_nul16.ok());
            CHECK(r_nul16.code == "keys_bad_line");

            const fs::path p_sur16 = base / "n2_u16_lone_sur.keys";
            write_bytes(p_sur16, {0xFF, 0xFE, '#', 0x00, 0x00, 0xD8, '\n', 0x00});
            const auto r_sur16 = snap_linux::inspect_prod_keys(p_sur16.string());
            CHECK(!r_sur16.ok());
            CHECK(r_sur16.code == "keys_bad_line");
        }

        // 7g. Duplicate required keys -> FAIL safely without leaking values
        {
            const fs::path p_dup = base / "n2_dup_req.keys";
            write_text(p_dup,
                       "header_key = " + secret_val + "\n"
                       "header_key = " + secret_val + "\n");
            const auto r_dup = snap_linux::inspect_prod_keys(p_dup.string());
            CHECK(!r_dup.ok());
            CHECK(r_dup.code == "keys_bad_line");
            CHECK(r_dup.problem.find(secret_val) == std::string::npos);
        }

        // 7h. Wrong-length required key and missing required header_key -> FAIL safely
        {
            const fs::path p_short_req = base / "n2_short_req.keys";
            write_text(p_short_req, "header_key = 0123456789abcdef\n");
            const auto r_short = snap_linux::inspect_prod_keys(p_short_req.string());
            CHECK(!r_short.ok());
            CHECK(r_short.code == "keys_bad_line");

            const fs::path p_missing_req = base / "n2_missing_req.keys";
            write_text(p_missing_req, "master_key_00 = 0123456789abcdef0123456789abcdef\n");
            const auto r_missing = snap_linux::inspect_prod_keys(p_missing_req.string());
            CHECK(!r_missing.ok());
            CHECK(r_missing.code == "keys_not_keys");
        }
    }

    // F4: Cancel interrupts cache lock acquisition promptly across real processes without corrupting cache
    {
        const fs::path lock_cache = base / "f4_lock_cache";
        std::string err;
        CHECK(snap_linux::open_prep_cache_root(lock_cache.string(), err));

        int ready_pipe[2]{-1, -1};
        int release_pipe[2]{-1, -1};
        CHECK(::pipe(ready_pipe) == 0);
        CHECK(::pipe(release_pipe) == 0);

        // Process A acquires cache lock and holds it until parent writes to release_pipe
        const pid_t child_a = ::fork();
        CHECK(child_a >= 0);
        if (child_a == 0) {
            ::close(ready_pipe[0]);
            ::close(release_pipe[1]);
            snap_linux::PrepCacheLock child_lock;
            std::string cerr;
            const bool ok = child_lock.acquire(lock_cache.string(), cerr);
            const char msg = ok ? '1' : '0';
            (void)::write(ready_pipe[1], &msg, 1);
            ::close(ready_pipe[1]);
            char wait_ch = 0;
            (void)::read(release_pipe[0], &wait_ch, 1);
            ::close(release_pipe[0]);
            child_lock.release();
            _exit(ok ? 0 : 1);
        }
        ::close(ready_pipe[1]);
        ::close(release_pipe[0]);

        char ready_ch = 0;
        CHECK(::read(ready_pipe[0], &ready_ch, 1) == 1 && ready_ch == '1');
        ::close(ready_pipe[0]);

        // Process B starts preparation against the locked cache and is cancelled after ~150 ms
        auto val = snap_linux::validate_game_source_sync(ext_dir.string(), "", lock_cache.string(), "", vtable);
        CHECK(val.ok);
        snap_linux::PrepRunRequest req;
        req.cache_root = lock_cache.string();
        req.validated = val;
        req.version_table = vtable;

        std::atomic<bool> cancel_b{false};
        std::thread canceller([&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            cancel_b.store(true, std::memory_order_release);
        });

        const auto t0 = std::chrono::steady_clock::now();
        snap_linux::PrepProgressSnapshot b_snap;
        const bool b_ok = snap_linux::run_game_preparation_sync(req, b_snap, nullptr, &cancel_b);
        canceller.join();
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count();

        // 4. B exited promptly with Cancelled without waiting for A
        CHECK(!b_ok);
        CHECK(b_snap.state == snap_linux::PrepJobState::Cancelled);
        CHECK(elapsed_ms < 2000);

        // 5. Process A's lock is still held (instant cancel check proves lock is still contended)
        {
            snap_linux::PrepCacheLock probe_lock;
            std::string perr;
            std::atomic<bool> probe_cancel{false};
            std::thread pc([&]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
                probe_cancel.store(true, std::memory_order_release);
            });
            const auto lres = probe_lock.acquire_cancellable(lock_cache.string(), perr, &probe_cancel, 15);
            pc.join();
            CHECK(lres == snap_linux::CacheLockResult::Cancelled);
        }

        // 5b. AsyncPrepWorker destructor (simulating window close) must NOT hang while Process A holds the lock
        {
            const auto wt0 = std::chrono::steady_clock::now();
            {
                snap_linux::AsyncPrepWorker worker_b;
                worker_b.start_preparation(req);
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                // Leaving scope invokes ~AsyncPrepWorker() -> request_cancel() + wait()
            }
            const auto wms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - wt0)
                                 .count();
            CHECK(wms < 2000);
        }

        // 6. No partial stage or active.json was created by B
        CHECK(!fs::exists(lock_cache / "active.json"));
        CHECK(!fs::exists(lock_cache / "stages"));

        // Release Process A's lock and wait for A to exit
        const char go = 'G';
        (void)::write(release_pipe[1], &go, 1);
        ::close(release_pipe[1]);
        int ast = 0;
        CHECK(::waitpid(child_a, &ast, 0) == child_a && WIFEXITED(ast) && WEXITSTATUS(ast) == 0);

        // 7. B retries successfully now that the lock is available
        snap_linux::PrepProgressSnapshot retry_snap;
        CHECK(snap_linux::run_game_preparation_sync(req, retry_snap));
        CHECK(retry_snap.state == snap_linux::PrepJobState::Succeeded);
        CHECK(snap_linux::verify_active_cache(lock_cache.string(), vtable).ok);
    }

    // N4: Concurrent multi-process first-use cache-root initialization must be race-free
    // while strictly preserving symlink and non-empty unmarked directory refusal.
    {
        const fs::path n4_base = base / "n4_concurrent_init";
        fs::create_directories(n4_base);

        auto run_concurrent_init_rounds = [&](const std::string &prefix, int rounds, int workers, bool precreate_empty) {
            int failures = 0;
            for (int r = 0; r < rounds; ++r) {
                const fs::path rroot = n4_base / (prefix + "_" + std::to_string(r));
                if (precreate_empty) {
                    fs::create_directories(rroot);
                }
                int start_pipe[2]{-1, -1};
                CHECK(::pipe(start_pipe) == 0);

                std::vector<pid_t> pids;
                pids.reserve(static_cast<size_t>(workers));
                for (int w = 0; w < workers; ++w) {
                    const pid_t pid = ::fork();
                    if (pid == 0) {
                        ::close(start_pipe[1]);
                        char go = 0;
                        (void)::read(start_pipe[0], &go, 1);
                        ::close(start_pipe[0]);
                        snap_linux::PrepCacheLock lk;
                        std::string lerr;
                        const bool ok = lk.acquire(rroot.string(), lerr);
                        if (ok) lk.release();
                        _exit(ok ? 0 : 1);
                    }
                    pids.push_back(pid);
                }
                ::close(start_pipe[0]);
                const std::string go_bytes(static_cast<size_t>(workers), 'G');
                (void)::write(start_pipe[1], go_bytes.data(), go_bytes.size());
                ::close(start_pipe[1]);

                for (pid_t pid : pids) {
                    int st = 0;
                    if (::waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
                        ++failures;
                    }
                }

                // Marker must exist as a non-symlink regular file
                std::error_code lec;
                const fs::path marker = rroot / snap_linux::kPrepCacheMarker;
                const auto mst = fs::symlink_status(marker, lec);
                CHECK(!lec && fs::is_regular_file(mst) && !fs::is_symlink(mst));
            }
            CHECK(failures == 0);

            // Confirm zero leftover temporary staging directories or marker temp files in n4_base
            for (const auto &entry : fs::directory_iterator(n4_base)) {
                const std::string fn = entry.path().filename().string();
                CHECK(fn.rfind(".snap_prep_init.", 0) != 0);
                CHECK(fn.rfind(".snap_prep_marker.", 0) != 0);
            }
        };

        // 1. Nonexistent cache root (20 rounds x 6 processes)
        run_concurrent_init_rounds("nonexistent", 20, 6, false);

        // 2. Pre-created empty cache root (10 rounds x 6 processes)
        run_concurrent_init_rounds("empty_precreated", 10, 6, true);

        // 3. Safety invariants: symlink root, symlink marker, and non-empty unmarked dir MUST still be refused
        {
            const fs::path real_target = n4_base / "real_target_dir";
            fs::create_directories(real_target);
            const fs::path sym_root = n4_base / "symlink_cache_root";
            fs::create_directory_symlink(real_target, sym_root);
            std::string serr;
            CHECK(!snap_linux::open_prep_cache_root(sym_root.string(), serr));
            CHECK(!fs::exists(real_target / snap_linux::kPrepCacheMarker));
        }
        {
            const fs::path sym_marker_root = n4_base / "symlink_marker_root";
            fs::create_directories(sym_marker_root);
            const fs::path dec = n4_base / "decoy_marker.txt";
            write_text(dec, "decoy\n");
            fs::create_symlink(dec, sym_marker_root / snap_linux::kPrepCacheMarker);
            std::string serr;
            CHECK(!snap_linux::open_prep_cache_root(sym_marker_root.string(), serr));
        }
        {
            const fs::path user_dir = n4_base / "non_empty_user_dir";
            write_text(user_dir / "precious_save.dat", "USER_DATA_KEEP");
            std::string serr;
            CHECK(!snap_linux::open_prep_cache_root(user_dir.string(), serr));
            CHECK(!fs::exists(user_dir / snap_linux::kPrepCacheMarker));
            std::ifstream in(user_dir / "precious_save.dat");
            std::string content;
            std::getline(in, content);
            CHECK(content == "USER_DATA_KEEP");
        }
    }

    fs::remove_all(base, ec);
    std::printf("prep_pipeline_linux_test: %d checks, %d failures\n", g_checks.load(), g_fail.load());
    return g_fail.load() ? 1 : 0;
}
