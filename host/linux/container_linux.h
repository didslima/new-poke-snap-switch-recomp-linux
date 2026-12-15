// SPDX-License-Identifier: MIT
// Read-only Nintendo Switch container table parser for NSP (PFS0) and XCI (nested HFS0).
// Mirrors builder/snapbuild/containers.py: reads only small file tables (a few KiB) and streams
// individual members by offset without ever loading multi-GB dumps into memory.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>

namespace snap_linux {

struct ContainerMember {
    std::string name;
    uint64_t offset = 0;
    uint64_t size = 0;
    std::string partition; // "" for NSP; "normal" or "secure" for XCI
};

using ContainerMemberMap = std::unordered_map<std::string, ContainerMember>;

// Parses file table of a .nsp (PFS0) or .xci (nested HFS0 normal + secure partitions;
// the firmware update partition is intentionally ignored).
bool read_container_members(const std::string &path, ContainerMemberMap &out, std::string &err);

// Streams [offset, offset+size) from `src_path` to `dst_path` atomically (.part -> rename),
// optionally computing SHA-256, checking free space, reporting byte progress, and honoring cancellation.
// Returns true on success; sets `*cancelled_out = true` if aborted via `cancel_flag`.
bool copy_container_member(const std::string &src_path,
                           uint64_t offset,
                           uint64_t size,
                           const std::string &dst_path,
                           std::string &err,
                           bool check_free_space = true,
                           std::string *sha256_hex_out = nullptr,
                           const std::function<void(uint64_t done, uint64_t total)> &progress = nullptr,
                           const std::atomic<bool> *cancel_flag = nullptr,
                           bool *cancelled_out = nullptr);

} // namespace snap_linux
