// SPDX-License-Identifier: GPL-3.0-or-later
// Player command-line flags of the game exe (docs/command-line.md). Header only and free of Windows and runtime includes, so
// tests/hle/cli_flags_test.cpp checks it on its own. host/boot.cpp main() calls parse() first, applies the result, and hands `rest`
// to the older handlers (save import/export, benchmark, shader preparation, the developer boot commands).
//
//   --play                        skip the launcher window and start the game; the process ends when the game closes
//   --safe-mode                   docs/safe-mode.md
//   --fullscreen | --borderless   borderless full-screen window on the chosen monitor (the game has no exclusive mode)
//   --windowed                    a normal window
//   --monitor <n>  --width <px>  --height <px>
//   --steam-deck                  the Steam Deck preset (host/steamdeck.h, docs/steam-deck.md): borderless 1280 x 800, handheld picture settings,
//                                 bigger HUD, Xbox button icons. Flags after it win (--set hud_scale=200, --width ...).
//   --profile <name or id>        the profile to play (also the profile of --import-save / --export-save)
//   --set <key>=<value>           one settings key for this run only (repeatable); a name that starts with SNAP_ sets that variable
//   --romfs <folder>              extracted RomFS folder (sets SNAP_ROMFS; overrides env and extracted/romfs-v262144 fallback)
//   --data-dir <folder>           Windows: one folder for saves, settings, mods, caches and logs. Linux: the config and save folders only (docs/command-line.md)
//   --vsync on|adaptive|fast|off  --aniso off|2|4|8|16  --hdr-photos on|off  --shiny off|on|<n>   (SNAP_VSYNC, SNAP_ANISO, SNAP_HDR_PHOTOS, SNAP_SHINY[_ODDS]; this run only)
//   --crash-prompt on|off         the "closed unexpectedly" notice and the session marker behind it (SNAP_CRASH_PROMPT); this run only
//   --backup on|off  --backup-folder <folder>  --backup-keep <n>  --backup-include <saves,settings,photos>
//                                 the profile backups to a sync folder (docs/sync-backups.md): after the game closes, and with --backups now; this run only
//   --update | --check-install | --report | --restore-backup | --backups | --upscalers | --hdtex | --mods
//                                 one launcher action without the launcher window (host/launcher.cpp run_action); the game does not start.
//                                 No action opens a dialog. --restore-backup, --backups, --upscalers, --hdtex and --mods take everything after them as their
//                                 own arguments (action_takes_args), so the other player flags go before them.
//   --help | -h | /?   --version
#pragma once
#include <cctype>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include "steamdeck.h"

namespace snap_cli {

struct Parsed {
  bool help = false, version = false, play = false, safe = false;
  std::string data_dir, profile, romfs;
  std::string action;                                      // one launcher action (action_names) without its "--", or ""
  std::vector<std::string> action_args;                    // what followed an action that takes arguments (action_takes_args)
  std::vector<std::pair<std::string, std::string>> env;    // variables to set for this run (window flags, --set SNAP_X=v)
  std::vector<std::pair<std::string, std::string>> sets;   // --set key=value, in order
  std::vector<std::string> rest;                           // everything else, in order, for the older handlers
  std::string error;                                       // not empty: print it and exit 2
};

inline std::string on_off(const std::string& s) {
  if (s == "on" || s == "1" || s == "true" || s == "yes") return "1";
  if (s == "off" || s == "0" || s == "false" || s == "no") return "0";
  return "";
}

inline bool is_number(const std::string& s) {
  if (s.empty() || s.size() > 6) return false;
  for (char c : s) if (c < '0' || c > '9') return false;
  return true;
}

// Launcher actions that have a flag of their own: "--" + name.
inline const std::vector<std::string>& action_names() {
  static const std::vector<std::string> k = {"update", "check-install", "report", "restore-backup", "backups", "upscalers", "hdtex", "mods"};
  return k;
}

// These actions own every argument after them (--mods list|conflicts|order|move|enable|disable, docs/mods.md): --restore-backup [latest | <n>], --backups [list | now | auto | verify [<n>] | restore <n|latest> ...], --upscalers [<name> --accept-license <name>],
// --hdtex [the builder's hdtex options]. Without arguments each one prints its state and changes nothing.
inline bool action_takes_args(const std::string& n) { return n == "restore-backup" || n == "backups" || n == "upscalers" || n == "hdtex" || n == "mods"; }

// "saves,settings,photos" (any subset, comma or space separated) -> the same list in lower case, or "" when a word is not one of them.
inline std::string backup_include(const std::string& s) {
  std::string out;
  size_t i = 0;
  while (i <= s.size()) {
    size_t j = s.find_first_of(", ;", i);
    if (j == std::string::npos) j = s.size();
    std::string w = s.substr(i, j - i);
    for (char& c : w) c = (char)std::tolower((unsigned char)c);
    i = j + 1;
    if (w.empty()) continue;
    if (w != "saves" && w != "settings" && w != "photos") return "";
    if (!out.empty()) out += ",";
    out += w;
  }
  return out;
}

inline Parsed parse(const std::vector<std::string>& args) {
  Parsed p;
  auto value = [&](size_t& i, std::string* out) {
    if (i + 1 >= args.size()) { p.error = args[i] + " needs a value"; return false; }
    *out = args[++i];
    return true;
  };
  for (size_t i = 0; i < args.size() && p.error.empty(); i++) {
    const std::string& a = args[i];
    std::string v;
    if (a == "--help" || a == "-h" || a == "/?") p.help = true;
    else if (a == "--version") p.version = true;
    else if (a == "--play") p.play = true;
    else if (a == "--safe-mode") p.safe = true;
    else if (a == "--fullscreen" || a == "--borderless") p.env.push_back({"SNAP_WINDOW_MODE", "borderless"});
    else if (a == "--windowed") p.env.push_back({"SNAP_WINDOW_MODE", "windowed"});
    else if (a == "--steam-deck") {
      for (auto& kv : snapdeck::env()) p.env.push_back(kv);
      for (const snapdeck::Kv& kv : snapdeck::cfg()) p.sets.push_back({kv.key, kv.val});
    }
    else if (a == "--pause-in-background" || a == "--mute-in-background" || a == "--update-check" || a == "--crash-prompt") {
      if (!value(i, &v)) break;
      const std::string b = on_off(v);
      if (b.empty()) { p.error = a + " needs on or off, got \"" + v + "\""; break; }
      p.env.push_back({a == "--pause-in-background" ? "SNAP_WINDOW_PAUSE" : a == "--mute-in-background" ? "SNAP_WINDOW_MUTE_BG" : a == "--crash-prompt" ? "SNAP_CRASH_PROMPT" : "SNAP_UPDATE_CHECK", b});
    } else if (a == "--frame-cap") {
      if (!value(i, &v)) break;
      if (!is_number(v)) { p.error = a + " needs a whole number of frames per second (0 = no extra limit), got \"" + v + "\""; break; }
      p.env.push_back({"SNAP_WINDOW_FRAME_CAP", v});
    } else if (a == "--hdr-photos") {   // HDR copies of exported photos (docs/hdr-photos.md); needs HDR output
      if (!value(i, &v)) break;
      const std::string b = on_off(v);
      if (b.empty()) { p.error = a + " needs on or off, got \"" + v + "\""; break; }
      p.env.push_back({"SNAP_HDR_PHOTOS", b});
    } else if (a == "--shiny") {   // rare shiny Pokemon (runtime/nvn/nvn_shiny.cpp): off, on (the default odds) or 1 in <n>; --shiny 1 forces every Pokemon (test)
      if (!value(i, &v)) break;
      if (v == "off" || v == "0" || v == "no") p.env.push_back({"SNAP_SHINY", "0"});
      else if (v == "on" || v == "yes") p.env.push_back({"SNAP_SHINY", "1"});
      else if (is_number(v) && std::atol(v.c_str()) >= 1) { p.env.push_back({"SNAP_SHINY", "1"}); p.env.push_back({"SNAP_SHINY_ODDS", v}); }
      else { p.error = a + " needs off, on or a whole number n for 1 in n, got \"" + v + "\""; break; }
    } else if (a == "--vsync") {
      if (!value(i, &v)) break;
      if (v == "mailbox") v = "fast";
      if (v != "on" && v != "adaptive" && v != "fast" && v != "off") { p.error = a + " needs on, adaptive, fast or off, got \"" + v + "\""; break; }
      p.env.push_back({"SNAP_VSYNC", v});
    } else if (a == "--aniso") {
      if (!value(i, &v)) break;
      if (v == "off") v = "0";
      if (v != "0" && v != "1" && v != "2" && v != "4" && v != "8" && v != "16") { p.error = a + " needs off, 2, 4, 8 or 16, got \"" + v + "\""; break; }
      p.env.push_back({"SNAP_ANISO", v});
    } else if (a == "--backup") {
      if (!value(i, &v)) break;
      const std::string b = on_off(v);
      if (b.empty()) { p.error = a + " needs on or off, got \"" + v + "\""; break; }
      p.env.push_back({"SNAP_SYNC_BACKUP", b});
    } else if (a == "--backup-folder") {
      if (!value(i, &v)) break;
      if (v.empty()) { p.error = a + " needs a folder"; break; }
      p.env.push_back({"SNAP_SYNC_BACKUP_FOLDER", v});
    } else if (a == "--backup-keep") {
      if (!value(i, &v)) break;
      if (!is_number(v) || std::atol(v.c_str()) < 1 || std::atol(v.c_str()) > 100) { p.error = a + " needs a whole number from 1 to 100, got \"" + v + "\""; break; }
      p.env.push_back({"SNAP_SYNC_BACKUP_KEEP", v});
    } else if (a == "--backup-include") {
      if (!value(i, &v)) break;
      const std::string inc = backup_include(v);
      if (inc.empty()) { p.error = a + " needs some of saves, settings and photos (for example saves,settings), got \"" + v + "\""; break; }
      p.env.push_back({"SNAP_SYNC_BACKUP_INCLUDE", inc});
    } else if (a == "--update-channel") {
      if (!value(i, &v)) break;
      if (v != "stable" && v != "testing") { p.error = a + " needs stable or testing, got \"" + v + "\""; break; }
      p.env.push_back({"SNAP_UPDATE_CHANNEL", v});
    }
    else if (a == "--monitor" || a == "--width" || a == "--height") {
      if (!value(i, &v)) break;
      if (!is_number(v)) { p.error = a + " needs a whole number, got \"" + v + "\""; break; }
      p.env.push_back({a == "--monitor" ? "SNAP_WINDOW_MONITOR" : a == "--width" ? "SNAP_WINDOW_W" : "SNAP_WINDOW_H", v});
    } else if (a == "--profile") {
      if (!value(i, &p.profile)) break;
    } else if (a == "--romfs") {
      if (!value(i, &p.romfs)) break;
      if (p.romfs.empty()) p.error = "--romfs needs a folder";
    } else if (a == "--data-dir") {
      if (!value(i, &p.data_dir)) break;
      if (p.data_dir.empty()) p.error = "--data-dir needs a folder";
    } else if (a == "--set") {
      if (!value(i, &v)) break;
      const size_t eq = v.find('=');
      if (eq == std::string::npos || eq == 0) { p.error = "--set needs key=value, got \"" + v + "\""; break; }
      const std::string k = v.substr(0, eq), val = v.substr(eq + 1);
      if (k.compare(0, 5, "SNAP_") == 0) p.env.push_back({k, val});
      else p.sets.push_back({k, val});
    } else {
      bool act = false;
      if (a.compare(0, 2, "--") == 0) for (const std::string& n : action_names()) if (a.compare(2, std::string::npos, n) == 0) act = true;
      if (!act) { p.rest.push_back(a); continue; }
      if (!p.action.empty()) { p.error = "only one of --" + p.action + " and " + a + " at a time"; break; }
      p.action = a.substr(2);
      if (action_takes_args(p.action)) {
        p.action_args.assign(args.begin() + (std::ptrdiff_t)i + 1, args.end());
        break;
      }
    }
  }
  if (p.error.empty() && !p.action.empty() && p.play) p.error = "--" + p.action + " does not start the game; leave out --play";
  if (p.error.empty() && !p.action.empty() && !p.rest.empty()) p.error = "--" + p.action + " cannot be used with " + p.rest[0];
  return p;
}

// The first "--" option in `rest` that no handler knows, or "". The lists are the options host/boot.cpp, host/benchmark.cpp and
// host/shaderprep.cpp read; an option added there must be added here.
inline std::string first_unknown(const std::vector<std::string>& rest) {
  static const char* const kTakesValue[] = {"--import-save", "--export-save", "--benchmark-view", "--courses", "--main", "--sdk", "--probe",
                                            "--iters", "--trace", "--timeout", "--stub"};
  static const char* const kPlain[] = {"--benchmark", "--benchmark-capped", "--benchmark-uncapped", "--prepare-shaders", "--force", "--visible",
                                       "--list", "--stop", "--libc", "--stop-after-init"};
  for (size_t i = 0; i < rest.size(); i++) {
    const std::string& a = rest[i];
    if (a.compare(0, 2, "--") != 0) continue;
    bool known = false;
    for (const char* k : kTakesValue) if (a == k) { known = true; i++; break; }
    if (!known) for (const char* k : kPlain) if (a == k) { known = true; break; }
    if (!known) return a;
  }
  return "";
}

// "builder_version": "<x>" out of config.json text, or "" (a development build has no config.json).
inline std::string version_from_config(const std::string& text) {
  const char* key = "\"builder_version\"";
  size_t k = text.find(key);
  if (k == std::string::npos) return "";
  size_t a = text.find('"', text.find(':', k + 17));
  if (a == std::string::npos) return "";
  size_t b = text.find('"', a + 1);
  if (b == std::string::npos) return "";
  return text.substr(a + 1, b - a - 1);
}

inline const char* help_text() {
  return "Snap Recomp\n"
         "\n"
         "  SnapRecomp.exe                    open the launcher\n"
         "  SnapRecomp.exe --play [options]   start the game without the launcher window\n"
         "\n"
         "Options:\n"
         "  --play                       skip the launcher window; the process ends when the game closes\n"
         "  --safe-mode                  mods, HD packs, enhanced effects and the shader cache off for this start\n"
         "  --fullscreen, --borderless   borderless full-screen window\n"
         "  --windowed                   normal window\n"
         "  --monitor <n>                monitor number, 0 is the first\n"
         "  --width <px> --height <px>   window size\n"
         "  --profile <name>             profile to play or to import to / export from\n"
         "  --romfs <folder>             extracted RomFS folder (overrides SNAP_ROMFS)\n"
         "  --set <key>=<value>          one setting for this start only, repeatable (keys: docs/command-line.md);\n"
         "                               a name that starts with SNAP_ sets that environment variable\n"
#ifdef _WIN32
         "  --data-dir <folder>          keep saves, settings, mods, caches and logs in this folder\n"
#else
         "  --data-dir <folder>          keep the config and the saves in this folder (<folder>/config, <folder>/save); mods, caches and logs stay where they are\n"
#endif
         "  --vsync on|adaptive|fast|off  swapchain present mode (fast = mailbox); a mode the driver lacks falls back and is logged\n"
         "  --aniso off|2|4|8|16          anisotropic filtering (off = the game's own)\n"
         "  --hdr-photos on|off           also write an HDR PNG copy of each exported photo (needs HDR output)\n"
         "  --shiny off|on|<n>            rare shiny Pokemon: on = the default odds, <n> = 1 in n\n"
         "  --crash-prompt on|off        tell me at the next start when the last session did not close (default on)\n"
         "  --backup on|off              copy the profile to the backup folder when the game closes\n"
         "  --backup-folder <folder>     where the backup zips go (a Syncthing, Nextcloud or Dropbox folder, for example)\n"
         "  --backup-keep <n>            backup zips kept per profile, 1 to 100 (default 3)\n"
         "  --backup-include <list>      what goes in: any of saves, settings, photos (default all three)\n"
         "\n"
         "Launcher actions without the launcher window (the game does not start):\n"
         "  --update                     install the newest version; it runs in its own window (exit 0 = started)\n"
         "  --check-install              check the game files and print the result (exit 0 = all good, 1 = something is wrong)\n"
         "  --report                     make the problem report zip and print where it is; nothing is uploaded\n"
#ifdef _WIN32
         "  --restore-backup [latest|<n>]\n"
#else
         "  --restore-backup [latest|<n>|pending [confirm|cancel]]\n"
#endif
         "                               list the save backups, or put one back (no window)\n"
         "  --backups [list | now | config | verify [<n>] | restore <n|latest> [--into-current --yes]]\n"
         "                               the profile backups: list them, back up now, save the --backup* flags (config), check one, or restore one into a new profile (no window)\n"
         "  --mods [list|conflicts [--files] [<id>]|order <id>...|move <id> up|down|top|bottom|<n>|enable <id>...|disable <id>...]\n"
         "                               mod packs in priority order, which pack wins each shared file, or change the order (no window)\n"
         "  --upscalers [<name> --accept-license <name>]\n"
         "                               list DLSS / FSR / XeSS, or download one whose license you accept (no window)\n"
         "  --hdtex [options]            HD texture state, or the HD texture tool with its own options (no window)\n"
         "\n"
         "Other commands (no game window unless noted):\n"
         "  --import-save <folder or zip>, --export-save <folder>\n"
         "  --benchmark [--benchmark-capped | --benchmark-uncapped] [--benchmark-view <file>]   plays the benchmark ride\n"
         "  --prepare-shaders [--force] [--visible] [--list] [--stop] [--courses <list>]\n"
         "  --help, --version\n";
}

}  // namespace snap_cli
