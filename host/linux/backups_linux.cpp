// SPDX-License-Identifier: MIT
#include "backups_linux.h"

#include <spawn.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "cli_flags.h"
#include "hle/hle.h"
#include "hle/hle_config.h"
#include "hle/profiles.h"
#include "hle/save_backup.h"
#include "hle/sync_backup.h"

extern char** environ;

namespace snap_linux {

int run_backups_command(const std::vector<std::string>& args, const std::function<void(const std::string&)>& say) {
  namespace sb = hle::syncbackup;
  hle::load_config("");
  const std::string dir = sb::config_dir();
  const sb::Settings set = sb::read_settings(dir);
  const std::string sub = args.empty() ? "list" : args[0];
  if (sub != "list" && sub != "now" && sub != "auto" && sub != "verify" && sub != "restore" && sub != "config") {
    say("--backups takes list, now, config, verify [<number>] or restore <number|latest> [--into-current --yes], got \"" + sub + "\"");
    return 2;
  }
  if (sub == "config") {   // Linux has no launcher page for these: this keeps the --backup* flags of this command line in backup.json
    std::string err;
    if (set.enabled && set.folder.empty()) { say("Backups are on but no folder is chosen. Add --backup-folder <folder>."); return 1; }
    if (!sb::write_settings(dir, set, &err)) { say("The backup settings were not saved. " + err); return 1; }
    say(std::string("Backups are ") + (set.enabled ? "on" : "off") + ", folder " + (set.folder.empty() ? "(none)" : set.folder) + ", keep " + std::to_string(set.keep) +
        ", include " + sb::include_text(set) + ". Saved in " + sb::settings_path(dir) + ".");
    return 0;
  }
  if (sub == "auto" && (!set.enabled || set.folder.empty())) return 0;
  if (set.folder.empty()) {
    say("No backup folder is set. Use --backup-folder <folder> (with --backup on), or set SNAP_SYNC_BACKUP_FOLDER.");
    return sub == "list" ? 0 : 1;
  }
  if (sub == "list" || sub == "verify" || sub == "restore") {
    const auto backups = sb::list_backups(set.folder);
    if (sub == "list") {
      if (backups.empty()) { say("There are no backups in " + set.folder + " yet."); return 0; }
      say("Backups in " + set.folder + ", newest first:");
      for (size_t i = 0; i < backups.size(); ++i) say("  " + std::to_string(i + 1) + "  " + sb::describe(backups[i]) + (backups[i].valid ? "  " + backups[i].summary : ""));
      return 0;
    }
    size_t pick = 0;
    const std::string which = args.size() > 1 ? args[1] : "latest";
    if (which != "latest") {
      if (!snap_cli::is_number(which) || std::atoi(which.c_str()) < 1) { say("Pick a backup by its number from --backups list, or latest; got \"" + which + "\""); return 2; }
      pick = (size_t)std::atoi(which.c_str()) - 1;
    }
    if (pick >= backups.size()) {
      say(backups.empty() ? "There are no backups in " + set.folder + " yet." : "There is no backup number " + which + "; the list has " + std::to_string(backups.size()) + ".");
      return 1;
    }
    const sb::Backup& b = backups[pick];
    if (sub == "verify") {
      std::string err;
      if (!sb::verify_zip(b.path, &err)) { say(b.file + " did not verify: " + err); return 1; }
      say(b.file + " verified: every file matches its manifest.");
      return 0;
    }
    bool into_current = false, yes = false;
    for (size_t i = 2; i < args.size(); ++i) {
      if (args[i] == "--into-current") into_current = true;
      else if (args[i] == "--yes") yes = true;
      else { say("Unknown option " + args[i] + " for --backups restore (--into-current, --yes)"); return 2; }
    }
    if (into_current && !yes) { say("Replacing the current profile's save needs --yes as well. Without --into-current the backup goes into a new profile."); return 2; }
    sb::Source src;
    std::string err;
    if (!sb::resolve_source("", &src, &err)) { say(err); return 1; }
    sb::RestoreReport rep;
    bool running = false;
    const bool ok = into_current ? sb::restore_replace_current(b.path, src, sb::RestoreOptions(), true, &rep, &err, &running)
                                 : sb::restore_new_profile(b.path, src, sb::RestoreOptions(), &rep, &err);
    if (!ok) { say("The backup was not restored. " + err); return 1; }
    say(into_current ? "The current profile now holds the backup from " + hle::profiles::format_time(b.when) + "."
                     : "The backup from " + hle::profiles::format_time(b.when) + " is now the new profile \"" + rep.profile_name + "\".");
    say(hle::saveport::format_report(rep.save, true));
    if (rep.settings_restored) say("Settings restored.");
    say("Photos: " + std::to_string(rep.photos_restored) + " restored, " + std::to_string(rep.photos_kept) + " already there (never overwritten).");
    for (const std::string& n : rep.notes) say(n);
    return 0;
  }
  // now | auto
  sb::Source src;
  std::string err;
  if (!sb::resolve_source("", &src, &err)) { say(err); sb::RunResult f; f.message = err; sb::write_last(dir, f); return 1; }
  if (sub == "auto") {   // the game that started this has just closed: give it a moment to release the save folder (its flock goes with the process)
    for (int i = 0; i < 40 && hle::profiles::save_in_use(src.save_root); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(500));
  }
  const sb::RunResult r = sb::run_backup(src, set, sub == "now");
  sb::write_last(dir, r);
  say(r.message);
  for (const std::string& n : r.notes) say(n);
  return r.outcome == sb::Outcome::Made || r.outcome == sb::Outcome::Unchanged ? 0 : 1;
}

int run_restore_backup_command(const std::vector<std::string>& args, const std::function<void(const std::string&)>& say) {
  hle::load_config("");
  std::string label;
  const std::string root = hle::saveport::target_save_root("", &label);
  if (root.empty()) { say("No save folder could be chosen: " + label); return 1; }
  const auto backups = hle::savebackup::list(root);
  if (args.empty()) {
    if (backups.empty()) { say("There are no backups of " + label + " yet. A backup is made each time the game starts and before every import or restore."); return 0; }
    say("Backups of " + label + ", newest first:");
    for (size_t i = 0; i < backups.size(); ++i) {
      char line[64];
      std::snprintf(line, sizeof line, "  %zu  %.1f MB  ", i + 1, (double)backups[i].bytes / (1024.0 * 1024.0));
      say(line + hle::savebackup::describe(backups[i]) + (backups[i].valid ? "" : "  (damaged: " + backups[i].problem + "; cannot be restored)"));
    }
    say("Put one back with --restore-backup <number> or --restore-backup latest. Your current save is backed up first.");
    return 0;
  }
  if (!args.empty() && args[0] == "pending") {   // the request queued from the game's menu: see it, confirm it when it is old, or drop it
    const std::string sub = args.size() > 1 ? args[1] : "";
    if (args.size() > 2 || (!sub.empty() && sub != "confirm" && sub != "cancel")) { say("usage: --restore-backup pending [confirm|cancel]"); return 2; }
    hle::savebackup::RestoreRequest rq;
    if (!hle::savebackup::queued_restore_info(root, &rq)) { say("No restore is queued for " + label + "."); return sub == "confirm" ? 1 : 0; }
    if (sub == "cancel") {
      hle::savebackup::cancel_queued_restore(root);
      say("The queued restore of " + rq.folder + " was cancelled. Your save and your backups were not touched.");
      return 0;
    }
    const std::string when = hle::profiles::format_time(rq.queued_at);
    if (sub == "confirm") {
      std::string err;
      if (!hle::savebackup::renew_queued_restore(root, &err)) { say(err); return 1; }
      say("The restore of " + rq.folder + " (queued " + when + ") is confirmed. It is applied the next time the game starts; your current save is backed up first.");
      return 0;
    }
    say("A restore of " + rq.folder + " of " + label + " is queued (" + (rq.future ? std::string("date not trusted") : when + (rq.stamped ? "" : ", from the file's date") + ", " + std::to_string(rq.age_seconds / 3600) + " hours ago") + ").");
    if (rq.future) say("Its date cannot be trusted (" + rq.why + "), so the game will NOT apply it by itself. Run --restore-backup pending confirm to apply it at the next start, or --restore-backup pending cancel to drop it.");
    else if (rq.stale) say("It is older than " + std::to_string(hle::savebackup::kRestoreRequestMaxAgeHours) + " hours, so the game will NOT apply it by itself. Run --restore-backup pending confirm to apply it at the next start, or --restore-backup pending cancel to drop it.");
    else say("It is applied the next time the game starts. Run --restore-backup pending cancel to drop it.");
    return 0;
  }
  size_t pick = 0;
  if (args.size() != 1) { say("--restore-backup takes one argument: latest, or a number from its list"); return 2; }
  if (args[0] != "latest") {
    if (!snap_cli::is_number(args[0]) || std::atoi(args[0].c_str()) < 1) { say("--restore-backup takes latest or a number from its list, got \"" + args[0] + "\""); return 2; }
    pick = (size_t)std::atoi(args[0].c_str()) - 1;
  } else {   // the newest one that holds a loadable save (a damaged folder is listed but is not a backup)
    const int k = hle::savebackup::newest_intact(root, backups);
    if (k < 0 && !backups.empty()) { say("None of the " + std::to_string(backups.size()) + " backups of " + label + " is intact, so nothing was restored. Run --restore-backup to see what is wrong with each."); return 1; }
    pick = k < 0 ? 0 : (size_t)k;
  }
  if (pick >= backups.size()) { say(backups.empty() ? "There are no backups of " + label + " yet." : "There is no backup number " + args[0] + "; the list has " + std::to_string(backups.size()) + "."); return 1; }
  hle::saveport::Report r;
  std::string err;
  bool running = false;
  if (!hle::savebackup::restore(root, backups[pick].folder, &r, &err, &running)) { say("The backup was not restored. " + err); return 1; }
  say("The backup from " + hle::savebackup::describe(backups[pick]) + " was restored.\n" + hle::saveport::format_report(r, true));
  return 0;
}

bool spawn_backup_after_exit() {
  const char* sd = std::getenv("SNAP_SAVE_DIR");
  const char* force = std::getenv("SNAP_SYNC_BACKUP");
  if (sd && *sd && !(force && *force == '1')) return false;   // a test run keeps its own folders
  const hle::syncbackup::Settings set = hle::syncbackup::read_settings(hle::syncbackup::config_dir());
  if (!set.enabled || set.folder.empty()) return false;
  // From an AppImage start the new copy through the AppImage itself: this process's own binary lives in a mount that goes away with the game.
  std::string exe;
  if (const char* ai = std::getenv("APPIMAGE"); ai && *ai) exe = ai;
  else {
    char buf[4096];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return false;
    exe.assign(buf, (size_t)n);
  }
  std::vector<std::string> envs;
  for (char** e = environ; e && *e; ++e) envs.push_back(*e);
  std::vector<char*> envp;
  for (auto& s : envs) envp.push_back(s.data());
  envp.push_back(nullptr);
  std::string a0 = exe, a1 = "--backups", a2 = "auto";
  char* argv[] = {a0.data(), a1.data(), a2.data(), nullptr};
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", 0, 0);
  posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", 1, 0);
  posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", 1, 0);
  posix_spawnattr_t at;
  posix_spawnattr_init(&at);
  posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSID);   // its own session: closing the terminal or the game's process group does not stop it
  pid_t pid = 0;
  const int rc = posix_spawn(&pid, exe.c_str(), &fa, &at, argv, envp.data());
  posix_spawn_file_actions_destroy(&fa);
  posix_spawnattr_destroy(&at);
  return rc == 0;
}

}  // namespace snap_linux
