// SPDX-License-Identifier: MIT
// SDL3 + Dear ImGui graphical launcher for New Pokemon Snap Recomp (Linux).
// Supports player-facing first-run installation (extracted folder or NSP/XCI + 2.0.1 update + prod.keys),
// persistent resumable preparation cache, returning-player Ready screen, Cache Manager, and
// backward-compatible legacy 6-component Advanced Diagnostics.
#pragma once

#include <array>
#include <cstddef>
#include <string>
#include <vector>

#include "launcher_config_linux.h"
#include "prep_cache_linux.h"
#include "prep_controller_linux.h"

struct SDL_Renderer;
struct ImDrawData;
struct ImFont;

namespace snap_linux {

enum class ComponentHealth {
    Valid = 0,
    Missing,
    Invalid,
};

struct LauncherHealthSummary {
    ComponentHealth main_elf = ComponentHealth::Missing;
    ComponentHealth sdk_elf = ComponentHealth::Missing;
    ComponentHealth main_lib = ComponentHealth::Missing;
    ComponentHealth sdk_lib = ComponentHealth::Missing;
    ComponentHealth romfs = ComponentHealth::Missing;
    ComponentHealth data_dir = ComponentHealth::Missing;

    int configured_count = 0; // 0..6 (legacy) or 0..3 (cached)
    int total_count = 6;
    bool ready_to_launch = false;
    bool using_managed_cache = false;
    bool cache_verification_failed = false;
    std::string summary_error;
};

enum class LauncherScreen {
    Welcome = 0,
    SourceSelect,
    Validate,
    CachePlan,
    Preparing,
    Interrupted,
    Ready,
    CacheManager,
    AdvancedLegacy,
};

// Responsive layout geometry computed from current viewport dimensions.
struct LauncherLayout {
    bool two_column = true;
    float outer_pad_x = 24.0f;
    float outer_pad_y = 20.0f;
    float shell_x = 0.0f;
    float shell_y = 0.0f;
    float shell_w = 0.0f;
    float shell_h = 0.0f;
    float left_col_w = 0.0f;
    float right_col_w = 0.0f;
    float col_gap = 18.0f;
    float header_h = 84.0f;
    float footer_h = 66.0f;
};

enum class LauncherActionKind {
    None = 0,
    // Wizard navigation & setup actions:
    GoWelcome,
    GoSourceSelect,
    GoCachePlan,
    GoReady,
    GoCacheManager,
    GoAdvancedLegacy,
    BrowseSourceDir,
    BrowseKeysFile,
    UseDetectedEmulatorKey,
    RunValidation,
    CancelValidation,
    StartPreparation,
    ResumePreparation,
    CancelPreparation,
    // Cache management actions:
    VerifyCache,
    CancelCacheVerify,
    RebuildCache,
    ClearCacheConfirmed,
    // Legacy / shared actions:
    AutoDetect,
    BrowseMainElf,
    BrowseSdkElf,
    BrowseMainLib,
    BrowseSdkLib,
    BrowseRomfs,
    BrowseDataDir,
    SaveConfig,
    InstallDesktopMenu,
    Play,
};

struct LauncherFonts {
    ImFont *title = nullptr;
    ImFont *section = nullptr;
    ImFont *body = nullptr;
    ImFont *small = nullptr;
    // Larger Welcome Screen typography (34/23/21/19 px) while keeping other screens at base sizes.
    ImFont *welcome_title = nullptr;
    ImFont *welcome_section = nullptr;
    ImFont *welcome_body = nullptr;
    ImFont *welcome_small = nullptr;
};

struct LauncherUiModel {
    LauncherScreen screen = LauncherScreen::Welcome;
    LauncherConfig cfg;
    std::string cfg_path;
    std::string cache_root;
    std::string version_badge;
    std::string status_msg;
    bool status_is_error = false;
    bool picker_pending = false;
    bool validating = false;
    bool verifying_cache = false;
    bool launching = false;
    bool builtin_aot_linked =
#ifdef SNAP_LINUX_HAS_AOT
        true;
#else
        false;
#endif
    bool show_advanced = false;
    bool edit_paths_inline = false;
    bool show_prep_log = false;
    bool confirm_clear_cache = false;

    // Source selection & validation state:
    std::string draft_source_mode = "extracted"; // "extracted" | "dump"
    std::string draft_source_dir;
    std::string draft_keys_path;
    std::vector<std::string> detected_emulator_keys;
    std::string selected_emulator_key;
    SourceValidationReport validation;

    // Preparation progress & active cache state:
    PrepProgressSnapshot prep;
    CacheVerifyReport cache_status;

    std::array<char, 1024> main_elf_buf{};
    std::array<char, 1024> sdk_elf_buf{};
    std::array<char, 1024> main_lib_buf{};
    std::array<char, 1024> sdk_lib_buf{};
    std::array<char, 1024> romfs_buf{};
    std::array<char, 1024> data_dir_buf{};

    void sync_buffers_from_cfg();
};

// Evaluates per-component health and overall readiness for both managed-cache and legacy configs.
// When `builtin_aot_linked` is true, empty libsnap_main.a / libsnap_sdk.a paths do not block Play.
LauncherHealthSummary evaluate_launcher_health(const LauncherConfig &cfg,
                                               const CacheVerifyReport *cache_status = nullptr,
                                               bool builtin_aot_linked = false);

// Determines initial screen on launcher startup (Ready if cache or legacy config is valid, else Welcome).
LauncherScreen determine_initial_screen(const LauncherConfig &cfg,
                                        const CacheVerifyReport &cache_status,
                                        bool builtin_aot_linked = false);

// Computes truthful post-preparation cache status: sets `full_content_verified` ONLY when
// preparation actually hashed all RomFS contents (never when the verify stage was reused from cache).
CacheVerifyReport resolve_post_prep_cache_status(const std::string &cache_root,
                                                 const PrepProgressSnapshot &prep,
                                                 const VersionTable &table = default_v201_version_table());

// Applies a completed/cancelled background cache-verification report to `model` without
// falsely claiming full verification on cancel or masking failures.
void apply_cache_verify_result(LauncherUiModel &model, CacheVerifyReport crep);

// Refreshes `model.cache_status` during navigation (e.g., to Ready or CacheManager): preserves
// explicit verification failures and only carries `full_content_verified` when the exact same
// active cache manifest was already full-content verified in this session.
void refresh_cache_status_after_navigation(LauncherUiModel &model,
                                           const VersionTable &table = default_v201_version_table());

// Shortens a long filesystem path for card display while keeping the meaningful tail readable.
std::string shorten_path_for_display(const std::string &path, size_t max_chars = 46);

// Computes responsive centered shell and column dimensions for any desktop viewport.
LauncherLayout compute_launcher_layout(float win_w, float win_h);

// Applies the New Pokemon Snap inspired dark studio ImGui theme.
void apply_launcher_theme();

// Loads proportional sans-serif Linux system fonts (with graceful fallback to ImGui default).
LauncherFonts load_launcher_fonts(float dpi_scale);

// Renders one ImGui frame of the launcher UI into the active ImGui context and returns
// any user action triggered during the frame.
LauncherActionKind draw_launcher_frame(LauncherUiModel &model, const LauncherFonts &fonts, float win_w, float win_h);

// Renders Dear ImGui draw data through an SDL3 renderer (hardware or software).
void render_imgui_to_sdl(SDL_Renderer *renderer, ImDrawData *draw_data);

// Opens the graphical launcher window, manages game setup/cache/video, and launches the game.
int run_launcher_gui(const std::string &argv0, const std::string &initial_error = "");

} // namespace snap_linux
