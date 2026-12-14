// SPDX-License-Identifier: MIT
// Native Linux game-version verification for New Pokemon Snap 2.0.1 (v262144).
// Mirrors builder/snapbuild/versioncheck.py and builder/versions.json using only public
// Build IDs, SHA-256 digests, and hashed RomFS sentinel paths (never game asset names or content).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace snap_linux {

struct NsoExpectation {
    std::string build_id;
    std::string image_sha256;
};

struct KnownGameVersion {
    std::string name;
    std::string main_build_id;
    std::string sdk_build_id;
};

struct RomfsSentinel {
    std::string path_sha256;
    uint64_t size = 0;
};

struct VersionTable {
    std::string game_version;
    NsoExpectation main_nso;
    NsoExpectation sdk_nso;
    std::vector<KnownGameVersion> known_versions;
    uint64_t romfs_file_count = 0;
    uint64_t romfs_total_bytes = 0;
    std::string romfs_listing_sha256;
    std::vector<RomfsSentinel> romfs_sentinels;
};

struct NsoCheckResult {
    bool ok = false;
    std::string matched_version;
    std::string build_id;
    std::string image_sha256;
    std::vector<std::string> problems;
    bool matches_2_0_0 = false;
};

struct RomfsCheckResult {
    bool ok = false;
    std::string resolved_root;
    uint64_t file_count = 0;
    std::string listing_sha256;
    std::vector<std::string> problems;
};

struct GameVersionCheckResult {
    bool ok = false;
    std::string game_version;
    std::string resolved_romfs;
    std::string main_image_sha256;
    std::string sdk_image_sha256;
    std::string romfs_listing_sha256;
    std::vector<std::string> problems;
    std::vector<std::string> notes;
};

// Returns the built-in New Pokemon Snap 2.0.1 (v262144) verification table matching builder/versions.json.
const VersionTable &default_v201_version_table();

// Hashes a romfs-relative path (lowercase, forward slashes) with SHA-256 hex.
std::string romfs_path_key(const std::string &rel_path);

// Unwraps a redundant `path/romfs` wrapper folder when `path` holds no files of its own.
std::string resolve_romfs_root(const std::string &path);

// Validates a single NSO (`role` is "main" or "sdk") against `table`.
NsoCheckResult check_nso_version(const std::string &path, const std::string &role, const VersionTable &table);

// Validates the extracted RomFS tree against `table`.
// When `verify_full_listing` is true, checks all 32 sentinels plus the full sorted listing SHA-256.
// When false, performs a fast sentinel check (suitable for startup cache verification).
RomfsCheckResult check_romfs_version(const std::string &path, const VersionTable &table,
                                     bool main_is_2_0_x = false, bool verify_full_listing = true);

// Validates main NSO, sdk NSO, and RomFS together against `table`.
GameVersionCheckResult check_game_version_all(const std::string &main_nso_path,
                                              const std::string &sdk_nso_path,
                                              const std::string &romfs_path,
                                              const VersionTable &table = default_v201_version_table());

} // namespace snap_linux
