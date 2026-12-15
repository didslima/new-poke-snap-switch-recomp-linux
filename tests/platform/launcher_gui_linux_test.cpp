// SPDX-License-Identifier: MIT
// Automated unit + headless SDL3/ImGui rendering and interaction tests for the Linux GUI launcher.
#include "linux/launcher_config_linux.h"
#include "linux/launcher_gui_linux.h"
#include "linux/nso2elf_linux.h"
#include "util/sha256.h"

#include <SDL3/SDL.h>
#include "imgui.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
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

void write_dummy_file(const fs::path &p) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p);
    out << "dummy\n";
}

struct HeadlessImGui {
    SDL_Surface *surface = nullptr;
    SDL_Renderer *renderer = nullptr;
    SDL_Texture *font_tex = nullptr;
    snap_linux::LauncherFonts fonts{};
    int w = 0;
    int h = 0;

    bool init(int width, int height) {
        w = width;
        h = height;
        surface = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
        if (!surface) return false;
        renderer = SDL_CreateSoftwareRenderer(surface);
        if (!renderer) return false;

        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO &io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        snap_linux::apply_launcher_theme();
        fonts = snap_linux::load_launcher_fonts(1.0f);

        unsigned char *pixels = nullptr;
        int tex_w = 0, tex_h = 0;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &tex_w, &tex_h);
        font_tex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, tex_w, tex_h);
        if (!font_tex) return false;
        SDL_UpdateTexture(font_tex, nullptr, pixels, tex_w * 4);
        SDL_SetTextureBlendMode(font_tex, SDL_BLENDMODE_BLEND);
        io.Fonts->SetTexID(static_cast<ImTextureID>(reinterpret_cast<intptr_t>(font_tex)));
        return true;
    }

    snap_linux::LauncherActionKind render_frame(snap_linux::LauncherUiModel &model, bool present = true) {
        ImGuiIO &io = ImGui::GetIO();
        io.DisplaySize = ImVec2(static_cast<float>(w), static_cast<float>(h));
        io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
        io.DeltaTime = 1.0f / 60.0f;

        ImGui::NewFrame();
        const auto act = snap_linux::draw_launcher_frame(model, fonts, static_cast<float>(w), static_cast<float>(h));
        ImGui::Render();

        if (present) {
            SDL_SetRenderDrawColor(renderer, 12, 19, 25, 255);
            SDL_RenderClear(renderer);
            snap_linux::render_imgui_to_sdl(renderer, ImGui::GetDrawData());
            SDL_RenderPresent(renderer);
        }
        return act;
    }

    snap_linux::LauncherActionKind click_at(snap_linux::LauncherUiModel &model, float x, float y) {
        ImGuiIO &io = ImGui::GetIO();
        io.AddMousePosEvent(x, y);
        render_frame(model, false);
        io.AddMouseButtonEvent(0, true);
        const auto act1 = render_frame(model, false);
        io.AddMouseButtonEvent(0, false);
        const auto act2 = render_frame(model, false);
        return act2 != snap_linux::LauncherActionKind::None ? act2 : act1;
    }

    bool save_bmp(const fs::path &path) {
        return SDL_SaveBMP(surface, path.string().c_str());
    }

    ~HeadlessImGui() {
        if (font_tex) SDL_DestroyTexture(font_tex);
        if (ImGui::GetCurrentContext()) ImGui::DestroyContext();
        if (renderer) SDL_DestroyRenderer(renderer);
        if (surface) SDL_DestroySurface(surface);
    }
};

void test_health_and_validation(const fs::path &base) {
    using snap_linux::ComponentHealth;

    // 1. Empty config -> all Missing, 0/6, Play disabled
    {
        snap_linux::LauncherConfig cfg;
        const auto h = snap_linux::evaluate_launcher_health(cfg);
        CHECK(h.main_elf == ComponentHealth::Missing);
        CHECK(h.sdk_elf == ComponentHealth::Missing);
        CHECK(h.main_lib == ComponentHealth::Missing);
        CHECK(h.sdk_lib == ComponentHealth::Missing);
        CHECK(h.romfs == ComponentHealth::Missing);
        CHECK(h.data_dir == ComponentHealth::Missing);
        CHECK(h.configured_count == 0);
        CHECK(h.total_count == 6);
        CHECK(!h.ready_to_launch);
        CHECK(!h.summary_error.empty());
    }

    // 2. Wrong types / non-existent paths -> Invalid (not Missing), Play disabled
    const fs::path dummy_file = base / "not_a_dir.bin";
    const fs::path dummy_dir = base / "not_a_file_dir";
    write_dummy_file(dummy_file);
    fs::create_directories(dummy_dir);

    {
        snap_linux::LauncherConfig cfg;
        cfg.main_elf = dummy_dir.string();                       // directory instead of file -> Invalid
        cfg.sdk_elf = (base / "does_not_exist.elf").string();    // missing path -> Invalid
        cfg.main_lib = (base / "no_main.a").string();            // missing path -> Invalid
        cfg.sdk_lib = "";                                        // empty -> Missing
        cfg.romfs = dummy_file.string();                         // file instead of dir -> Invalid
        cfg.data_dir = dummy_file.string();                      // regular file as data_dir -> Invalid

        const auto h = snap_linux::evaluate_launcher_health(cfg);
        CHECK(h.main_elf == ComponentHealth::Invalid);
        CHECK(h.sdk_elf == ComponentHealth::Invalid);
        CHECK(h.main_lib == ComponentHealth::Invalid);
        CHECK(h.sdk_lib == ComponentHealth::Missing);
        CHECK(h.romfs == ComponentHealth::Invalid);
        CHECK(h.data_dir == ComponentHealth::Invalid);
        CHECK(h.configured_count == 0);
        CHECK(!h.ready_to_launch);
    }

    // 3. Valid 6/6 setup -> Play enabled; missing 1 required -> Play disabled
    const fs::path f_main = base / "game" / "elf" / "main.elf";
    const fs::path f_sdk  = base / "game" / "elf" / "sdk.elf";
    const fs::path f_mlib = base / "game" / "lib" / "libsnap_main.a";
    const fs::path f_slib = base / "game" / "lib" / "libsnap_sdk.a";
    const fs::path d_rom  = base / "game" / "romfs";
    const fs::path d_data = base / "save_data";
    write_dummy_file(f_main);
    write_dummy_file(f_sdk);
    write_dummy_file(f_mlib);
    write_dummy_file(f_slib);
    fs::create_directories(d_rom);
    fs::create_directories(d_data);

    snap_linux::LauncherConfig full_cfg;
    full_cfg.main_elf = f_main.string();
    full_cfg.sdk_elf = f_sdk.string();
    full_cfg.main_lib = f_mlib.string();
    full_cfg.sdk_lib = f_slib.string();
    full_cfg.romfs = d_rom.string();
    full_cfg.data_dir = d_data.string();

    {
        const auto h = snap_linux::evaluate_launcher_health(full_cfg);
        CHECK(h.main_elf == ComponentHealth::Valid);
        CHECK(h.sdk_elf == ComponentHealth::Valid);
        CHECK(h.main_lib == ComponentHealth::Valid);
        CHECK(h.sdk_lib == ComponentHealth::Valid);
        CHECK(h.romfs == ComponentHealth::Valid);
        CHECK(h.data_dir == ComponentHealth::Valid);
        CHECK(h.configured_count == 6);
        CHECK(h.ready_to_launch);
        CHECK(h.summary_error.empty());
    }

    // Remove ROMFS -> 5/6 configured, Play MUST be disabled
    {
        snap_linux::LauncherConfig partial = full_cfg;
        partial.romfs.clear();
        const auto h = snap_linux::evaluate_launcher_health(partial);
        CHECK(h.romfs == ComponentHealth::Missing);
        CHECK(h.configured_count == 5);
        CHECK(!h.ready_to_launch);
    }

    // Empty data_dir with valid 5 required -> 5/6 configured, Play still enabled (matches validate_launcher_config)
    {
        snap_linux::LauncherConfig no_dd = full_cfg;
        no_dd.data_dir.clear();
        const auto h = snap_linux::evaluate_launcher_health(no_dd);
        CHECK(h.data_dir == ComponentHealth::Missing);
        CHECK(h.configured_count == 5);
        CHECK(h.ready_to_launch == snap_linux::validate_launcher_config(no_dd).all_ok());
        CHECK(h.ready_to_launch);
    }

    // C4: Built-in AOT linked -> empty main_lib/sdk_lib are truly optional; invalid non-empty .a still blocks Play
    {
        snap_linux::LauncherConfig aot_cfg = full_cfg;
        aot_cfg.main_lib.clear();
        aot_cfg.sdk_lib.clear();
        const auto h_no_aot = snap_linux::evaluate_launcher_health(aot_cfg, nullptr, false);
        CHECK(!h_no_aot.ready_to_launch);
        const auto h_with_aot = snap_linux::evaluate_launcher_health(aot_cfg, nullptr, true);
        CHECK(h_with_aot.ready_to_launch);

        snap_linux::LauncherConfig bad_opt = aot_cfg;
        bad_opt.main_lib = (base / "nonexistent.a").string();
        const auto h_bad_opt = snap_linux::evaluate_launcher_health(bad_opt, nullptr, true);
        CHECK(!h_bad_opt.ready_to_launch);
    }

    // F3: Explicit cache verification failure MUST NEVER be overridden by path existence
    {
        snap_linux::LauncherConfig cache_cfg;
        cache_cfg.config_version = 2;
        cache_cfg.setup_mode = "cache";
        cache_cfg.main_elf = f_main.string();
        cache_cfg.sdk_elf = f_sdk.string();
        cache_cfg.romfs = d_rom.string();
        cache_cfg.data_dir = d_data.string();

        // 1. Valid cache -> Play enabled, initial screen Ready
        snap_linux::CacheVerifyReport ok_rep;
        ok_rep.ok = true;
        ok_rep.has_active = true;
        ok_rep.full_content_verified = true;
        ok_rep.summary = "Full content integrity verified.";
        const auto h_ok = snap_linux::evaluate_launcher_health(cache_cfg, &ok_rep, false);
        CHECK(h_ok.using_managed_cache);
        CHECK(h_ok.ready_to_launch);
        CHECK(!h_ok.cache_verification_failed);
        CHECK(snap_linux::determine_initial_screen(cache_cfg, ok_rep, false) == snap_linux::LauncherScreen::Ready);
        CHECK(snap_linux::determine_initial_screen(cache_cfg, ok_rep, true) == snap_linux::LauncherScreen::Ready);

        // 2. Explicit verification failure with ALL files present -> Play MUST be disabled (both non-AOT & AOT!)
        snap_linux::CacheVerifyReport fail_rep;
        fail_rep.ok = false;
        fail_rep.has_active = true;
        fail_rep.summary = "Cached main.elf failed SHA-256 integrity verification.";
        fail_rep.problems.push_back(fail_rep.summary);
        const auto h_fail_no_aot = snap_linux::evaluate_launcher_health(cache_cfg, &fail_rep, false);
        CHECK(h_fail_no_aot.using_managed_cache);
        CHECK(!h_fail_no_aot.ready_to_launch);
        CHECK(h_fail_no_aot.cache_verification_failed);
        CHECK(h_fail_no_aot.summary_error == fail_rep.summary);
        const auto h_fail_aot = snap_linux::evaluate_launcher_health(cache_cfg, &fail_rep, true);
        CHECK(!h_fail_aot.ready_to_launch);
        CHECK(h_fail_aot.cache_verification_failed);
        // Must NOT open Ready screen when cache verification failed!
        CHECK(snap_linux::determine_initial_screen(cache_cfg, fail_rep, false) == snap_linux::LauncherScreen::CacheManager);
        CHECK(snap_linux::determine_initial_screen(cache_cfg, fail_rep, true) == snap_linux::LauncherScreen::CacheManager);

        // Unverified managed cache (nullptr cache_status) must NOT enable Play from path existence alone
        const auto h_unverified = snap_linux::evaluate_launcher_health(cache_cfg, nullptr, true);
        CHECK(!h_unverified.ready_to_launch);
        CHECK(h_unverified.cache_verification_failed);

        // 3. Missing main.elf -> Play MUST be disabled even if stale cache_status.ok was true
        snap_linux::LauncherConfig missing_main = cache_cfg;
        missing_main.main_elf = (base / "missing_main.elf").string();
        const auto h_missing_main = snap_linux::evaluate_launcher_health(missing_main, &ok_rep, true);
        CHECK(!h_missing_main.ready_to_launch);
        CHECK(h_missing_main.main_elf == ComponentHealth::Invalid);

        // 4. Auto-mode config with active failed cache (same-size RomFS corruption) -> Play disabled even with AOT
        snap_linux::LauncherConfig auto_cfg = cache_cfg;
        auto_cfg.setup_mode.clear();
        snap_linux::CacheVerifyReport romfs_fail;
        romfs_fail.ok = false;
        romfs_fail.has_active = true;
        romfs_fail.summary = "RomFS content verification failed: 1 file(s) failed SHA-256 content verification.";
        romfs_fail.problems.push_back(romfs_fail.summary);
        CHECK(!snap_linux::evaluate_launcher_health(auto_cfg, &romfs_fail, true).ready_to_launch);
        CHECK(snap_linux::determine_initial_screen(auto_cfg, romfs_fail, true) == snap_linux::LauncherScreen::CacheManager);
    }
}

void test_path_shortening() {
    CHECK(snap_linux::shorten_path_for_display("").empty());
    CHECK(snap_linux::shorten_path_for_display("/opt/snap/main.elf", 40) == "/opt/snap/main.elf");

    const std::string deep = "/var/home/player/Projects/new-poke-snap-recomp/build/linux-aot-abi3/main/lib/libsnap_main.a";
    const std::string shortened = snap_linux::shorten_path_for_display(deep, 36);
    CHECK(shortened.size() < deep.size());
    CHECK(shortened.find("libsnap_main.a") != std::string::npos);
    CHECK(shortened.find("\xE2\x80\xA6") != std::string::npos);
}

void test_responsive_layouts() {
    // Small desktop window -> single column, fits inside bounds
    {
        const auto l = snap_linux::compute_launcher_layout(800.0f, 600.0f);
        CHECK(!l.two_column);
        CHECK(l.shell_x >= 0.0f && l.shell_y >= 0.0f);
        CHECK(l.shell_x + l.shell_w <= 800.0f + 0.5f);
        CHECK(l.shell_y + l.shell_h <= 600.0f + 0.5f);
    }
    // 1920x1080 -> centered two-column
    {
        const auto l = snap_linux::compute_launcher_layout(1920.0f, 1080.0f);
        CHECK(l.two_column);
        CHECK(l.shell_w == 1200.0f);
        CHECK(l.shell_x == 360.0f);
        CHECK(l.left_col_w > l.right_col_w);
    }
    // 2560x1440 -> centered two-column
    {
        const auto l = snap_linux::compute_launcher_layout(2560.0f, 1440.0f);
        CHECK(l.two_column);
        CHECK(l.shell_w == 1280.0f);
        CHECK(l.shell_x == 640.0f);
    }
    // 5120x1440 super ultrawide -> centered two-column, constrained max width (no 5000px stretch)
    {
        const auto l = snap_linux::compute_launcher_layout(5120.0f, 1440.0f);
        CHECK(l.two_column);
        CHECK(l.shell_w == 1280.0f);
        CHECK(l.shell_x == 1920.0f);
    }
}

void test_headless_render_and_interactions(const fs::path &base, const std::string &screenshot_dir) {
    // Use realistic deep paths to exercise path shortening cleanly in screenshots and layout tests.
    const fs::path deep_root = base / "Games" / "New Pokemon Snap Recomp" / "linux-aot-abi3";
    const fs::path f_main = deep_root / "elf" / "main.elf";
    const fs::path f_sdk  = deep_root / "elf" / "sdk.elf";
    const fs::path f_mlib = deep_root / "main" / "lib" / "libsnap_main.a";
    const fs::path f_slib = deep_root / "sdk" / "lib" / "libsnap_sdk.a";
    const fs::path d_rom  = base / "Games" / "New Pokemon Snap Recomp" / "extracted" / "romfs-v262144";
    const fs::path d_data = base / "xdg-data" / "SnapRecomp";
    write_dummy_file(f_main);
    write_dummy_file(f_sdk);
    write_dummy_file(f_mlib);
    write_dummy_file(f_slib);
    fs::create_directories(d_rom);
    fs::create_directories(d_data);

    snap_linux::LauncherUiModel ready_model;
    ready_model.screen = snap_linux::LauncherScreen::Ready;
    ready_model.cfg.config_version = 2;
    ready_model.cfg.setup_mode = "cache";
    ready_model.cfg.source_kind = "dump";
    ready_model.cfg.source_dir = (base / "Games" / "New Pokemon Snap Dumps").string();
    ready_model.cfg.main_elf = f_main.string();
    ready_model.cfg.sdk_elf = f_sdk.string();
    ready_model.cfg.romfs = d_rom.string();
    ready_model.cfg.data_dir = d_data.string();
    ready_model.cfg.window_mode = "fullscreen";
    ready_model.cfg.width = 5120;
    ready_model.cfg.height = 1440;
    ready_model.cfg_path = (base / "config" / "new-pokemon-snap-recomp" / "config").string();
    ready_model.cache_root = (base / "xdg-cache" / "SnapRecomp" / "prep").string();
    ready_model.cache_status.ok = true;
    ready_model.cache_status.has_active = true;
    ready_model.cache_status.total_cache_bytes = 27682406ull;
    ready_model.cache_status.summary = "Cache verified (2.0.1 (v262144), 26.4 MiB).";
    ready_model.cache_status.active.game_version = "2.0.1 (v262144)";
    ready_model.cache_status.active.source_kind = "extracted";
    ready_model.cache_status.active.source_dir = ready_model.cfg.source_dir;
    ready_model.version_badge = "v1.5.0  |  1.5.0-linux.1";
    ready_model.sync_buffers_from_cfg();

    // Verify determine_initial_screen() behavior:
    //  a) Empty config + no cache -> Welcome
    {
        snap_linux::LauncherConfig empty_cfg;
        snap_linux::CacheVerifyReport no_cache;
        CHECK(snap_linux::determine_initial_screen(empty_cfg, no_cache) == snap_linux::LauncherScreen::Welcome);
    }
    //  b) Valid managed cache -> Ready
    CHECK(snap_linux::determine_initial_screen(ready_model.cfg, ready_model.cache_status) == snap_linux::LauncherScreen::Ready);
    //  c) Valid legacy 6-path config without cache -> Ready (zero-breakage migration)
    {
        snap_linux::LauncherConfig legacy;
        legacy.main_elf = f_main.string();
        legacy.sdk_elf = f_sdk.string();
        legacy.main_lib = f_mlib.string();
        legacy.sdk_lib = f_slib.string();
        legacy.romfs = d_rom.string();
        legacy.data_dir = d_data.string();
        snap_linux::CacheVerifyReport no_cache;
        CHECK(snap_linux::determine_initial_screen(legacy, no_cache) == snap_linux::LauncherScreen::Ready);
    }

    // 1. 1920x1080 render + interaction verification across Ready, Welcome, SourceSelect, Validate, CachePlan, Preparing, Interrupted, CacheManager, AdvancedLegacy
    {
        HeadlessImGui ui;
        CHECK(ui.init(1920, 1080));
        ui.render_frame(ready_model, false);
        ui.render_frame(ready_model, true);

        const auto lay = snap_linux::compute_launcher_layout(1920.0f, 1080.0f);
        const float play_cx = lay.shell_x + lay.shell_w - 18.0f - 100.0f;
        const float play_cy = lay.shell_y + lay.shell_h - lay.footer_h + 32.0f;
        const float save_cx = lay.shell_x + 18.0f + 59.0f;
        const float kde_cx  = lay.shell_x + 18.0f + 118.0f + 10.0f + 76.0f;

        if (!screenshot_dir.empty()) {
            ImGui::GetIO().AddMousePosEvent(-100.0f, -100.0f);
            ui.render_frame(ready_model, true);
            CHECK(ui.save_bmp(fs::path(screenshot_dir) / "launcher-1920x1080-ready.bmp"));
        }

        // Play, Save Config, Add to KDE Menu must fire on Ready screen
        CHECK(ui.click_at(ready_model, play_cx, play_cy) == snap_linux::LauncherActionKind::Play);
        CHECK(ui.click_at(ready_model, save_cx, play_cy) == snap_linux::LauncherActionKind::SaveConfig);
        CHECK(ui.click_at(ready_model, kde_cx, play_cy) == snap_linux::LauncherActionKind::InstallDesktopMenu);

        // F3 UI consistency: failed verification with all files present disables Play on Ready;
        // subsequent successful rebuild re-enables Play cleanly.
        {
            snap_linux::LauncherUiModel failed_model = ready_model;
            failed_model.screen = snap_linux::LauncherScreen::Ready;
            failed_model.cache_status.ok = false;
            failed_model.cache_status.has_active = true;
            failed_model.cache_status.full_content_verified = false;
            failed_model.cache_status.summary = "Cached main.elf failed SHA-256 integrity verification.";
            failed_model.cache_status.problems = {failed_model.cache_status.summary};
            ui.render_frame(failed_model, false);
            ui.render_frame(failed_model, true);
            // Play MUST be disabled despite main.elf, sdk.elf, romfs all existing on disk!
            CHECK(ui.click_at(failed_model, play_cx, play_cy) == snap_linux::LauncherActionKind::None);

            // CacheManager Back button when failed must NOT route to Ready
            failed_model.screen = snap_linux::LauncherScreen::CacheManager;
            ui.render_frame(failed_model, false);
            ui.render_frame(failed_model, true);
            const float back_cx = lay.shell_x + 18.0f + 75.0f;
            CHECK(ui.click_at(failed_model, back_cx, play_cy) == snap_linux::LauncherActionKind::GoWelcome);

            // Simulate successful cache rebuild -> cache_status.ok becomes true -> Play becomes enabled!
            failed_model.cache_status.ok = true;
            failed_model.cache_status.full_content_verified = true;
            failed_model.cache_status.problems.clear();
            failed_model.cache_status.summary = "Full content integrity verified (2.0.1 (v262144), 3310 RomFS files hashed).";
            failed_model.screen = snap_linux::LauncherScreen::Ready;
            ui.render_frame(failed_model, false);
            ui.render_frame(failed_model, true);
            CHECK(ui.click_at(failed_model, play_cx, play_cy) == snap_linux::LauncherActionKind::Play);
        }

        // Welcome screen render + screenshot
        {
            snap_linux::LauncherUiModel wm;
            wm.screen = snap_linux::LauncherScreen::Welcome;
            wm.version_badge = ready_model.version_badge;
            wm.cache_root = ready_model.cache_root;
            ui.render_frame(wm, false);
            ui.render_frame(wm, true);
            if (!screenshot_dir.empty()) {
                ImGui::GetIO().AddMousePosEvent(-100.0f, -100.0f);
                ui.render_frame(wm, true);
                CHECK(ui.save_bmp(fs::path(screenshot_dir) / "launcher-1920x1080-welcome.bmp"));
            }
        }

        // SourceSelect screen render (dump mode with detected emulator key)
        {
            snap_linux::LauncherUiModel sm = ready_model;
            sm.screen = snap_linux::LauncherScreen::SourceSelect;
            sm.draft_source_mode = "dump";
            sm.draft_source_dir = (base / "Games" / "Snap Dumps").string();
            sm.draft_keys_path.clear();
            sm.detected_emulator_keys = {(base / ".config" / "Ryujinx" / "system" / "prod.keys").string()};
            ui.render_frame(sm, false);
            ui.render_frame(sm, true);
            if (!screenshot_dir.empty()) {
                ImGui::GetIO().AddMousePosEvent(-100.0f, -100.0f);
                ui.render_frame(sm, true);
                CHECK(ui.save_bmp(fs::path(screenshot_dir) / "launcher-1920x1080-source.bmp"));
            }
            // Clicking "Validate Files" in footer must fire RunValidation
            CHECK(ui.click_at(sm, play_cx, play_cy) == snap_linux::LauncherActionKind::RunValidation);
        }

        // Validate + CachePlan + Preparing + Interrupted + CacheManager screens render cleanly
        {
            snap_linux::LauncherUiModel vm = ready_model;
            vm.screen = snap_linux::LauncherScreen::Validate;
            vm.validation.ok = true;
            vm.validation.source_kind = "dump";
            vm.validation.source_dir = ready_model.cfg.source_dir;
            vm.validation.has_dump_plan = true;
            vm.validation.base_dump_name = "New Pokemon Snap [Base].xci";
            vm.validation.patch_dump_name = "New Pokemon Snap [Update 2.0.1].nsp";
            vm.validation.summary = "Verified base dump + 2.0.1 update.";
            vm.validation.disk.peak_bytes = 16965120819ull;
            vm.validation.disk.final_bytes = 7408818585ull;
            vm.validation.disk.free_bytes = 128849018880ull;
            vm.validation.disk.sufficient = true;
            vm.validation.disk.note = "Temporary NCA copies are automatically deleted right after extraction.";
            ui.render_frame(vm, false);
            ui.render_frame(vm, true);
            CHECK(ui.click_at(vm, play_cx, play_cy) == snap_linux::LauncherActionKind::GoCachePlan);

            vm.screen = snap_linux::LauncherScreen::CachePlan;
            ui.render_frame(vm, false);
            ui.render_frame(vm, true);
            if (!screenshot_dir.empty()) {
                ImGui::GetIO().AddMousePosEvent(-100.0f, -100.0f);
                ui.render_frame(vm, true);
                CHECK(ui.save_bmp(fs::path(screenshot_dir) / "launcher-1920x1080-cacheplan.bmp"));
            }
            CHECK(ui.click_at(vm, play_cx, play_cy) == snap_linux::LauncherActionKind::StartPreparation);

            vm.screen = snap_linux::LauncherScreen::Preparing;
            vm.prep.state = snap_linux::PrepJobState::Running;
            vm.prep.overall_progress = 0.62;
            vm.prep.headline = "Preparing game cache";
            vm.prep.detail = "Extracting patched game assets (RomFS)";
            vm.prep.stages = {
                {"extract", "Extract game files (NSP/XCI + 2.0.1 update)", "Extracting patched RomFS (68%)", snap_linux::PrepStageStatus::Running, 0.68},
                {"verify", "Verify New Pokemon Snap 2.0.1 integrity", "Waiting...", snap_linux::PrepStageStatus::Pending, 0.0},
                {"elf", "Prepare native ELF binaries (main.elf & sdk.elf)", "Already cached (will reuse)", snap_linux::PrepStageStatus::Cached, 1.0},
            };
            ui.render_frame(vm, false);
            ui.render_frame(vm, true);
            if (!screenshot_dir.empty()) {
                ImGui::GetIO().AddMousePosEvent(-100.0f, -100.0f);
                ui.render_frame(vm, true);
                CHECK(ui.save_bmp(fs::path(screenshot_dir) / "launcher-1920x1080-preparing.bmp"));
            }
            CHECK(ui.click_at(vm, play_cx, play_cy) == snap_linux::LauncherActionKind::CancelPreparation);

            vm.screen = snap_linux::LauncherScreen::Interrupted;
            vm.prep.state = snap_linux::PrepJobState::Cancelled;
            vm.prep.error_message = "Cancelled by user; completed stages were preserved.";
            ui.render_frame(vm, false);
            ui.render_frame(vm, true);
            CHECK(ui.click_at(vm, play_cx, play_cy) == snap_linux::LauncherActionKind::ResumePreparation);

            vm.screen = snap_linux::LauncherScreen::CacheManager;
            ui.render_frame(vm, false);
            ui.render_frame(vm, true);
            if (!screenshot_dir.empty()) {
                ImGui::GetIO().AddMousePosEvent(-100.0f, -100.0f);
                ui.render_frame(vm, true);
                CHECK(ui.save_bmp(fs::path(screenshot_dir) / "launcher-1920x1080-cachemgr.bmp"));
            }
        }

        // AdvancedLegacy incomplete setup -> Play MUST NOT fire
        snap_linux::LauncherUiModel incomplete = ready_model;
        incomplete.screen = snap_linux::LauncherScreen::AdvancedLegacy;
        incomplete.cfg.setup_mode = "legacy";
        incomplete.cache_status.ok = false;
        incomplete.cfg.sdk_lib.clear();
        incomplete.cfg.romfs = (base / "not_a_dir.bin").string();
        incomplete.show_advanced = true;
        incomplete.sync_buffers_from_cfg();
        ui.render_frame(incomplete, false);
        ui.render_frame(incomplete, true);

        if (!screenshot_dir.empty()) {
            ImGui::GetIO().AddMousePosEvent(-100.0f, -100.0f);
            ui.render_frame(incomplete, true);
            CHECK(ui.save_bmp(fs::path(screenshot_dir) / "launcher-1920x1080-advanced.bmp"));
        }

        CHECK(ui.click_at(incomplete, play_cx, play_cy) == snap_linux::LauncherActionKind::None);
    }

    // 2. 5120x1440 ultrawide render (Ready + Welcome)
    {
        HeadlessImGui ui;
        CHECK(ui.init(5120, 1440));
        ui.render_frame(ready_model, false);
        ui.render_frame(ready_model, true);
        if (!screenshot_dir.empty()) {
            CHECK(ui.save_bmp(fs::path(screenshot_dir) / "launcher-5120x1440-ultrawide.bmp"));
        }

        snap_linux::LauncherUiModel wm;
        wm.screen = snap_linux::LauncherScreen::Welcome;
        wm.version_badge = ready_model.version_badge;
        wm.cache_root = ready_model.cache_root;
        ui.render_frame(wm, false);
        ui.render_frame(wm, true);
        if (!screenshot_dir.empty()) {
            ImGui::GetIO().AddMousePosEvent(-100.0f, -100.0f);
            ui.render_frame(wm, true);
            CHECK(ui.save_bmp(fs::path(screenshot_dir) / "launcher-5120x1440-welcome.bmp"));
        }
    }

    // 3. 800x600 compact single-column render + M8 Welcome CTA above-the-fold + M3 async validation cancel
    {
        HeadlessImGui ui;
        CHECK(ui.init(800, 600));
        ui.render_frame(ready_model, false);
        ui.render_frame(ready_model, true);
        if (!screenshot_dir.empty()) {
            CHECK(ui.save_bmp(fs::path(screenshot_dir) / "launcher-800x600-compact.bmp"));
        }

        // M8: Welcome screen "Set Up Game" button must be clickable above the fold at 800x600 (no scroll needed)
        {
            CHECK(ui.fonts.welcome_title != nullptr);
            CHECK(ui.fonts.welcome_section != nullptr);
            CHECK(ui.fonts.welcome_body != nullptr);
            CHECK(ui.fonts.welcome_small != nullptr);
            if (ui.fonts.title != ui.fonts.body) {
                // Base fonts for all other screens remain unchanged (24 / 16 / 15 / 13 px).
                CHECK(ui.fonts.title->LegacySize == 24.0f);
                CHECK(ui.fonts.section->LegacySize == 16.0f);
                CHECK(ui.fonts.body->LegacySize == 15.0f);
                CHECK(ui.fonts.small->LegacySize == 13.0f);
                // Welcome Screen fonts are clearly larger (34 / 23 / 21 / 19 px) while preserving hierarchy.
                CHECK(ui.fonts.welcome_title->LegacySize == 34.0f);
                CHECK(ui.fonts.welcome_section->LegacySize == 23.0f);
                CHECK(ui.fonts.welcome_body->LegacySize == 21.0f);
                CHECK(ui.fonts.welcome_small->LegacySize == 19.0f);
                CHECK(ui.fonts.welcome_title->LegacySize > ui.fonts.welcome_section->LegacySize);
                CHECK(ui.fonts.welcome_section->LegacySize > ui.fonts.welcome_body->LegacySize);
                CHECK(ui.fonts.welcome_body->LegacySize > ui.fonts.welcome_small->LegacySize);
            }

            snap_linux::LauncherUiModel wm;
            wm.screen = snap_linux::LauncherScreen::Welcome;
            wm.version_badge = ready_model.version_badge;
            wm.cache_root = ready_model.cache_root;
            ui.render_frame(wm, false);
            ui.render_frame(wm, true);
            if (!screenshot_dir.empty()) {
                ImGui::GetIO().AddMousePosEvent(-100.0f, -100.0f);
                ui.render_frame(wm, true);
                CHECK(ui.save_bmp(fs::path(screenshot_dir) / "launcher-800x600-welcome.bmp"));
            }
            // Scan vertically along horizontal center (x=400) inside the Welcome body to confirm button is hit-testable
            bool hit_setup_cta = false;
            for (float y = 360.0f; y <= 490.0f; y += 8.0f) {
                if (ui.click_at(wm, 400.0f, y) == snap_linux::LauncherActionKind::GoSourceSelect) {
                    hit_setup_cta = true;
                    break;
                }
            }
            CHECK(hit_setup_cta);
        }

        // M3: Validate screen in validating=true busy state must fire CancelValidation and disable Continue
        {
            snap_linux::LauncherUiModel bm = ready_model;
            bm.screen = snap_linux::LauncherScreen::Validate;
            bm.validating = true;
            bm.draft_source_dir = ready_model.cfg.source_dir;
            ui.render_frame(bm, false);
            ui.render_frame(bm, true);
            const auto lay8 = snap_linux::compute_launcher_layout(800.0f, 600.0f);
            const float fy = lay8.shell_y + lay8.shell_h - lay8.footer_h + 32.0f;
            CHECK(ui.click_at(bm, lay8.shell_x + 18.0f + 70.0f, fy) == snap_linux::LauncherActionKind::CancelValidation);
            CHECK(ui.click_at(bm, lay8.shell_x + lay8.shell_w - 18.0f - 88.0f, fy) == snap_linux::LauncherActionKind::None);
        }
    }
}

void test_real_cache_tamper_and_rebuild_ui(const fs::path &base) {
    // End-to-end F3 regression: build a real persistent cache, tamper main.elf SHA-256 while keeping
    // all paths present on disk, verify verify_active_cache() fails AND Play is disabled in the UI,
    // then force_rebuild and confirm Play becomes enabled again.
    auto wr32 = [](std::vector<uint8_t> &b, size_t off, uint32_t v) { std::memcpy(b.data() + off, &v, 4); };
    auto wr64 = [](std::vector<uint8_t> &b, size_t off, uint64_t v) { std::memcpy(b.data() + off, &v, 8); };
    auto wri32 = [](std::vector<uint8_t> &b, size_t off, int32_t v) { std::memcpy(b.data() + off, &v, 4); };
    auto wri64 = [](std::vector<uint8_t> &b, size_t off, int64_t v) { std::memcpy(b.data() + off, &v, 8); };
    auto make_nso = [&](const uint8_t bid[20], uint8_t salt) {
        std::vector<uint8_t> text(0x1000, 0), ro(0x1000, 0), data(0x1000, 0);
        wr32(text, 0x00, 0x14000001u);
        wr32(text, 0x04, 0x100u);
        std::memcpy(text.data() + 0x100, "MOD0", 4);
        wri32(text, 0x104, 0x1F00);
        wri32(text, 0x108, 0x2F00);
        wri32(text, 0x10C, 0x3F00);
        wri32(text, 0x118, 0x2F00);
        text[0x200] = salt;
        ro[0] = 0; ro[1] = 'f'; ro[2] = 0;
        wr32(ro, 0x100 + 24, 1); ro[0x100 + 28] = 0x12; ro[0x100 + 30] = 1;
        wr64(ro, 0x100 + 32, 0x200); wr64(ro, 0x100 + 40, 0x10);
        wr32(ro, 0x200, 1); wr32(ro, 0x204, 2);
        wr64(ro, 0x300, 0x2200); wr64(ro, 0x308, 1027); wr64(ro, 0x310, 0x200);
        wri64(data, 0, 4); wr64(data, 8, 0x1200);
        wri64(data, 16, 5); wr64(data, 24, 0x1000);
        wri64(data, 32, 6); wr64(data, 40, 0x1100);
        wri64(data, 48, 7); wr64(data, 56, 0x1300);
        wri64(data, 64, 8); wr64(data, 72, 24);
        wri64(data, 80, 10); wr64(data, 88, 3);
        wri64(data, 96, 0); wr64(data, 104, 0);
        std::vector<uint8_t> nso(0x3100, 0);
        std::memcpy(nso.data(), "NSO0", 4);
        wr32(nso, 0x0C, (1u << 3) | (1u << 4) | (1u << 5));
        wr32(nso, 0x10, 0x100); wr32(nso, 0x14, 0x0); wr32(nso, 0x18, 0x1000);
        wr32(nso, 0x20, 0x1100); wr32(nso, 0x24, 0x1000); wr32(nso, 0x28, 0x1000);
        wr32(nso, 0x30, 0x2100); wr32(nso, 0x34, 0x2000); wr32(nso, 0x38, 0x1000);
        wr32(nso, 0x3C, 0x1000);
        std::memcpy(nso.data() + 0x40, bid, 20);
        wr32(nso, 0x60, 0x1000); wr32(nso, 0x64, 0x1000); wr32(nso, 0x68, 0x1000);
        wr32(nso, 0x90, 0); wr32(nso, 0x94, 3); wr32(nso, 0x98, 0x100); wr32(nso, 0x9C, 48);
        auto put_sha = [&](size_t off, const std::vector<uint8_t> &seg) {
            snap_util::Sha256 h; h.update(seg.data(), seg.size()); h.finish(nso.data() + off);
        };
        put_sha(0xA0, text); put_sha(0xC0, ro); put_sha(0xE0, data);
        std::memcpy(nso.data() + 0x100, text.data(), text.size());
        std::memcpy(nso.data() + 0x1100, ro.data(), ro.size());
        std::memcpy(nso.data() + 0x2100, data.data(), data.size());
        return nso;
    };

    const fs::path src_dir = base / "f3_real_src";
    const fs::path cache_dir = base / "f3_real_cache";
    fs::create_directories(src_dir / "exefs");
    fs::create_directories(src_dir / "romfs" / "common");
    fs::create_directories(src_dir / "romfs" / "nx");

    const uint8_t mbid[20] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20};
    const uint8_t sbid[20] = {21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40};
    auto write_bin = [](const fs::path &p, const std::vector<uint8_t> &v) {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char *>(v.data()), static_cast<std::streamsize>(v.size()));
    };
    write_bin(src_dir / "exefs" / "main", make_nso(mbid, 0x11));
    write_bin(src_dir / "exefs" / "sdk", make_nso(sbid, 0x22));
    write_dummy_file(src_dir / "romfs" / "common" / "a.bin");
    write_dummy_file(src_dir / "romfs" / "nx" / "b.bin");

    snap_linux::VersionTable vt;
    vt.game_version = "2.0.1 (v262144)";
    snap_linux::NsoHeader mh, sh;
    snap_linux::NsoErrorInfo ne;
    std::string md, sd;
    CHECK(snap_linux::read_nso_header((src_dir / "exefs" / "main").string(), mh, ne));
    CHECK(snap_linux::read_nso_header((src_dir / "exefs" / "sdk").string(), sh, ne));
    CHECK(snap_linux::compute_nso_image_digest((src_dir / "exefs" / "main").string(), mh, md, ne));
    CHECK(snap_linux::compute_nso_image_digest((src_dir / "exefs" / "sdk").string(), sh, sd, ne));
    vt.main_nso = {mh.build_id_hex, md};
    vt.sdk_nso = {sh.build_id_hex, sd};
    vt.known_versions = {{"2.0.1 (v262144)", mh.build_id_hex, sh.build_id_hex}};
    vt.romfs_file_count = 2;
    vt.romfs_sentinels = {
        {snap_linux::romfs_path_key("common/a.bin"), 6},
        {snap_linux::romfs_path_key("nx/b.bin"), 6},
    };
    vt.romfs_listing_sha256 = snap_linux::check_romfs_version((src_dir / "romfs").string(), vt, false, true).listing_sha256;

    auto val = snap_linux::validate_game_source_sync(src_dir.string(), "", cache_dir.string(), "", vt);
    CHECK(val.ok);
    snap_linux::PrepRunRequest req;
    req.cache_root = cache_dir.string();
    req.validated = val;
    req.version_table = vt;
    snap_linux::PrepProgressSnapshot snap;
    CHECK(snap_linux::run_game_preparation_sync(req, snap));

    snap_linux::LauncherUiModel model;
    model.screen = snap_linux::LauncherScreen::Ready;
    model.cache_root = cache_dir.string();
    model.cfg.config_version = 2;
    model.cfg.setup_mode = "cache";
    model.cfg.main_elf = snap.result_manifest.main_elf;
    model.cfg.sdk_elf = snap.result_manifest.sdk_elf;
    model.cfg.romfs = snap.result_manifest.romfs;
    model.cfg.data_dir = (base / "f3_saves").string();
    model.cache_status = snap_linux::verify_active_cache(cache_dir.string(), vt);
    CHECK(model.cache_status.ok);
    CHECK(snap_linux::evaluate_launcher_health(model.cfg, &model.cache_status, true).ready_to_launch);

    HeadlessImGui ui;
    CHECK(ui.init(1920, 1080));
    const auto lay = snap_linux::compute_launcher_layout(1920.0f, 1080.0f);
    const float play_cx = lay.shell_x + lay.shell_w - 18.0f - 100.0f;
    const float play_cy = lay.shell_y + lay.shell_h - lay.footer_h + 32.0f;

    // 1. Valid cache -> Play enabled
    ui.render_frame(model, false);
    CHECK(ui.click_at(model, play_cx, play_cy) == snap_linux::LauncherActionKind::Play);

    // 2. Tamper cached main.elf body (keep valid ELF header and exact same file size -> invalid SHA-256!)
    {
        std::fstream f(model.cfg.main_elf, std::ios::binary | std::ios::in | std::ios::out);
        f.seekp(128);
        char b = 0;
        f.read(&b, 1);
        f.seekp(128);
        b ^= 0x5A;
        f.write(&b, 1);
    }
    model.cache_status = snap_linux::verify_active_cache(cache_dir.string(), vt);
    CHECK(!model.cache_status.ok);
    CHECK(snap_linux::validate_cached_launch_paths(model.cfg)); // Files STILL exist on disk!
    CHECK(!snap_linux::evaluate_launcher_health(model.cfg, &model.cache_status, false).ready_to_launch);
    CHECK(!snap_linux::evaluate_launcher_health(model.cfg, &model.cache_status, true).ready_to_launch);
    CHECK(snap_linux::determine_initial_screen(model.cfg, model.cache_status, true) == snap_linux::LauncherScreen::CacheManager);
    ui.render_frame(model, false);
    CHECK(ui.click_at(model, play_cx, play_cy) == snap_linux::LauncherActionKind::None);

    // 3. Force rebuild -> restores valid cache -> Play becomes enabled again!
    req.force_rebuild = true;
    snap_linux::PrepProgressSnapshot rebuilt;
    CHECK(snap_linux::run_game_preparation_sync(req, rebuilt));
    model.cfg.main_elf = rebuilt.result_manifest.main_elf;
    model.cfg.sdk_elf = rebuilt.result_manifest.sdk_elf;
    model.cfg.romfs = rebuilt.result_manifest.romfs;
    model.cache_status = snap_linux::verify_active_cache(cache_dir.string(), vt);
    CHECK(model.cache_status.ok);
    CHECK(snap_linux::evaluate_launcher_health(model.cfg, &model.cache_status, true).ready_to_launch);
    ui.render_frame(model, false);
    CHECK(ui.click_at(model, play_cx, play_cy) == snap_linux::LauncherActionKind::Play);
}

void test_n1_truthful_verification_status(const fs::path &base) {
    // N1 regression: `full_content_verified` must be true ONLY when full RomFS SHA-256 content
    // hashing actually ran for the current active cache manifest, and never on cached verify-stage
    // reuse, cancelled verification, failed verification, or after active cache identity changes.
    auto wr32 = [](std::vector<uint8_t> &b, size_t off, uint32_t v) { std::memcpy(b.data() + off, &v, 4); };
    auto wr64 = [](std::vector<uint8_t> &b, size_t off, uint64_t v) { std::memcpy(b.data() + off, &v, 8); };
    auto wri32 = [](std::vector<uint8_t> &b, size_t off, int32_t v) { std::memcpy(b.data() + off, &v, 4); };
    auto wri64 = [](std::vector<uint8_t> &b, size_t off, int64_t v) { std::memcpy(b.data() + off, &v, 8); };
    auto make_nso = [&](const uint8_t bid[20], uint8_t salt) {
        std::vector<uint8_t> text(0x1000, 0), ro(0x1000, 0), data(0x1000, 0);
        wr32(text, 0x00, 0x14000001u);
        wr32(text, 0x04, 0x100u);
        std::memcpy(text.data() + 0x100, "MOD0", 4);
        wri32(text, 0x104, 0x1F00);
        wri32(text, 0x108, 0x2F00);
        wri32(text, 0x10C, 0x3F00);
        wri32(text, 0x118, 0x2F00);
        text[0x200] = salt;
        ro[0] = 0; ro[1] = 'f'; ro[2] = 0;
        wr32(ro, 0x100 + 24, 1); ro[0x100 + 28] = 0x12; ro[0x100 + 30] = 1;
        wr64(ro, 0x100 + 32, 0x200); wr64(ro, 0x100 + 40, 0x10);
        wr32(ro, 0x200, 1); wr32(ro, 0x204, 2);
        wr64(ro, 0x300, 0x2200); wr64(ro, 0x308, 1027); wr64(ro, 0x310, 0x200);
        wri64(data, 0, 4); wr64(data, 8, 0x1200);
        wri64(data, 16, 5); wr64(data, 24, 0x1000);
        wri64(data, 32, 6); wr64(data, 40, 0x1100);
        wri64(data, 48, 7); wr64(data, 56, 0x1300);
        wri64(data, 64, 8); wr64(data, 72, 24);
        wri64(data, 80, 10); wr64(data, 88, 3);
        wri64(data, 96, 0); wr64(data, 104, 0);
        std::vector<uint8_t> nso(0x3100, 0);
        std::memcpy(nso.data(), "NSO0", 4);
        wr32(nso, 0x0C, (1u << 3) | (1u << 4) | (1u << 5));
        wr32(nso, 0x10, 0x100); wr32(nso, 0x14, 0x0); wr32(nso, 0x18, 0x1000);
        wr32(nso, 0x20, 0x1100); wr32(nso, 0x24, 0x1000); wr32(nso, 0x28, 0x1000);
        wr32(nso, 0x30, 0x2100); wr32(nso, 0x34, 0x2000); wr32(nso, 0x38, 0x1000);
        wr32(nso, 0x3C, 0x1000);
        std::memcpy(nso.data() + 0x40, bid, 20);
        wr32(nso, 0x60, 0x1000); wr32(nso, 0x64, 0x1000); wr32(nso, 0x68, 0x1000);
        wr32(nso, 0x90, 0); wr32(nso, 0x94, 3); wr32(nso, 0x98, 0x100); wr32(nso, 0x9C, 48);
        auto put_sha = [&](size_t off, const std::vector<uint8_t> &seg) {
            snap_util::Sha256 h; h.update(seg.data(), seg.size()); h.finish(nso.data() + off);
        };
        put_sha(0xA0, text); put_sha(0xC0, ro); put_sha(0xE0, data);
        std::memcpy(nso.data() + 0x100, text.data(), text.size());
        std::memcpy(nso.data() + 0x1100, ro.data(), ro.size());
        std::memcpy(nso.data() + 0x2100, data.data(), data.size());
        return nso;
    };

    const fs::path src_dir = base / "n1_src";
    const fs::path cache_dir = base / "n1_cache";
    fs::create_directories(src_dir / "exefs");
    fs::create_directories(src_dir / "romfs" / "common");
    fs::create_directories(src_dir / "romfs" / "nx");

    const uint8_t mbid[20] = {11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30};
    const uint8_t sbid[20] = {31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50};
    auto write_bin = [](const fs::path &p, const std::vector<uint8_t> &v) {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char *>(v.data()), static_cast<std::streamsize>(v.size()));
    };
    write_bin(src_dir / "exefs" / "main", make_nso(mbid, 0x33));
    write_bin(src_dir / "exefs" / "sdk", make_nso(sbid, 0x44));
    const fs::path rom_a = src_dir / "romfs" / "common" / "a.bin";
    const fs::path rom_b = src_dir / "romfs" / "nx" / "b.bin";
    write_dummy_file(rom_a);
    write_dummy_file(rom_b);

    snap_linux::VersionTable vt;
    vt.game_version = "2.0.1 (v262144)";
    snap_linux::NsoHeader mh, sh;
    snap_linux::NsoErrorInfo ne;
    std::string md, sd;
    CHECK(snap_linux::read_nso_header((src_dir / "exefs" / "main").string(), mh, ne));
    CHECK(snap_linux::read_nso_header((src_dir / "exefs" / "sdk").string(), sh, ne));
    CHECK(snap_linux::compute_nso_image_digest((src_dir / "exefs" / "main").string(), mh, md, ne));
    CHECK(snap_linux::compute_nso_image_digest((src_dir / "exefs" / "sdk").string(), sh, sd, ne));
    vt.main_nso = {mh.build_id_hex, md};
    vt.sdk_nso = {sh.build_id_hex, sd};
    vt.known_versions = {{"2.0.1 (v262144)", mh.build_id_hex, sh.build_id_hex}};
    vt.romfs_file_count = 2;
    vt.romfs_sentinels = {
        {snap_linux::romfs_path_key("common/a.bin"), 6},
        {snap_linux::romfs_path_key("nx/b.bin"), 6},
    };
    vt.romfs_listing_sha256 = snap_linux::check_romfs_version((src_dir / "romfs").string(), vt, false, true).listing_sha256;

    auto val = snap_linux::validate_game_source_sync(src_dir.string(), "", cache_dir.string(), "", vt);
    CHECK(val.ok);
    snap_linux::PrepRunRequest req;
    req.cache_root = cache_dir.string();
    req.validated = val;
    req.version_table = vt;

    // 1. Fresh preparation -> Stage 2 freshly hashed all RomFS contents -> full_content_verified == true
    snap_linux::PrepProgressSnapshot fresh_snap;
    CHECK(snap_linux::run_game_preparation_sync(req, fresh_snap));
    CHECK(fresh_snap.state == snap_linux::PrepJobState::Succeeded);
    CHECK(fresh_snap.full_content_hashed);
    const auto fresh_status = snap_linux::resolve_post_prep_cache_status(cache_dir.string(), fresh_snap, vt);
    CHECK(fresh_status.ok);
    CHECK(fresh_status.has_active);
    CHECK(fresh_status.full_content_verified);

    // 2. Reused cached verification stage -> Stage 2 hit cache -> full_content_verified MUST be false!
    snap_linux::PrepProgressSnapshot reused_snap;
    CHECK(snap_linux::run_game_preparation_sync(req, reused_snap));
    CHECK(reused_snap.state == snap_linux::PrepJobState::Succeeded);
    CHECK(!reused_snap.full_content_hashed);
    bool saw_cached_verify = false;
    for (const auto &st : reused_snap.stages) {
        if (st.id == "verify" && st.status == snap_linux::PrepStageStatus::Cached) {
            saw_cached_verify = true;
        }
    }
    CHECK(saw_cached_verify);
    const auto reused_status = snap_linux::resolve_post_prep_cache_status(cache_dir.string(), reused_snap, vt);
    CHECK(reused_status.ok);
    CHECK(reused_status.has_active);
    CHECK(!reused_status.full_content_verified);
    CHECK(reused_status.summary.find("reused") != std::string::npos);

    // 3. Same-size RomFS content mutation with preserved mtime:
    //    Re-running preparation hits cached verify stage -> MUST NOT claim full_content_verified!
    //    Full verify_active_cache() MUST detect the same-size corruption and fail!
    const auto orig_mtime = fs::last_write_time(rom_a);
    {
        std::ofstream out(rom_a, std::ios::binary | std::ios::trunc);
        out << "Xummy\n";
    }
    fs::last_write_time(rom_a, orig_mtime);

    snap_linux::PrepProgressSnapshot mutated_reused_snap;
    CHECK(snap_linux::run_game_preparation_sync(req, mutated_reused_snap));
    CHECK(!mutated_reused_snap.full_content_hashed);
    const auto mutated_reused_status =
        snap_linux::resolve_post_prep_cache_status(cache_dir.string(), mutated_reused_snap, vt);
    CHECK(!mutated_reused_status.full_content_verified);

    const auto fast_mut = snap_linux::fast_check_active_cache(cache_dir.string(), vt);
    CHECK(!fast_mut.full_content_verified);

    const auto full_mut = snap_linux::verify_active_cache(cache_dir.string(), vt);
    CHECK(!full_mut.ok);
    CHECK(!full_mut.full_content_verified);

    // 4. apply_cache_verify_result(): failed verification, cancelled verification, and navigation checks
    snap_linux::LauncherUiModel model;
    model.screen = snap_linux::LauncherScreen::Ready;
    model.cache_root = cache_dir.string();
    model.cfg.config_version = 2;
    model.cfg.setup_mode = "cache";
    model.cfg.main_elf = fresh_snap.result_manifest.main_elf;
    model.cfg.sdk_elf = fresh_snap.result_manifest.sdk_elf;
    model.cfg.romfs = fresh_snap.result_manifest.romfs;
    model.cfg.data_dir = (base / "n1_saves").string();
    model.cache_status = reused_status; // healthy metadata-only (full_content_verified == false)

    // 4a. Cancelled verification must NOT set full_content_verified == true and must keep prior status
    {
        snap_linux::CacheVerifyReport cancelled_rep;
        cancelled_rep.ok = false;
        cancelled_rep.cancelled = true;
        cancelled_rep.has_active = true;
        cancelled_rep.summary = "Cache verification cancelled.";
        snap_linux::apply_cache_verify_result(model, cancelled_rep);
        CHECK(model.cache_status.ok);
        CHECK(!model.cache_status.full_content_verified);
        CHECK(!model.status_is_error);
        CHECK(model.status_msg.find("cancelled") != std::string::npos);
    }

    // 4b. Failed full verification -> ok == false, full_content_verified == false, Play disabled
    snap_linux::apply_cache_verify_result(model, full_mut);
    CHECK(!model.cache_status.ok);
    CHECK(!model.cache_status.full_content_verified);
    CHECK(model.status_is_error);
    CHECK(!snap_linux::evaluate_launcher_health(model.cfg, &model.cache_status, true).ready_to_launch);

    // 4c. Cancelled verification after an explicit failure must NOT clear the failure
    {
        snap_linux::CacheVerifyReport cancelled_rep;
        cancelled_rep.ok = false;
        cancelled_rep.cancelled = true;
        cancelled_rep.has_active = true;
        snap_linux::apply_cache_verify_result(model, cancelled_rep);
        CHECK(!model.cache_status.ok);
        CHECK(!model.cache_status.full_content_verified);
    }

    // 4d. Navigating away and back to Ready while failed must preserve the explicit failure
    snap_linux::refresh_cache_status_after_navigation(model, vt);
    CHECK(!model.cache_status.ok);
    CHECK(!model.cache_status.full_content_verified);

    // Restore original RomFS content and apply successful full verification
    write_dummy_file(rom_a);
    fs::last_write_time(rom_a, orig_mtime);
    const auto full_ok = snap_linux::verify_active_cache(cache_dir.string(), vt);
    CHECK(full_ok.ok && full_ok.full_content_verified);
    snap_linux::apply_cache_verify_result(model, full_ok);
    CHECK(model.cache_status.ok);
    CHECK(model.cache_status.full_content_verified);
    CHECK(!model.status_is_error);
    CHECK(snap_linux::evaluate_launcher_health(model.cfg, &model.cache_status, true).ready_to_launch);

    // 5a. Navigating away and back to Ready with unchanged active cache retains full_content_verified == true
    snap_linux::refresh_cache_status_after_navigation(model, vt);
    CHECK(model.cache_status.ok);
    CHECK(model.cache_status.full_content_verified);

    // 5b. Navigating away and back to Ready when metadata-only stays full_content_verified == false
    model.cache_status = reused_status;
    CHECK(!model.cache_status.full_content_verified);
    snap_linux::refresh_cache_status_after_navigation(model, vt);
    CHECK(model.cache_status.ok);
    CHECK(!model.cache_status.full_content_verified);

    // 5c. Navigating away and back to Ready when active cache identity changed clears full_content_verified
    model.cache_status = full_ok;
    CHECK(model.cache_status.full_content_verified);
    model.cache_status.active.romfs_content_sha256 = "0000000000000000000000000000000000000000000000000000000000000000";
    snap_linux::refresh_cache_status_after_navigation(model, vt);
    CHECK(model.cache_status.ok);
    CHECK(!model.cache_status.full_content_verified);
}

} // namespace

int main(int argc, char **argv) {
    std::string screenshot_dir;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--dump-screenshots") == 0) {
            screenshot_dir = argv[i + 1];
        }
    }
    if (!screenshot_dir.empty()) {
        std::error_code ec;
        fs::create_directories(screenshot_dir, ec);
    }

    const fs::path base = fs::temp_directory_path() / "snap_launcher_gui_test";
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base, ec);

    test_health_and_validation(base);
    test_path_shortening();
    test_responsive_layouts();
    test_headless_render_and_interactions(base, screenshot_dir);
    test_real_cache_tamper_and_rebuild_ui(base);
    test_n1_truthful_verification_status(base);

    fs::remove_all(base, ec);
    std::printf("launcher_gui_linux_test: %d checks, %d failures\n", g_checks.load(), g_fail.load());
    return g_fail.load() ? 1 : 0;
}
