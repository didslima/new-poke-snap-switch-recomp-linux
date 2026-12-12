// SPDX-License-Identifier: MIT
// Crash resume on Linux (docs/crash-resume.md): a session marker kept while the game runs, and the notice at the next start when the last
// session did not close. Header-only logic is host/crash_resume.h (shared with upstream); this is the Linux process handling around it.
//
// What is and is not here: the marker, the dead-owner check, the damaged-save check and the notice. NOT here: "resume where you were". That
// needs the game's current UI scene, which upstream gets from inline hooks (host/mods/routes.cpp) that are no-ops in this build, so the marker's
// scene stays empty and nothing can skip the title screen or menus.
#pragma once
#include <string>

#include "crash_resume.h"

namespace snap_linux {

// SNAP_CRASH_PROMPT=0 turns the marker and the notice off. Default on.
bool session_enabled();
// SNAP_CRASH_DIR, else <data folder>/logs.
std::string session_dir();
std::string session_marker_path();

// The process start time as /proc/<pid>/stat reports it (clock ticks since boot), 0 when unreadable: with the pid it identifies the owner, so a reused pid is
// never mistaken for the game that wrote the marker.
unsigned long long process_start_ticks(long pid);

// Writes the marker for this process (temp file + rename). Does nothing when disabled or when a live game already owns it. False on a write failure
// (never fatal: the game runs without a marker).
bool session_begin();

struct PreviousSession {
  bool found = false;       // a marker exists
  bool unclean = false;     // ... and its owner is gone (or it is torn): the last session did not close
  bool running = false;     // ... and its owner is alive: another game is running, nothing to report
  snap_resume::Session session;
  bool save_flagged = false;
  std::string save_why;
  std::string crash_file;   // <dir>/_crash.txt when it is newer than the marker, else ""
};
// Reads the marker. `save_root` (may be empty) is checked with savebackup::save_flagged when the last session did not close.
PreviousSession session_previous(const std::string& save_root);
// One short paragraph for a log or a launcher status line; "" when there is nothing to say.
std::string session_notice(const PreviousSession& p);
// Removes the marker, whoever the owner is, once the player has been told (the notice is shown once).
void session_acknowledge();

}  // namespace snap_linux

extern "C" void snap_session_end();   // clean exit: removes the marker if this process owns it
