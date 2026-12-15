// SPDX-License-Identifier: MIT
// Linux Switch dump scanner, prod.keys hygiene/inspection, NSTool runner, CNMT identification,
// and base+2.0.1-update BKTR extraction backend.
// Rules:
//  - Never modifies or deletes user game folders, dumps, or prod.keys.
//  - Never copies, prints, or logs key values (reads key names & hex lengths only).
//  - Scrubs long hex runs and user home paths from tool diagnostics.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "container_linux.h"

namespace snap_linux {

inline constexpr const char *kSnapBaseTitleId = "0100f4300bf2c000";
inline constexpr const char *kSnapPatchTitleId = "0100f4300bf2c800";
inline constexpr uint32_t kSnapWantedUpdateVersion = 262144; // 2.0.1

struct KeysInspection {
    std::string path;
    std::unordered_map<std::string, size_t> key_hex_lengths; // key name -> hex char count (NEVER values!)
    std::string problem;
    std::string code; // "keys_unreadable" | "keys_not_keys" | "keys_bad_line" | "keys_generation"

    bool ok() const { return problem.empty(); }
    bool has(const std::string &name) const;
    bool has_header_key() const;
    bool has_generation(int index, bool titlekey) const;
    std::string summary() const; // safe log line (names & counts only)
};

struct CnmtContentEntry {
    std::string type; // "Program", "Control", "Data", ...
    std::string id;   // 32-char hex
    uint64_t size = 0;
    std::string sha256;
};

struct CnmtTitleInfo {
    std::string title_id;
    uint32_t version = 0;
    bool has_version = false;
    std::string meta_type;
    std::string dump_file;
    std::string cnmt_name;
    std::string tik_name;
    std::vector<CnmtContentEntry> contents;
};

struct DumpFileInfo {
    std::string path;
    std::string name;
    std::string kind; // "nsp" | "xci"
    uint64_t size = 0;
    uint64_t dev = 0;
    uint64_t ino = 0;
    int64_t mtime_sec = 0;
    int64_t mtime_nsec = 0;
    bool has_stat = false;
    ContainerMemberMap members;
    std::vector<CnmtTitleInfo> titles;
    std::string error;
    std::string error_code;
    std::string scrubbed_reason;
};

struct GameSourceScan {
    std::string folder;
    std::string kind; // "extracted" | "dump" | ""
    // Filled when kind == "extracted":
    std::string extracted_main_nso;
    std::string extracted_sdk_nso;
    std::string extracted_romfs;
    std::vector<std::string> partial_extracted_missing;
    // Filled when dumps are present:
    std::vector<DumpFileInfo> dumps;
    std::vector<std::string> unsupported_compressed; // .nsz / .xcz
    std::string keys_path;
    std::vector<std::string> emulator_keys;
    std::vector<std::string> notes;
};

struct DumpExtractionPlan {
    DumpFileInfo base_dump;
    CnmtTitleInfo base_title;
    DumpFileInfo patch_dump;
    CnmtTitleInfo patch_title;
    CnmtContentEntry base_program_nca;
    CnmtContentEntry patch_program_nca;
};

struct DumpExtractOutput {
    std::string main_nso;
    std::string sdk_nso;
    std::string romfs_dir;
    std::string base_program_nca_sha256;
    std::string update_program_nca_sha256;
};

struct NstoolDiagnosis {
    std::string code;
    std::string user_message;
    std::string scrubbed_reason;
    bool about_keys() const;
};

std::string snap_version_display_name(uint32_t version);

// Discovers existing emulator prod.keys on Linux (read-only; offered to player for opt-in only).
std::vector<std::string> discover_linux_emulator_keys();

// Scans a user folder cheaply (names, sizes, 4-byte NSO magic; no decryption or hashing).
bool scan_game_source_folder(const std::string &folder, GameSourceScan &out, std::string &err);

// Inspects a prod.keys file in place for key names and hex lengths only. Never retains key values.
KeysInspection inspect_prod_keys(const std::string &keys_path);

// Scrubs long hex runs (>=24 hex digits) and absolute paths from tool output so secrets/usernames never leak.
std::string scrub_tool_output(const std::string &raw, size_t max_len = 500);

// Classifies an NSTool failure into a user-friendly diagnosis.
NstoolDiagnosis diagnose_nstool_error(const std::string &output, const std::string &dump_name,
                                      const KeysInspection *keys, bool had_ticket);

// Parses `nstool -t cnmt` text output.
CnmtTitleInfo parse_cnmt_text(const std::string &text);

// Finds the Linux nstool binary (SNAP_NSTOOL -> <exe_dir>/nstool -> PATH).
std::string find_nstool_binary(const std::string &exe_dir = "");

// Runs `nstool -k <keys> <args...>` in its own process group with cooperative cancellation.
bool run_nstool_cancellable(const std::string &nstool_bin,
                            const std::string &keys_path,
                            const std::vector<std::string> &args,
                            int &exit_code_out,
                            std::string &combined_output_out,
                            std::string &err,
                            const std::atomic<bool> *cancel_flag = nullptr,
                            bool *cancelled_out = nullptr);

// Reads CNMT metadata from each .nsp/.xci in `scan.dumps` using `nstool_bin` and `keys`.
bool identify_dump_files(GameSourceScan &scan,
                         const std::string &nstool_bin,
                         const KeysInspection &keys,
                         const std::string &scratch_dir,
                         const std::function<void(const std::string &)> &log = nullptr,
                         const std::atomic<bool> *cancel_flag = nullptr,
                         bool *cancelled_out = nullptr);

// Selects Base (0100f4300bf2c000) + Update 2.0.1 (0100f4300bf2c800 v262144) or returns a clear error.
bool pick_v201_dump_plan(const GameSourceScan &scan, DumpExtractionPlan &plan_out,
                         std::string &err, std::string *err_code_out = nullptr);

// Extracts exefs/{main,sdk} and BKTR-patched romfs/ from `plan` into `dest_stage_dir`, using `scratch_dir`
// for temporary NCA copies (always deleted before returning).
bool extract_dump_plan(const DumpExtractionPlan &plan,
                       const std::string &nstool_bin,
                       const KeysInspection &keys,
                       const std::string &dest_stage_dir,
                       const std::string &scratch_dir,
                       DumpExtractOutput &out,
                       std::string &err,
                       const std::function<void(double frac, const std::string &detail)> &progress = nullptr,
                       const std::function<void(const std::string &)> &log = nullptr,
                       const std::atomic<bool> *cancel_flag = nullptr,
                       bool *cancelled_out = nullptr);

} // namespace snap_linux
