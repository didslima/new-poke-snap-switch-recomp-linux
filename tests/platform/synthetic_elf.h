// SPDX-License-Identifier: MIT
// A minimal synthetic ELF64 LE ET_DYN AArch64 image that host/loader.cpp accepts, shared by the init and session lifecycle tests.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "hle/guest_tls.h"

#pragma pack(push, 1)
struct Elf64Ehdr {
    uint8_t id[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct Elf64Phdr {
    uint32_t type, flags;
    uint64_t off, vaddr, paddr, filesz, memsz, align;
};
struct Elf64Dyn {
    int64_t tag;
    uint64_t val;
};
struct Elf64Sym {
    uint32_t name;
    uint8_t info, other;
    uint16_t shndx;
    uint64_t value, size;
};
#pragma pack(pop)

// Builds a minimal ELF64 LE ET_DYN AArch64 image; if `with_tls_vars` is true, exports
// nnmuslThreadPointerInitializer and nnmuslThreadPointerDestroyer pointing into rw data.
static bool write_test_elf(const std::string &path, bool with_tls_vars) {
    constexpr uint64_t kDynStrOff = 0x200;
    constexpr uint64_t kDynSymOff = 0x300;
    constexpr uint64_t kHashOff = 0x400;
    constexpr uint64_t kDynOff = 0x500;
    constexpr uint64_t kVarsOff = 0x600;
    constexpr uint64_t kFileSize = 0x1000;
    // Ensure memsz covers hle::kMainTlsImageVaddr + 8 if this is the main stand-in.
    const uint64_t memsz = with_tls_vars ? 0x2000 : (hle::kMainTlsImageVaddr + 0x100);

    std::vector<uint8_t> buf(kFileSize, 0);
    Elf64Ehdr eh{};
    std::memcpy(eh.id, "\x7f" "ELF\x02\x01\x01", 7);
    eh.type = 3;
    eh.machine = 0xB7;
    eh.version = 1;
    eh.phoff = sizeof(Elf64Ehdr);
    eh.ehsize = sizeof(Elf64Ehdr);
    eh.phentsize = sizeof(Elf64Phdr);
    eh.phnum = 2;
    std::memcpy(buf.data(), &eh, sizeof(eh));

    Elf64Phdr ph[2]{};
    ph[0].type = 1;
    ph[0].flags = 5;   // R|X
    ph[0].off = 0;
    ph[0].vaddr = 0;
    ph[0].filesz = kFileSize;
    ph[0].memsz = memsz;
    ph[0].align = 0x1000;

    ph[1].type = 2;    // PT_DYNAMIC
    ph[1].flags = 6;
    ph[1].off = kDynOff;
    ph[1].vaddr = kDynOff;
    ph[1].filesz = 6 * sizeof(Elf64Dyn);
    ph[1].memsz = 6 * sizeof(Elf64Dyn);
    ph[1].align = 8;
    std::memcpy(buf.data() + sizeof(Elf64Ehdr), ph, sizeof(ph));

    // .dynstr
    uint32_t n_init = 0, n_dest = 0;
    size_t str_pos = 1;
    auto add_str = [&](const char *s) -> uint32_t {
        uint32_t off = (uint32_t)str_pos;
        size_t len = std::strlen(s) + 1;
        std::memcpy(buf.data() + kDynStrOff + str_pos, s, len);
        str_pos += len;
        return off;
    };
    if (with_tls_vars) {
        n_init = add_str("nnmuslThreadPointerInitializer");
        n_dest = add_str("nnmuslThreadPointerDestroyer");
    }

    // .dynsym (index 0 = null, 1 = tp_init, 2 = tp_destroy)
    uint32_t nsyms = with_tls_vars ? 3 : 1;
    if (with_tls_vars) {
        Elf64Sym s1{};
        s1.name = n_init;
        s1.info = (1 << 4) | 1;   // STB_GLOBAL | STT_OBJECT
        s1.shndx = 1;
        s1.value = kVarsOff;
        s1.size = 8;
        std::memcpy(buf.data() + kDynSymOff + 1 * sizeof(Elf64Sym), &s1, sizeof(s1));

        Elf64Sym s2{};
        s2.name = n_dest;
        s2.info = (1 << 4) | 1;
        s2.shndx = 1;
        s2.value = kVarsOff + 8;
        s2.size = 8;
        std::memcpy(buf.data() + kDynSymOff + 2 * sizeof(Elf64Sym), &s2, sizeof(s2));
    }

    // DT_HASH: nbucket=1, nchain=nsyms
    uint32_t hash_hdr[2] = {1, nsyms};
    std::memcpy(buf.data() + kHashOff, hash_hdr, sizeof(hash_hdr));

    Elf64Dyn dyns[6] = {
        {5, kDynStrOff},
        {6, kDynSymOff},
        {4, kHashOff},
        {7, kDynOff},
        {8, 0},
        {0, 0},
    };
    std::memcpy(buf.data() + kDynOff, dyns, sizeof(dyns));

    FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(buf.data(), 1, buf.size(), f) == buf.size();
    std::fclose(f);
    return ok;
}
