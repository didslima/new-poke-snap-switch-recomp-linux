// SPDX-License-Identifier: MIT
#include "prep_controller_linux.h"

#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <filesystem>

#include "nso2elf_linux.h"
#include "util/sha256.h"

namespace fs = std::filesystem;

namespace snap_linux {
namespace {

constexpr size_t kMaxLogLines = 250;

// Creates a private mode-0700 scratch directory using mkdtemp, preferring cache_root over shared /tmp.
bool make_private_scratch_dir(const std::string &cache_root, const std::string &prefix,
                              fs::path &dir_out, std::string &err) {
    dir_out.clear();
    fs::path parent;
    std::string dummy_err;
    if (!cache_root.empty() && open_prep_cache_root(cache_root, dummy_err)) {
        parent = fs::path(cache_root);
    } else {
        std::error_code ec;
        parent = fs::temp_directory_path(ec);
        if (ec || parent.empty()) parent = fs::path("/tmp");
    }
    std::string tmpl = (parent / (prefix + ".XXXXXX")).string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    char *created = ::mkdtemp(buf.data());
    if (!created) {
        err = "cannot create private scratch directory in \"" + parent.string() + "\"";
        return false;
    }
    dir_out = fs::path(created);
    return true;
}

size_t count_regular_files(const fs::path &dir) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec) || ec) return 0;
    size_t count = 0;
    for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_symlink(ec) && it->is_regular_file(ec) && !ec) ++count;
    }
    return count;
}

std::string nstool_identity(const std::string &nstool_bin) {
    if (nstool_bin.empty()) return "none";
    std::string hex;
    uint64_t sz = 0;
    if (snap_util::sha256_file(nstool_bin, &hex, &sz)) return hex;
    return fs::path(nstool_bin).filename().string();
}

std::string compute_extract_key(const DumpExtractionPlan &plan, const std::string &nstool_id) {
    return compute_stage_key({
        "extract",
        std::to_string(kPrepPipelineVersion),
        "2.0.1-v262144",
        plan.base_program_nca.id,
        plan.base_program_nca.sha256,
        plan.patch_program_nca.id,
        plan.patch_program_nca.sha256,
        nstool_id,
    });
}

std::string compute_verify_key(const std::string &game_version,
                               const std::string &main_img_sha,
                               const std::string &sdk_img_sha,
                               const std::string &romfs_list_sha) {
    return compute_stage_key({
        "verify",
        std::to_string(kPrepPipelineVersion),
        game_version,
        main_img_sha,
        sdk_img_sha,
        romfs_list_sha,
    });
}

std::string compute_elf_key(const std::string &main_img_sha, const std::string &sdk_img_sha) {
    return compute_stage_key({
        "elf",
        std::to_string(kPrepPipelineVersion),
        kNso2ElfImplVersion,
        main_img_sha,
        sdk_img_sha,
    });
}

double compute_overall_progress(const std::vector<PrepStageRow> &stages) {
    if (stages.empty()) return 0.0;
    double total_w = 0.0;
    double done_w = 0.0;
    for (const auto &s : stages) {
        const double w = (s.id == "extract") ? 0.80 : (s.id == "verify" ? 0.10 : 0.10);
        total_w += w;
        if (s.status == PrepStageStatus::Done || s.status == PrepStageStatus::Cached || s.status == PrepStageStatus::Skipped) {
            done_w += w;
        } else if (s.status == PrepStageStatus::Running) {
            done_w += w * std::clamp(s.progress, 0.0, 1.0);
        }
    }
    return total_w > 0.0 ? std::clamp(done_w / total_w, 0.0, 1.0) : 0.0;
}

} // namespace

SourceValidationReport validate_game_source_sync(const std::string &source_dir,
                                                 const std::string &keys_override,
                                                 const std::string &cache_root,
                                                 const std::string &exe_dir,
                                                 const VersionTable &table,
                                                 const std::atomic<bool> *cancel_flag,
                                                 const std::string &preferred_mode) {
    SourceValidationReport rep;
    rep.source_dir = source_dir;
    rep.game_version = table.game_version;

    GameSourceScan scan;
    std::string scan_err;
    if (!scan_game_source_folder(source_dir, scan, scan_err)) {
        rep.problems.push_back(scan_err);
        rep.summary = scan_err;
        rep.error_code = "folder_unreadable";
        return rep;
    }

    // Honor explicit user mode preference when a folder contains both extracted files and dumps.
    if (preferred_mode == "dump" && !scan.dumps.empty()) {
        scan.kind = "dump";
    } else if (preferred_mode == "extracted" &&
               !scan.extracted_main_nso.empty() &&
               !scan.extracted_sdk_nso.empty() &&
               !scan.extracted_romfs.empty()) {
        scan.kind = "extracted";
    }

    rep.source_kind = scan.kind;
    rep.emulator_keys = scan.emulator_keys;
    rep.notes = scan.notes;

    const std::string effective_keys = !keys_override.empty() ? keys_override : scan.keys_path;
    rep.keys_path = effective_keys;

    if (scan.kind == "extracted") {
        const GameVersionCheckResult vr = check_game_version_all(
            scan.extracted_main_nso, scan.extracted_sdk_nso, scan.extracted_romfs, table);
        rep.main_nso = scan.extracted_main_nso;
        rep.sdk_nso = scan.extracted_sdk_nso;
        rep.romfs_dir = vr.resolved_romfs.empty() ? scan.extracted_romfs : vr.resolved_romfs;
        rep.main_image_sha256 = vr.main_image_sha256;
        rep.sdk_image_sha256 = vr.sdk_image_sha256;
        rep.romfs_listing_sha256 = vr.romfs_listing_sha256;
        for (const auto &n : vr.notes) rep.notes.push_back(n);
        if (!vr.ok) {
            rep.problems = vr.problems;
            rep.summary = vr.problems.front();
            rep.error_code = "version_mismatch";
            return rep;
        }
        rep.planned_elf_key = compute_elf_key(rep.main_image_sha256, rep.sdk_image_sha256);
        rep.elf_already_cached = !cache_root.empty() && has_complete_stage(cache_root, "elf", rep.planned_elf_key);
        rep.disk = estimate_prep_disk_space(cache_root, "extracted", true, rep.elf_already_cached);
        rep.ok = true;
        rep.summary = "Verified extracted New Pokemon Snap " + table.game_version + " files.";
        return rep;
    }

    if (scan.kind == "dump") {
        if (effective_keys.empty()) {
            rep.needs_keys = true;
            rep.error_code = "keys_missing";
            rep.problems.push_back("Game dump files were found, but no prod.keys file was selected. Choose your own prod.keys file.");
            rep.summary = rep.problems.front();
            return rep;
        }
        rep.keys_info = inspect_prod_keys(effective_keys);
        if (!rep.keys_info.ok()) {
            rep.needs_keys = true;
            rep.error_code = rep.keys_info.code;
            rep.problems.push_back(rep.keys_info.problem);
            rep.summary = rep.keys_info.problem;
            return rep;
        }
        rep.nstool_bin = find_nstool_binary(exe_dir);
        if (rep.nstool_bin.empty()) {
            rep.nstool_missing = true;
            rep.error_code = "nstool_missing";
            rep.problems.push_back("NSP/XCI extraction requires the Linux nstool helper, which was not found alongside this launcher or in PATH. You can still use an already-extracted game folder.");
            rep.summary = rep.problems.front();
            return rep;
        }

        fs::path scratch;
        std::string scratch_err;
        if (!make_private_scratch_dir(cache_root, "_scratch.ident", scratch, scratch_err)) {
            rep.error_code = "scratch_unavailable";
            rep.problems.push_back(scratch_err);
            rep.summary = scratch_err;
            return rep;
        }
        struct ScratchGuard {
            fs::path p;
            ~ScratchGuard() {
                std::error_code e;
                if (!p.empty()) fs::remove_all(p, e);
            }
        } scratch_guard{scratch};

        bool cancelled = false;
        identify_dump_files(scan, rep.nstool_bin, rep.keys_info, scratch.string(), nullptr, cancel_flag, &cancelled);
        if (cancelled) {
            rep.error_code = "cancelled";
            rep.problems.push_back("Validation cancelled.");
            rep.summary = "Validation cancelled.";
            return rep;
        }

        std::string pick_err, pick_code;
        if (!pick_v201_dump_plan(scan, rep.dump_plan, pick_err, &pick_code)) {
            rep.error_code = pick_code;
            rep.needs_keys = (pick_code == "keys_unreadable" || pick_code == "keys_not_keys" ||
                              pick_code == "keys_bad_line" || pick_code == "keys_generation");
            rep.problems.push_back(pick_err);
            rep.summary = pick_err;
            return rep;
        }

        rep.has_dump_plan = true;
        rep.base_dump_name = rep.dump_plan.base_dump.name;
        rep.patch_dump_name = rep.dump_plan.patch_dump.name;
        rep.planned_extract_key = compute_extract_key(rep.dump_plan, nstool_identity(rep.nstool_bin));
        rep.extract_already_cached = !cache_root.empty() && has_complete_stage(cache_root, "extract", rep.planned_extract_key);
        if (rep.extract_already_cached) {
            StageReceipt ext_rec;
            if (has_complete_stage(cache_root, "extract", rep.planned_extract_key, &ext_rec)) {
                auto mi = ext_rec.meta.find("main_image_sha256");
                auto si = ext_rec.meta.find("sdk_image_sha256");
                if (mi != ext_rec.meta.end() && si != ext_rec.meta.end() && !mi->second.empty() && !si->second.empty()) {
                    rep.planned_elf_key = compute_elf_key(mi->second, si->second);
                    rep.elf_already_cached = has_complete_stage(cache_root, "elf", rep.planned_elf_key);
                }
            }
        }
        rep.disk = estimate_prep_disk_space(cache_root, "dump", rep.extract_already_cached, rep.elf_already_cached);
        rep.ok = true;
        rep.summary = "Verified base dump (" + rep.base_dump_name + ") + 2.0.1 update (" + rep.patch_dump_name + ").";
        return rep;
    }

    if (!scan.notes.empty()) {
        rep.problems.push_back(scan.notes.front());
    } else {
        rep.problems.push_back("No supported game files were found in this folder.");
    }
    rep.summary = rep.problems.front();
    rep.error_code = !scan.unsupported_compressed.empty() ? "compressed_unsupported" : "not_found";
    return rep;
}

bool run_game_preparation_sync(const PrepRunRequest &req,
                               PrepProgressSnapshot &final_out,
                               const std::function<void(const PrepProgressSnapshot &)> &on_update,
                               const std::atomic<bool> *cancel_flag) {
    PrepProgressSnapshot snap;
    snap.state = PrepJobState::Running;
    snap.headline = "Preparing game cache";

    const bool is_dump = (req.validated.source_kind == "dump");
    if (is_dump) {
        snap.stages.push_back({"extract", "Extract game files (NSP/XCI + 2.0.1 update)", "Waiting...", PrepStageStatus::Pending, 0.0});
    }
    snap.stages.push_back({"verify", "Verify New Pokemon Snap 2.0.1 integrity", "Waiting...", PrepStageStatus::Pending, 0.0});
    snap.stages.push_back({"elf", "Prepare native ELF binaries (main.elf & sdk.elf)", "Waiting...", PrepStageStatus::Pending, 0.0});

    auto emit = [&]() {
        snap.overall_progress = compute_overall_progress(snap.stages);
        if (on_update) on_update(snap);
    };
    auto append_log = [&](const std::string &line) {
        if (snap.log_lines.size() >= kMaxLogLines) snap.log_lines.erase(snap.log_lines.begin());
        snap.log_lines.push_back(line);
        emit();
    };
    auto find_stage = [&](const std::string &id) -> PrepStageRow * {
        for (auto &s : snap.stages) {
            if (s.id == id) return &s;
        }
        return nullptr;
    };
    auto check_cancel = [&]() -> bool {
        return cancel_flag && cancel_flag->load(std::memory_order_acquire);
    };
    auto finish_error = [&](const std::string &stage_id, const std::string &msg, bool was_cancelled) {
        if (auto *sr = find_stage(stage_id)) {
            sr->status = was_cancelled ? PrepStageStatus::Cancelled : PrepStageStatus::Failed;
            sr->detail = was_cancelled ? "Cancelled (completed stages preserved)" : msg;
        }
        snap.state = was_cancelled ? PrepJobState::Cancelled : PrepJobState::Failed;
        snap.headline = was_cancelled ? "Preparation cancelled" : "Preparation failed";
        snap.detail = msg;
        snap.error_message = msg;
        append_log((was_cancelled ? "[CANCELLED] " : "[ERROR] ") + msg);
        final_out = snap;
        return false;
    };

    snap.detail = "Waiting for preparation cache lock...";
    emit();

    std::string err;
    PrepCacheLock lock;
    const CacheLockResult lock_res = lock.acquire_cancellable(req.cache_root, err, cancel_flag);
    if (lock_res == CacheLockResult::Cancelled) {
        return finish_error(snap.stages.front().id, err, true);
    }
    if (lock_res != CacheLockResult::Acquired) {
        return finish_error(snap.stages.front().id, err, false);
    }
    sweep_stale_prep_staging(req.cache_root);

    std::string main_nso = req.validated.main_nso;
    std::string sdk_nso = req.validated.sdk_nso;
    std::string romfs_dir = req.validated.romfs_dir;
    std::string extract_key;

    // -------------------------------------------------------------------------
    // Stage 1: Extract (dump mode only)
    // -------------------------------------------------------------------------
    if (is_dump) {
        auto *sr = find_stage("extract");
        const std::string nstool_bin = !req.validated.nstool_bin.empty()
                                           ? req.validated.nstool_bin
                                           : find_nstool_binary(req.exe_dir);
        if (nstool_bin.empty()) {
            return finish_error("extract", "Linux nstool binary was not found.", false);
        }
        extract_key = !req.validated.planned_extract_key.empty()
                          ? req.validated.planned_extract_key
                          : compute_extract_key(req.validated.dump_plan, nstool_identity(nstool_bin));

        StageReceipt existing_ext;
        if (!req.force_rebuild && has_complete_stage(req.cache_root, "extract", extract_key, &existing_ext)) {
            const fs::path ext_dir(prep_stage_dir(req.cache_root, "extract", extract_key));
            main_nso = (ext_dir / "exefs" / "main").string();
            sdk_nso = (ext_dir / "exefs" / "sdk").string();
            romfs_dir = (ext_dir / "romfs").string();
            sr->status = PrepStageStatus::Cached;
            sr->progress = 1.0;
            sr->detail = "Reused from cache";
            append_log("Stage extract: cache hit (" + extract_key.substr(0, 12) + ")");
        } else {
            if (check_cancel()) return finish_error("extract", "Cancelled before extraction.", true);
            sr->status = PrepStageStatus::Running;
            sr->detail = "Starting extraction...";
            snap.detail = sr->detail;
            append_log("Stage extract: extracting base + 2.0.1 update into staging folder...");

            std::string staging_dir;
            if (!create_stage_staging_dir(req.cache_root, "extract", extract_key, staging_dir, err)) {
                return finish_error("extract", err, false);
            }
            const fs::path scratch = fs::path(req.cache_root) / ("_scratch." + std::to_string(static_cast<long>(::getpid())));
            DumpExtractOutput ext_out;
            bool cancelled = false;
            const bool ok = extract_dump_plan(
                req.validated.dump_plan, nstool_bin, req.validated.keys_info, staging_dir, scratch.string(),
                ext_out, err,
                [&](double frac, const std::string &detail) {
                    sr->progress = frac;
                    sr->detail = detail;
                    snap.detail = detail;
                    emit();
                },
                [&](const std::string &line) { append_log("  " + line); },
                cancel_flag, &cancelled);
            if (!ok) {
                remove_staging_dir(req.cache_root, staging_dir);
                return finish_error("extract", err, cancelled);
            }

            // Hash extracted NSOs and verify RomFS presence for receipt metadata.
            std::string m_hex, s_hex, m_img, s_img;
            uint64_t m_sz = 0, s_sz = 0;
            if (!snap_util::sha256_file(ext_out.main_nso, &m_hex, &m_sz) || m_sz == 0 || m_hex.size() != 64 ||
                !snap_util::sha256_file(ext_out.sdk_nso, &s_hex, &s_sz) || s_sz == 0 || s_hex.size() != 64) {
                remove_staging_dir(req.cache_root, staging_dir);
                return finish_error("extract", "Failed hashing extracted main/sdk NSO binaries.", false);
            }
            NsoHeader mhdr, shdr;
            NsoErrorInfo nerr;
            if (!read_nso_header(ext_out.main_nso, mhdr, nerr) ||
                !compute_nso_image_digest(ext_out.main_nso, mhdr, m_img, nerr) ||
                !read_nso_header(ext_out.sdk_nso, shdr, nerr) ||
                !compute_nso_image_digest(ext_out.sdk_nso, shdr, s_img, nerr)) {
                remove_staging_dir(req.cache_root, staging_dir);
                return finish_error("extract", "Failed reading extracted NSO image digests: " + nerr.message, false);
            }
            const size_t romfs_files = count_regular_files(fs::path(ext_out.romfs_dir));
            if (romfs_files == 0) {
                remove_staging_dir(req.cache_root, staging_dir);
                return finish_error("extract", "Extraction completed with an empty or missing RomFS directory.", false);
            }

            StageReceipt rec;
            rec.stage = "extract";
            rec.key = extract_key;
            rec.files.push_back({"exefs/main", m_sz, m_hex});
            rec.files.push_back({"exefs/sdk", s_sz, s_hex});
            rec.meta["romfs_dir"] = "romfs";
            rec.meta["romfs_file_count"] = std::to_string(romfs_files);
            rec.meta["main_image_sha256"] = m_img;
            rec.meta["sdk_image_sha256"] = s_img;
            rec.meta["base_program_nca_sha256"] = ext_out.base_program_nca_sha256;
            rec.meta["update_program_nca_sha256"] = ext_out.update_program_nca_sha256;

            std::string final_ext_dir;
            if (!commit_stage_dir(req.cache_root, staging_dir, rec, final_ext_dir, err)) {
                remove_staging_dir(req.cache_root, staging_dir);
                return finish_error("extract", err, false);
            }
            main_nso = (fs::path(final_ext_dir) / "exefs" / "main").string();
            sdk_nso = (fs::path(final_ext_dir) / "exefs" / "sdk").string();
            romfs_dir = (fs::path(final_ext_dir) / "romfs").string();
            sr->status = PrepStageStatus::Done;
            sr->progress = 1.0;
            sr->detail = "Extracted & cached";
            append_log("Stage extract: committed (" + extract_key.substr(0, 12) + ")");
        }
    }

    // -------------------------------------------------------------------------
    // Stage 2: Verify 2.0.1 integrity + RomFS content manifest
    // -------------------------------------------------------------------------
    std::string main_img_sha;
    std::string sdk_img_sha;
    std::string romfs_list_sha;
    std::string romfs_content_sha;
    uint64_t romfs_file_count = 0;
    uint64_t romfs_total_bytes = 0;
    std::string verify_key;
    {
        auto *sr = find_stage("verify");
        if (check_cancel()) return finish_error("verify", "Cancelled before verification.", true);
        sr->status = PrepStageStatus::Running;
        sr->progress = 0.1;
        sr->detail = "Verifying main, sdk, and RomFS...";
        snap.detail = sr->detail;
        append_log("Stage verify: checking 2.0.1 hashes and RomFS listing...");

        const GameVersionCheckResult vr = check_game_version_all(main_nso, sdk_nso, romfs_dir, req.version_table);
        if (!vr.ok) {
            return finish_error("verify", vr.problems.front(), false);
        }
        romfs_dir = vr.resolved_romfs;
        main_img_sha = vr.main_image_sha256;
        sdk_img_sha = vr.sdk_image_sha256;
        romfs_list_sha = vr.romfs_listing_sha256;
        romfs_file_count = vr.romfs_file_count;
        romfs_total_bytes = vr.romfs_total_bytes;
        verify_key = compute_verify_key(req.version_table.game_version, main_img_sha, sdk_img_sha, romfs_list_sha);

        StageReceipt existing_verify;
        bool verify_hit = false;
        if (!req.force_rebuild && has_complete_stage(req.cache_root, "verify", verify_key, &existing_verify)) {
            auto it_csha = existing_verify.meta.find("romfs_content_sha256");
            auto it_cnt = existing_verify.meta.find("romfs_file_count");
            if (it_csha != existing_verify.meta.end() && it_csha->second.size() == 64 &&
                it_cnt != existing_verify.meta.end() && it_cnt->second == std::to_string(romfs_file_count)) {
                romfs_content_sha = it_csha->second;
                verify_hit = true;
            }
        }

        if (verify_hit) {
            snap.full_content_hashed = false;
            sr->status = PrepStageStatus::Cached;
            sr->progress = 1.0;
            sr->detail = "Manifest reused from cache (metadata check only)";
            append_log("Stage verify: matched cached receipt (" + verify_key.substr(0, 12) + "; RomFS not re-hashed)");
        } else {
            sr->progress = 0.2;
            sr->detail = "Indexing RomFS content SHA-256 hashes...";
            snap.detail = sr->detail;
            append_log("Stage verify: computing RomFS content SHA-256 manifest (" +
                       std::to_string(romfs_file_count) + " files)...");

            const RomfsContentManifestResult cres = compute_romfs_content_manifest(
                romfs_dir,
                [&](uint64_t done_bytes, uint64_t total_bytes, uint64_t done_files, uint64_t total_files) {
                    const double bf = total_bytes ? static_cast<double>(done_bytes) / static_cast<double>(total_bytes) : 1.0;
                    sr->progress = 0.2 + 0.75 * std::clamp(bf, 0.0, 1.0);
                    sr->detail = "Indexing RomFS (" + std::to_string(done_files) + " / " + std::to_string(total_files) + " files)";
                    snap.detail = sr->detail;
                    emit();
                },
                cancel_flag);
            if (cres.cancelled) {
                return finish_error("verify", "Cancelled during RomFS integrity indexing.", true);
            }
            if (!cres.ok) {
                return finish_error("verify", cres.problems.empty() ? "RomFS content indexing failed." : cres.problems.front(), false);
            }
            if (cres.file_count != romfs_file_count || cres.listing_sha256 != romfs_list_sha) {
                return finish_error("verify", "RomFS contents changed during verification; please retry.", false);
            }
            romfs_content_sha = cres.content_sha256;
            romfs_total_bytes = cres.total_bytes;

            std::string staging_dir;
            if (!create_stage_staging_dir(req.cache_root, "verify", verify_key, staging_dir, err)) {
                return finish_error("verify", err, false);
            }
            const std::string manifest_tsv = serialize_romfs_content_manifest(cres.entries);
            const fs::path manifest_dst = fs::path(staging_dir) / kRomfsManifestFilename;
            if (!write_stage_file_atomic(manifest_dst.string(), manifest_tsv, err)) {
                remove_staging_dir(req.cache_root, staging_dir);
                return finish_error("verify", err, false);
            }
            std::string written_sha;
            uint64_t written_sz = 0;
            if (!snap_util::sha256_file(manifest_dst.string(), &written_sha, &written_sz) ||
                written_sz != manifest_tsv.size() || written_sha != romfs_content_sha) {
                remove_staging_dir(req.cache_root, staging_dir);
                return finish_error("verify", "Failed verifying written RomFS content manifest.", false);
            }

            StageReceipt rec;
            rec.stage = "verify";
            rec.key = verify_key;
            rec.files.push_back({kRomfsManifestFilename, written_sz, written_sha});
            rec.meta["game_version"] = req.version_table.game_version;
            rec.meta["main_image_sha256"] = main_img_sha;
            rec.meta["sdk_image_sha256"] = sdk_img_sha;
            rec.meta["romfs_listing_sha256"] = romfs_list_sha;
            rec.meta["romfs_content_sha256"] = romfs_content_sha;
            rec.meta["romfs_file_count"] = std::to_string(romfs_file_count);
            rec.meta["romfs_total_bytes"] = std::to_string(romfs_total_bytes);
            std::string final_vdir;
            if (!commit_stage_dir(req.cache_root, staging_dir, rec, final_vdir, err)) {
                remove_staging_dir(req.cache_root, staging_dir);
                return finish_error("verify", err, false);
            }
            snap.full_content_hashed = true;
            sr->status = PrepStageStatus::Done;
            sr->progress = 1.0;
            sr->detail = "Verified " + req.version_table.game_version + " (" + std::to_string(romfs_file_count) + " files hashed)";
            append_log("Stage verify: passed & freshly hashed (" + req.version_table.game_version + ")");
        }
    }

    // -------------------------------------------------------------------------
    // Stage 3: Deterministic NSO -> ELF conversion (main.elf & sdk.elf)
    // -------------------------------------------------------------------------
    const std::string elf_key = compute_elf_key(main_img_sha, sdk_img_sha);
    std::string final_main_elf, final_sdk_elf;
    std::string main_elf_sha, sdk_elf_sha;
    uint64_t main_elf_sz = 0, sdk_elf_sz = 0;
    {
        auto *sr = find_stage("elf");
        if (check_cancel()) return finish_error("elf", "Cancelled before ELF conversion.", true);

        StageReceipt existing_elf;
        bool elf_hit = false;
        if (!req.force_rebuild && has_complete_stage(req.cache_root, "elf", elf_key, &existing_elf)) {
            for (const auto &f : existing_elf.files) {
                if (f.rel_path == "main.elf") { main_elf_sz = f.size; main_elf_sha = f.sha256; }
                if (f.rel_path == "sdk.elf") { sdk_elf_sz = f.size; sdk_elf_sha = f.sha256; }
            }
            if (main_elf_sz > 0 && main_elf_sha.size() == 64 && sdk_elf_sz > 0 && sdk_elf_sha.size() == 64) {
                elf_hit = true;
            } else {
                main_elf_sz = sdk_elf_sz = 0;
                main_elf_sha.clear();
                sdk_elf_sha.clear();
            }
        }
        if (elf_hit) {
            const fs::path edir(prep_stage_dir(req.cache_root, "elf", elf_key));
            final_main_elf = (edir / "main.elf").string();
            final_sdk_elf = (edir / "sdk.elf").string();
            sr->status = PrepStageStatus::Cached;
            sr->progress = 1.0;
            sr->detail = "Reused from cache";
            append_log("Stage elf: cache hit (" + elf_key.substr(0, 12) + ")");
        } else {
            sr->status = PrepStageStatus::Running;
            sr->progress = 0.1;
            sr->detail = "Converting main NSO -> main.elf...";
            snap.detail = sr->detail;
            append_log("Stage elf: converting main and sdk NSO modules to ELF64 AArch64...");

            std::string staging_dir;
            if (!create_stage_staging_dir(req.cache_root, "elf", elf_key, staging_dir, err)) {
                return finish_error("elf", err, false);
            }
            const fs::path st_main = fs::path(staging_dir) / "main.elf";
            const fs::path st_sdk = fs::path(staging_dir) / "sdk.elf";

            if (!convert_nso_file_to_elf(main_nso, st_main.string(), err)) {
                remove_staging_dir(req.cache_root, staging_dir);
                return finish_error("elf", "Failed converting main NSO: " + err, false);
            }
            if (check_cancel()) {
                remove_staging_dir(req.cache_root, staging_dir);
                return finish_error("elf", "Cancelled during ELF conversion.", true);
            }
            sr->progress = 0.55;
            sr->detail = "Converting sdk NSO -> sdk.elf...";
            snap.detail = sr->detail;
            emit();

            if (!convert_nso_file_to_elf(sdk_nso, st_sdk.string(), err)) {
                remove_staging_dir(req.cache_root, staging_dir);
                return finish_error("elf", "Failed converting sdk NSO: " + err, false);
            }

            if (!snap_util::sha256_file(st_main.string(), &main_elf_sha, &main_elf_sz) ||
                !snap_util::sha256_file(st_sdk.string(), &sdk_elf_sha, &sdk_elf_sz)) {
                remove_staging_dir(req.cache_root, staging_dir);
                return finish_error("elf", "Failed hashing converted ELF binaries.", false);
            }

            StageReceipt rec;
            rec.stage = "elf";
            rec.key = elf_key;
            rec.files.push_back({"main.elf", main_elf_sz, main_elf_sha});
            rec.files.push_back({"sdk.elf", sdk_elf_sz, sdk_elf_sha});
            rec.meta["nso2elf_impl"] = kNso2ElfImplVersion;

            std::string final_edir;
            if (!commit_stage_dir(req.cache_root, staging_dir, rec, final_edir, err)) {
                remove_staging_dir(req.cache_root, staging_dir);
                return finish_error("elf", err, false);
            }
            final_main_elf = (fs::path(final_edir) / "main.elf").string();
            final_sdk_elf = (fs::path(final_edir) / "sdk.elf").string();
            sr->status = PrepStageStatus::Done;
            sr->progress = 1.0;
            sr->detail = "Converted & cached (" + format_bytes_human(main_elf_sz + sdk_elf_sz) + ")";
            append_log("Stage elf: committed (" + elf_key.substr(0, 12) + ")");
        }
    }

    // -------------------------------------------------------------------------
    // Atomic active.json promotion
    // -------------------------------------------------------------------------
    ActiveCacheManifest active;
    active.pipeline_version = kPrepPipelineVersion;
    active.game_version = req.version_table.game_version;
    active.source_kind = req.validated.source_kind;
    active.source_dir = req.validated.source_dir;
    active.extract_key = extract_key;
    active.verify_key = verify_key;
    active.elf_key = elf_key;
    active.main_elf = final_main_elf;
    active.sdk_elf = final_sdk_elf;
    active.romfs = romfs_dir;
    active.main_elf_sha256 = main_elf_sha;
    active.sdk_elf_sha256 = sdk_elf_sha;
    active.main_elf_size = main_elf_sz;
    active.sdk_elf_size = sdk_elf_sz;
    active.romfs_file_count = romfs_file_count;
    active.romfs_total_bytes = romfs_total_bytes;
    active.romfs_listing_sha256 = romfs_list_sha;
    active.romfs_content_sha256 = romfs_content_sha;
    active.cached_bytes = measure_prep_cache_bytes(req.cache_root);
    active.verified_at = static_cast<int64_t>(std::time(nullptr));

    if (!write_active_cache_manifest(req.cache_root, active, err)) {
        return finish_error("elf", err, false);
    }

    snap.state = PrepJobState::Succeeded;
    snap.overall_progress = 1.0;
    snap.headline = "Game cache ready";
    snap.detail = "New Pokemon Snap " + active.game_version + " is prepared and ready to play.";
    snap.result_manifest = active;
    append_log("Active cache manifest promoted (" + format_bytes_human(active.cached_bytes) + " total).");
    final_out = snap;
    return true;
}

AsyncPrepWorker::~AsyncPrepWorker() {
    request_cancel();
    wait();
}

bool AsyncPrepWorker::is_running() const {
    return running_.load(std::memory_order_acquire);
}

void AsyncPrepWorker::start_preparation(const PrepRunRequest &req) {
    wait();
    cancel_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(mu_);
        snap_ = PrepProgressSnapshot{};
        snap_.state = PrepJobState::Running;
        snap_.headline = "Starting preparation...";
    }
    worker_ = std::thread([this, req]() {
        PrepProgressSnapshot final_snap;
        try {
            run_game_preparation_sync(
                req, final_snap,
                [this](const PrepProgressSnapshot &s) {
                    std::lock_guard<std::mutex> lk(mu_);
                    snap_ = s;
                },
                &cancel_);
        } catch (const std::exception &e) {
            final_snap = snapshot();
            final_snap.state = PrepJobState::Failed;
            final_snap.headline = "Preparation failed";
            final_snap.detail = std::string("Unexpected error: ") + e.what();
            final_snap.error_message = final_snap.detail;
            final_snap.log_lines.push_back("[ERROR] " + final_snap.detail);
        } catch (...) {
            final_snap = snapshot();
            final_snap.state = PrepJobState::Failed;
            final_snap.headline = "Preparation failed";
            final_snap.detail = "Unexpected unknown error during preparation.";
            final_snap.error_message = final_snap.detail;
            final_snap.log_lines.push_back("[ERROR] " + final_snap.detail);
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            snap_ = std::move(final_snap);
        }
        running_.store(false, std::memory_order_release);
    });
}

void AsyncPrepWorker::request_cancel() {
    cancel_.store(true, std::memory_order_release);
}

void AsyncPrepWorker::wait() {
    if (worker_.joinable()) {
        worker_.join();
    }
}

void AsyncPrepWorker::reset() {
    request_cancel();
    wait();
    std::lock_guard<std::mutex> lk(mu_);
    snap_ = PrepProgressSnapshot{};
}

PrepProgressSnapshot AsyncPrepWorker::snapshot() const {
    std::lock_guard<std::mutex> lk(mu_);
    return snap_;
}

AsyncValidationWorker::~AsyncValidationWorker() {
    request_cancel();
    wait();
}

bool AsyncValidationWorker::is_running() const {
    return running_.load(std::memory_order_acquire);
}

void AsyncValidationWorker::start(const std::string &source_dir,
                                  const std::string &keys_override,
                                  const std::string &cache_root,
                                  const std::string &exe_dir,
                                  const std::string &preferred_mode,
                                  const VersionTable &table) {
    request_cancel();
    wait();
    cancel_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(mu_);
        has_result_ = false;
        result_ = SourceValidationReport{};
    }
    running_.store(true, std::memory_order_release);
    worker_ = std::thread([this, source_dir, keys_override, cache_root, exe_dir, preferred_mode, table]() {
        SourceValidationReport rep;
        try {
            rep = validate_game_source_sync(source_dir, keys_override, cache_root, exe_dir, table, &cancel_, preferred_mode);
        } catch (const std::exception &e) {
            rep.source_dir = source_dir;
            rep.error_code = "exception";
            rep.summary = std::string("Validation failed unexpectedly: ") + e.what();
            rep.problems.push_back(rep.summary);
        } catch (...) {
            rep.source_dir = source_dir;
            rep.error_code = "exception";
            rep.summary = "Validation failed due to an unknown error.";
            rep.problems.push_back(rep.summary);
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            result_ = std::move(rep);
            has_result_ = true;
        }
        running_.store(false, std::memory_order_release);
    });
}

void AsyncValidationWorker::request_cancel() {
    cancel_.store(true, std::memory_order_release);
}

void AsyncValidationWorker::wait() {
    if (worker_.joinable()) {
        worker_.join();
    }
}

bool AsyncValidationWorker::take_completed(SourceValidationReport &out) {
    if (running_.load(std::memory_order_acquire)) return false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!has_result_) return false;
        out = std::move(result_);
        has_result_ = false;
    }
    wait();
    return true;
}

AsyncCacheVerifyWorker::~AsyncCacheVerifyWorker() {
    request_cancel();
    wait();
}

bool AsyncCacheVerifyWorker::is_running() const {
    return running_.load(std::memory_order_acquire);
}

void AsyncCacheVerifyWorker::start(const std::string &cache_root, bool full_hash, const VersionTable &table) {
    request_cancel();
    wait();
    cancel_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(mu_);
        has_result_ = false;
        result_ = CacheVerifyReport{};
    }
    running_.store(true, std::memory_order_release);
    worker_ = std::thread([this, cache_root, full_hash, table]() {
        CacheVerifyReport rep;
        try {
            rep = full_hash ? verify_active_cache(cache_root, table, &cancel_)
                            : fast_check_active_cache(cache_root, table);
        } catch (const std::exception &e) {
            rep.ok = false;
            rep.summary = std::string("Cache verification error: ") + e.what();
            rep.problems.push_back(rep.summary);
        } catch (...) {
            rep.ok = false;
            rep.summary = "Cache verification failed due to an unknown error.";
            rep.problems.push_back(rep.summary);
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            result_ = std::move(rep);
            has_result_ = true;
        }
        running_.store(false, std::memory_order_release);
    });
}

void AsyncCacheVerifyWorker::request_cancel() {
    cancel_.store(true, std::memory_order_release);
}

void AsyncCacheVerifyWorker::wait() {
    if (worker_.joinable()) {
        worker_.join();
    }
}

bool AsyncCacheVerifyWorker::take_completed(CacheVerifyReport &out) {
    if (running_.load(std::memory_order_acquire)) return false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!has_result_) return false;
        out = std::move(result_);
        has_result_ = false;
    }
    wait();
    return true;
}

} // namespace snap_linux
