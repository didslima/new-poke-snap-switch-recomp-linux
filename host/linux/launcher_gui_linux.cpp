// SPDX-License-Identifier: MIT
#include "launcher_gui_linux.h"
#include "launcher_config_linux.h"

#include <SDL3/SDL.h>
#include "imgui.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace snap_linux {

namespace {

// Lental Studio Dark palette (inspired by New Pokemon Snap and docs/logo/snap-recomp-logo.svg).
constexpr ImVec4 kColCardBg         = ImVec4(0.071f, 0.110f, 0.145f, 1.00f); // #121C25
constexpr ImVec4 kColRowBg          = ImVec4(0.090f, 0.141f, 0.188f, 1.00f); // #172430
constexpr ImVec4 kColRowHoverBg     = ImVec4(0.110f, 0.173f, 0.227f, 1.00f); // #1C2C3A
constexpr ImVec4 kColInputBg        = ImVec4(0.059f, 0.094f, 0.125f, 1.00f); // #0F1820
constexpr ImVec4 kColBorderSubtle   = ImVec4(0.133f, 0.208f, 0.271f, 1.00f); // #223545
constexpr ImVec4 kColBorderRow      = ImVec4(0.153f, 0.235f, 0.302f, 1.00f); // #273C4D
constexpr ImVec4 kColTextPrimary    = ImVec4(0.945f, 0.961f, 0.973f, 1.00f); // #F1F5F8
constexpr ImVec4 kColTextSecondary  = ImVec4(0.608f, 0.698f, 0.753f, 1.00f); // #9BB2C0
constexpr ImVec4 kColTextMuted      = ImVec4(0.451f, 0.549f, 0.612f, 1.00f); // #738C9C
constexpr ImVec4 kColTextDarkInk    = ImVec4(0.055f, 0.082f, 0.106f, 1.00f); // #0E151B

constexpr ImVec4 kColAccentGold     = ImVec4(0.914f, 0.663f, 0.227f, 1.00f); // #E9A93A
constexpr ImVec4 kColAccentGoldHov  = ImVec4(0.957f, 0.725f, 0.306f, 1.00f); // #F4B94E
constexpr ImVec4 kColAccentGoldAct  = ImVec4(0.816f, 0.573f, 0.153f, 1.00f); // #D09227
constexpr ImVec4 kColAccentTeal     = ImVec4(0.169f, 0.557f, 0.620f, 1.00f); // #2B8E9E
constexpr ImVec4 kColAccentTealHov  = ImVec4(0.208f, 0.639f, 0.710f, 1.00f); // #35A3B5
constexpr ImVec4 kColAccentTealAct  = ImVec4(0.137f, 0.463f, 0.522f, 1.00f); // #237685

constexpr ImVec4 kColValidText      = ImVec4(0.275f, 0.855f, 0.545f, 1.00f); // #46DA8B
constexpr ImVec4 kColValidBg        = ImVec4(0.180f, 0.769f, 0.463f, 0.14f);
constexpr ImVec4 kColValidBorder    = ImVec4(0.275f, 0.855f, 0.545f, 0.40f);

constexpr ImVec4 kColMissingText    = ImVec4(0.957f, 0.737f, 0.361f, 1.00f); // #F4BC5C
constexpr ImVec4 kColMissingBg      = ImVec4(0.949f, 0.702f, 0.298f, 0.14f);
constexpr ImVec4 kColMissingBorder  = ImVec4(0.957f, 0.737f, 0.361f, 0.42f);

constexpr ImVec4 kColInvalidText    = ImVec4(0.961f, 0.447f, 0.404f, 1.00f); // #F57267
constexpr ImVec4 kColInvalidBg      = ImVec4(0.933f, 0.376f, 0.333f, 0.16f);
constexpr ImVec4 kColInvalidBorder  = ImVec4(0.961f, 0.447f, 0.404f, 0.46f);

enum class PickerTarget {
    None = 0,
    SourceDir,
    KeysFile,
    MainElf,
    SdkElf,
    MainLib,
    SdkLib,
    Romfs,
    DataDir,
};

struct PickerState {
    std::mutex mu;
    bool pending = false;
    PickerTarget target = PickerTarget::None;
    std::string chosen_path;
    std::string error;
};

struct DialogCallbackCtx {
    std::shared_ptr<PickerState> state;
};

void SDLCALL on_dialog_done(void *userdata, const char *const *filelist, int /*filter*/) {
    std::unique_ptr<DialogCallbackCtx> ctx(static_cast<DialogCallbackCtx *>(userdata));
    if (!ctx || !ctx->state) return;
    std::lock_guard<std::mutex> lk(ctx->state->mu);
    if (!filelist) {
        const char *sdl_err = SDL_GetError();
        ctx->state->error = (sdl_err && *sdl_err) ? sdl_err : "File dialog failed.";
    } else if (filelist[0] && *filelist[0]) {
        ctx->state->chosen_path = filelist[0];
        ctx->state->error.clear();
    }
    ctx->state->pending = false;
}

std::string resolve_self_exe_path(const std::string &argv0) {
    char buf[4096] = {};
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        return std::string(buf);
    }
    return argv0;
}

std::string resolve_bundled_icon_path(const std::string &self_exe) {
    if (self_exe.empty()) return {};
    std::error_code ec;
    const fs::path bin_dir = fs::path(self_exe).parent_path();
    const fs::path cand = bin_dir.parent_path() / "share" / "icons" / "hicolor" / "256x256" / "apps" / "new-pokemon-snap-recomp.png";
    if (fs::is_regular_file(cand, ec) && !ec) return cand.string();
    return {};
}

std::string build_version_badge() {
#if defined(SNAP_VERSION) && defined(SNAP_LINUX_PORT_VERSION)
    return std::string("v") + SNAP_VERSION + "  |  " + SNAP_LINUX_PORT_VERSION;
#elif defined(SNAP_VERSION)
    return std::string("v") + SNAP_VERSION + " (Linux)";
#else
    return "Linux Development Build";
#endif
}

ImGuiKey sdl_key_to_imgui(SDL_Keycode key) {
    switch (key) {
        case SDLK_TAB: return ImGuiKey_Tab;
        case SDLK_LEFT: return ImGuiKey_LeftArrow;
        case SDLK_RIGHT: return ImGuiKey_RightArrow;
        case SDLK_UP: return ImGuiKey_UpArrow;
        case SDLK_DOWN: return ImGuiKey_DownArrow;
        case SDLK_PAGEUP: return ImGuiKey_PageUp;
        case SDLK_PAGEDOWN: return ImGuiKey_PageDown;
        case SDLK_HOME: return ImGuiKey_Home;
        case SDLK_END: return ImGuiKey_End;
        case SDLK_INSERT: return ImGuiKey_Insert;
        case SDLK_DELETE: return ImGuiKey_Delete;
        case SDLK_BACKSPACE: return ImGuiKey_Backspace;
        case SDLK_SPACE: return ImGuiKey_Space;
        case SDLK_RETURN:
        case SDLK_KP_ENTER: return ImGuiKey_Enter;
        case SDLK_ESCAPE: return ImGuiKey_Escape;
        case SDLK_A: return ImGuiKey_A;
        case SDLK_C: return ImGuiKey_C;
        case SDLK_V: return ImGuiKey_V;
        case SDLK_X: return ImGuiKey_X;
        case SDLK_Y: return ImGuiKey_Y;
        case SDLK_Z: return ImGuiKey_Z;
        default: return ImGuiKey_None;
    }
}

void copy_to_buf(const std::string &src, std::array<char, 1024> &dst) {
    dst.fill('\0');
    const size_t n = std::min(src.size(), dst.size() - 1);
    std::memcpy(dst.data(), src.data(), n);
}

struct ResolutionPreset {
    const char *label;
    int w;
    int h;
};

constexpr ResolutionPreset kResPresets[] = {
    {"1280 \xC3\x97 720 (HD)", 1280, 720},
    {"1920 \xC3\x97 1080 (Full HD)", 1920, 1080},
    {"2560 \xC3\x97 1440 (QHD)", 2560, 1440},
    {"3440 \xC3\x97 1440 (Ultrawide 21:9)", 3440, 1440},
    {"3840 \xC3\x97 2160 (4K UHD)", 3840, 2160},
    {"5120 \xC3\x97 1440 (Super Ultrawide 32:9)", 5120, 1440},
    {"Custom", 0, 0},
};

int match_res_preset(int w, int h) {
    for (int i = 0; i < 6; ++i) {
        if (kResPresets[i].w == w && kResPresets[i].h == h) return i;
    }
    return 6;
}

ComponentHealth check_regular_file_health(const std::string &path) {
    if (path.empty()) return ComponentHealth::Missing;
    return is_valid_regular_file(path) ? ComponentHealth::Valid : ComponentHealth::Invalid;
}

ComponentHealth check_romfs_health(const std::string &path) {
    if (path.empty()) return ComponentHealth::Missing;
    return is_valid_romfs_dir(path) ? ComponentHealth::Valid : ComponentHealth::Invalid;
}

ComponentHealth check_data_dir_health(const std::string &path) {
    if (path.empty()) return ComponentHealth::Missing;
    std::error_code ec;
    const fs::path p(path);
    if (fs::exists(p, ec) && !ec) {
        if (!fs::is_directory(p, ec) || ec) return ComponentHealth::Invalid;
        if (::access(p.c_str(), R_OK | W_OK | X_OK) != 0) return ComponentHealth::Invalid;
        return ComponentHealth::Valid;
    }
    fs::path cur = p.parent_path();
    while (!cur.empty() && cur != cur.parent_path()) {
        if (fs::exists(cur, ec) && !ec) {
            return (fs::is_directory(cur, ec) && !ec) ? ComponentHealth::Valid : ComponentHealth::Invalid;
        }
        cur = cur.parent_path();
    }
    return ComponentHealth::Valid;
}

struct FontFamilyPair {
    const char *regular;
    const char *bold;
};

bool find_font_family_pair(std::string &regular_out, std::string &bold_out) {
    static constexpr FontFamilyPair kFamilies[] = {
        {"/usr/share/fonts/inter/Inter-Regular.ttf", "/usr/share/fonts/inter/Inter-SemiBold.ttf"},
        {"/usr/share/fonts/inter/Inter-Regular.ttf", "/usr/share/fonts/inter/Inter-Bold.ttf"},
        {"/usr/share/fonts/google-noto/NotoSans-Regular.ttf", "/usr/share/fonts/google-noto/NotoSans-Bold.ttf"},
        {"/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf", "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf"},
        {"/usr/share/fonts/noto/NotoSans-Regular.ttf", "/usr/share/fonts/noto/NotoSans-Bold.ttf"},
        {"/usr/share/fonts/liberation-sans/LiberationSans-Regular.ttf", "/usr/share/fonts/liberation-sans/LiberationSans-Bold.ttf"},
        {"/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf", "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf"},
        {"/usr/share/fonts/truetype/liberation2/LiberationSans-Regular.ttf", "/usr/share/fonts/truetype/liberation2/LiberationSans-Bold.ttf"},
        {"/usr/share/fonts/truetype/ubuntu/Ubuntu-R.ttf", "/usr/share/fonts/truetype/ubuntu/Ubuntu-B.ttf"},
        {"/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf"},
        {"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"},
        {"/usr/share/fonts/abattis-cantarell-fonts/Cantarell-Regular.otf", "/usr/share/fonts/abattis-cantarell-fonts/Cantarell-Bold.otf"},
        {"/usr/share/fonts/adwaita-sans-fonts/AdwaitaSans-Regular.ttf", "/usr/share/fonts/adwaita-sans-fonts/AdwaitaSans-Regular.ttf"},
    };
    std::error_code ec;
    for (const auto &fam : kFamilies) {
        if (fs::is_regular_file(fam.regular, ec) && !ec && ::access(fam.regular, R_OK) == 0) {
            regular_out = fam.regular;
            if (fs::is_regular_file(fam.bold, ec) && !ec && ::access(fam.bold, R_OK) == 0) {
                bold_out = fam.bold;
            } else {
                bold_out = regular_out;
            }
            return true;
        }
    }
    return false;
}

void draw_canvas_backdrop(ImDrawList *bg, float win_w, float win_h, const LauncherLayout &lay) {
    bg->AddRectFilledMultiColor(
        ImVec2(0.0f, 0.0f),
        ImVec2(win_w, win_h),
        IM_COL32(11, 18, 25, 255),
        IM_COL32(14, 24, 33, 255),
        IM_COL32(10, 16, 22, 255),
        IM_COL32(12, 19, 26, 255));

    const float side_space = lay.shell_x;
    if (side_space > 56.0f) {
        const ImU32 reticle_col = IM_COL32(43, 142, 158, 28);
        const ImU32 reticle_gold = IM_COL32(233, 169, 58, 26);
        const float m = 22.0f;
        const float arm = 26.0f;
        bg->AddLine(ImVec2(m, m), ImVec2(m + arm, m), reticle_col, 1.5f);
        bg->AddLine(ImVec2(m, m), ImVec2(m, m + arm), reticle_col, 1.5f);
        bg->AddLine(ImVec2(win_w - m, m), ImVec2(win_w - m - arm, m), reticle_col, 1.5f);
        bg->AddLine(ImVec2(win_w - m, m), ImVec2(win_w - m, m + arm), reticle_col, 1.5f);
        bg->AddLine(ImVec2(m, win_h - m), ImVec2(m + arm, win_h - m), reticle_gold, 1.5f);
        bg->AddLine(ImVec2(m, win_h - m), ImVec2(m, win_h - m - arm), reticle_gold, 1.5f);
        bg->AddLine(ImVec2(win_w - m, win_h - m), ImVec2(win_w - m - arm, win_h - m), reticle_gold, 1.5f);
        bg->AddLine(ImVec2(win_w - m, win_h - m), ImVec2(win_w - m, win_h - m - arm), reticle_gold, 1.5f);

        const float ring_r = std::min(220.0f, side_space * 0.45f);
        bg->AddCircle(ImVec2(side_space * 0.35f, win_h * 0.5f), ring_r, IM_COL32(43, 142, 158, 16), 48, 1.0f);
        bg->AddCircle(ImVec2(win_w - side_space * 0.35f, win_h * 0.5f), ring_r, IM_COL32(233, 169, 58, 14), 48, 1.0f);
    }
}

void draw_snap_aperture_emblem(ImDrawList *dl, ImVec2 center, float radius) {
    dl->AddCircleFilled(center, radius, IM_COL32(19, 32, 43, 255), 36);
    dl->AddCircle(center, radius, IM_COL32(55, 118, 133, 200), 36, 1.8f);
    dl->AddCircle(center, radius * 0.72f, IM_COL32(43, 142, 158, 180), 32, 1.4f);

    const float r_in = radius * 0.36f;
    const float r_out = radius * 0.68f;
    for (int i = 0; i < 6; ++i) {
        const float a = static_cast<float>(i) * 1.04719755f - 0.52359878f;
        const ImVec2 p0(center.x + std::cos(a) * r_in, center.y + std::sin(a) * r_in);
        const ImVec2 p1(center.x + std::cos(a + 0.52f) * r_out, center.y + std::sin(a + 0.52f) * r_out);
        dl->AddLine(p0, p1, IM_COL32(233, 169, 58, 165), 1.4f);
    }

    dl->AddCircleFilled(center, radius * 0.32f, IM_COL32(233, 169, 58, 245), 24);
    dl->AddCircleFilled(center, radius * 0.14f, IM_COL32(15, 24, 32, 255), 18);
    dl->AddCircleFilled(ImVec2(center.x - radius * 0.08f, center.y - radius * 0.08f),
                        radius * 0.055f, IM_COL32(255, 245, 224, 230), 12);

    const float c = radius * 0.88f;
    const float k = radius * 0.28f;
    const ImU32 brk = IM_COL32(232, 105, 84, 200);
    dl->AddLine(ImVec2(center.x - c, center.y - c), ImVec2(center.x - c + k, center.y - c), brk, 1.6f);
    dl->AddLine(ImVec2(center.x - c, center.y - c), ImVec2(center.x - c, center.y - c + k), brk, 1.6f);
    dl->AddLine(ImVec2(center.x + c, center.y + c), ImVec2(center.x + c - k, center.y + c), brk, 1.6f);
    dl->AddLine(ImVec2(center.x + c, center.y + c), ImVec2(center.x + c, center.y + c - k), brk, 1.6f);
}

void health_visuals(ComponentHealth h, const char *&label, ImVec4 &text_col, ImVec4 &bg_col, ImVec4 &border_col) {
    switch (h) {
        case ComponentHealth::Valid:
            label = "Valid";
            text_col = kColValidText;
            bg_col = kColValidBg;
            border_col = kColValidBorder;
            break;
        case ComponentHealth::Missing:
            label = "Missing";
            text_col = kColMissingText;
            bg_col = kColMissingBg;
            border_col = kColMissingBorder;
            break;
        case ComponentHealth::Invalid:
            label = "Invalid";
            text_col = kColInvalidText;
            bg_col = kColInvalidBg;
            border_col = kColInvalidBorder;
            break;
    }
}

void stage_visuals(PrepStageStatus st, const char *&label, ImVec4 &text_col, ImVec4 &bg_col, ImVec4 &border_col) {
    switch (st) {
        case PrepStageStatus::Pending:
            label = "Pending";
            text_col = kColTextSecondary;
            bg_col = ImVec4(0.11f, 0.17f, 0.22f, 0.70f);
            border_col = kColBorderRow;
            break;
        case PrepStageStatus::Cached:
            label = "Cached";
            text_col = kColAccentTealHov;
            bg_col = ImVec4(0.17f, 0.56f, 0.62f, 0.18f);
            border_col = ImVec4(0.21f, 0.64f, 0.71f, 0.45f);
            break;
        case PrepStageStatus::Running:
            label = "Running";
            text_col = kColAccentGold;
            bg_col = kColMissingBg;
            border_col = kColMissingBorder;
            break;
        case PrepStageStatus::Done:
            label = "Done";
            text_col = kColValidText;
            bg_col = kColValidBg;
            border_col = kColValidBorder;
            break;
        case PrepStageStatus::Failed:
            label = "Failed";
            text_col = kColInvalidText;
            bg_col = kColInvalidBg;
            border_col = kColInvalidBorder;
            break;
        case PrepStageStatus::Cancelled:
            label = "Cancelled";
            text_col = kColMissingText;
            bg_col = kColMissingBg;
            border_col = kColMissingBorder;
            break;
        case PrepStageStatus::Skipped:
            label = "Skipped";
            text_col = kColTextMuted;
            bg_col = ImVec4(0.09f, 0.14f, 0.18f, 0.60f);
            border_col = kColBorderSubtle;
            break;
    }
}

float calc_status_pill_width(const char *label, ImFont *small_font) {
    if (small_font) ImGui::PushFont(small_font);
    const ImVec2 ts = ImGui::CalcTextSize(label);
    if (small_font) ImGui::PopFont();
    return ts.x + 28.0f;
}

void draw_status_pill(ImDrawList *dl, ImVec2 pos, const char *label,
                      const ImVec4 &text_col, const ImVec4 &bg_col, const ImVec4 &border_col,
                      ImFont *small_font) {
    if (small_font) ImGui::PushFont(small_font);
    const ImVec2 ts = ImGui::CalcTextSize(label);
    const float h = 22.0f;
    const float w = ts.x + 28.0f;
    const ImVec2 p1(pos.x + w, pos.y + h);
    dl->AddRectFilled(pos, p1, ImGui::ColorConvertFloat4ToU32(bg_col), 11.0f);
    dl->AddRect(pos, p1, ImGui::ColorConvertFloat4ToU32(border_col), 11.0f, 0, 1.0f);
    dl->AddCircleFilled(ImVec2(pos.x + 11.0f, pos.y + h * 0.5f), 3.3f, ImGui::ColorConvertFloat4ToU32(text_col), 12);
    dl->AddText(ImVec2(pos.x + 20.0f, pos.y + (h - ts.y) * 0.5f), ImGui::ColorConvertFloat4ToU32(text_col), label);
    if (small_font) ImGui::PopFont();
}

void draw_progress_bar_custom(float width, float height, float frac, const ImVec4 &fill_col) {
    const ImVec2 bp0 = ImGui::GetCursorScreenPos();
    const ImVec2 bp1(bp0.x + width, bp0.y + height);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(bp0, bp1, ImGui::ColorConvertFloat4ToU32(kColInputBg), height * 0.5f);
    dl->AddRect(bp0, bp1, ImGui::ColorConvertFloat4ToU32(kColBorderSubtle), height * 0.5f, 0, 1.0f);
    const float clamped = std::clamp(frac, 0.0f, 1.0f);
    if (clamped > 0.0f) {
        const float fw = std::max(height, width * clamped);
        dl->AddRectFilled(bp0, ImVec2(std::min(bp1.x, bp0.x + fw), bp1.y),
                          ImGui::ColorConvertFloat4ToU32(fill_col), height * 0.5f);
    }
    ImGui::Dummy(ImVec2(width, height + 4.0f));
}

bool draw_primary_gold_button(const char *label, ImVec2 size, bool enabled, ImFont *font) {
    bool clicked = false;
    ImGui::BeginDisabled(!enabled);
    if (font) ImGui::PushFont(font);
    if (enabled) {
        ImGui::PushStyleColor(ImGuiCol_Button, kColAccentGold);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColAccentGoldHov);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, kColAccentGoldAct);
        ImGui::PushStyleColor(ImGuiCol_Text, kColTextDarkInk);
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.98f, 0.80f, 0.42f, 0.70f));
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.141f, 0.192f, 0.235f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.141f, 0.192f, 0.235f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.141f, 0.192f, 0.235f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_Text, kColTextMuted);
        ImGui::PushStyleColor(ImGuiCol_Border, kColBorderSubtle);
    }
    clicked = ImGui::Button(label, size);
    ImGui::PopStyleColor(5);
    if (font) ImGui::PopFont();
    ImGui::EndDisabled();
    return clicked;
}

bool draw_teal_button(const char *label, ImVec2 size, bool enabled, ImFont *font) {
    bool clicked = false;
    ImGui::BeginDisabled(!enabled);
    if (font) ImGui::PushFont(font);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.118f, 0.251f, 0.302f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColAccentTeal);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, kColAccentTealAct);
    ImGui::PushStyleColor(ImGuiCol_Text, kColTextPrimary);
    clicked = ImGui::Button(label, size);
    ImGui::PopStyleColor(4);
    if (font) ImGui::PopFont();
    ImGui::EndDisabled();
    return clicked;
}

void draw_wizard_stepper(int active_step, const LauncherFonts &fonts) {
    static const char *kSteps[] = {"1. Source", "2. Validate", "3. Cache Plan", "4. Prepare"};
    if (fonts.small) ImGui::PushFont(fonts.small);
    for (int i = 0; i < 4; ++i) {
        if (i > 0) {
            ImGui::SameLine(0.0f, 10.0f);
            ImGui::TextColored(kColTextMuted, "\xE2\x80\xBA");
            ImGui::SameLine(0.0f, 10.0f);
        }
        const ImVec4 col = (i < active_step)
                               ? kColValidText
                               : (i == active_step ? kColAccentGold : kColTextMuted);
        ImGui::TextColored(col, "%s", kSteps[i]);
    }
    if (fonts.small) ImGui::PopFont();
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
}

int spawn_and_wait_game(const std::string &self_exe, const LauncherConfig &cfg, std::string &err_out) {
    err_out.clear();
    const std::vector<std::string> args = build_launch_cli_args(self_exe, cfg);
    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (const std::string &a : args) {
        argv.push_back(const_cast<char *>(a.c_str()));
    }
    argv.push_back(nullptr);

    std::fflush(nullptr);
    const pid_t pid = ::fork();
    if (pid < 0) {
        err_out = std::string("Failed to start game process: ") + std::strerror(errno);
        return -1;
    }
    if (pid == 0) {
        ::execv(self_exe.c_str(), argv.data());
        std::fprintf(stderr, "snap_boot_linux: execv('%s') failed: %s\n", self_exe.c_str(), std::strerror(errno));
        _exit(127);
    }

    int st = 0;
    while (::waitpid(pid, &st, 0) < 0) {
        if (errno == EINTR) continue;
        err_out = std::string("Failed waiting for game process: ") + std::strerror(errno);
        return -1;
    }
    if (WIFEXITED(st)) {
        const int rc = WEXITSTATUS(st);
        if (rc != 0) err_out = "Game exited with status code " + std::to_string(rc) + ".";
        return rc;
    }
    if (WIFSIGNALED(st)) {
        const int sig = WTERMSIG(st);
        err_out = "Game terminated by signal " + std::to_string(sig) + ".";
        return 128 + sig;
    }
    return 1;
}

void apply_active_cache_to_config(LauncherConfig &cfg, const ActiveCacheManifest &m, const std::string &cache_root) {
    cfg.config_version = 2;
    cfg.setup_mode = "cache";
    cfg.source_kind = m.source_kind;
    cfg.source_dir = m.source_dir;
    cfg.cache_root = cache_root;
    cfg.main_elf = m.main_elf;
    cfg.sdk_elf = m.sdk_elf;
    cfg.main_lib.clear();
    cfg.sdk_lib.clear();
    cfg.romfs = m.romfs;
    if (cfg.data_dir.empty()) cfg.data_dir = default_data_dir();
}

} // namespace

void LauncherUiModel::sync_buffers_from_cfg() {
    copy_to_buf(cfg.main_elf, main_elf_buf);
    copy_to_buf(cfg.sdk_elf, sdk_elf_buf);
    copy_to_buf(cfg.main_lib, main_lib_buf);
    copy_to_buf(cfg.sdk_lib, sdk_lib_buf);
    copy_to_buf(cfg.romfs, romfs_buf);
    copy_to_buf(cfg.data_dir, data_dir_buf);
}

LauncherHealthSummary evaluate_launcher_health(const LauncherConfig &cfg,
                                               const CacheVerifyReport *cache_status,
                                               bool builtin_aot_linked) {
    LauncherHealthSummary out;
    out.main_elf = check_regular_file_health(cfg.main_elf);
    out.sdk_elf  = check_regular_file_health(cfg.sdk_elf);
    out.main_lib = check_regular_file_health(cfg.main_lib);
    out.sdk_lib  = check_regular_file_health(cfg.sdk_lib);
    out.romfs    = check_romfs_health(cfg.romfs);
    out.data_dir = check_data_dir_health(cfg.data_dir);

    const bool managed_cache_mode = (cfg.setup_mode == "cache");
    const bool explicit_cache_ok = (cache_status != nullptr && cache_status->ok && cfg.setup_mode != "legacy");
    const bool explicit_cache_failed = (cache_status != nullptr && !cache_status->ok &&
                                        (managed_cache_mode || (cache_status->has_active && cfg.setup_mode != "legacy")));

    if (managed_cache_mode || explicit_cache_ok || explicit_cache_failed) {
        out.using_managed_cache = true;
        out.total_count = 3;
        int ok_cnt = 0;
        if (out.main_elf == ComponentHealth::Valid) ++ok_cnt;
        if (out.sdk_elf == ComponentHealth::Valid) ++ok_cnt;
        if (out.romfs == ComponentHealth::Valid) ++ok_cnt;
        out.configured_count = ok_cnt;

        // An explicit cache verification failure is authoritative and must never be
        // overridden by file-path existence alone.
        if (cache_status && !cache_status->ok) {
            out.cache_verification_failed = true;
            out.ready_to_launch = false;
            if (!cache_status->summary.empty()) {
                out.summary_error = cache_status->summary;
            } else if (!cache_status->problems.empty()) {
                out.summary_error = cache_status->problems.front();
            } else {
                out.summary_error = "Preparation cache verification failed. Verify or rebuild the cache before launching.";
            }
            return out;
        }
        if (!cache_status) {
            out.cache_verification_failed = true;
            out.ready_to_launch = false;
            out.summary_error = "Preparation cache has not been verified yet.";
            return out;
        }
        out.ready_to_launch = validate_cached_launch_paths(cfg, &out.summary_error);
        return out;
    }

    int ok_cnt = 0;
    if (out.main_elf == ComponentHealth::Valid) ++ok_cnt;
    if (out.sdk_elf  == ComponentHealth::Valid) ++ok_cnt;
    if (out.main_lib == ComponentHealth::Valid) ++ok_cnt;
    if (out.sdk_lib  == ComponentHealth::Valid) ++ok_cnt;
    if (out.romfs    == ComponentHealth::Valid) ++ok_cnt;
    if (out.data_dir == ComponentHealth::Valid) ++ok_cnt;
    out.configured_count = ok_cnt;
    out.total_count = 6;

    if (builtin_aot_linked) {
        // When built-in AOT is linked, libsnap_main.a / libsnap_sdk.a are optional when left empty,
        // but if explicitly specified they must point to valid regular files.
        const bool base_ok = validate_cached_launch_paths(cfg, &out.summary_error);
        const bool mlib_bad = !cfg.main_lib.empty() && out.main_lib != ComponentHealth::Valid;
        const bool slib_bad = !cfg.sdk_lib.empty() && out.sdk_lib != ComponentHealth::Valid;
        if (base_ok && (mlib_bad || slib_bad)) {
            out.summary_error = "Optional AOT library path is invalid (clear it to use built-in AOT or select a valid .a file).";
        }
        out.ready_to_launch = base_ok && !mlib_bad && !slib_bad;
        return out;
    }

    const ComponentStatus st = validate_launcher_config(cfg, &out.summary_error);
    out.ready_to_launch = st.all_ok();
    return out;
}

LauncherScreen determine_initial_screen(const LauncherConfig &cfg,
                                        const CacheVerifyReport &cache_status,
                                        bool builtin_aot_linked) {
    const LauncherHealthSummary h = evaluate_launcher_health(cfg, &cache_status, builtin_aot_linked);
    if (h.ready_to_launch) {
        return LauncherScreen::Ready;
    }
    if (h.cache_verification_failed && (cache_status.has_active || cfg.setup_mode == "cache")) {
        return LauncherScreen::CacheManager;
    }
    return LauncherScreen::Welcome;
}

static bool same_active_cache_identity(const ActiveCacheManifest &a, const ActiveCacheManifest &b) {
    return !a.verify_key.empty() &&
           a.verify_key == b.verify_key &&
           a.elf_key == b.elf_key &&
           a.extract_key == b.extract_key &&
           a.romfs_content_sha256 == b.romfs_content_sha256 &&
           a.main_elf_sha256 == b.main_elf_sha256 &&
           a.sdk_elf_sha256 == b.sdk_elf_sha256;
}

CacheVerifyReport resolve_post_prep_cache_status(const std::string &cache_root,
                                                 const PrepProgressSnapshot &prep,
                                                 const VersionTable &table) {
    CacheVerifyReport rep = prelaunch_check_active_cache(cache_root, table);
    if (rep.ok && prep.full_content_hashed) {
        rep.full_content_verified = true;
        rep.summary = std::string("Full content integrity verified during preparation (") +
                      rep.active.game_version + ", " +
                      std::to_string(rep.active.romfs_file_count) + " RomFS files hashed, " +
                      format_bytes_human(rep.total_cache_bytes) + ").";
    } else if (rep.ok) {
        rep.full_content_verified = false;
        rep.summary = std::string("Matches manifest recorded at preparation (") +
                      rep.active.game_version + ", cached verification stage reused, " +
                      format_bytes_human(rep.total_cache_bytes) + ").";
    }
    return rep;
}

void apply_cache_verify_result(LauncherUiModel &model, CacheVerifyReport crep) {
    if (crep.cancelled) {
        model.status_msg = "Full content check cancelled.";
        model.status_is_error = false;
        return;
    }
    model.cache_status = std::move(crep);
    model.status_msg = model.cache_status.summary;
    model.status_is_error = !model.cache_status.ok;
}

void refresh_cache_status_after_navigation(LauncherUiModel &model, const VersionTable &table) {
    // Preserve an explicit cache verification failure rather than masking it with a quick metadata check.
    if (model.cache_status.has_active && !model.cache_status.ok) {
        return;
    }
    const CacheVerifyReport prev = model.cache_status;
    CacheVerifyReport fresh = fast_check_active_cache(model.cache_root, table);
    if (fresh.ok && prev.ok && prev.full_content_verified &&
        same_active_cache_identity(prev.active, fresh.active)) {
        fresh.full_content_verified = true;
        fresh.summary = prev.summary;
    }
    model.cache_status = std::move(fresh);
}

std::string shorten_path_for_display(const std::string &path, size_t max_chars) {
    if (path.empty()) return {};
    std::string display = path;
    const char *home_env = std::getenv("HOME");
    if (home_env && *home_env) {
        const std::string home(home_env);
        if (display == home) {
            display = "~";
        } else if (display.size() > home.size() &&
                   display.compare(0, home.size(), home) == 0 &&
                   display[home.size()] == '/') {
            display = "~" + display.substr(home.size());
        }
    }
    if (display.size() <= max_chars || max_chars < 12) return display;

    const fs::path p(display);
    const std::string fname = p.filename().string();
    const std::string parent = p.parent_path().filename().string();
    std::string tail = fname;
    if (!parent.empty() && parent != "/" && parent != "~" && (parent.size() + 1 + fname.size() + 6) <= max_chars) {
        tail = parent + "/" + fname;
    }
    const std::string prefix = (display.rfind("~/", 0) == 0) ? "~/" : "/";
    const std::string ell = "\xE2\x80\xA6/";
    if (prefix.size() + ell.size() + tail.size() <= max_chars) {
        return prefix + ell + tail;
    }
    const size_t keep = max_chars > 3 ? (max_chars - 3) : 1;
    return "\xE2\x80\xA6" + display.substr(display.size() - keep);
}

LauncherLayout compute_launcher_layout(float win_w, float win_h) {
    LauncherLayout lay;
    const float w = std::max(320.0f, win_w);
    const float h = std::max(240.0f, win_h);

    lay.outer_pad_x = (w >= 1200.0f) ? 32.0f : 16.0f;
    lay.outer_pad_y = (h >= 760.0f) ? 26.0f : 14.0f;

    const float max_shell_w = (w >= 2200.0f) ? 1280.0f : 1200.0f;
    const float max_shell_h = 780.0f;
    lay.shell_w = std::min(w - lay.outer_pad_x * 2.0f, max_shell_w);
    lay.shell_h = std::min(h - lay.outer_pad_y * 2.0f, max_shell_h);
    lay.shell_w = std::max(300.0f, lay.shell_w);
    lay.shell_h = std::max(220.0f, lay.shell_h);

    lay.shell_x = std::floor((w - lay.shell_w) * 0.5f);
    lay.shell_y = std::floor((h - lay.shell_h) * 0.5f);

    lay.header_h = (lay.shell_h >= 640.0f) ? 86.0f : 76.0f;
    lay.footer_h = 66.0f;

    lay.two_column = (lay.shell_w >= 860.0f && lay.shell_h >= 540.0f);
    lay.col_gap = 18.0f;
    if (lay.two_column) {
        const float inner = lay.shell_w - lay.col_gap;
        lay.right_col_w = std::clamp(std::floor(inner * 0.37f), 310.0f, 400.0f);
        lay.left_col_w = std::max(440.0f, inner - lay.right_col_w);
    } else {
        lay.left_col_w = lay.shell_w;
        lay.right_col_w = lay.shell_w;
    }
    return lay;
}

void apply_launcher_theme() {
    ImGui::StyleColorsDark();
    ImGuiStyle &s = ImGui::GetStyle();

    s.WindowRounding = 12.0f;
    s.ChildRounding = 12.0f;
    s.FrameRounding = 7.0f;
    s.PopupRounding = 8.0f;
    s.ScrollbarRounding = 8.0f;
    s.GrabRounding = 7.0f;
    s.TabRounding = 7.0f;

    s.WindowBorderSize = 0.0f;
    s.ChildBorderSize = 1.0f;
    s.FrameBorderSize = 1.0f;
    s.PopupBorderSize = 1.0f;

    s.WindowPadding = ImVec2(18.0f, 16.0f);
    s.FramePadding = ImVec2(11.0f, 7.0f);
    s.ItemSpacing = ImVec2(10.0f, 8.0f);
    s.ItemInnerSpacing = ImVec2(8.0f, 6.0f);
    s.ScrollbarSize = 10.0f;

    ImVec4 *c = s.Colors;
    c[ImGuiCol_WindowBg]         = ImVec4(0.047f, 0.075f, 0.098f, 1.00f);
    c[ImGuiCol_ChildBg]          = kColCardBg;
    c[ImGuiCol_PopupBg]          = ImVec4(0.082f, 0.125f, 0.165f, 0.98f);
    c[ImGuiCol_Border]           = kColBorderSubtle;
    c[ImGuiCol_BorderShadow]     = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_Text]             = kColTextPrimary;
    c[ImGuiCol_TextDisabled]     = kColTextMuted;
    c[ImGuiCol_FrameBg]          = kColInputBg;
    c[ImGuiCol_FrameBgHovered]   = ImVec4(0.086f, 0.137f, 0.180f, 1.00f);
    c[ImGuiCol_FrameBgActive]    = ImVec4(0.106f, 0.169f, 0.220f, 1.00f);
    c[ImGuiCol_Button]           = ImVec4(0.118f, 0.180f, 0.235f, 1.00f);
    c[ImGuiCol_ButtonHovered]    = ImVec4(0.153f, 0.235f, 0.306f, 1.00f);
    c[ImGuiCol_ButtonActive]     = ImVec4(0.184f, 0.278f, 0.361f, 1.00f);
    c[ImGuiCol_Header]           = ImVec4(0.125f, 0.204f, 0.267f, 1.00f);
    c[ImGuiCol_HeaderHovered]    = ImVec4(0.169f, 0.278f, 0.353f, 1.00f);
    c[ImGuiCol_HeaderActive]     = kColAccentTeal;
    c[ImGuiCol_CheckMark]        = kColAccentGold;
    c[ImGuiCol_SliderGrab]       = kColAccentTeal;
    c[ImGuiCol_SliderGrabActive] = kColAccentGold;
    c[ImGuiCol_Separator]        = ImVec4(0.145f, 0.224f, 0.290f, 0.90f);
    c[ImGuiCol_ScrollbarBg]      = ImVec4(0.055f, 0.086f, 0.114f, 0.60f);
    c[ImGuiCol_ScrollbarGrab]    = ImVec4(0.180f, 0.271f, 0.345f, 0.85f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.231f, 0.345f, 0.435f, 1.00f);
    c[ImGuiCol_ScrollbarGrabActive]  = kColAccentTeal;
}

LauncherFonts load_launcher_fonts(float dpi_scale) {
    LauncherFonts fonts{};
    ImGuiIO &io = ImGui::GetIO();
    io.Fonts->Clear();

    const float scale = std::clamp(dpi_scale, 1.0f, 3.0f);
    std::string regular_path, bold_path;
    if (find_font_family_pair(regular_path, bold_path)) {
        static const ImWchar kGlyphRanges[] = {
            0x0020, 0x00FF,
            0x2010, 0x203A,
            0,
        };
        auto make_cfg = []() {
            ImFontConfig cfg;
            cfg.OversampleH = 2;
            cfg.OversampleV = 2;
            cfg.PixelSnapH = true;
            return cfg;
        };

        ImFontConfig cfg_body = make_cfg();
        ImFontConfig cfg_small = make_cfg();
        ImFontConfig cfg_section = make_cfg();
        ImFontConfig cfg_title = make_cfg();
        ImFontConfig cfg_w_body = make_cfg();
        ImFontConfig cfg_w_small = make_cfg();
        ImFontConfig cfg_w_section = make_cfg();
        ImFontConfig cfg_w_title = make_cfg();

        fonts.body    = io.Fonts->AddFontFromFileTTF(regular_path.c_str(), std::round(15.0f * scale), &cfg_body, kGlyphRanges);
        fonts.small   = io.Fonts->AddFontFromFileTTF(regular_path.c_str(), std::round(13.0f * scale), &cfg_small, kGlyphRanges);
        fonts.section = io.Fonts->AddFontFromFileTTF(bold_path.c_str(), std::round(16.0f * scale), &cfg_section, kGlyphRanges);
        fonts.title   = io.Fonts->AddFontFromFileTTF(bold_path.c_str(), std::round(24.0f * scale), &cfg_title, kGlyphRanges);

        // Welcome Screen typography (clearly larger for desktop/ultrawide readability while keeping hierarchy).
        fonts.welcome_body    = io.Fonts->AddFontFromFileTTF(regular_path.c_str(), std::round(21.0f * scale), &cfg_w_body, kGlyphRanges);
        fonts.welcome_small   = io.Fonts->AddFontFromFileTTF(regular_path.c_str(), std::round(19.0f * scale), &cfg_w_small, kGlyphRanges);
        fonts.welcome_section = io.Fonts->AddFontFromFileTTF(bold_path.c_str(), std::round(23.0f * scale), &cfg_w_section, kGlyphRanges);
        fonts.welcome_title   = io.Fonts->AddFontFromFileTTF(bold_path.c_str(), std::round(34.0f * scale), &cfg_w_title, kGlyphRanges);
    }

    if (!fonts.body) {
        ImFontConfig font_cfg;
        font_cfg.SizePixels = std::round(15.0f * scale);
        ImFont *def = io.Fonts->AddFontDefault(&font_cfg);
        fonts.title = def;
        fonts.section = def;
        fonts.body = def;
        fonts.small = def;
        fonts.welcome_title = def;
        fonts.welcome_section = def;
        fonts.welcome_body = def;
        fonts.welcome_small = def;
    }

    io.FontGlobalScale = 1.0f / scale;
    return fonts;
}

LauncherActionKind draw_launcher_frame(LauncherUiModel &model, const LauncherFonts &fonts, float win_w, float win_h) {
    LauncherActionKind action = LauncherActionKind::None;
    const LauncherLayout lay = compute_launcher_layout(win_w, win_h);
    const LauncherHealthSummary health = evaluate_launcher_health(model.cfg, &model.cache_status, model.builtin_aot_linked);

    draw_canvas_backdrop(ImGui::GetBackgroundDrawList(), win_w, win_h, lay);

    ImGui::SetNextWindowPos(ImVec2(lay.shell_x, lay.shell_y));
    ImGui::SetNextWindowSize(ImVec2(lay.shell_w, lay.shell_h));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::Begin(
        "##LauncherShell",
        nullptr,
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
            ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleVar();

    // =========================================================================
    // 1. HEADER CARD (shared across all screens)
    // =========================================================================
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCardBg);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.0f, 14.0f));
    ImGui::BeginChild("##HeaderCard", ImVec2(lay.shell_w, lay.header_h), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    {
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const ImVec2 win_pos = ImGui::GetWindowPos();
        const ImVec2 win_sz = ImGui::GetWindowSize();

        dl->AddRectFilled(
            ImVec2(win_pos.x + 12.0f, win_pos.y + 1.0f),
            ImVec2(win_pos.x + win_sz.x - 12.0f, win_pos.y + 3.0f),
            ImGui::ColorConvertFloat4ToU32(ImVec4(0.914f, 0.663f, 0.227f, 0.55f)),
            1.0f);

        const float emblem_r = 23.0f;
        const ImVec2 emblem_center(win_pos.x + 20.0f + emblem_r, win_pos.y + win_sz.y * 0.5f);
        draw_snap_aperture_emblem(dl, emblem_center, emblem_r);

        const float text_x = 20.0f + emblem_r * 2.0f + 16.0f;
        ImGui::SetCursorPos(ImVec2(text_x, 14.0f));
        if (fonts.title) ImGui::PushFont(fonts.title);
        ImGui::TextColored(kColTextPrimary, "New Pok\xC3\xA9mon Snap Recomp");
        const float title_end_x = ImGui::GetItemRectMax().x - win_pos.x;
        if (fonts.title) ImGui::PopFont();

        const std::string &ver = model.version_badge.empty() ? build_version_badge() : model.version_badge;
        if (fonts.small) ImGui::PushFont(fonts.small);
        const ImVec2 ver_sz = ImGui::CalcTextSize(ver.c_str());
        const ImVec2 pill_p0(win_pos.x + title_end_x + 12.0f, win_pos.y + 19.0f);
        const ImVec2 pill_p1(pill_p0.x + ver_sz.x + 16.0f, pill_p0.y + ver_sz.y + 6.0f);
        if (pill_p1.x < win_pos.x + win_sz.x - 185.0f) {
            dl->AddRectFilled(pill_p0, pill_p1, ImGui::ColorConvertFloat4ToU32(ImVec4(0.114f, 0.184f, 0.239f, 1.0f)), 10.0f);
            dl->AddRect(pill_p0, pill_p1, ImGui::ColorConvertFloat4ToU32(kColBorderRow), 10.0f, 0, 1.0f);
            dl->AddText(ImVec2(pill_p0.x + 8.0f, pill_p0.y + 3.0f), ImGui::ColorConvertFloat4ToU32(kColTextSecondary), ver.c_str());
        }
        if (fonts.small) ImGui::PopFont();

        const char *subtitle = "Explore the Lental region natively on Linux.";
        switch (model.screen) {
            case LauncherScreen::Welcome:       subtitle = "Set up your copy of New Pok\xC3\xA9mon Snap v2.0.1 to get started."; break;
            case LauncherScreen::SourceSelect:  subtitle = "Choose an extracted game folder or Switch dump files (NSP/XCI)."; break;
            case LauncherScreen::Validate:      subtitle = "Checking your game files and 2.0.1 update integrity."; break;
            case LauncherScreen::CachePlan:     subtitle = "Review local preparation cache and required disk space."; break;
            case LauncherScreen::Preparing:     subtitle = "Preparing reusable local game cache \xE2\x80\x94 completed stages are saved automatically."; break;
            case LauncherScreen::Interrupted:   subtitle = "Preparation paused or interrupted \xE2\x80\x94 resume anytime without repeating completed stages."; break;
            case LauncherScreen::Ready:         subtitle = "Game verified and ready \xE2\x80\x94 adjust display preferences or launch below."; break;
            case LauncherScreen::CacheManager:  subtitle = "Verify, rebuild, or clean the disposable preparation cache (saves are never touched)."; break;
            case LauncherScreen::AdvancedLegacy: subtitle = "Advanced diagnostics and manual component paths."; break;
        }
        ImGui::SetCursorPos(ImVec2(text_x, 46.0f));
        if (fonts.body) ImGui::PushFont(fonts.body);
        ImGui::TextColored(kColTextSecondary, "%s", subtitle);
        if (fonts.body) ImGui::PopFont();

        // Top-right badge reflecting launcher state (active transient states take precedence over cached readiness)
        const char *badge_lbl = "Setup Needed";
        ImVec4 b_txt = kColMissingText, b_bg = kColMissingBg, b_brd = kColMissingBorder;
        if (model.screen == LauncherScreen::Preparing) {
            badge_lbl = "Preparing...";
            b_txt = kColAccentGold; b_bg = kColMissingBg; b_brd = kColMissingBorder;
        } else if (model.validating) {
            badge_lbl = "Validating...";
            b_txt = kColAccentGold; b_bg = kColMissingBg; b_brd = kColMissingBorder;
        } else if (model.verifying_cache) {
            badge_lbl = "Verifying...";
            b_txt = kColAccentGold; b_bg = kColMissingBg; b_brd = kColMissingBorder;
        } else if (model.screen == LauncherScreen::Interrupted) {
            badge_lbl = "Paused";
            b_txt = kColInvalidText; b_bg = kColInvalidBg; b_brd = kColInvalidBorder;
        } else if (health.cache_verification_failed) {
            badge_lbl = "Cache Error";
            b_txt = kColInvalidText; b_bg = kColInvalidBg; b_brd = kColInvalidBorder;
        } else if (health.ready_to_launch) {
            badge_lbl = health.using_managed_cache
                            ? (model.cache_status.full_content_verified ? "v2.0.1 Verified" : "v2.0.1 Cached")
                            : "Ready (Legacy)";
            b_txt = kColValidText; b_bg = kColValidBg; b_brd = kColValidBorder;
        }
        const float pill_w = calc_status_pill_width(badge_lbl, fonts.small);
        draw_status_pill(dl, ImVec2(win_pos.x + win_sz.x - 20.0f - pill_w, win_pos.y + (win_sz.y - 22.0f) * 0.5f),
                         badge_lbl, b_txt, b_bg, b_brd, fonts.small);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();

    // =========================================================================
    // 2. MIDDLE BODY AREA
    // =========================================================================
    const float section_gap = 14.0f;
    const float body_h = std::max(160.0f, lay.shell_h - lay.header_h - lay.footer_h - section_gap * 2.0f);
    ImGui::Dummy(ImVec2(0.0f, section_gap - ImGui::GetStyle().ItemSpacing.y));

    // Helper: Display Settings card (reused in Ready and AdvancedLegacy)
    auto draw_display_card = [&](float card_w, float card_h, bool show_advanced_link) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCardBg);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 14.0f));
        const ImGuiChildFlags flags = (card_h > 0.0f)
                                          ? ImGuiChildFlags_Borders
                                          : (ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
        ImGui::BeginChild("##DisplayCard", ImVec2(card_w, card_h), flags);
        {
            if (fonts.section) ImGui::PushFont(fonts.section);
            ImGui::TextColored(kColTextPrimary, "Display Settings");
            if (fonts.section) ImGui::PopFont();
            if (fonts.small) ImGui::PushFont(fonts.small);
            ImGui::TextColored(kColTextMuted, "Applied when launching the game.");
            if (fonts.small) ImGui::PopFont();

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            if (fonts.small) ImGui::PushFont(fonts.small);
            ImGui::TextColored(kColTextSecondary, "Window Mode");
            if (fonts.small) ImGui::PopFont();

            const char *mode_labels[] = {"Fullscreen", "Borderless", "Windowed"};
            const char *mode_keys[]   = {"fullscreen", "borderless", "windowed"};
            const float avail_w = ImGui::GetContentRegionAvail().x;
            const float seg_gap = 6.0f;
            const float seg_w = std::floor((avail_w - seg_gap * 2.0f) / 3.0f);
            for (int i = 0; i < 3; ++i) {
                if (i > 0) ImGui::SameLine(0.0f, seg_gap);
                const bool active = (model.cfg.window_mode == mode_keys[i]);
                if (active) {
                    ImGui::PushStyleColor(ImGuiCol_Button, kColAccentTeal);
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColAccentTealHov);
                    ImGui::PushStyleColor(ImGuiCol_ButtonActive, kColAccentTealAct);
                    ImGui::PushStyleColor(ImGuiCol_Text, kColTextPrimary);
                } else {
                    ImGui::PushStyleColor(ImGuiCol_Button, kColRowBg);
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColRowHoverBg);
                    ImGui::PushStyleColor(ImGuiCol_ButtonActive, kColAccentTealAct);
                    ImGui::PushStyleColor(ImGuiCol_Text, kColTextSecondary);
                }
                if (ImGui::Button(mode_labels[i], ImVec2(seg_w, 30.0f))) {
                    model.cfg.window_mode = mode_keys[i];
                }
                ImGui::PopStyleColor(4);
            }

            ImGui::Spacing();
            if (fonts.small) ImGui::PushFont(fonts.small);
            ImGui::TextColored(kColTextSecondary, "Resolution Preset");
            if (fonts.small) ImGui::PopFont();

            int res_idx = match_res_preset(model.cfg.width, model.cfg.height);
            const char *res_labels[] = {
                kResPresets[0].label, kResPresets[1].label, kResPresets[2].label,
                kResPresets[3].label, kResPresets[4].label, kResPresets[5].label,
                kResPresets[6].label,
            };
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::Combo("##ResPreset", &res_idx, res_labels, 7)) {
                if (res_idx < 6) {
                    model.cfg.width = kResPresets[res_idx].w;
                    model.cfg.height = kResPresets[res_idx].h;
                } else {
                    model.show_advanced = true;
                }
            }

            const bool is_custom_res = (res_idx == 6);
            if (is_custom_res) {
                ImGui::Spacing();
                const float half_w = std::max(72.0f, (ImGui::GetContentRegionAvail().x - 28.0f) * 0.5f);
                ImGui::SetNextItemWidth(half_w);
                ImGui::InputInt("##W_custom", &model.cfg.width, 0, 0);
                ImGui::SameLine();
                ImGui::TextColored(kColTextMuted, "\xC3\x97");
                ImGui::SameLine();
                ImGui::SetNextItemWidth(half_w);
                ImGui::InputInt("##H_custom", &model.cfg.height, 0, 0);
            }

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            ImGui::SetNextItemOpen(model.show_advanced, ImGuiCond_Always);
            ImGui::PushStyleColor(ImGuiCol_Header, kColRowBg);
            ImGui::PushStyleColor(ImGuiCol_HeaderHovered, kColRowHoverBg);
            ImGui::PushStyleColor(ImGuiCol_HeaderActive, kColRowHoverBg);
            const bool adv_open = ImGui::CollapsingHeader("Advanced Settings");
            ImGui::PopStyleColor(3);
            model.show_advanced = adv_open;

            if (adv_open) {
                ImGui::Spacing();
                if (!is_custom_res) {
                    const float half_w = std::max(72.0f, (ImGui::GetContentRegionAvail().x - 28.0f) * 0.5f);
                    ImGui::SetNextItemWidth(half_w);
                    ImGui::InputInt("##W_adv", &model.cfg.width, 0, 0);
                    ImGui::SameLine();
                    ImGui::TextColored(kColTextMuted, "\xC3\x97");
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(half_w);
                    ImGui::InputInt("##H_adv", &model.cfg.height, 0, 0);
                    ImGui::Spacing();
                }
                if (fonts.small) ImGui::PushFont(fonts.small);
                if (show_advanced_link) {
                    if (ImGui::Button("Advanced Diagnostics & Raw Paths...", ImVec2(-1.0f, 28.0f))) {
                        action = LauncherActionKind::GoAdvancedLegacy;
                    }
                } else {
                    ImGui::Checkbox("Edit component paths directly", &model.edit_paths_inline);
                }
                if (!model.cfg_path.empty()) {
                    ImGui::Spacing();
                    ImGui::TextColored(kColTextMuted, "Config: %s", shorten_path_for_display(model.cfg_path, 36).c_str());
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", model.cfg_path.c_str());
                }
                if (fonts.small) ImGui::PopFont();
            }

            model.cfg.width = std::clamp(model.cfg.width, 320, 16384);
            model.cfg.height = std::clamp(model.cfg.height, 240, 16384);

            if (card_h > 0.0f) {
                const float rem = ImGui::GetContentRegionAvail().y;
                if (rem > 72.0f) {
                    ImGui::Dummy(ImVec2(0.0f, rem - 68.0f));
                    ImGui::Separator();
                    ImGui::Spacing();
                    if (fonts.small) ImGui::PushFont(fonts.small);
                    const char *mode_pretty = (model.cfg.window_mode == "windowed")
                                                  ? "Windowed"
                                                  : (model.cfg.window_mode == "borderless" ? "Borderless" : "Fullscreen");
                    ImGui::TextColored(kColTextSecondary, "Active: %s  \xE2\x80\xA2  %d \xC3\x97 %d",
                                       mode_pretty, model.cfg.width, model.cfg.height);
                    ImGui::TextColored(kColTextMuted, "Tip: Press F1 in-game for graphics, audio & controls.");
                    if (fonts.small) ImGui::PopFont();
                }
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    };

    // Helper: draw one stage row (used in Preparing & Interrupted)
    auto draw_stage_row = [&](const PrepStageRow &st) {
        ImGui::PushID(st.id.c_str());
        const char *lbl = nullptr;
        ImVec4 txt, bg, brd;
        stage_visuals(st.status, lbl, txt, bg, brd);

        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColRowBg);
        ImGui::PushStyleColor(ImGuiCol_Border, kColBorderRow);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 9.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 10.0f));
        ImGui::BeginChild("##StageRow", ImVec2(0.0f, 64.0f), ImGuiChildFlags_Borders,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        {
            ImDrawList *dl = ImGui::GetWindowDrawList();
            const ImVec2 rp = ImGui::GetWindowPos();
            const ImVec2 rs = ImGui::GetWindowSize();
            dl->AddRectFilled(ImVec2(rp.x + 1.0f, rp.y + 8.0f), ImVec2(rp.x + 4.0f, rp.y + rs.y - 8.0f),
                              ImGui::ColorConvertFloat4ToU32(txt), 2.0f);

            ImGui::SetCursorPos(ImVec2(14.0f, 9.0f));
            if (fonts.section) ImGui::PushFont(fonts.section);
            ImGui::TextColored(kColTextPrimary, "%s", st.title.c_str());
            if (fonts.section) ImGui::PopFont();

            const float pw = calc_status_pill_width(lbl, fonts.small);
            draw_status_pill(dl, ImVec2(rp.x + rs.x - 12.0f - pw, rp.y + 10.0f), lbl, txt, bg, brd, fonts.small);

            ImGui::SetCursorPos(ImVec2(14.0f, 36.0f));
            if (fonts.small) ImGui::PushFont(fonts.small);
            ImGui::TextColored(kColTextSecondary, "%s", st.detail.c_str());
            if (fonts.small) ImGui::PopFont();
        }
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(2);
        ImGui::PopID();
    };

    // -------------------------------------------------------------------------
    // SCREEN RENDERERS
    // -------------------------------------------------------------------------
    if (model.screen == LauncherScreen::Welcome) {
        const bool compact = (body_h < 470.0f);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCardBg);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, compact ? ImVec2(20.0f, 10.0f) : ImVec2(28.0f, 14.0f));
        ImGui::BeginChild("##WelcomeCard", ImVec2(lay.shell_w, body_h), ImGuiChildFlags_Borders);
        {
            const float cw = ImGui::GetContentRegionAvail().x;
            const ImVec2 cp = ImGui::GetCursorScreenPos();
            const float emblem_r = compact ? 22.0f : 32.0f;
            draw_snap_aperture_emblem(ImGui::GetWindowDrawList(),
                                      ImVec2(cp.x + cw * 0.5f, cp.y + emblem_r + (compact ? 2.0f : 4.0f)),
                                      emblem_r);
            ImGui::Dummy(ImVec2(cw, compact ? 48.0f : 74.0f));

            // Full Welcome typography on standard/ultrawide windows; compact mode keeps larger title/CTA
            // while fitting all 3 feature cards and both CTAs cleanly above the fold at 800x600.
            ImFont *w_title   = fonts.welcome_title   ? fonts.welcome_title   : fonts.title;
            ImFont *w_cta     = fonts.welcome_section ? fonts.welcome_section : fonts.section;
            ImFont *w_section = (!compact && fonts.welcome_section) ? fonts.welcome_section : fonts.section;
            ImFont *w_body    = (!compact && fonts.welcome_body)    ? fonts.welcome_body    : fonts.body;
            ImFont *w_small   = (!compact && fonts.welcome_small)   ? fonts.welcome_small   : fonts.body;

            auto center_text = [&](ImFont *f, const ImVec4 &col, const char *txt) {
                if (f) ImGui::PushFont(f);
                const float tw = ImGui::CalcTextSize(txt).x;
                if (tw <= cw) {
                    ImGui::SetCursorPosX(std::max(16.0f, (ImGui::GetWindowWidth() - tw) * 0.5f));
                    ImGui::TextColored(col, "%s", txt);
                } else {
                    ImGui::PushStyleColor(ImGuiCol_Text, col);
                    ImGui::TextWrapped("%s", txt);
                    ImGui::PopStyleColor();
                }
                if (f) ImGui::PopFont();
            };

            center_text(w_title, kColTextPrimary, "Welcome to New Pok\xC3\xA9mon Snap Recomp");
            if (!compact) ImGui::Spacing();
            center_text(w_body, kColTextSecondary,
                        "One-time setup validates your copy of New Pok\xC3\xA9mon Snap 2.0.1 and builds a reusable local cache.");
            center_text(w_small, kColTextMuted,
                        "Your original game files are never modified, and saves stay completely separate from the cache.");

            ImGui::Dummy(ImVec2(cw, compact ? 6.0f : 14.0f));

            // 3 concise feature highlight cards
            const float gap = 12.0f;
            const float card_w = (cw >= 640.0f) ? std::floor((cw - gap * 2.0f) / 3.0f) : cw;
            const float feat_h = compact ? 112.0f : 154.0f;
            struct Feature { const char *tag; const char *title; const char *desc; };
            const Feature feats[3] = {
                {"OPTION 1", "Extracted Folder", "Point to an extracted v2.0.1 folder (main, sdk, romfs). ~26 MiB cached; RomFS used in place."},
                {"OPTION 2", "NSP / XCI Dump", "Import base game + 2.0.1 update NSP with your own prod.keys. Verified & extracted locally."},
                {"SAFE & FAST", "Persistent Cache", "Stages are cached and resumable. Clear or rebuild anytime without touching your saves."},
            };
            for (int i = 0; i < 3; ++i) {
                if (i > 0 && cw >= 640.0f) ImGui::SameLine(0.0f, gap);
                ImGui::PushStyleColor(ImGuiCol_ChildBg, kColRowBg);
                ImGui::PushStyleColor(ImGuiCol_Border, kColBorderRow);
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, compact ? ImVec2(12.0f, 8.0f) : ImVec2(16.0f, 12.0f));
                ImGui::PushID(i);
                ImGui::BeginChild("##Feat", ImVec2(card_w, feat_h), ImGuiChildFlags_Borders,
                                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
                if (w_small) ImGui::PushFont(w_small);
                ImGui::TextColored(kColAccentGold, "%s", feats[i].tag);
                if (w_small) ImGui::PopFont();
                if (w_section) ImGui::PushFont(w_section);
                ImGui::TextColored(kColTextPrimary, "%s", feats[i].title);
                if (w_section) ImGui::PopFont();
                if (w_small) ImGui::PushFont(w_small);
                ImGui::PushStyleColor(ImGuiCol_Text, kColTextSecondary);
                ImGui::TextWrapped("%s", feats[i].desc);
                ImGui::PopStyleColor();
                if (w_small) ImGui::PopFont();
                ImGui::EndChild();
                ImGui::PopID();
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor(2);
            }

            ImGui::Dummy(ImVec2(cw, compact ? 8.0f : 16.0f));
            const float cta_w = compact ? 250.0f : 280.0f;
            ImGui::SetCursorPosX(std::max(16.0f, (ImGui::GetWindowWidth() - cta_w) * 0.5f));
            if (draw_primary_gold_button("Set Up Game", ImVec2(cta_w, compact ? 42.0f : 50.0f), true, w_cta)) {
                action = LauncherActionKind::GoSourceSelect;
            }
            if (!compact) ImGui::Spacing();
            const float adv_w = compact ? 304.0f : 396.0f;
            ImGui::SetCursorPosX(std::max(16.0f, (ImGui::GetWindowWidth() - adv_w) * 0.5f));
            if (w_small) ImGui::PushFont(w_small);
            if (ImGui::Button("Advanced: Use Existing Prepared Files", ImVec2(adv_w, compact ? 28.0f : 38.0f))) {
                action = LauncherActionKind::GoAdvancedLegacy;
            }
            if (w_small) ImGui::PopFont();
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    } else if (model.screen == LauncherScreen::SourceSelect) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCardBg);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22.0f, 18.0f));
        ImGui::BeginChild("##SourceSelectCard", ImVec2(lay.shell_w, body_h), ImGuiChildFlags_Borders);
        {
            draw_wizard_stepper(0, fonts);
            if (fonts.section) ImGui::PushFont(fonts.section);
            ImGui::TextColored(kColTextPrimary, "How would you like to provide your game files?");
            if (fonts.section) ImGui::PopFont();
            ImGui::Spacing();

            const float cw = ImGui::GetContentRegionAvail().x;
            const float gap = 14.0f;
            const float opt_w = (cw >= 620.0f) ? std::floor((cw - gap) * 0.5f) : cw;

            auto draw_source_choice = [&](const char *id, const char *mode_key, const char *title, const char *desc, const char *meta) {
                const bool sel = (model.draft_source_mode == mode_key);
                ImGui::PushID(id);
                ImGui::PushStyleColor(ImGuiCol_ChildBg, sel ? ImVec4(0.106f, 0.192f, 0.243f, 1.00f) : kColRowBg);
                ImGui::PushStyleColor(ImGuiCol_Border, sel ? kColAccentGold : kColBorderRow);
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 14.0f));
                ImGui::BeginChild("##Opt", ImVec2(opt_w, 122.0f), ImGuiChildFlags_Borders,
                                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
                {
                    if (fonts.section) ImGui::PushFont(fonts.section);
                    ImGui::TextColored(sel ? kColAccentGold : kColTextPrimary, "%s", title);
                    if (fonts.section) ImGui::PopFont();

                    if (fonts.small) ImGui::PushFont(fonts.small);
                    ImGui::PushStyleColor(ImGuiCol_Text, kColTextSecondary);
                    ImGui::TextWrapped("%s", desc);
                    ImGui::PopStyleColor();
                    ImGui::Spacing();
                    ImGui::TextColored(kColTextMuted, "%s", meta);
                    if (fonts.small) ImGui::PopFont();

                    if (ImGui::IsWindowHovered() && ImGui::IsMouseClicked(0)) {
                        model.draft_source_mode = mode_key;
                    }
                }
                ImGui::EndChild();
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor(2);
                ImGui::PopID();
            };

            draw_source_choice("opt_ext", "extracted",
                               "Already Extracted Game Folder",
                               "Choose a folder containing your extracted New Pok\xC3\xA9mon Snap 2.0.1 files (main, sdk, and romfs/).",
                               "Fastest  \xE2\x80\xA2  ~26 MiB cached  \xE2\x80\xA2  No decryption needed");
            if (cw >= 620.0f) ImGui::SameLine(0.0f, gap);
            draw_source_choice("opt_dump", "dump",
                               "Switch Dump (NSP / XCI) + 2.0.1 Update",
                               "Choose a folder with your base game (.nsp/.xci), required 2.0.1 update (.nsp), and your own prod.keys.",
                               "~6.9 GiB cached (~15.8 GiB peak during extraction)");

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            // Folder picker row
            if (fonts.section) ImGui::PushFont(fonts.section);
            ImGui::TextColored(kColTextPrimary,
                               model.draft_source_mode == "dump" ? "Game Dump Folder" : "Extracted Game Folder");
            if (fonts.section) ImGui::PopFont();

            const float btn_w = 136.0f;
            const float box_w = std::max(160.0f, cw - btn_w - 10.0f);
            ImGui::PushStyleColor(ImGuiCol_ChildBg, kColInputBg);
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 7.0f);
            ImGui::BeginChild("##SrcPathBox", ImVec2(box_w, 34.0f), ImGuiChildFlags_Borders,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            ImGui::SetCursorPos(ImVec2(10.0f, 8.0f));
            if (fonts.small) ImGui::PushFont(fonts.small);
            const std::string src_disp = model.draft_source_dir.empty()
                                             ? "No folder selected yet"
                                             : shorten_path_for_display(model.draft_source_dir, 64);
            ImGui::TextColored(model.draft_source_dir.empty() ? kColTextMuted : kColTextPrimary, "%s", src_disp.c_str());
            if (fonts.small) ImGui::PopFont();
            if (ImGui::IsWindowHovered() && !model.draft_source_dir.empty()) {
                ImGui::SetTooltip("%s", model.draft_source_dir.c_str());
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();

            ImGui::SameLine(0.0f, 10.0f);
            if (draw_teal_button("Browse Folder...", ImVec2(btn_w, 34.0f), !model.picker_pending, fonts.small)) {
                action = LauncherActionKind::BrowseSourceDir;
            }

            if (model.draft_source_mode == "dump") {
                ImGui::Spacing();
                if (fonts.section) ImGui::PushFont(fonts.section);
                ImGui::TextColored(kColTextPrimary, "Console Keys (prod.keys)");
                if (fonts.section) ImGui::PopFont();
                if (fonts.small) ImGui::PushFont(fonts.small);
                ImGui::TextColored(kColTextMuted, "Read in place only \xE2\x80\x94 never copied, uploaded, or logged.");
                if (fonts.small) ImGui::PopFont();

                ImGui::PushStyleColor(ImGuiCol_ChildBg, kColInputBg);
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 7.0f);
                ImGui::BeginChild("##KeysPathBox", ImVec2(box_w, 34.0f), ImGuiChildFlags_Borders,
                                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
                ImGui::SetCursorPos(ImVec2(10.0f, 8.0f));
                if (fonts.small) ImGui::PushFont(fonts.small);
                const std::string key_disp = model.draft_keys_path.empty()
                                                 ? "Auto-detect in dump folder or browse..."
                                                 : shorten_path_for_display(model.draft_keys_path, 64);
                ImGui::TextColored(model.draft_keys_path.empty() ? kColTextMuted : kColTextPrimary, "%s", key_disp.c_str());
                if (fonts.small) ImGui::PopFont();
                if (ImGui::IsWindowHovered() && !model.draft_keys_path.empty()) {
                    ImGui::SetTooltip("%s", model.draft_keys_path.c_str());
                }
                ImGui::EndChild();
                ImGui::PopStyleVar();
                ImGui::PopStyleColor();

                ImGui::SameLine(0.0f, 10.0f);
                if (draw_teal_button("Browse Keys...", ImVec2(btn_w, 34.0f), !model.picker_pending, fonts.small)) {
                    action = LauncherActionKind::BrowseKeysFile;
                }

                if (!model.detected_emulator_keys.empty() && model.draft_keys_path.empty()) {
                    ImGui::Spacing();
                    if (fonts.small) ImGui::PushFont(fonts.small);
                    ImGui::TextColored(kColAccentTealHov, "Detected local emulator keys (optional):");
                    for (size_t i = 0; i < std::min<size_t>(2, model.detected_emulator_keys.size()); ++i) {
                        ImGui::PushID(static_cast<int>(i));
                        const std::string lbl = "Use " + shorten_path_for_display(model.detected_emulator_keys[i], 52);
                        if (ImGui::Button(lbl.c_str())) {
                            model.selected_emulator_key = model.detected_emulator_keys[i];
                            action = LauncherActionKind::UseDetectedEmulatorKey;
                        }
                        ImGui::PopID();
                    }
                    if (fonts.small) ImGui::PopFont();
                }
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    } else if (model.screen == LauncherScreen::Validate) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCardBg);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22.0f, 18.0f));
        ImGui::BeginChild("##ValidateCard", ImVec2(lay.shell_w, body_h), ImGuiChildFlags_Borders);
        {
            draw_wizard_stepper(1, fonts);
            if (model.validating) {
                if (fonts.section) ImGui::PushFont(fonts.section);
                ImGui::TextColored(kColAccentGold, "Validating Game Files...");
                if (fonts.section) ImGui::PopFont();
                ImGui::Spacing();
                if (fonts.body) ImGui::PushFont(fonts.body);
                ImGui::TextWrapped("Inspecting selected folder, 2.0.1 metadata, and existing cache stages in the background...");
                if (fonts.body) ImGui::PopFont();
                ImGui::Spacing();
                const float pulse = 0.25f + 0.50f * (0.5f + 0.5f * std::sin(static_cast<float>(ImGui::GetTime()) * 3.0f));
                draw_progress_bar_custom(std::max(120.0f, ImGui::GetContentRegionAvail().x), 10.0f, pulse, kColAccentGold);
                if (fonts.small) ImGui::PushFont(fonts.small);
                ImGui::TextColored(kColTextMuted, "Source folder: %s",
                                   shorten_path_for_display(model.draft_source_dir, 66).c_str());
                if (fonts.small) ImGui::PopFont();
            } else {
                const auto &vr = model.validation;
                if (fonts.section) ImGui::PushFont(fonts.section);
                ImGui::TextColored(vr.ok ? kColValidText : kColInvalidText,
                                   vr.ok ? "Game Files Verified (v2.0.1)" : "Validation Issues Found");
                if (fonts.section) ImGui::PopFont();
                ImGui::Spacing();

                if (fonts.body) ImGui::PushFont(fonts.body);
                if (vr.ok) {
                    ImGui::TextWrapped("%s", vr.summary.empty() ? "Ready to continue." : vr.summary.c_str());
                } else if (!vr.problems.empty()) {
                    ImGui::TextWrapped("Please resolve the issue(s) below before preparing the cache:");
                } else {
                    ImGui::TextWrapped("%s", vr.summary.empty() ? "Select a folder to validate." : vr.summary.c_str());
                }
                if (fonts.body) ImGui::PopFont();
                ImGui::Spacing();

                // Checklist summary card
                ImGui::PushStyleColor(ImGuiCol_ChildBg, kColRowBg);
                ImGui::PushStyleColor(ImGuiCol_Border, kColBorderRow);
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
                ImGui::BeginChild("##ValList", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
                {
                    if (fonts.small) ImGui::PushFont(fonts.small);
                    ImGui::TextColored(kColTextSecondary, "Source folder: %s",
                                       shorten_path_for_display(vr.source_dir, 66).c_str());
                    ImGui::TextColored(kColTextSecondary, "Detected mode: %s",
                                       vr.source_kind == "dump" ? "Switch Dump (NSP/XCI + Update)"
                                                                : (vr.source_kind == "extracted" ? "Extracted Game Folder" : "Unknown"));
                    if (vr.source_kind == "dump" && vr.has_dump_plan) {
                        ImGui::TextColored(kColValidText, "Base game: %s", vr.base_dump_name.c_str());
                        ImGui::TextColored(kColValidText, "2.0.1 update: %s", vr.patch_dump_name.c_str());
                    } else if (vr.source_kind == "extracted" && vr.ok) {
                        ImGui::TextColored(kColValidText, "main & sdk NSO: verified New Pok\xC3\xA9mon Snap 2.0.1");
                        ImGui::TextColored(kColValidText, "RomFS: verified 2.0.1 file listing");
                    }
                    for (const auto &prob : vr.problems) {
                        ImGui::Spacing();
                        ImGui::PushStyleColor(ImGuiCol_Text, kColInvalidText);
                        ImGui::TextWrapped("\xE2\x80\xA2  %s", prob.c_str());
                        ImGui::PopStyleColor();
                    }
                    for (const auto &note : vr.notes) {
                        ImGui::PushStyleColor(ImGuiCol_Text, kColTextMuted);
                        ImGui::TextWrapped("Note: %s", note.c_str());
                        ImGui::PopStyleColor();
                    }
                    if (fonts.small) ImGui::PopFont();
                }
                ImGui::EndChild();
                ImGui::PopStyleVar();
                ImGui::PopStyleColor(2);

                if (!vr.ok && vr.needs_keys) {
                    ImGui::Spacing();
                    if (draw_teal_button("Choose prod.keys...", ImVec2(180.0f, 32.0f), !model.picker_pending, fonts.small)) {
                        action = LauncherActionKind::BrowseKeysFile;
                    }
                }
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    } else if (model.screen == LauncherScreen::CachePlan) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCardBg);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22.0f, 18.0f));
        ImGui::BeginChild("##CachePlanCard", ImVec2(lay.shell_w, body_h), ImGuiChildFlags_Borders);
        {
            draw_wizard_stepper(2, fonts);
            const auto &vr = model.validation;
            const auto &dk = vr.disk;

            if (fonts.section) ImGui::PushFont(fonts.section);
            ImGui::TextColored(kColTextPrimary, "Prepare Local Reusable Cache?");
            if (fonts.section) ImGui::PopFont();
            if (fonts.small) ImGui::PushFont(fonts.small);
            ImGui::TextColored(kColTextSecondary,
                               "Completed stages are saved so future launches start immediately and interrupted runs can resume.");
            if (fonts.small) ImGui::PopFont();
            ImGui::Spacing();

            // Planned stages box
            ImGui::PushStyleColor(ImGuiCol_ChildBg, kColRowBg);
            ImGui::PushStyleColor(ImGuiCol_Border, kColBorderRow);
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
            ImGui::BeginChild("##PlanStages", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
            {
                if (fonts.small) ImGui::PushFont(fonts.small);
                ImGui::TextColored(kColAccentGold, "PLANNED STAGES");
                if (vr.source_kind == "dump") {
                    ImGui::TextColored(vr.extract_already_cached ? kColAccentTealHov : kColTextPrimary,
                                       "1. Extract base + 2.0.1 update  \xE2\x80\x94  %s",
                                       vr.extract_already_cached ? "Already cached (will reuse)" : "Will run");
                }
                ImGui::TextColored(kColTextPrimary, "%sVerify New Pok\xC3\xA9mon Snap 2.0.1 integrity",
                                   vr.source_kind == "dump" ? "2. " : "1. ");
                ImGui::TextColored(vr.elf_already_cached ? kColAccentTealHov : kColTextPrimary,
                                   "%sConvert native ELF binaries (main.elf & sdk.elf)  \xE2\x80\x94  %s",
                                   vr.source_kind == "dump" ? "3. " : "2. ",
                                   vr.elf_already_cached ? "Already cached (will reuse)" : "Will run");
                if (fonts.small) ImGui::PopFont();
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(2);

            ImGui::Spacing();

            // Disk space & storage separation box
            ImGui::PushStyleColor(ImGuiCol_ChildBg, kColRowBg);
            ImGui::PushStyleColor(ImGuiCol_Border, dk.sufficient ? kColValidBorder : kColInvalidBorder);
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
            ImGui::BeginChild("##PlanDisk", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
            {
                if (fonts.small) ImGui::PushFont(fonts.small);
                ImGui::TextColored(kColAccentGold, "ESTIMATED DISK USAGE & STORAGE");
                ImGui::TextColored(kColTextPrimary, "Peak temporary space: %s   |   Final cache size: %s",
                                   format_bytes_human(dk.peak_bytes).c_str(),
                                   format_bytes_human(dk.final_bytes).c_str());
                ImGui::TextColored(dk.sufficient ? kColValidText : kColInvalidText,
                                   "Available free space: %s (%s)",
                                   format_bytes_human(dk.free_bytes).c_str(),
                                   dk.sufficient ? "Sufficient" : "Not enough free space");
                ImGui::Spacing();
                ImGui::TextColored(kColTextSecondary, "Disposable cache: %s", shorten_path_for_display(model.cache_root, 60).c_str());
                ImGui::TextColored(kColTextSecondary, "Permanent saves:  %s (never touched by cache cleanup)",
                                   shorten_path_for_display(model.cfg.data_dir.empty() ? default_data_dir() : model.cfg.data_dir, 46).c_str());
                if (!dk.note.empty()) {
                    ImGui::Spacing();
                    ImGui::PushStyleColor(ImGuiCol_Text, kColTextMuted);
                    ImGui::TextWrapped("%s", dk.note.c_str());
                    ImGui::PopStyleColor();
                }
                if (fonts.small) ImGui::PopFont();
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(2);
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    } else if (model.screen == LauncherScreen::Preparing || model.screen == LauncherScreen::Interrupted) {
        const bool is_interrupted = (model.screen == LauncherScreen::Interrupted);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCardBg);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22.0f, 18.0f));
        ImGui::BeginChild("##PrepCard", ImVec2(lay.shell_w, body_h), ImGuiChildFlags_Borders);
        {
            draw_wizard_stepper(3, fonts);
            if (fonts.section) ImGui::PushFont(fonts.section);
            ImGui::TextColored(is_interrupted ? kColInvalidText : kColTextPrimary, "%s",
                               model.prep.headline.empty() ? "Preparing game cache..." : model.prep.headline.c_str());
            if (fonts.section) ImGui::PopFont();

            if (fonts.small) ImGui::PushFont(fonts.small);
            char pct_buf[32];
            std::snprintf(pct_buf, sizeof(pct_buf), "%.0f%%", model.prep.overall_progress * 100.0);
            ImGui::TextColored(kColTextSecondary, "%s  (%s)", model.prep.detail.c_str(), pct_buf);
            if (fonts.small) ImGui::PopFont();

            draw_progress_bar_custom(std::max(120.0f, ImGui::GetContentRegionAvail().x), 10.0f,
                                     static_cast<float>(model.prep.overall_progress),
                                     is_interrupted ? kColInvalidText : kColAccentTeal);
            ImGui::Spacing();

            for (const auto &st : model.prep.stages) {
                draw_stage_row(st);
            }

            if (is_interrupted && !model.prep.error_message.empty()) {
                ImGui::Spacing();
                if (fonts.small) ImGui::PushFont(fonts.small);
                ImGui::PushStyleColor(ImGuiCol_Text, kColInvalidText);
                ImGui::TextWrapped("Details: %s", model.prep.error_message.c_str());
                ImGui::PopStyleColor();
                if (fonts.small) ImGui::PopFont();
            }

            ImGui::Spacing();
            ImGui::SetNextItemOpen(model.show_prep_log, ImGuiCond_Always);
            model.show_prep_log = ImGui::CollapsingHeader("Preparation Log");
            if (model.show_prep_log) {
                ImGui::PushStyleColor(ImGuiCol_ChildBg, kColInputBg);
                ImGui::BeginChild("##PrepLogBox", ImVec2(0.0f, 110.0f), ImGuiChildFlags_Borders);
                if (fonts.small) ImGui::PushFont(fonts.small);
                for (const auto &ln : model.prep.log_lines) {
                    ImGui::TextUnformatted(ln.c_str());
                }
                if (fonts.small) ImGui::PopFont();
                ImGui::EndChild();
                ImGui::PopStyleColor();
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    } else if (model.screen == LauncherScreen::CacheManager) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCardBg);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22.0f, 18.0f));
        ImGui::BeginChild("##CacheMgrCard", ImVec2(lay.shell_w, body_h), ImGuiChildFlags_Borders);
        {
            if (fonts.section) ImGui::PushFont(fonts.section);
            ImGui::TextColored(kColTextPrimary, "Persistent Preparation Cache");
            if (fonts.section) ImGui::PopFont();
            if (fonts.small) ImGui::PushFont(fonts.small);
            ImGui::TextColored(kColTextSecondary,
                               "Saves, profiles, photos, and original game files live outside this cache and are never deleted.");
            if (fonts.small) ImGui::PopFont();

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            ImGui::PushStyleColor(ImGuiCol_ChildBg, kColRowBg);
            ImGui::PushStyleColor(ImGuiCol_Border, kColBorderRow);
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
            ImGui::BeginChild("##CacheSummary", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
            {
                if (fonts.small) ImGui::PushFont(fonts.small);
                ImGui::TextColored(kColTextPrimary, "Cache Location: %s",
                                   shorten_path_for_display(model.cache_root, 64).c_str());
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", model.cache_root.c_str());
                ImGui::TextColored(kColTextSecondary, "Disk Usage: %s",
                                   format_bytes_human(model.cache_status.total_cache_bytes).c_str());
                const ImVec4 status_col = model.cache_status.ok
                                              ? kColValidText
                                              : (model.cache_status.has_active ? kColInvalidText : kColMissingText);
                ImGui::TextColored(status_col,
                                   "Status: %s",
                                   model.cache_status.summary.empty() ? "Not verified" : model.cache_status.summary.c_str());
                if (model.cache_status.ok) {
                    ImGui::TextColored(model.cache_status.full_content_verified ? kColValidText : kColAccentTealHov,
                                       "Verification Level: %s",
                                       model.cache_status.full_content_verified
                                           ? "Full Content Verified (SHA-256 of ELFs + all RomFS files)"
                                           : "Quick Metadata Check \xE2\x80\x94 matches recorded manifest (run Full Content Check to hash all RomFS files)");
                } else if (model.cache_status.has_active) {
                    ImGui::TextColored(kColInvalidText,
                                       "Verification Level: Failed \xE2\x80\x94 Play is disabled until the cache is repaired or rebuilt.");
                    for (size_t i = 0; i < std::min<size_t>(3, model.cache_status.problems.size()); ++i) {
                        ImGui::PushStyleColor(ImGuiCol_Text, kColInvalidText);
                        ImGui::TextWrapped("\xE2\x80\xA2  %s", model.cache_status.problems[i].c_str());
                        ImGui::PopStyleColor();
                    }
                }
                if (model.cache_status.has_active) {
                    ImGui::TextColored(kColTextMuted, "Game Version: %s  |  Source: %s",
                                       model.cache_status.active.game_version.c_str(),
                                       model.cache_status.active.source_kind.c_str());
                }
                if (fonts.small) ImGui::PopFont();
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(2);

            ImGui::Spacing();
            const bool cm_busy = model.verifying_cache || model.validating;
            if (model.verifying_cache) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.35f, 0.16f, 0.16f, 1.00f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.48f, 0.20f, 0.20f, 1.00f));
                if (ImGui::Button("Cancel Content Check", ImVec2(190.0f, 34.0f))) {
                    action = LauncherActionKind::CancelCacheVerify;
                }
                ImGui::PopStyleColor(2);
            } else {
                if (draw_teal_button("Full Content Check (SHA-256)", ImVec2(218.0f, 34.0f), !cm_busy, fonts.small)) {
                    action = LauncherActionKind::VerifyCache;
                }
            }
            ImGui::SameLine(0.0f, 10.0f);
            ImGui::BeginDisabled(cm_busy);
            if (ImGui::Button("Rebuild Cache", ImVec2(150.0f, 34.0f))) {
                action = LauncherActionKind::RebuildCache;
            }
            ImGui::SameLine(0.0f, 10.0f);
            if (ImGui::Button("Change Game Source...", ImVec2(180.0f, 34.0f))) {
                action = LauncherActionKind::GoSourceSelect;
            }
            ImGui::EndDisabled();

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            if (!model.confirm_clear_cache) {
                ImGui::BeginDisabled(cm_busy);
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.32f, 0.14f, 0.14f, 1.00f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.45f, 0.18f, 0.18f, 1.00f));
                if (ImGui::Button("Clean Preparation Cache...", ImVec2(210.0f, 32.0f))) {
                    model.confirm_clear_cache = true;
                }
                ImGui::PopStyleColor(2);
                ImGui::EndDisabled();
            } else {
                if (fonts.small) ImGui::PushFont(fonts.small);
                ImGui::TextColored(kColInvalidText,
                                   "Confirm clearing all cached binaries/extracted data? Saves and original dumps will NOT be touched.");
                if (fonts.small) ImGui::PopFont();
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.18f, 0.18f, 1.00f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.68f, 0.22f, 0.22f, 1.00f));
                if (ImGui::Button("Yes, Clear Cache", ImVec2(150.0f, 32.0f))) {
                    model.confirm_clear_cache = false;
                    action = LauncherActionKind::ClearCacheConfirmed;
                }
                ImGui::PopStyleColor(2);
                ImGui::SameLine(0.0f, 10.0f);
                if (ImGui::Button("Keep Cache", ImVec2(120.0f, 32.0f))) {
                    model.confirm_clear_cache = false;
                }
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    } else if (model.screen == LauncherScreen::AdvancedLegacy) {
        // Legacy 6-component view preserved for Advanced Diagnostics & power users.
        auto draw_component_row = [&](const char *id, const char *friendly_name, const char *tech_name,
                                      const char *description, ComponentHealth h, std::array<char, 1024> &buf,
                                      std::string &field, LauncherActionKind browse_action) {
            ImGui::PushID(id);
            const char *status_lbl = nullptr;
            ImVec4 st_txt, st_bg, st_brd;
            health_visuals(h, status_lbl, st_txt, st_bg, st_brd);

            const float row_h = model.edit_paths_inline ? 68.0f : 58.0f;
            ImGui::PushStyleColor(ImGuiCol_ChildBg, kColRowBg);
            ImGui::PushStyleColor(ImGuiCol_Border, kColBorderRow);
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 9.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 8.0f));
            ImGui::BeginChild("##Row", ImVec2(0.0f, row_h), ImGuiChildFlags_Borders,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            {
                ImDrawList *dl = ImGui::GetWindowDrawList();
                const ImVec2 rp = ImGui::GetWindowPos();
                const ImVec2 rs = ImGui::GetWindowSize();
                dl->AddRectFilled(ImVec2(rp.x + 1.0f, rp.y + 8.0f), ImVec2(rp.x + 4.0f, rp.y + rs.y - 8.0f),
                                  ImGui::ColorConvertFloat4ToU32(st_txt), 2.0f);

                ImGui::SetCursorPos(ImVec2(14.0f, 6.0f));
                if (fonts.section) ImGui::PushFont(fonts.section);
                ImGui::TextColored(kColTextPrimary, "%s", friendly_name);
                if (fonts.section) ImGui::PopFont();
                ImGui::SameLine(0.0f, 8.0f);
                if (fonts.small) ImGui::PushFont(fonts.small);
                ImGui::SetCursorPosY(8.0f);
                ImGui::TextColored(kColTextMuted, "(%s)  \xE2\x80\xA2  %s", tech_name, description);
                if (fonts.small) ImGui::PopFont();

                const float pill_w = calc_status_pill_width(status_lbl, fonts.small);
                draw_status_pill(dl, ImVec2(rp.x + rs.x - 12.0f - pill_w, rp.y + 6.0f),
                                 status_lbl, st_txt, st_bg, st_brd, fonts.small);

                const float browse_w = 88.0f;
                const float path_w = std::max(120.0f, rs.x - 14.0f - 12.0f - browse_w - 10.0f);
                ImGui::SetCursorPos(ImVec2(14.0f, model.edit_paths_inline ? 32.0f : 30.0f));

                if (model.edit_paths_inline) {
                    if (fonts.small) ImGui::PushFont(fonts.small);
                    ImGui::SetNextItemWidth(path_w);
                    if (ImGui::InputText("##path", buf.data(), buf.size())) field = buf.data();
                    if (fonts.small) ImGui::PopFont();
                } else {
                    const size_t max_chars = static_cast<size_t>(std::max(24.0f, path_w / 7.2f));
                    const std::string short_p = field.empty() ? std::string("Not configured") : shorten_path_for_display(field, max_chars);
                    const ImVec2 box_p0(rp.x + 14.0f, rp.y + 30.0f);
                    const ImVec2 box_p1(box_p0.x + path_w, box_p0.y + 22.0f);
                    dl->AddRectFilled(box_p0, box_p1, ImGui::ColorConvertFloat4ToU32(kColInputBg), 5.0f);
                    dl->AddRect(box_p0, box_p1, ImGui::ColorConvertFloat4ToU32(kColBorderSubtle), 5.0f, 0, 1.0f);
                    if (fonts.small) ImGui::PushFont(fonts.small);
                    dl->PushClipRect(ImVec2(box_p0.x + 8.0f, box_p0.y), ImVec2(box_p1.x - 8.0f, box_p1.y), true);
                    dl->AddText(ImVec2(box_p0.x + 8.0f, box_p0.y + 4.0f),
                                ImGui::ColorConvertFloat4ToU32(field.empty() ? kColTextMuted : kColTextSecondary),
                                short_p.c_str());
                    dl->PopClipRect();
                    if (fonts.small) ImGui::PopFont();
                    ImGui::InvisibleButton("##PathHit", ImVec2(path_w, 22.0f));
                    if (ImGui::IsItemHovered() && !field.empty()) ImGui::SetTooltip("%s", field.c_str());
                }

                ImGui::SetCursorPos(ImVec2(rs.x - 12.0f - browse_w, 29.0f));
                if (fonts.small) ImGui::PushFont(fonts.small);
                ImGui::BeginDisabled(model.picker_pending || model.launching);
                if (ImGui::Button("Browse", ImVec2(browse_w, 24.0f))) action = browse_action;
                ImGui::EndDisabled();
                if (fonts.small) ImGui::PopFont();
            }
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(2);
            ImGui::PopID();
        };

        auto draw_legacy_card = [&](float card_w, float card_h) {
            ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCardBg);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 14.0f));
            const ImGuiChildFlags cflags = (card_h > 0.0f) ? ImGuiChildFlags_Borders : (ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
            ImGui::BeginChild("##AdvancedLegacyCard", ImVec2(card_w, card_h), cflags);
            {
                if (fonts.section) ImGui::PushFont(fonts.section);
                ImGui::TextColored(kColTextPrimary, "Advanced Diagnostics & Raw Paths");
                if (fonts.section) ImGui::PopFont();
                const float det_w = 114.0f;
                ImGui::SameLine(std::max(240.0f, ImGui::GetWindowWidth() - 16.0f - det_w));
                if (draw_teal_button("Auto-Detect", ImVec2(det_w, 26.0f), !model.picker_pending, fonts.small)) {
                    action = LauncherActionKind::AutoDetect;
                }
                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();
                const char *aot_desc = model.builtin_aot_linked
                                           ? "Optional (built-in AOT linked)"
                                           : "Required AOT archive (not built-in)";
                draw_component_row("main_elf", "Main Game Binary", "main.elf", "Primary Switch ELF",
                                   health.main_elf, model.main_elf_buf, model.cfg.main_elf, LauncherActionKind::BrowseMainElf);
                draw_component_row("sdk_elf", "SDK Runtime Binary", "sdk.elf", "System SDK ELF",
                                   health.sdk_elf, model.sdk_elf_buf, model.cfg.sdk_elf, LauncherActionKind::BrowseSdkElf);
                draw_component_row("main_lib", "Main AOT Library", "libsnap_main.a", aot_desc,
                                   health.main_lib, model.main_lib_buf, model.cfg.main_lib, LauncherActionKind::BrowseMainLib);
                draw_component_row("sdk_lib", "SDK AOT Library", "libsnap_sdk.a", aot_desc,
                                   health.sdk_lib, model.sdk_lib_buf, model.cfg.sdk_lib, LauncherActionKind::BrowseSdkLib);
                draw_component_row("romfs", "Game Assets (ROMFS)", "ROMFS folder", "Extracted assets and courses",
                                   health.romfs, model.romfs_buf, model.cfg.romfs, LauncherActionKind::BrowseRomfs);
                draw_component_row("data_dir", "Save & Data Directory", "Save / Data dir", "Profiles, saves, photos",
                                   health.data_dir, model.data_dir_buf, model.cfg.data_dir, LauncherActionKind::BrowseDataDir);
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();
        };

        if (lay.two_column) {
            draw_legacy_card(lay.left_col_w, body_h);
            ImGui::SameLine(0.0f, lay.col_gap);
            draw_display_card(lay.right_col_w, body_h, false);
        } else {
            ImGui::BeginChild("##AdvScroll", ImVec2(lay.shell_w, body_h), ImGuiChildFlags_None);
            const float iw = std::max(280.0f, ImGui::GetContentRegionAvail().x);
            draw_legacy_card(iw, 0.0f);
            ImGui::Spacing();
            draw_display_card(iw, 0.0f, false);
            ImGui::EndChild();
        }
    } else {
        // =====================================================================
        // READY SCREEN (default returning-player home view)
        // =====================================================================
        auto draw_game_ready_card = [&](float card_w, float card_h) {
            ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCardBg);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 16.0f));
            const ImGuiChildFlags cflags = (card_h > 0.0f) ? ImGuiChildFlags_Borders : (ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
            const ImGuiWindowFlags wflags = (card_h > 0.0f) ? ImGuiWindowFlags_None : (ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            ImGui::BeginChild("##GameReadyCard", ImVec2(card_w, card_h), cflags, wflags);
            {
                if (fonts.section) ImGui::PushFont(fonts.section);
                ImGui::TextColored(kColTextPrimary, "Game Installation");
                if (fonts.section) ImGui::PopFont();
                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();

                // Clean hero status block
                const ImVec4 hero_border = health.ready_to_launch
                                               ? kColValidBorder
                                               : (health.cache_verification_failed ? kColInvalidBorder : kColMissingBorder);
                const ImVec4 hero_title_col = health.ready_to_launch
                                                  ? kColValidText
                                                  : (health.cache_verification_failed ? kColInvalidText : kColMissingText);
                const char *hero_title = health.ready_to_launch
                                             ? "New Pok\xC3\xA9mon Snap 2.0.1 is Ready"
                                             : (health.cache_verification_failed
                                                    ? "Cache Integrity Verification Failed"
                                                    : "Game Setup Needs Attention");
                ImGui::PushStyleColor(ImGuiCol_ChildBg, kColRowBg);
                ImGui::PushStyleColor(ImGuiCol_Border, hero_border);
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 14.0f));
                ImGui::BeginChild("##ReadyHero", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
                {
                    if (fonts.section) ImGui::PushFont(fonts.section);
                    ImGui::TextColored(hero_title_col, "%s", hero_title);
                    if (fonts.section) ImGui::PopFont();

                    if (fonts.small) ImGui::PushFont(fonts.small);
                    if (health.using_managed_cache && health.ready_to_launch) {
                        ImGui::TextColored(kColTextSecondary, "Mode: Managed Persistent Cache (%s)  \xE2\x80\xA2  %s",
                                           format_bytes_human(model.cache_status.total_cache_bytes).c_str(),
                                           model.cache_status.full_content_verified
                                               ? "Full Content Verified (SHA-256)"
                                               : "Matches Recorded Manifest (metadata only)");
                        if (!model.cache_status.active.source_dir.empty()) {
                            ImGui::TextColored(kColTextMuted, "Source: %s",
                                               shorten_path_for_display(model.cache_status.active.source_dir, 54).c_str());
                            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", model.cache_status.active.source_dir.c_str());
                        }
                    } else if (health.cache_verification_failed) {
                        ImGui::PushStyleColor(ImGuiCol_Text, kColInvalidText);
                        ImGui::TextWrapped("%s", health.summary_error.c_str());
                        ImGui::PopStyleColor();
                        ImGui::TextColored(kColTextMuted, "Rebuild or verify the cache to re-enable Play (your saves are unaffected).");
                    } else if (health.ready_to_launch) {
                        ImGui::TextColored(kColTextSecondary, "Mode: Existing Manual Configuration (Legacy 6-Path)");
                        ImGui::TextColored(kColTextMuted, "Your existing setup works seamlessly. You can migrate to managed cache anytime.");
                    } else {
                        ImGui::PushStyleColor(ImGuiCol_Text, kColMissingText);
                        ImGui::TextWrapped("%s", health.summary_error.c_str());
                        ImGui::PopStyleColor();
                    }
                    if (fonts.small) ImGui::PopFont();

                    ImGui::Spacing();
                    if (health.cache_verification_failed) {
                        if (draw_teal_button("Rebuild Cache", ImVec2(140.0f, 30.0f), true, fonts.small)) {
                            action = LauncherActionKind::RebuildCache;
                        }
                        ImGui::SameLine(0.0f, 10.0f);
                        if (fonts.small) ImGui::PushFont(fonts.small);
                        if (ImGui::Button("Manage Cache...", ImVec2(142.0f, 30.0f))) {
                            action = LauncherActionKind::GoCacheManager;
                        }
                        ImGui::SameLine(0.0f, 10.0f);
                        if (ImGui::Button("Change Source...", ImVec2(142.0f, 30.0f))) {
                            action = LauncherActionKind::GoSourceSelect;
                        }
                        if (fonts.small) ImGui::PopFont();
                    } else {
                        if (draw_teal_button("Manage Cache...", ImVec2(154.0f, 30.0f), true, fonts.small)) {
                            action = LauncherActionKind::GoCacheManager;
                        }
                        ImGui::SameLine(0.0f, 10.0f);
                        if (fonts.small) ImGui::PushFont(fonts.small);
                        if (ImGui::Button("Change Game Source...", ImVec2(174.0f, 30.0f))) {
                            action = LauncherActionKind::GoSourceSelect;
                        }
                        if (fonts.small) ImGui::PopFont();
                    }
                }
                ImGui::EndChild();
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor(2);

                ImGui::Spacing();

                // Permanent Save & Data Directory card (explicitly separate from cache)
                ImGui::PushStyleColor(ImGuiCol_ChildBg, kColRowBg);
                ImGui::PushStyleColor(ImGuiCol_Border, kColBorderRow);
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 12.0f));
                ImGui::BeginChild("##SaveDataRow", ImVec2(0.0f, 84.0f), ImGuiChildFlags_Borders,
                                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
                {
                    if (fonts.section) ImGui::PushFont(fonts.section);
                    ImGui::TextColored(kColTextPrimary, "Saves, Profiles & Photos");
                    if (fonts.section) ImGui::PopFont();
                    if (fonts.small) ImGui::PushFont(fonts.small);
                    ImGui::TextColored(kColTextMuted, "Stored outside the disposable cache so your progress is always safe.");
                    const std::string dd = model.cfg.data_dir.empty() ? default_data_dir() : model.cfg.data_dir;
                    ImGui::TextColored(kColTextSecondary, "%s", shorten_path_for_display(dd, 50).c_str());
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", dd.c_str());
                    ImGui::SameLine(std::max(200.0f, ImGui::GetWindowWidth() - 16.0f - 88.0f));
                    if (ImGui::Button("Browse", ImVec2(88.0f, 24.0f))) {
                        action = LauncherActionKind::BrowseDataDir;
                    }
                    if (fonts.small) ImGui::PopFont();
                }
                ImGui::EndChild();
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor(2);
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();
        };

        if (lay.two_column) {
            draw_game_ready_card(lay.left_col_w, body_h);
            ImGui::SameLine(0.0f, lay.col_gap);
            draw_display_card(lay.right_col_w, body_h, true);
        } else {
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
            ImGui::BeginChild("##ReadyScroll", ImVec2(lay.shell_w, body_h), ImGuiChildFlags_None);
            const float iw = std::max(280.0f, ImGui::GetContentRegionAvail().x);
            draw_game_ready_card(iw, 0.0f);
            ImGui::Spacing();
            draw_display_card(iw, 0.0f, true);
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();
        }
    }

    // =========================================================================
    // 3. PINNED BOTTOM ACTION BAR (context-aware per screen)
    // =========================================================================
    ImGui::SetCursorPosY(lay.shell_h - lay.footer_h);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCardBg);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 12.0f));
    ImGui::BeginChild("##ActionFooter", ImVec2(lay.shell_w, lay.footer_h), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    {
        const float btn_h = 40.0f;
        const float right_w = (lay.shell_w >= 800.0f) ? 200.0f : 176.0f;
        const float right_x = lay.shell_w - 18.0f - right_w;

        if (model.screen == LauncherScreen::Ready || model.screen == LauncherScreen::AdvancedLegacy) {
            const float save_w = 118.0f;
            const float kde_w = 152.0f;
            ImGui::BeginDisabled(model.launching);
            if (model.screen == LauncherScreen::AdvancedLegacy) {
                if (ImGui::Button("Back", ImVec2(82.0f, btn_h))) {
                    action = health.ready_to_launch ? LauncherActionKind::GoReady : LauncherActionKind::GoWelcome;
                }
                ImGui::SameLine(0.0f, 10.0f);
            }
            if (ImGui::Button("Save Config", ImVec2(save_w, btn_h))) {
                action = LauncherActionKind::SaveConfig;
            }
            ImGui::SameLine(0.0f, 10.0f);
            if (ImGui::Button("Add to KDE Menu", ImVec2(kde_w, btn_h))) {
                action = LauncherActionKind::InstallDesktopMenu;
            }
            ImGui::EndDisabled();

            // Status message in middle
            const float left_end = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + 14.0f;
            if (right_x - left_end > 110.0f) {
                const std::string msg = model.status_msg.empty()
                                            ? (health.ready_to_launch ? "Ready to launch." : "Complete setup to enable Play.")
                                            : model.status_msg;
                const ImVec4 col = model.status_is_error ? kColInvalidText : kColTextSecondary;
                if (fonts.small) ImGui::PushFont(fonts.small);
                ImGui::SetCursorPos(ImVec2(left_end, (lay.footer_h - ImGui::CalcTextSize(msg.c_str()).y) * 0.5f));
                ImGui::PushTextWrapPos(right_x - 12.0f);
                ImGui::TextColored(col, "%s", msg.c_str());
                ImGui::PopTextWrapPos();
                if (fonts.small) ImGui::PopFont();
            }

            // Primary Play CTA
            ImGui::SetCursorPos(ImVec2(right_x, 12.0f));
            const bool play_en = health.ready_to_launch && !model.picker_pending && !model.launching;
            const ImVec2 btn_pos = ImGui::GetCursorScreenPos();
            if (draw_primary_gold_button(model.launching ? "Launching..." : "   Play",
                                         ImVec2(right_w, btn_h), play_en, fonts.section)) {
                action = LauncherActionKind::Play;
            }
            if (!model.launching) {
                ImDrawList *dl = ImGui::GetWindowDrawList();
                const float tri_cx = btn_pos.x + right_w * 0.5f - 28.0f;
                const float tri_cy = btn_pos.y + btn_h * 0.5f;
                const ImU32 tri_col = ImGui::ColorConvertFloat4ToU32(play_en ? kColTextDarkInk : kColTextMuted);
                dl->AddTriangleFilled(ImVec2(tri_cx - 4.0f, tri_cy - 6.0f),
                                      ImVec2(tri_cx - 4.0f, tri_cy + 6.0f),
                                      ImVec2(tri_cx + 6.5f, tri_cy), tri_col);
            }
        } else if (model.screen == LauncherScreen::SourceSelect) {
            if (ImGui::Button("Back", ImVec2(100.0f, btn_h))) {
                action = health.ready_to_launch ? LauncherActionKind::GoReady : LauncherActionKind::GoWelcome;
            }
            ImGui::SetCursorPos(ImVec2(right_x, 12.0f));
            if (draw_primary_gold_button("Validate Files", ImVec2(right_w, btn_h),
                                         !model.draft_source_dir.empty() && !model.picker_pending, fonts.section)) {
                action = LauncherActionKind::RunValidation;
            }
        } else if (model.screen == LauncherScreen::Validate) {
            if (model.validating) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.35f, 0.16f, 0.16f, 1.00f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.48f, 0.20f, 0.20f, 1.00f));
                if (ImGui::Button("Cancel Check", ImVec2(140.0f, btn_h))) {
                    action = LauncherActionKind::CancelValidation;
                }
                ImGui::PopStyleColor(2);
                ImGui::SetCursorPos(ImVec2(right_x, 12.0f));
                draw_primary_gold_button("Continue", ImVec2(right_w, btn_h), false, fonts.section);
            } else {
                if (ImGui::Button("Back", ImVec2(100.0f, btn_h))) {
                    action = LauncherActionKind::GoSourceSelect;
                }
                ImGui::SameLine(0.0f, 10.0f);
                if (ImGui::Button("Retry Check", ImVec2(124.0f, btn_h))) {
                    action = LauncherActionKind::RunValidation;
                }
                ImGui::SetCursorPos(ImVec2(right_x, 12.0f));
                if (draw_primary_gold_button("Continue", ImVec2(right_w, btn_h), model.validation.ok, fonts.section)) {
                    action = LauncherActionKind::GoCachePlan;
                }
            }
        } else if (model.screen == LauncherScreen::CachePlan) {
            if (ImGui::Button("Back", ImVec2(100.0f, btn_h))) {
                action = LauncherActionKind::GoSourceSelect;
            }
            ImGui::SetCursorPos(ImVec2(right_x - 20.0f, 12.0f));
            if (draw_primary_gold_button("Prepare Cache Now", ImVec2(right_w + 20.0f, btn_h),
                                         model.validation.ok && model.validation.disk.sufficient, fonts.section)) {
                action = LauncherActionKind::StartPreparation;
            }
        } else if (model.screen == LauncherScreen::Preparing) {
            if (fonts.small) ImGui::PushFont(fonts.small);
            ImGui::SetCursorPos(ImVec2(18.0f, 24.0f));
            ImGui::TextColored(kColTextSecondary, "Completed stages are preserved if you cancel.");
            if (fonts.small) ImGui::PopFont();
            ImGui::SetCursorPos(ImVec2(right_x, 12.0f));
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.35f, 0.16f, 0.16f, 1.00f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.48f, 0.20f, 0.20f, 1.00f));
            if (ImGui::Button("Cancel Preparation", ImVec2(right_w, btn_h))) {
                action = LauncherActionKind::CancelPreparation;
            }
            ImGui::PopStyleColor(2);
        } else if (model.screen == LauncherScreen::Interrupted) {
            if (ImGui::Button("Change Files", ImVec2(130.0f, btn_h))) {
                action = LauncherActionKind::GoSourceSelect;
            }
            ImGui::SetCursorPos(ImVec2(right_x, 12.0f));
            if (draw_primary_gold_button("Resume Preparation", ImVec2(right_w, btn_h), model.validation.ok, fonts.section)) {
                action = LauncherActionKind::ResumePreparation;
            }
        } else if (model.screen == LauncherScreen::CacheManager) {
            ImGui::BeginDisabled(model.verifying_cache);
            if (ImGui::Button("Back to Launcher", ImVec2(150.0f, btn_h))) {
                model.confirm_clear_cache = false;
                action = health.ready_to_launch ? LauncherActionKind::GoReady : LauncherActionKind::GoWelcome;
            }
            ImGui::EndDisabled();
            if (!model.status_msg.empty()) {
                if (fonts.small) ImGui::PushFont(fonts.small);
                const float msg_x = 184.0f;
                const float wrap_w = std::max(80.0f, lay.shell_w - msg_x - 18.0f);
                const ImVec2 ts = ImGui::CalcTextSize(model.status_msg.c_str(), nullptr, false, wrap_w);
                ImGui::SetCursorPos(ImVec2(msg_x, std::max(8.0f, (lay.footer_h - ts.y) * 0.5f)));
                ImGui::PushTextWrapPos(lay.shell_w - 18.0f);
                ImGui::TextColored(model.status_is_error ? kColInvalidText : kColValidText, "%s", model.status_msg.c_str());
                ImGui::PopTextWrapPos();
                if (fonts.small) ImGui::PopFont();
            }
        } else {
            // Welcome footer
            if (fonts.small) ImGui::PushFont(fonts.small);
            ImGui::SetCursorPos(ImVec2(18.0f, 24.0f));
            ImGui::TextColored(kColTextMuted, "Bring your own copy of New Pok\xC3\xA9mon Snap (Switch v2.0.1).");
            if (fonts.small) ImGui::PopFont();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();

    ImGui::End();
    return action;
}

void render_imgui_to_sdl(SDL_Renderer *renderer, ImDrawData *draw_data) {
    if (!draw_data || draw_data->CmdListsCount == 0) return;

    const float scale_x = draw_data->FramebufferScale.x;
    const float scale_y = draw_data->FramebufferScale.y;
    const float off_x = draw_data->DisplayPos.x;
    const float off_y = draw_data->DisplayPos.y;

    SDL_SetRenderScale(renderer, scale_x, scale_y);

    std::vector<SDL_FColor> colors;
    for (int n = 0; n < draw_data->CmdListsCount; ++n) {
        const ImDrawList *cmd_list = draw_data->CmdLists[n];
        const ImDrawVert *vtx = cmd_list->VtxBuffer.Data;
        const ImDrawIdx *idx = cmd_list->IdxBuffer.Data;

        colors.resize(static_cast<size_t>(cmd_list->VtxBuffer.Size));
        for (int i = 0; i < cmd_list->VtxBuffer.Size; ++i) {
            const ImU32 col = vtx[i].col;
            colors[i].r = ((col >> IM_COL32_R_SHIFT) & 0xFF) / 255.0f;
            colors[i].g = ((col >> IM_COL32_G_SHIFT) & 0xFF) / 255.0f;
            colors[i].b = ((col >> IM_COL32_B_SHIFT) & 0xFF) / 255.0f;
            colors[i].a = ((col >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f;
        }

        for (int cmd_i = 0; cmd_i < cmd_list->CmdBuffer.Size; ++cmd_i) {
            const ImDrawCmd &pcmd = cmd_list->CmdBuffer[cmd_i];
            if (pcmd.UserCallback) {
                pcmd.UserCallback(cmd_list, &pcmd);
                continue;
            }

            SDL_Rect clip{};
            clip.x = static_cast<int>(pcmd.ClipRect.x - off_x);
            clip.y = static_cast<int>(pcmd.ClipRect.y - off_y);
            clip.w = static_cast<int>(pcmd.ClipRect.z - pcmd.ClipRect.x);
            clip.h = static_cast<int>(pcmd.ClipRect.w - pcmd.ClipRect.y);
            if (clip.w <= 0 || clip.h <= 0) continue;
            SDL_SetRenderClipRect(renderer, &clip);

            auto *tex = reinterpret_cast<SDL_Texture *>(static_cast<intptr_t>(pcmd.GetTexID()));
            SDL_RenderGeometryRaw(
                renderer,
                tex,
                reinterpret_cast<const float *>(reinterpret_cast<const char *>(vtx) + offsetof(ImDrawVert, pos)),
                sizeof(ImDrawVert),
                colors.data(),
                sizeof(SDL_FColor),
                reinterpret_cast<const float *>(reinterpret_cast<const char *>(vtx) + offsetof(ImDrawVert, uv)),
                sizeof(ImDrawVert),
                cmd_list->VtxBuffer.Size,
                idx + pcmd.IdxOffset,
                static_cast<int>(pcmd.ElemCount),
                sizeof(ImDrawIdx));
        }
    }
    SDL_SetRenderClipRect(renderer, nullptr);
    SDL_SetRenderScale(renderer, 1.0f, 1.0f);
}

int run_launcher_gui(const std::string &argv0, const std::string &initial_error) {
    const std::string self_exe = resolve_self_exe_path(argv0);
    const std::string exe_dir = self_exe.empty() ? std::string() : fs::path(self_exe).parent_path().string();

    LauncherUiModel model;
    model.cfg_path = launcher_config_path();
    model.version_badge = build_version_badge();
    model.status_msg = initial_error;
    model.status_is_error = !initial_error.empty();

    std::string load_err;
    if (!load_launcher_config(model.cfg_path, model.cfg, load_err) && !load_err.empty()) {
        model.status_msg = load_err;
        model.status_is_error = true;
    }
    model.cache_root = model.cfg.cache_root.empty() ? default_prep_cache_dir() : model.cfg.cache_root;
    if (model.cfg.data_dir.empty()) model.cfg.data_dir = default_data_dir();

    // Check active persistent cache first (fast startup check).
    model.cache_status = fast_check_active_cache(model.cache_root);
    if (model.cache_status.ok) {
        apply_active_cache_to_config(model.cfg, model.cache_status.active, model.cache_root);
    } else if (model.cfg.setup_mode != "cache") {
        // Legacy auto-detect fallback (preserves seamless behavior for existing 6-path users).
        auto_detect_launcher_paths(model.cfg, exe_dir);
    }

    model.draft_source_dir = model.cfg.source_dir;
    model.draft_keys_path = model.cfg.keys_path;
    if (!model.cfg.source_kind.empty()) model.draft_source_mode = model.cfg.source_kind;
    model.detected_emulator_keys = discover_linux_emulator_keys();
    model.screen = determine_initial_screen(model.cfg, model.cache_status, model.builtin_aot_linked);

    AsyncPrepWorker prep_worker;
    AsyncValidationWorker val_worker;
    AsyncCacheVerifyWorker cache_worker;
    bool pending_rebuild_after_val = false;

    while (true) {
        if (!SDL_Init(SDL_INIT_VIDEO)) {
            std::fprintf(stderr, "snap_boot_linux: failed to initialize SDL3 video for launcher GUI: %s\n", SDL_GetError());
            return 1;
        }

        SDL_Window *window = SDL_CreateWindow(
            "New Pok\xC3\xA9mon Snap Recomp \xE2\x80\x94 Launcher",
            1120,
            740,
            SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
        if (!window) {
            std::fprintf(stderr, "snap_boot_linux: failed to create launcher window: %s\n", SDL_GetError());
            SDL_Quit();
            return 1;
        }
        SDL_SetWindowMinimumSize(window, 720, 540);

        SDL_Renderer *renderer = SDL_CreateRenderer(window, nullptr);
        if (!renderer) {
            std::fprintf(stderr, "snap_boot_linux: failed to create SDL3 renderer: %s\n", SDL_GetError());
            SDL_DestroyWindow(window);
            SDL_Quit();
            return 1;
        }
        SDL_SetRenderVSync(renderer, 1);

        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO &io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        apply_launcher_theme();

        float dpi_scale = SDL_GetWindowDisplayScale(window);
        if (dpi_scale < 1.0f) dpi_scale = 1.0f;
        const LauncherFonts fonts = load_launcher_fonts(dpi_scale);

        unsigned char *pixels = nullptr;
        int tex_w = 0, tex_h = 0;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &tex_w, &tex_h);
        SDL_Texture *font_tex = SDL_CreateTexture(
            renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, tex_w, tex_h);
        SDL_UpdateTexture(font_tex, nullptr, pixels, tex_w * 4);
        SDL_SetTextureBlendMode(font_tex, SDL_BLENDMODE_BLEND);
        io.Fonts->SetTexID(static_cast<ImTextureID>(reinterpret_cast<intptr_t>(font_tex)));

        model.launching = false;
        model.sync_buffers_from_cfg();

        auto picker = std::make_shared<PickerState>();
        bool running = true;
        bool launch_requested = false;
        Uint64 last_ticks = SDL_GetTicks();

        SDL_StartTextInput(window);

        auto open_file_picker = [&](PickerTarget t, const char *filter_name, const char *pattern, const std::string &current) {
            std::lock_guard<std::mutex> lk(picker->mu);
            if (picker->pending) return;
            picker->pending = true;
            picker->target = t;
            picker->chosen_path.clear();
            picker->error.clear();
            SDL_ClearError();
            const SDL_DialogFileFilter filters[] = {{filter_name, pattern}};
            const char *def_loc = current.empty() ? nullptr : current.c_str();
            auto *ctx = new DialogCallbackCtx{picker};
            SDL_ShowOpenFileDialog(on_dialog_done, ctx, window, filters, 1, def_loc, false);
        };

        auto open_folder_picker = [&](PickerTarget t, const std::string &current) {
            std::lock_guard<std::mutex> lk(picker->mu);
            if (picker->pending) return;
            picker->pending = true;
            picker->target = t;
            picker->chosen_path.clear();
            picker->error.clear();
            SDL_ClearError();
            const char *def_loc = current.empty() ? nullptr : current.c_str();
            auto *ctx = new DialogCallbackCtx{picker};
            SDL_ShowOpenFolderDialog(on_dialog_done, ctx, window, def_loc, false);
        };

        auto start_prep = [&](bool force_rebuild) {
            PrepRunRequest req;
            req.cache_root = model.cache_root;
            req.exe_dir = exe_dir;
            req.validated = model.validation;
            req.force_rebuild = force_rebuild;
            model.screen = LauncherScreen::Preparing;
            model.status_msg.clear();
            model.status_is_error = false;
            prep_worker.start_preparation(req);
        };

        auto start_validation_async = [&](bool rebuild_on_ok) {
            pending_rebuild_after_val = rebuild_on_ok;
            model.validating = true;
            model.screen = LauncherScreen::Validate;
            model.status_msg.clear();
            model.status_is_error = false;
            val_worker.start(model.draft_source_dir, model.draft_keys_path, model.cache_root, exe_dir, model.draft_source_mode);
        };

        while (running) {
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) {
                switch (ev.type) {
                    case SDL_EVENT_QUIT:
                        running = false;
                        break;
                    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                        if (ev.window.windowID == SDL_GetWindowID(window)) running = false;
                        break;
                    case SDL_EVENT_MOUSE_MOTION:
                        io.AddMousePosEvent(ev.motion.x, ev.motion.y);
                        break;
                    case SDL_EVENT_MOUSE_BUTTON_DOWN:
                    case SDL_EVENT_MOUSE_BUTTON_UP: {
                        int btn = -1;
                        if (ev.button.button == SDL_BUTTON_LEFT) btn = 0;
                        else if (ev.button.button == SDL_BUTTON_RIGHT) btn = 1;
                        else if (ev.button.button == SDL_BUTTON_MIDDLE) btn = 2;
                        if (btn >= 0) io.AddMouseButtonEvent(btn, ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
                        break;
                    }
                    case SDL_EVENT_MOUSE_WHEEL:
                        io.AddMouseWheelEvent(ev.wheel.x, ev.wheel.y);
                        break;
                    case SDL_EVENT_KEY_DOWN:
                    case SDL_EVENT_KEY_UP: {
                        const ImGuiKey ik = sdl_key_to_imgui(ev.key.key);
                        if (ik != ImGuiKey_None) io.AddKeyEvent(ik, ev.type == SDL_EVENT_KEY_DOWN);
                        io.AddKeyEvent(ImGuiMod_Ctrl, (ev.key.mod & SDL_KMOD_CTRL) != 0);
                        io.AddKeyEvent(ImGuiMod_Shift, (ev.key.mod & SDL_KMOD_SHIFT) != 0);
                        io.AddKeyEvent(ImGuiMod_Alt, (ev.key.mod & SDL_KMOD_ALT) != 0);
                        break;
                    }
                    case SDL_EVENT_TEXT_INPUT:
                        io.AddInputCharactersUTF8(ev.text.text);
                        break;
                    default:
                        break;
                }
            }

            // Poll background preparation worker progress
            if (model.screen == LauncherScreen::Preparing) {
                model.prep = prep_worker.snapshot();
                if (model.prep.state == PrepJobState::Succeeded) {
                    prep_worker.wait();
                    apply_active_cache_to_config(model.cfg, model.prep.result_manifest, model.cache_root);
                    model.cfg.keys_path = model.draft_keys_path;
                    model.sync_buffers_from_cfg();
                    model.cache_status = resolve_post_prep_cache_status(model.cache_root, model.prep);
                    if (model.cache_status.ok) {
                        std::string save_err;
                        if (save_launcher_config(model.cfg_path, model.cfg, save_err)) {
                            model.status_msg = "Game cache ready — click Play to launch.";
                            model.status_is_error = false;
                        } else {
                            model.status_msg = "Cache ready, but saving launcher config failed: " + save_err;
                            model.status_is_error = true;
                        }
                        model.screen = LauncherScreen::Ready;
                    } else {
                        model.status_msg = model.cache_status.summary;
                        model.status_is_error = true;
                        model.screen = LauncherScreen::CacheManager;
                    }
                } else if (model.prep.state == PrepJobState::Failed || model.prep.state == PrepJobState::Cancelled) {
                    prep_worker.wait();
                    model.screen = LauncherScreen::Interrupted;
                }
            }

            // Poll background source validation worker
            if (model.validating) {
                SourceValidationReport vrep;
                if (val_worker.take_completed(vrep)) {
                    model.validating = false;
                    model.validation = std::move(vrep);
                    if (!model.validation.source_kind.empty()) {
                        model.draft_source_mode = model.validation.source_kind;
                    }
                    if (!model.validation.keys_path.empty()) {
                        model.draft_keys_path = model.validation.keys_path;
                    }
                    const bool do_rebuild = pending_rebuild_after_val;
                    pending_rebuild_after_val = false;
                    if (do_rebuild && model.validation.ok) {
                        start_prep(true);
                    } else {
                        model.screen = LauncherScreen::Validate;
                    }
                }
            }

            // Poll background cache integrity verification worker
            if (model.verifying_cache) {
                CacheVerifyReport crep;
                if (cache_worker.take_completed(crep)) {
                    model.verifying_cache = false;
                    apply_cache_verify_result(model, std::move(crep));
                }
            }

            // Apply async SDL3 file/folder picker result
            {
                std::lock_guard<std::mutex> lk(picker->mu);
                model.picker_pending = picker->pending;
                if (!picker->pending && picker->target != PickerTarget::None) {
                    if (!picker->chosen_path.empty()) {
                        switch (picker->target) {
                            case PickerTarget::SourceDir:
                                model.draft_source_dir = picker->chosen_path;
                                break;
                            case PickerTarget::KeysFile:
                                model.draft_keys_path = picker->chosen_path;
                                if (model.screen == LauncherScreen::Validate) {
                                    start_validation_async(false);
                                }
                                break;
                            case PickerTarget::MainElf: model.cfg.main_elf = picker->chosen_path; break;
                            case PickerTarget::SdkElf:  model.cfg.sdk_elf  = picker->chosen_path; break;
                            case PickerTarget::MainLib: model.cfg.main_lib = picker->chosen_path; break;
                            case PickerTarget::SdkLib:  model.cfg.sdk_lib  = picker->chosen_path; break;
                            case PickerTarget::Romfs:   model.cfg.romfs    = picker->chosen_path; break;
                            case PickerTarget::DataDir: model.cfg.data_dir = picker->chosen_path; break;
                            case PickerTarget::None: break;
                        }
                        if (picker->target != PickerTarget::SourceDir && picker->target != PickerTarget::KeysFile) {
                            model.sync_buffers_from_cfg();
                            std::string save_err;
                            if (save_launcher_config(model.cfg_path, model.cfg, save_err)) {
                                model.status_msg = "Selection updated and saved.";
                                model.status_is_error = false;
                            } else {
                                model.status_msg = save_err;
                                model.status_is_error = true;
                            }
                        }
                    } else if (!picker->error.empty()) {
                        model.status_msg = picker->error;
                        model.status_is_error = true;
                    }
                    picker->target = PickerTarget::None;
                    picker->chosen_path.clear();
                    picker->error.clear();
                }
            }

            int win_w = 0, win_h = 0, fb_w = 0, fb_h = 0;
            SDL_GetWindowSize(window, &win_w, &win_h);
            SDL_GetWindowSizeInPixels(window, &fb_w, &fb_h);
            io.DisplaySize = ImVec2(static_cast<float>(win_w), static_cast<float>(win_h));
            io.DisplayFramebufferScale = ImVec2(
                win_w > 0 ? static_cast<float>(fb_w) / static_cast<float>(win_w) : 1.0f,
                win_h > 0 ? static_cast<float>(fb_h) / static_cast<float>(win_h) : 1.0f);

            const Uint64 now = SDL_GetTicks();
            io.DeltaTime = std::max(0.001f, static_cast<float>(now - last_ticks) / 1000.0f);
            last_ticks = now;

            ImGui::NewFrame();
            const LauncherActionKind action = draw_launcher_frame(
                model, fonts, static_cast<float>(win_w), static_cast<float>(win_h));
            ImGui::Render();

            SDL_SetRenderDrawColor(renderer, 12, 19, 25, 255);
            SDL_RenderClear(renderer);
            render_imgui_to_sdl(renderer, ImGui::GetDrawData());
            SDL_RenderPresent(renderer);

            switch (action) {
                case LauncherActionKind::None:
                    break;
                case LauncherActionKind::GoWelcome:
                    model.screen = LauncherScreen::Welcome;
                    break;
                case LauncherActionKind::GoSourceSelect:
                    model.detected_emulator_keys = discover_linux_emulator_keys();
                    model.screen = LauncherScreen::SourceSelect;
                    break;
                case LauncherActionKind::GoCachePlan:
                    model.screen = LauncherScreen::CachePlan;
                    break;
                case LauncherActionKind::GoReady:
                    refresh_cache_status_after_navigation(model);
                    model.screen = LauncherScreen::Ready;
                    break;
                case LauncherActionKind::GoCacheManager:
                    refresh_cache_status_after_navigation(model);
                    model.confirm_clear_cache = false;
                    model.screen = LauncherScreen::CacheManager;
                    break;
                case LauncherActionKind::GoAdvancedLegacy:
                    model.screen = LauncherScreen::AdvancedLegacy;
                    break;
                case LauncherActionKind::BrowseSourceDir:
                    open_folder_picker(PickerTarget::SourceDir, model.draft_source_dir);
                    break;
                case LauncherActionKind::BrowseKeysFile:
                    open_file_picker(PickerTarget::KeysFile, "Key Files", "keys;txt", model.draft_keys_path);
                    break;
                case LauncherActionKind::UseDetectedEmulatorKey:
                    if (!model.selected_emulator_key.empty()) {
                        model.draft_keys_path = model.selected_emulator_key;
                    }
                    break;
                case LauncherActionKind::RunValidation:
                    start_validation_async(false);
                    break;
                case LauncherActionKind::CancelValidation:
                    val_worker.request_cancel();
                    break;
                case LauncherActionKind::StartPreparation:
                case LauncherActionKind::ResumePreparation:
                    start_prep(false);
                    break;
                case LauncherActionKind::CancelPreparation:
                    prep_worker.request_cancel();
                    break;
                case LauncherActionKind::VerifyCache:
                    if (!model.verifying_cache) {
                        model.verifying_cache = true;
                        model.status_msg = "Running full SHA-256 content verification in background...";
                        model.status_is_error = false;
                        cache_worker.start(model.cache_root, true);
                    }
                    break;
                case LauncherActionKind::CancelCacheVerify:
                    cache_worker.request_cancel();
                    break;
                case LauncherActionKind::RebuildCache: {
                    const std::string src_dir = !model.draft_source_dir.empty()
                                                    ? model.draft_source_dir
                                                    : model.cache_status.active.source_dir;
                    if (src_dir.empty()) {
                        model.screen = LauncherScreen::SourceSelect;
                    } else {
                        model.draft_source_dir = src_dir;
                        start_validation_async(true);
                    }
                    break;
                }
                case LauncherActionKind::ClearCacheConfirmed: {
                    std::string cerr;
                    if (clean_prep_cache(model.cache_root, cerr)) {
                        model.cache_status = fast_check_active_cache(model.cache_root);
                        if (model.cfg.setup_mode == "cache") {
                            model.cfg.main_elf.clear();
                            model.cfg.sdk_elf.clear();
                            model.cfg.romfs.clear();
                            model.sync_buffers_from_cfg();
                            std::string serr;
                            save_launcher_config(model.cfg_path, model.cfg, serr);
                        }
                        model.status_msg = "Preparation cache cleared. Saves and original game files were preserved.";
                        model.status_is_error = false;
                    } else {
                        model.status_msg = cerr;
                        model.status_is_error = true;
                    }
                    break;
                }
                case LauncherActionKind::AutoDetect: {
                    auto_detect_launcher_paths(model.cfg, exe_dir);
                    model.sync_buffers_from_cfg();
                    std::string save_err;
                    const bool saved = save_launcher_config(model.cfg_path, model.cfg, save_err);
                    const LauncherHealthSummary after = evaluate_launcher_health(model.cfg, &model.cache_status, model.builtin_aot_linked);
                    if (!saved) {
                        model.status_msg = "Auto-detect ran, but saving config failed: " + save_err;
                        model.status_is_error = true;
                    } else {
                        model.status_msg = after.ready_to_launch
                                               ? "All required components detected."
                                               : "Auto-detect finished; some items still need selection.";
                        model.status_is_error = !after.ready_to_launch;
                    }
                    break;
                }
                case LauncherActionKind::BrowseMainElf:
                    open_file_picker(PickerTarget::MainElf, "ELF Files", "elf", model.cfg.main_elf);
                    break;
                case LauncherActionKind::BrowseSdkElf:
                    open_file_picker(PickerTarget::SdkElf, "ELF Files", "elf", model.cfg.sdk_elf);
                    break;
                case LauncherActionKind::BrowseMainLib:
                    open_file_picker(PickerTarget::MainLib, "Static Libraries", "a", model.cfg.main_lib);
                    break;
                case LauncherActionKind::BrowseSdkLib:
                    open_file_picker(PickerTarget::SdkLib, "Static Libraries", "a", model.cfg.sdk_lib);
                    break;
                case LauncherActionKind::BrowseRomfs:
                    open_folder_picker(PickerTarget::Romfs, model.cfg.romfs);
                    break;
                case LauncherActionKind::BrowseDataDir:
                    open_folder_picker(PickerTarget::DataDir, model.cfg.data_dir);
                    break;
                case LauncherActionKind::SaveConfig: {
                    std::string save_err;
                    if (save_launcher_config(model.cfg_path, model.cfg, save_err)) {
                        model.status_msg = "Configuration saved to " + shorten_path_for_display(model.cfg_path, 42);
                        model.status_is_error = false;
                    } else {
                        model.status_msg = save_err;
                        model.status_is_error = true;
                    }
                    break;
                }
                case LauncherActionKind::InstallDesktopMenu: {
                    const char *appimage_env = std::getenv("APPIMAGE");
                    const std::string target_exec = (appimage_env && *appimage_env) ? std::string(appimage_env) : self_exe;
                    const std::string icon_src = resolve_bundled_icon_path(self_exe);
                    std::string desk_msg;
                    const bool ok = install_desktop_integration(target_exec, icon_src, desk_msg);
                    model.status_msg = desk_msg;
                    model.status_is_error = !ok;
                    break;
                }
                case LauncherActionKind::Play: {
                    LauncherHealthSummary hs = evaluate_launcher_health(model.cfg, &model.cache_status, model.builtin_aot_linked);
                    if (hs.ready_to_launch && hs.using_managed_cache) {
                        // Efficient pre-launch revalidation: verifies receipts, ELF SHA-256s, RomFS manifest & listing
                        // without re-hashing the entire 6.9 GiB RomFS on every ordinary launch.
                        const CacheVerifyReport prev = model.cache_status;
                        CacheVerifyReport pre = prelaunch_check_active_cache(model.cache_root);
                        if (pre.ok && prev.ok && prev.full_content_verified &&
                            same_active_cache_identity(prev.active, pre.active)) {
                            pre.full_content_verified = true;
                            pre.summary = prev.summary;
                        }
                        model.cache_status = std::move(pre);
                        hs = evaluate_launcher_health(model.cfg, &model.cache_status, model.builtin_aot_linked);
                    }
                    if (!hs.ready_to_launch) {
                        model.status_msg = hs.summary_error;
                        model.status_is_error = true;
                    } else {
                        std::string save_err;
                        if (!save_launcher_config(model.cfg_path, model.cfg, save_err)) {
                            model.status_msg = "Failed to save configuration before launch: " + save_err;
                            model.status_is_error = true;
                        } else {
                            model.launching = true;
                            launch_requested = true;
                            running = false;
                        }
                    }
                    break;
                }
            }
        }

        val_worker.request_cancel();
        val_worker.wait();
        cache_worker.request_cancel();
        cache_worker.wait();
        prep_worker.request_cancel();
        prep_worker.wait();

        SDL_StopTextInput(window);
        SDL_DestroyTexture(font_tex);
        ImGui::DestroyContext();
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        SDL_Quit();

        if (!launch_requested) {
            return 0;
        }

        std::string launch_err;
        const int game_rc = spawn_and_wait_game(self_exe, model.cfg, launch_err);
        if (game_rc == 0) {
            return 0;
        }
        model.status_msg = launch_err.empty() ? "Game exited with an error." : launch_err;
        model.status_is_error = true;
    }
}

} // namespace snap_linux
