// SPDX-License-Identifier: MIT
// Persistent, content-addressed, resumable Linux game preparation cache.
// Stored under $XDG_CACHE_HOME/SnapRecomp/prep (strictly separate from saves in $XDG_DATA_HOME/SnapRecomp).
// Guarantees atomic stage promotion, crash/cancel recovery, symlink safety, and sentinel-guarded cleanup.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "version_check_linux.h"

namespace snap_linux {

inline constexpr int kPrepPipelineVersion = 2;
inline constexpr const char *kPrepCacheMarker = "SNAPRECOMP_PREP_CACHE_ROOT";
inline constexpr const char *kNso2ElfImplVersion = "nso2elf-native-1";
inline constexpr const char *kRomfsManifestFilename = "romfs_manifest.tsv";
inline constexpr size_t kMaxSnapshotsPerStage = 2;

struct StageFileRecord {
    std::string rel_path;
    uint64_t size = 0;
    std::string sha256;
};

struct StageReceipt {
    int pipeline_version = kPrepPipelineVersion;
    std::string stage; // "extract" | "verify" | "elf"
    std::string key;
    int64_t completed_at = 0;
    std::vector<StageFileRecord> files;
    std::unordered_map<std::string, std::string> meta;
};

struct ActiveCacheManifest {
    int pipeline_version = kPrepPipelineVersion;
    std::string game_version;
    std::string source_kind; // "extracted" | "dump"
    std::string source_dir;
    std::string extract_key;
    std::string verify_key;
    std::string elf_key;
    std::string main_elf;
    std::string sdk_elf;
    std::string romfs;
    std::string main_elf_sha256;
    std::string sdk_elf_sha256;
    uint64_t main_elf_size = 0;
    uint64_t sdk_elf_size = 0;
    uint64_t romfs_file_count = 0;
    uint64_t romfs_total_bytes = 0;
    std::string romfs_listing_sha256;
    std::string romfs_content_sha256;
    uint64_t cached_bytes = 0;
    int64_t verified_at = 0;
};

struct CacheVerifyReport {
    bool ok = false;
    bool has_active = false;
    bool full_content_verified = false;
    bool cancelled = false;
    uint64_t total_cache_bytes = 0;
    std::string summary;
    std::vector<std::string> problems;
    ActiveCacheManifest active;
};

struct PrepDiskEstimate {
    uint64_t peak_bytes = 0;
    uint64_t final_bytes = 0;
    uint64_t free_bytes = 0;
    uint64_t required_free_bytes = 0; // peak + safety margin
    bool sufficient = false;
    std::string target_dir;
    std::string note;
};

enum class CacheLockResult {
    Acquired = 0,
    Cancelled,
    Error,
};

// RAII advisory flock on <cache_root>/lock with cancellable non-blocking polling.
class PrepCacheLock {
public:
    PrepCacheLock() = default;
    ~PrepCacheLock();
    PrepCacheLock(const PrepCacheLock &) = delete;
    PrepCacheLock &operator=(const PrepCacheLock &) = delete;
    PrepCacheLock(PrepCacheLock &&other) noexcept;
    PrepCacheLock &operator=(PrepCacheLock &&other) noexcept;

    CacheLockResult acquire_cancellable(const std::string &cache_root,
                                        std::string &err,
                                        const std::atomic<bool> *cancel_flag = nullptr,
                                        int poll_interval_ms = 25);
    bool acquire(const std::string &cache_root,
                 std::string &err,
                 const std::atomic<bool> *cancel_flag = nullptr,
                 bool *cancelled_out = nullptr);
    void release();
    bool locked() const { return fd_ >= 0; }

private:
    int fd_ = -1;
};

// Computes a deterministic SHA-256 hex cache key from an ordered list of key components.
std::string compute_stage_key(const std::vector<std::string> &parts);

// Validates or initializes `cache_root` with the SNAPRECOMP_PREP_CACHE_ROOT marker.
// Refuses symlinks and non-empty directories lacking the marker.
bool open_prep_cache_root(const std::string &cache_root, std::string &err);

// Sweeps stale *.staging.* and _scratch.* directories inside a marked cache root.
// Never deletes committed stages or active.json.
void sweep_stale_prep_staging(const std::string &cache_root);

// Returns path to stages/<stage>/<key>.
std::string prep_stage_dir(const std::string &cache_root, const std::string &stage, const std::string &key);

// Returns true when stages/<stage>/<key>/stage.json exists, parses cleanly, and all recorded files exist with matching sizes.
bool has_complete_stage(const std::string &cache_root, const std::string &stage, const std::string &key,
                        StageReceipt *receipt_out = nullptr);

// Creates a fresh staging directory stages/<stage>/<key>.staging.<pid> (removing any prior same-pid leftover).
bool create_stage_staging_dir(const std::string &cache_root, const std::string &stage, const std::string &key,
                              std::string &staging_dir_out, std::string &err);

// Writes stage.json atomically inside `staging_dir` and promotes it atomically to stages/<stage>/<key>.
// Also evicts old completed snapshots of `stage` beyond kMaxSnapshotsPerStage.
bool commit_stage_dir(const std::string &cache_root, const std::string &staging_dir,
                      const StageReceipt &receipt, std::string &final_dir_out, std::string &err);

// Removes a staging or scratch directory safely (only inside a marked cache root).
void remove_staging_dir(const std::string &cache_root, const std::string &dir_path);

// Atomically writes <cache_root>/active.json.
bool write_active_cache_manifest(const std::string &cache_root, const ActiveCacheManifest &manifest, std::string &err);

// Loads <cache_root>/active.json if present.
bool load_active_cache_manifest(const std::string &cache_root, ActiveCacheManifest &manifest_out, std::string &err);

// Fast startup metadata check (<50 ms): confirms active.json, stage receipts, ELF sizes/headers,
// RomFS file count, sentinels, listing SHA-256, and content-manifest presence (does not hash 6.9 GiB RomFS).
CacheVerifyReport fast_check_active_cache(const std::string &cache_root,
                                          const VersionTable &table = default_v201_version_table());

// Pre-launch integrity check (~60-80 ms): fast metadata check plus SHA-256 verification of
// main.elf, sdk.elf, and the cached RomFS content manifest file (avoids hashing 6.9 GiB RomFS on launch).
CacheVerifyReport prelaunch_check_active_cache(const std::string &cache_root,
                                               const VersionTable &table = default_v201_version_table());

// Full content-integrity verification: re-hashes cached ELFs, verifies romfs_manifest.tsv, and
// hashes every file in RomFS to detect same-size content modifications, missing/extra/resized files.
CacheVerifyReport verify_active_cache(const std::string &cache_root,
                                      const VersionTable &table = default_v201_version_table(),
                                      const std::atomic<bool> *cancel_flag = nullptr);

// Writes a UTF-8/binary text file atomically inside a verified staging directory.
bool write_stage_file_atomic(const std::string &dst_path, const std::string &content, std::string &err);

// Computes total bytes currently occupied by `cache_root` (0 if missing).
uint64_t measure_prep_cache_bytes(const std::string &cache_root);

// Estimates disk space needed for preparing `source_kind` ("extracted" or "dump"),
// accounting for stages already cached (`extract_cached`, `elf_cached`).
PrepDiskEstimate estimate_prep_disk_space(const std::string &cache_root,
                                          const std::string &source_kind,
                                          bool extract_cached = false,
                                          bool elf_cached = false);

// Safely deletes all contents inside `cache_root` (stages, active.json, scratch),
// refusing symlinks or directories lacking SNAPRECOMP_PREP_CACHE_ROOT. Never touches saves or user inputs.
bool clean_prep_cache(const std::string &cache_root, std::string &err,
                      const std::atomic<bool> *cancel_flag = nullptr);

// Formats a byte count cleanly (e.g. "26.4 MiB", "6.8 GiB").
std::string format_bytes_human(uint64_t bytes);

} // namespace snap_linux
