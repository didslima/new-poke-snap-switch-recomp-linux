// SPDX-License-Identifier: MIT
// Old and newer settings files must load without harm (docs/option-audit-linux.md). Upstream v1.5.0 retired 61 settings keys ("kRetiredKeys": a saved value
// reads as unset there); this fork keeps them, so a file written by either side has to load here: nothing is dropped, nothing is rewritten by a plain load,
// a later change of one setting keeps every other key (including ones this build has never heard of), and a config.json with unknown keys loads.
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "hle/hle_config.h"
#include "hle/settings.h"

namespace fs = std::filesystem;
extern "C" void os_get_stats(void*) {}
static int g_n = 0, g_fail = 0;
#define CHECK(c) do { ++g_n; if (!(c)) { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static std::string slurp(const fs::path& p) { std::ifstream f(p, std::ios::binary); return std::string((std::istreambuf_iterator<char>(f)), {}); }

// Every key upstream v1.5.0 retired (runtime/hle/settings.cpp kRetiredKeys, 2026-12-08 option audit), each with a value an older file could hold.
static const char* const kRetiredFile =
    "# per-profile settings (edited by the F1 menu)\n"
    "contact_shadows=1\n"
    "foliage_aa=1\n"
    "leaf_translucency=1\n"
    "soft_particles=1\n"
    "specular_aa=1\n"
    "gfx_pom=1\n"
    "gfx_bounce=1\n"
    "rt_reflect=1\n"
    "rt_gi=1\n"
    "rt_gi_rays=1\n"
    "atmos_shafts=1\n"
    "atmos_fog=1\n"
    "atmos_exposure=1\n"
    "atmos_bloom=1\n"
    "atmos_clouds=1\n"
    "atmos_sky=1\n"
    "water_ssr=1\n"
    "water_caustics=1\n"
    "water_foam=1\n"
    "water_ocean=1\n"
    "gfx_bokeh_dof=1\n"
    "gfx_motion_blur=1\n"
    "look=enhanced\n"
    "look_intensity=1.0\n"
    "gfx_hdr_expand=1\n"
    "gfx_pass_bloom=1\n"
    "gfx_pass_dof=1\n"
    "gfx_pass_grain=1\n"
    "gfx_pass_aberration=1\n"
    "ssao_quality=1\n"
    "gfx_ssao_samples=1\n"
    "gfx_ssao_hbao=1\n"
    "gfx_lod_bias=1\n"
    "gfx_distant_scenery=1\n"
    "gfx_lod_dist=3\n"
    "gfx_lod_force0=1\n"
    "gfx_draw_dist=4\n"
    "gfx_full_rate_anim=1\n"
    "frame_generation=on\n"
    "smooth_camera=1\n"
    "gfx_gpl=1\n"
    "ui_smooth=1\n"
    "neo_speed=1.5\n"
    "film=100\n"
    "skip_cutscenes=1\n"
    "shiny=512\n"
    "spawn_rand=1\n"
    "spawn_seed=1\n"
    "freecam=1\n"
    "freecam_freeze=1\n"
    "hires_photos=1\n"
    "hdr_photos=1\n"
    "audio_resampler=1\n"
    "audio_range=1\n"
    "stick_curve=1\n"
    "stick_deadzone=1\n"
    "gyro_smooth=1\n"
    "gyro_dead=1\n"
    "gyro_avg=1\n"
    "raw_mouse=1\n"
    "mouse_window_ms=1\n"
    // keys no build here has ever read: a file from a newer version, or a typo
    "future_option_a=on\n"
    "gfx_made_up=2.5\n";

int main() {
  const fs::path base = fs::temp_directory_path() / ("snap_cfg_compat_" + std::to_string((unsigned long long)getpid()));
  fs::remove_all(base);
  fs::create_directories(base);
  setenv("HOME", (base / "home").c_str(), 1);
  setenv("XDG_DATA_HOME", (base / "data").c_str(), 1);
  setenv("XDG_CONFIG_HOME", (base / "config").c_str(), 1);
  setenv("SNAP_PROFILES_DIR", (base / "profiles").c_str(), 1);
  unsetenv("SNAP_SAFE_MODE");

  // 1. config.json with keys this build does not know (and one it does): loads, the known one is honored.
  const fs::path cj = base / "config.json";
  { std::ofstream(cj) << "{\"save_backup_keep\": 4, \"crash_prompt\": false, \"shader_workers\": 8, \"some_future\": {\"a\": [1,2,3]}, \"data_root\": \"" << (base / "data" / "SnapRecomp").string() << "\"}"; }
  hle::load_config(cj.string());
  CHECK(hle::config().save_backup_keep == 4);
  if (hle::config().data_root.compare(0, base.string().size(), base.string()) != 0) { std::printf("refusing to run: the data folder %s is not under %s\n", hle::config().data_root.c_str(), base.c_str()); return 2; }
  CHECK(hle::config().data_root == (base / "data" / "SnapRecomp").string());

  // 2. a settings file full of retired and unknown keys: a plain load changes nothing on disk.
  fs::create_directories(hle::config().data_root);
  const fs::path cfg = fs::path(hle::config().data_root) / "settings.cfg";
  { std::ofstream(cfg, std::ios::binary) << kRetiredFile; }
  const std::string before = slurp(cfg);
  hle::settings::load();
  CHECK(slurp(cfg) == before);
  // ... and every retired key still reads back, so going to the other build and back loses nothing.
  CHECK(hle::settings::get("neo_speed", "") == "1.5");
  CHECK(hle::settings::get("film", "") == "100");
  CHECK(hle::settings::get("future_option_a", "") == "on");
  CHECK(hle::settings::get("gfx_made_up", "") == "2.5");
  CHECK(hle::settings::get("gfx_gpl", "") == "1");               // retired upstream and not implemented here: kept, inert
  CHECK(hle::settings::get("stick_deadzone", "") == "1");

  // 3. changing one setting keeps all the others, including the unknown ones.
  hle::settings::set("fps_target", "120");
  const std::string after = slurp(cfg);
  CHECK(after.find("fps_target=120") != std::string::npos);
  CHECK(after.find("future_option_a=on") != std::string::npos && after.find("gfx_made_up=2.5") != std::string::npos);
  int kept = 0, total = 0;
  { std::string line; std::istringstream is(before); while (std::getline(is, line)) { if (line.empty() || line[0] == '#') continue; ++total; if (after.find(line + "\n") != std::string::npos) ++kept; } }
  CHECK(total > 60 && kept == total);

  fs::remove_all(base);
  std::printf("config_compat_linux_test: %d checks, %d failed\n", g_n, g_fail);
  return g_fail ? 1 : 0;
}
