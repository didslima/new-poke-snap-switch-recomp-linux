// SPDX-License-Identifier: MIT
#include "session_linux.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "hle/hle_config.h"
#include "hle/save_backup.h"

namespace fs = std::filesystem;

namespace snap_linux {

bool session_enabled() {
  const char* e = std::getenv("SNAP_CRASH_PROMPT");
  return !(e && (*e == '0' || !std::strcmp(e, "off") || !std::strcmp(e, "false") || !std::strcmp(e, "no")));
}

std::string session_dir() {
  if (const char* e = std::getenv("SNAP_CRASH_DIR"); e && *e) return e;
  // Inside the running game the config is already loaded (and holds the chosen profile): never load it again from here.
  if (hle::config().data_root.empty()) hle::load_config("");
  return hle::config().data_root + "/logs";
}

std::string session_marker_path() { return session_dir() + "/session.marker"; }

unsigned long long process_start_ticks(long pid) {
  std::ifstream f("/proc/" + std::to_string(pid) + "/stat");
  std::string line;
  if (!f || !std::getline(f, line)) return 0;
  const size_t rp = line.rfind(')');   // the name may contain spaces and parentheses: the fields we want come after the last ')'
  if (rp == std::string::npos) return 0;
  std::istringstream is(line.substr(rp + 2));
  std::string tok;
  for (int i = 3; i <= 22; ++i) {   // field 3 (state) is the first after the name; 22 is starttime
    if (!(is >> tok)) return 0;
    if (i == 22) return std::strtoull(tok.c_str(), nullptr, 10);
  }
  return 0;
}

static bool owner_alive(const snap_resume::Session& s) {
  if (s.pid == 0) return false;
  if (::kill((pid_t)s.pid, 0) != 0 && errno != EPERM) return false;
  const unsigned long long now = process_start_ticks((long)s.pid);
  if (now == 0) return false;                       // gone between the two calls
  return s.start == 0 || s.start == now;            // a different start time = the pid was reused
}

static bool read_text(const std::string& p, std::string* out) {
  std::ifstream f(p, std::ios::binary);
  if (!f) return false;
  out->assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
  return true;
}

bool session_begin() {
  if (!session_enabled()) return false;
  const std::string path = session_marker_path();
  std::error_code ec;
  fs::create_directories(fs::path(path).parent_path(), ec);
  std::string old;
  snap_resume::Session prev;
  if (read_text(path, &old) && snap_resume::parse(old, &prev) && owner_alive(prev) && prev.pid != (uint64_t)::getpid()) return false;   // another game owns it
  snap_resume::Session s;
  s.pid = (uint64_t)::getpid();
  s.start = process_start_ticks(::getpid());
  s.when = (long long)std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  const std::string tmp = path + ".tmp";
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    f << snap_resume::format(s);
    f.flush();
    if (!f) { std::remove(tmp.c_str()); return false; }
  }
  if (::rename(tmp.c_str(), path.c_str()) != 0) { std::remove(tmp.c_str()); return false; }
  return true;
}

PreviousSession session_previous(const std::string& save_root) {
  PreviousSession r;
  if (!session_enabled()) return r;
  const std::string path = session_marker_path();
  std::error_code ec;
  if (!fs::exists(path, ec)) return r;
  r.found = true;
  std::string text;
  const bool readable = read_text(path, &text) && snap_resume::parse(text, &r.session);
  if (readable && owner_alive(r.session)) { r.running = true; return r; }
  r.unclean = true;   // owner gone, or a torn marker (a write interrupted by the crash itself)
  if (!save_root.empty()) r.save_flagged = hle::savebackup::save_flagged(save_root, &r.save_why);
  const std::string crash = session_dir() + "/_crash.txt";
  const auto cm = fs::last_write_time(crash, ec);
  if (!ec) {
    const auto mm = fs::last_write_time(path, ec);
    if (!ec && cm >= mm) r.crash_file = crash;
  }
  return r;
}

std::string session_notice(const PreviousSession& p) {
  if (!p.unclean) return "";
  std::string t = "The game closed unexpectedly last time";
  const std::string where = snap_resume::scene_label(p.session.scene);
  if (!where.empty()) t += " (it was on " + where + ")";
  t += ".";
  if (!p.crash_file.empty()) t += " A crash report was written: " + p.crash_file + ".";
  if (p.save_flagged) t += " Your save looks damaged (" + p.save_why + "). Put a backup back with --restore-backup (it lists them), or --backups restore if you keep profile backups; the damaged save is not touched until you do.";
  else t += " Your save is intact: the game writes it in generations, so at most the commit in flight is lost.";
  return t;
}

void session_acknowledge() {
  std::remove(session_marker_path().c_str());
}

}  // namespace snap_linux

extern "C" void snap_session_end() {
  // Only the owner removes it: another process's marker (a second instance that was refused) must stay.
  const std::string path = snap_linux::session_marker_path();
  std::string text;
  snap_resume::Session s;
  std::ifstream f(path, std::ios::binary);
  if (!f) return;
  text.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
  if (snap_resume::parse(text, &s) && s.pid == (uint64_t)::getpid()) std::remove(path.c_str());
}
