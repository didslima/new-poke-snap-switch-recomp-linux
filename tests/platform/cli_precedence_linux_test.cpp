// SPDX-License-Identifier: MIT
// A command-line flag must beat what the settings file saved, for this run only, and must not be written back (host/cli_flags.h -> setenv in
// host/linux/runner_linux.cpp -> hle::settings::load, which only exports a saved value when the variable is not already set).
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "cli_flags.h"
#include "hle/hle_config.h"
#include "hle/settings.h"

namespace fs = std::filesystem;
extern "C" void os_get_stats(void*) {}
static int g_n = 0, g_fail = 0;
#define CHECK(c) do { ++g_n; if (!(c)) { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static std::string env(const char* n) { const char* v = std::getenv(n); return v ? v : "<unset>"; }

int main() {
  const fs::path base = fs::temp_directory_path() / ("snap_cli_prec_" + std::to_string((unsigned long long)getpid()));
  fs::remove_all(base);
  fs::create_directories(base);
  setenv("HOME", (base / "home").c_str(), 1);   // never touch the real user data
  setenv("XDG_DATA_HOME", (base / "data").c_str(), 1);
  setenv("XDG_CONFIG_HOME", (base / "config").c_str(), 1);
  setenv("SNAP_PROFILES_DIR", (base / "profiles").c_str(), 1);
  for (const char* v : {"SNAP_VSYNC", "SNAP_ANISO", "SNAP_HDR_PHOTOS", "SNAP_SHINY", "SNAP_SHINY_ODDS"}) unsetenv(v);
  hle::load_config("");
  if (hle::config().data_root.compare(0, base.string().size(), base.string()) != 0) { std::printf("refusing to run: the data folder %s is not under %s\n", hle::config().data_root.c_str(), base.c_str()); return 2; }
  fs::create_directories(hle::config().data_root);
  const std::string cfg = hle::config().data_root + "/settings.cfg";
  const std::string saved = "vsync=adaptive\ngfx_aniso=4\nhdr_photos=0\nshiny=4096\n";
  { std::ofstream(cfg) << saved; }

  // Without flags: the saved values become the run's.
  hle::settings::load();
  CHECK(env("SNAP_VSYNC") == "adaptive" && env("SNAP_ANISO") == "4" && env("SNAP_HDR_PHOTOS") == "0");
  CHECK(env("SNAP_SHINY") == "1" && env("SNAP_SHINY_ODDS") == "4096");
  for (const char* v : {"SNAP_VSYNC", "SNAP_ANISO", "SNAP_HDR_PHOTOS", "SNAP_SHINY", "SNAP_SHINY_ODDS"}) unsetenv(v);

  // With flags: exactly what the runner does (setenv of the parsed env), then load.
  const snap_cli::Parsed p = snap_cli::parse({"--vsync", "off", "--aniso", "16", "--hdr-photos", "on", "--shiny", "off"});
  CHECK(p.error.empty());
  for (const auto& kv : p.env) setenv(kv.first.c_str(), kv.second.c_str(), 1);
  hle::settings::load();
  CHECK(env("SNAP_VSYNC") == "off" && env("SNAP_ANISO") == "16" && env("SNAP_HDR_PHOTOS") == "1");
  CHECK(env("SNAP_SHINY") == "0");            // --shiny off wins over the saved odds
  CHECK(env("SNAP_SHINY_ODDS") != "4096");    // and the saved odds are not exported next to it
  // The file is untouched: a flag is for this run only.
  std::ifstream f(cfg);
  const std::string after((std::istreambuf_iterator<char>(f)), {});
  CHECK(after == saved);

  fs::remove_all(base);
  std::printf("cli_precedence_linux_test: %d checks, %d failed\n", g_n, g_fail);
  return g_fail ? 1 : 0;
}
