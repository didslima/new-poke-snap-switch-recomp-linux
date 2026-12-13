// SPDX-License-Identifier: MIT
// Whole-save backups, kept beside the live save and never inside it:
//   <save_root>\..\backup\<YYYYMMDD-HHMMSS>-<reason>\<uid>\gens\<n>, CURRENT   (the layout copy_consistent writes: one consistent
//   generation per user, so a backup is itself a valid save root)
// <save_root> is <profiles>\<id>\save for a profile (so the backups sit in <profiles>\<id>\backup), else <save_root>-backup.
// Reasons: "launch" (every start, before the game mounts the save; skipped when the newest backup already holds the same
// generations), "import" and "restore" (before a save import or a restore replaces the current save).
// Retention: the newest `keep` launch backups, and separately the newest max(`keep`, kSafetyKeep) import/restore backups (so launches never push
// out the copy taken before an import, and a launch never prunes them at all). keep = hle.json "save_backup_keep" / env SNAP_SAVE_BACKUP_KEEP,
// default kDefaultKeep (3 on Linux, where one generation of a long-played save is over a gigabyte; 10 on Windows); 0 turns it all off.
// Only backups that hold a loadable save count toward `keep` and are ever deleted; a folder that holds none is left alone. A new backup is
// checked (sizes, generations) before it gets its final name and before any older one is removed, and nothing is started when the disk is clearly
// too full for it (see FreeSpaceProbe).
// Nothing here deletes or rewrites the live save: restore goes through saveport::import_save, which writes a new generation and
// keeps the one that was current.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "save_port.h"

namespace hle {
namespace savebackup {

#ifdef _WIN32
constexpr int kDefaultKeep = 10;   // launch backups kept
#else
constexpr int kDefaultKeep = 3;    // Linux: each copy can be over a gigabyte (docs/save-backups.md "Disk use")
#endif
constexpr int kSafetyKeep = 10;    // import/restore backups kept at least, on every platform: the copy taken before a destructive step is never pruned to the launch count

struct Entry {
  std::string folder;   // directory name under backup_root (also what restore() takes)
  std::string reason;   // launch | import | restore
  int64_t when = 0;     // unix seconds (from the folder name)
  int64_t bytes = 0;
  bool valid = true;    // intact: see inspect below. False = damaged or incomplete; never counted, never pruned, never picked by "latest", restore refuses it
  std::string problem;  // when !valid: what is wrong, for the player
};

int keep_count();                                          // env SNAP_SAVE_BACKUP_KEEP, else config().save_backup_keep, else kDefaultKeep
std::string backup_root(const std::string& save_root);     // where the backups of that save live
// Free space probe: returns true and sets *available (bytes) when it knows; false = unknown (the copy then goes ahead and a full disk is handled as a copy
// failure). nullptr = the real one (std::filesystem::space). `after_copy` runs on the finished temporary copy, before it is verified (tests damage it here).
struct TestHooks {
  bool (*free_space)(const std::string& dir, uint64_t* available) = nullptr;
  void (*after_copy)(const std::string& tmp_dir) = nullptr;
};
void set_test_hooks(const TestHooks& h);
// Tests only (declared by the tests, not here): prune_for_test and set_test_lock_errno, see tests/hle/save_backup_test_api.h.
// Bytes a backup of this save will need (the committed generation of every user folder, plus photos_hd), without the safety margin.
uint64_t estimate_backup_bytes(const std::string& save_root);
// Checks one backup folder. Without `deep` it reads no file contents: a backup made by this version carries BACKUP.manifest (every file with its size and
// a checksum, and the generation each user folder committed), and it passes when the files and sizes are exactly the listed ones, the generation markers still
// name the listed generations, and the small metadata files are byte for byte what they were. `deep` also reads every file and compares the checksum (restore
// does this before touching anything). A backup without a manifest (made before this check existed) passes when each user folder's generation holds the game's
// save files with the sizes the importer requires. Neither can tell whether the game would load the data: that needs the game; truncation, missing files,
// a changed marker and (deep) changed bytes are what is caught.
bool inspect(const std::string& backup_folder, bool deep, std::string* problem);
// Index in `backups` (list(), newest first) of the newest backup that passes a deep inspection (every byte checksummed), or -1. "latest" means this one:
// a newer backup that is damaged, even in a way only reading it shows, is skipped, and it is never chosen over an intact older one.
int newest_intact(const std::string& save_root, const std::vector<Entry>& backups);
// Copies the current save. `made` gets the new folder name, or stays empty when there was nothing to copy or the newest backup is
// identical. False (err set) only when a copy was needed and failed; callers log it and carry on, a failed backup never blocks the game.
bool make(const std::string& save_root, const char* reason, std::string* made, std::string* err, int keep = -1);
std::vector<Entry> list(const std::string& save_root);     // newest first
// Puts a backup back as the current save (a new generation; the one that was current stays as a backup generation). Takes a
// "restore" backup of the current save first. Refused while a game holds the save folder.
bool restore(const std::string& save_root, const std::string& folder, saveport::Report* rep, std::string* err, bool* refused_running = nullptr);
std::string describe(const Entry& e);                      // "2026-11-15 23:10 (at start)"

// Restore from inside a running game (F1 > Saves): the running game holds the save folder, so the pick is queued in <backup root>\restore.pending and
// applied at the next start (apply_queued_restore, right after backup_at_launch). The restart is the caller's.
bool queue_restore(const std::string& save_root, const std::string& folder, std::string* err);
std::string queued_restore(const std::string& save_root);       // the folder name waiting for the next start, or ""
void cancel_queued_restore(const std::string& save_root);
// A request carries the time it was made ("queued <unix seconds>" under the folder name). On Linux a request older than kRestoreRequestMaxAgeHours is not
// applied by itself at a start: the save may have moved on a lot since (a failed or blocked request is kept, see apply_queued_restore), and putting an old
// backup back unasked is the one thing this must not do. It stays, untouched, until the player confirms it (renew) or cancels it. A request from an older
// version has no time; its file's modification time stands in. Windows keeps its single try and has no age rule.
constexpr int kRestoreRequestMaxAgeHours = 24;
constexpr int kRestoreRequestClockSkewHours = 24;   // a request dated this far ahead or less is "just made" (clocks drift); beyond it the time is not believed
struct RestoreRequest {
  std::string folder;
  int64_t queued_at = 0;     // unix seconds
  bool stamped = false;      // false: taken from the file's modification time
  int64_t age_seconds = 0;   // now - queued_at (never negative)
  bool stale = false;        // older than kRestoreRequestMaxAgeHours
  bool future = false;       // the date cannot be trusted (see `why`): never applied by itself, never deleted
  std::string why;           // for `future`: ahead of the clock by more than kRestoreRequestClockSkewHours, not a number, or beyond what a time can hold
};
bool queued_restore_info(const std::string& save_root, RestoreRequest* out);   // false: nothing is queued
bool renew_queued_restore(const std::string& save_root, std::string* err);     // confirms a stale request: stamps it now, so the next start applies it
// Call once at start, BEFORE backup_at_launch(): holds a shared lock on the backup the queued restore names, so the launch backup's retention cannot delete it before
// apply_queued_restore() reads it (audit N1). apply_queued_restore() lets go on every path; release_queued_restore_source() is for a caller that does not apply.
void hold_queued_restore_source();
void release_queued_restore_source();
void apply_queued_restore();
// The start-up sequence of the Linux runner, in the order that matters: hold the queued restore's source, take the launch backup (with its retention), then apply the
// queued restore. host/linux/init_linux.cpp calls this and nothing else of it, and the tests call it too, so the order they check is the order the game runs.
void startup_backup_and_restore();                                    // at start; logs one line; a failed restore never blocks the game. Linux: the request is removed only after success

// Crash resume (host/crash_resume.h): true when a user folder of the save has files but no generation a mount could load, or CURRENT names an
// incomplete generation. A kill in the middle of a commit is not damage (the mount handles the leftover CURRENT.tmp and the unpublished generation).
bool save_flagged(const std::string& save_root, std::string* why);

// Called once at start, after the save profile is chosen and before the save mounts. Logs one line. Does nothing for a test run
// that sets SNAP_SAVE_DIR unless SNAP_SAVE_BACKUP=1.
void backup_at_launch();

}  // namespace savebackup
}  // namespace hle
