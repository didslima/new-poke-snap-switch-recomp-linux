// SPDX-License-Identifier: MIT
// Native Linux Switch NSO0 parser, LZ4 block decompressor, decompressed-image SHA-256
// calculator, and deterministic NSO0 -> ELF64 AArch64 ET_DYN converter.
// Matches builder/snapbuild/nso.py and scripts/nso2elf.py byte-for-byte with zero Python dependency.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace snap_linux {

struct NsoSegmentInfo {
    uint32_t file_off = 0;
    uint32_t mem_off = 0;
    uint32_t size = 0;
    uint32_t comp_size = 0;
    std::array<uint8_t, 32> hash{};
};

struct NsoHeader {
    uint32_t flags = 0;
    uint32_t bss_size = 0;
    std::array<NsoSegmentInfo, 3> segments{}; // 0=text, 1=rodata, 2=data
    std::array<uint8_t, 32> build_id_raw{};
    std::string build_id_hex; // first 20 bytes, uppercase hex (40 chars)
    uint32_t dynstr_ro = 0;
    uint32_t dynstr_sz = 0;
    uint32_t dynsym_ro = 0;
    uint32_t dynsym_sz = 0;
};

struct NsoErrorInfo {
    std::string code;    // e.g. "is_folder", "unreadable", "too_small", "is_nca", "is_pfs0", "no_magic", "truncated", "corrupt"
    std::string message;
};

// Pure LZ4 raw block decompressor (matches builder/snapbuild/nso.py::lz4_block_decompress).
bool lz4_block_decompress(const uint8_t *src, size_t src_len, size_t expected_size,
                          std::vector<uint8_t> &out, std::string &err);

// Reads and validates an NSO0 header from `path`.
bool read_nso_header(const std::string &path, NsoHeader &hdr, NsoErrorInfo &err);

// Reads and decompresses text/rodata/data segments, verifying embedded SHA-256 hashes when flagged,
// and computes the SHA-256 hex digest over (text || rodata || data) matching builder/versions.json.
bool compute_nso_image_digest(const std::string &path, const NsoHeader &hdr,
                              std::string &sha256_hex_out, NsoErrorInfo &err);

// Converts NSO0 file bytes directly to a deterministic ELF64 LE ET_DYN AArch64 image.
bool convert_nso_bytes_to_elf(const std::vector<uint8_t> &nso_bytes,
                              std::vector<uint8_t> &elf_out,
                              std::string &err,
                              std::string *image_sha256_out = nullptr,
                              std::string *build_id_out = nullptr);

// Converts `nso_path` to `elf_path` atomically (writes .tmp, fsyncs, renames).
bool convert_nso_file_to_elf(const std::string &nso_path,
                             const std::string &elf_path,
                             std::string &err,
                             std::string *image_sha256_out = nullptr,
                             std::string *build_id_out = nullptr);

} // namespace snap_linux
