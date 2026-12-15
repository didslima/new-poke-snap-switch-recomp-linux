// SPDX-License-Identifier: MIT
// High-level async/sync preparation controller bridging the Linux GUI launcher with the
// persistent stage cache, v2.0.1 validator, native nso2elf converter, and NSP/XCI extractor.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "dump_extract_linux.h"
#include "prep_cache_linux.h"
#include "version_check_linux.h"

namespace snap_linux {

enum class PrepStageStatus {
    Pending = 0,
    Cached,   // Reused from persistent cache without redoing work
    Running,
    Done,
    Failed,
    Cancelled,
    Skipped,
};

struct PrepStageRow {
    std::string id;    // "extract" | "verify" | "elf"
    std::string title; // Player-friendly name
    std::string detail;
    PrepStageStatus status = PrepStageStatus::Pending;
    double progress = 0.0; // 0..1
};

struct SourceValidationReport {
    bool ok = false;
    bool needs_keys = false;
    bool nstool_missing = false;
    std::string source_kind; // "extracted" | "dump" | ""
    std::string source_dir;
    std::string keys_path;
    std::string game_version;
    std::string summary;
    std::string error_code;
    std::vector<std::string> problems;
    std::vector<std::string> notes;
    std::vector<std::string> emulator_keys;

    // Populated for extracted mode:
    std::string main_nso;
    std::string sdk_nso;
    std::string romfs_dir;
    std::string main_image_sha256;
    std::string sdk_image_sha256;
    std::string romfs_listing_sha256;

    // Populated for dump mode:
    bool has_dump_plan = false;
    DumpExtractionPlan dump_plan;
    KeysInspection keys_info;
    std::string nstool_bin;
    std::string base_dump_name;
    std::string patch_dump_name;

    // Planned stage cache reuse & disk space estimate:
    std::string planned_extract_key;
    std::string planned_elf_key;
    bool extract_already_cached = false;
    bool elf_already_cached = false;
    PrepDiskEstimate disk;
};

struct PrepRunRequest {
    std::string cache_root;
    std::string exe_dir;
    SourceValidationReport validated;
    bool force_rebuild = false;
    VersionTable version_table = default_v201_version_table();
};

enum class PrepJobState {
    Idle = 0,
    Running,
    Succeeded,
    Failed,
    Cancelled,
};

struct PrepProgressSnapshot {
    PrepJobState state = PrepJobState::Idle;
    double overall_progress = 0.0; // 0..1
    std::string headline;
    std::string detail;
    std::string error_message;
    std::vector<PrepStageRow> stages;
    std::vector<std::string> log_lines;
    ActiveCacheManifest result_manifest;
    bool full_content_hashed = false; // True only when Stage 2 freshly hashed all RomFS contents in this run
};

// Synchronously scans and validates a user source folder (extracted folder OR dump folder + prod.keys),
// checks existing cache hits, and estimates disk space. Never modifies user files or cache.
SourceValidationReport validate_game_source_sync(const std::string &source_dir,
                                                 const std::string &keys_override,
                                                 const std::string &cache_root,
                                                 const std::string &exe_dir = "",
                                                 const VersionTable &table = default_v201_version_table(),
                                                 const std::atomic<bool> *cancel_flag = nullptr,
                                                 const std::string &preferred_mode = "");

// Synchronously executes the incremental, resumable, cancellable preparation pipeline,
// invoking `on_update` as progress changes.
bool run_game_preparation_sync(const PrepRunRequest &req,
                               PrepProgressSnapshot &final_out,
                               const std::function<void(const PrepProgressSnapshot &)> &on_update = nullptr,
                               const std::atomic<bool> *cancel_flag = nullptr);

// Background worker handle owned by the GUI event loop.
class AsyncPrepWorker {
public:
    AsyncPrepWorker() = default;
    ~AsyncPrepWorker();
    AsyncPrepWorker(const AsyncPrepWorker &) = delete;
    AsyncPrepWorker &operator=(const AsyncPrepWorker &) = delete;

    bool is_running() const;
    void start_preparation(const PrepRunRequest &req);
    void request_cancel();
    void wait();
    void reset();
    PrepProgressSnapshot snapshot() const;

private:
    mutable std::mutex mu_;
    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> cancel_{false};
    PrepProgressSnapshot snap_;
};

// Background worker for cancellable off-UI-thread source validation.
class AsyncValidationWorker {
public:
    AsyncValidationWorker() = default;
    ~AsyncValidationWorker();
    AsyncValidationWorker(const AsyncValidationWorker &) = delete;
    AsyncValidationWorker &operator=(const AsyncValidationWorker &) = delete;

    bool is_running() const;
    void start(const std::string &source_dir,
               const std::string &keys_override,
               const std::string &cache_root,
               const std::string &exe_dir = "",
               const std::string &preferred_mode = "",
               const VersionTable &table = default_v201_version_table());
    void request_cancel();
    void wait();
    bool take_completed(SourceValidationReport &out);

private:
    mutable std::mutex mu_;
    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> cancel_{false};
    bool has_result_ = false;
    SourceValidationReport result_;
};

// Background worker for off-UI-thread cache verification.
class AsyncCacheVerifyWorker {
public:
    AsyncCacheVerifyWorker() = default;
    ~AsyncCacheVerifyWorker();
    AsyncCacheVerifyWorker(const AsyncCacheVerifyWorker &) = delete;
    AsyncCacheVerifyWorker &operator=(const AsyncCacheVerifyWorker &) = delete;

    bool is_running() const;
    void start(const std::string &cache_root,
               bool full_hash = true,
               const VersionTable &table = default_v201_version_table());
    void request_cancel();
    void wait();
    bool take_completed(CacheVerifyReport &out);

private:
    mutable std::mutex mu_;
    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> cancel_{false};
    bool has_result_ = false;
    CacheVerifyReport result_;
};

} // namespace snap_linux
