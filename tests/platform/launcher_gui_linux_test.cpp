// SPDX-License-Identifier: MIT
// Automated unit + headless SDL3/ImGui rendering and interaction tests for the Linux GUI launcher.
#include "linux/launcher_config_linux.h"
#include "linux/launcher_gui_linux.h"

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

    // 2. 5120x1440 ultrawide render
    {
        HeadlessImGui ui;
        CHECK(ui.init(5120, 1440));
        ui.render_frame(ready_model, false);
        ui.render_frame(ready_model, true);
        if (!screenshot_dir.empty()) {
            CHECK(ui.save_bmp(fs::path(screenshot_dir) / "launcher-5120x1440-ultrawide.bmp"));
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
            snap_linux::LauncherUiModel wm;
            wm.screen = snap_linux::LauncherScreen::Welcome;
            wm.version_badge = ready_model.version_badge;
            wm.cache_root = ready_model.cache_root;
            ui.render_frame(wm, false);
            ui.render_frame(wm, true);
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

    fs::remove_all(base, ec);
    std::printf("launcher_gui_linux_test: %d checks, %d failures\n", g_checks.load(), g_fail.load());
    return g_fail.load() ? 1 : 0;
}
