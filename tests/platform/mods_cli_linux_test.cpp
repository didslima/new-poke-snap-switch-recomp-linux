// SPDX-License-Identifier: MIT
// `--mods` on Linux (host/linux/mods_cli_linux.cpp over runtime/mods/mods_core.cpp): the folder it picks, and the behaviours that only exist on a
// case-sensitive file system. The command's own logic (list/conflicts/order/move/enable/disable) is covered by tests/mods/mods_tests.cpp.
#include <fcntl.h>
#include <poll.h>
#include <chrono>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "linux/mods_cli_linux.h"
#include "hle/hle_config.h"
#include "hle/json_lite.h"
#include "mods/mods_core.h"

namespace fs = std::filesystem;
extern "C" void os_get_stats(void*) {}
static int g_n = 0, g_fail = 0;
#define CHECK_EQ(a, b) do { ++g_n; const auto va = (a); const auto vb = (b); if (!(va == vb)) { ++g_fail; std::printf("FAIL %s:%d: %s == %s (got %lld vs %lld)\n", __FILE__, __LINE__, #a, #b, (long long)va, (long long)vb); } } while (0)
#define CHECK(c) do { ++g_n; if (!(c)) { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static void put(const fs::path& p, const std::string& s) { fs::create_directories(p.parent_path()); std::ofstream(p, std::ios::binary) << s; }
static std::string get(const fs::path& p) { std::ifstream f(p, std::ios::binary); return std::string(std::istreambuf_iterator<char>(f), {}); }
static bool has(const std::string& h, const char* n) { return h.find(n) != std::string::npos; }
static std::string run(const std::vector<std::string>& a, int* code) {
  std::string out;
  *code = snap_linux::run_mods_command(a, [&](const std::string& s) { out += s; });
  return out;
}

static std::vector<std::vector<std::string>> writers_for_case() {
  return {{"enable", "zz"}, {"disable", "foo"}, {"order", "zz"}, {"move", "zz", "top"}};
}

int main() {
  alarm(240);   // nothing in this test may wait forever: a hang is killed by the signal and shows as a failed test
  const fs::path base = fs::temp_directory_path() / ("snap_mods_cli_" + std::to_string((unsigned long long)getpid()));
  fs::remove_all(base);
  // Never touch the real user data: the HLE config derives its data folder from XDG_DATA_HOME / HOME, so point both at the test's own folder first.
  setenv("HOME", (base / "home").c_str(), 1);
  setenv("XDG_DATA_HOME", (base / "home" / "data").c_str(), 1);
  setenv("XDG_CONFIG_HOME", (base / "home" / "config").c_str(), 1);
  // 1. the folder: SNAP_MODS_DIR wins; else <data folder>/mods, a Linux path (no backslashes, not ".\SnapRecomp\mods")
  setenv("SNAP_MODS_DIR", (base / "m").c_str(), 1);
  CHECK(snap_linux::mods_root() == (base / "m").string());
  unsetenv("SNAP_MODS_DIR");
  const std::string def = snap_linux::mods_root();
  CHECK(def == (base / "home" / "data" / "SnapRecomp" / "mods").string());   // <data folder>/mods, inside the test's own XDG folder
  setenv("SNAP_MODS_DIR", (base / "m").c_str(), 1);

  // 2. an empty or missing folder is not an error
  int code = 9;
  std::string o = run({"list"}, &code);
  CHECK(code == 0 && has(o, "no packs"));

  // 3. conflicts and a change that is written back to mods.json
  for (const char* id : {"aa", "bb"}) put(base / "m" / id / "pack.json", std::string("{\"name\":\"Pack ") + id + "\"}");
  put(base / "m" / "aa" / "common/UI/x.drp/icon.nutexb", "A");
  put(base / "m" / "bb" / "common/UI/x.drp/icon.nutexb", "B");
  put(base / "m" / "mods.json", "{\"packs\":[{\"id\":\"aa\",\"enabled\":true},{\"id\":\"bb\",\"enabled\":true}]}");
  o = run({"conflicts", "--files"}, &code);
  CHECK(code == 0 && has(o, "aa") && has(o, "bb") && has(o, "icon"));
  o = run({"move", "bb", "top"}, &code);
  CHECK(code == 0);
  const std::string mj = get(base / "m" / "mods.json");
  CHECK(mj.find("\"bb\"") < mj.find("\"aa\""));                    // bb is now first
  o = run({"nonsense"}, &code);
  CHECK(code == 2);
  o = run({"move", "ghost", "top"}, &code);
  CHECK(code != 0);

  // 4. a case-sensitive file system: two folders that differ only in capitals. Pack ids are matched without case (as on Windows), so only the
  //    first is ordered, and the command says the other one is not listed instead of silently hiding it.
  put(base / "m" / "Dup" / "pack.json", "{}");
  put(base / "m" / "dup" / "pack.json", "{}");
  o = run({"list"}, &code);
  CHECK(code == 0 && has(o, "differs from") && has(o, "only in capitals"));
  int dups = 0;
  for (const char* s : {"Dup", "dup"}) { const size_t k = o.find(std::string("] ") + s + "  (not in mods.json)"); if (k != std::string::npos) ++dups; }
  CHECK(dups == 1);

  fs::remove_all(base / "m" / "Dup");   // the collision is covered by 4 and by section 7; section 5 is about the folder being read-only
  fs::remove_all(base / "m" / "dup");

  // 5. a read-only mods.json folder: a change fails with code 1 and does not corrupt the file
  fs::permissions(base / "m", fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace);
  if (geteuid() != 0) {
    const std::string before = get(base / "m" / "mods.json");
    o = run({"disable", "aa"}, &code);
    CHECK(code == 1);
    CHECK(get(base / "m" / "mods.json") == before);
  }
  fs::permissions(base / "m", fs::perms::owner_all, fs::perm_options::replace);

  // 6. a mods.json that cannot be read is never replaced (audit F2): the bytes stay exactly as they were, the exit status is nonzero, the message names the
  //    file and the problem, and no temporary file is left. Every command that writes is checked; the read-only ones still work.
  const std::vector<std::string> writers[] = {{"enable", "aa"}, {"disable", "bb"}, {"order", "bb", "aa"}, {"move", "bb", "top"}};
  const fs::path m2 = base / "m2";
  auto tmp_files = [&](const fs::path& d) { int n = 0; for (auto& e : fs::directory_iterator(d)) if (e.path().extension() == ".tmp") ++n; return n; };
  auto reset_packs = [&](const fs::path& d) { for (const char* id : {"aa", "bb"}) put(d / id / "pack.json", std::string("{\"name\":\"Pack ") + id + "\"}"); };
  {
    setenv("SNAP_MODS_DIR", m2.c_str(), 1);
    reset_packs(m2);
    // 6b. malformed files of several kinds, each against every writing command
    const std::pair<const char*, std::string> bad[] = {
        {"trailing comma", "{\"note\": \"keep\", \"packs\": [{\"id\": \"aa\", \"enabled\": true},], \"x\": 1}"},
        {"trailing comma in an object", "{\"note\": \"keep\", \"packs\": [\"aa\"],}"},
        {"missing delimiter", "{\"note\": \"keep\" \"packs\": [\"aa\", \"bb\"]}"},
        {"unclosed", "{\"note\": \"keep\", \"packs\": [\"aa\", \"bb\""},
        {"not an object", "[\"aa\", \"bb\"]"},
        {"empty file", ""},
        {"garbage", "\x01\x02 not json at all \xff"},
    };
    for (const auto& b : bad) {
      for (const auto& w : writers) {
        put(m2 / "mods.json", b.second);
        std::string o = run(w, &code);
        CHECK(code != 0);                                          // nonzero status
        CHECK(get(m2 / "mods.json") == b.second);                  // byte for byte
        CHECK(has(o, "mods.json") && (has(o, "not valid JSON") || has(o, "not an object")));   // names the file and the problem
        CHECK(has(o, "was not changed"));
        CHECK(!has(o, "mods.json saved"));                         // never reports success
        CHECK_EQ(tmp_files(m2), 0);
      }
      put(m2 / "mods.json", b.second);
      std::string o = run({"list"}, &code);                        // a read-only command still works
      CHECK(code == 0);
      CHECK(get(m2 / "mods.json") == b.second);
    }
    put(m2 / "mods.json", bad[0].second);
    std::string o = run({"enable", "aa"}, &code);
    CHECK(has(o, "offset"));                                       // where the parser stopped
    // an unreadable file is refused too (not treated as "absent")
    if (geteuid() != 0) {
      const std::string valid = "{\"packs\": [\"aa\"]}";
      put(m2 / "mods.json", valid);
      fs::permissions(m2 / "mods.json", fs::perms::none, fs::perm_options::replace);
      o = run({"disable", "aa"}, &code);
      CHECK(code != 0);
      fs::permissions(m2 / "mods.json", fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
      CHECK(get(m2 / "mods.json") == valid);
    }
    // no mods.json at all: it is created
    fs::remove(m2 / "mods.json");
    o = run({"enable", "aa"}, &code);
    CHECK(code == 0 && fs::exists(m2 / "mods.json") && has(get(m2 / "mods.json"), "\"id\": \"aa\""));
  }

  // 6c. (N3) a valid file is edited by replacing only the "packs" value: everything around it stays byte for byte, and what cannot be kept is refused.
  //     Every case runs against all four writing commands.
  {
    auto split = [](const std::string& t, std::string* pre, std::string* post) {   // text before the packs value and after it (the value is a [ ... ])
      const size_t k = t.rfind("\"packs\"");   // the top-level one is the last in these files
      const size_t open = t.find('[', k);
      size_t depth = 0, e = open;
      for (; e < t.size(); ++e) { if (t[e] == '[') ++depth; if (t[e] == ']' && --depth == 0) { ++e; break; } }
      *pre = t.substr(0, open); *post = t.substr(e);
    };
    struct Keep { const char* what; std::string text; };
    const Keep keep[] = {
        {"comments", "// top comment\n{ // after the brace\n  \"note\": \"n\", // trailing\n  \"packs\": [\"aa\"]\n  // last line\n}\n// after the object\n"},
        {"decimal 0.123456789", "{\"ratio\": 0.123456789, \"packs\": [\"aa\"], \"after\": 1.50}"},
        {"large integer", "{\"big\": 12345678901234567890, \"tiny\": 1e-9, \"neg\": -0.0, \"packs\": [\"aa\"]}"},
        {"surrogate-pair escapes and raw emoji", "{\"u\": \"caf\\u00e9 \\ud83d\\ude00\", \"raw\": \"\xc3\xa9 \xf0\x9f\x98\x80\", \"packs\": [\"aa\"]}"},
        {"unknown nested objects and arrays", "{\"cfg\": {\"packs\": [1, 2], \"deep\": {\"a\": [[], {}, [{\"packs\": 3}]]}}, \"list\": [1, \"two\", null, true], \"packs\": [\"aa\"]}"},
        {"unknown keys and notes", "{\"_note\": \"hand edited\", \"version\": 3, \"packs\": [{\"id\": \"aa\", \"enabled\": true}], \"z\": null}"},
        {"tabs, CRLF and odd spacing", "{\r\n\t\"a\"  :1 ,\r\n\r\n\t\"packs\" :\t[ \"aa\" ]  ,\r\n\t\"b\":\t[1,2,\r\n3]\r\n}\r\n"},
        {"invalid UTF-8 in another string", "{\"x\": \"\xff\xfe\xc3\", \"packs\": [\"aa\"]}"},
        {"escaped key spelling", "{\"pa\\u0063ks\": [\"aa\"], \"k\": 1}"},
        {"packs listed first", "{\"packs\": [\"aa\"], \"tail\": {\"x\": [1]}}"},
        {"no packs key yet", "{\"note\": \"only a note\", // c\n \"n\": 12345678901234567890}"},
        {"empty object", "{}"},
        {"empty object with a comment", "{ // nothing yet\n}\n"},
    };
    for (const Keep& k : keep) {
      for (const auto& w : writers) {
        const int fail0 = g_fail;
        struct Say { int f0; const char* what; const std::string& cmd; const fs::path f; ~Say() { if (g_fail != f0) std::printf("    ^ case [%s], command %s; file now:\n%s\n    ----\n", what, cmd.c_str(), get(f).c_str()); } } say{fail0, k.what, w[0], m2 / "mods.json"};
        put(m2 / "mods.json", k.text);
        std::string o = run(w, &code);
        const std::string after = get(m2 / "mods.json");
        CHECK(code == 0);
        if (code != 0) std::printf("    [%s] %s", k.what, o.c_str());
        CHECK_EQ(tmp_files(m2), 0);
        std::string pre, post, pre2, post2;
        if (k.text.find("\"packs\"") != std::string::npos && k.text.find("pa\\u0063ks") == std::string::npos) {
          // the key and the value as the file spells them: bytes outside the list are the same
          split(k.text, &pre, &post);
          split(after, &pre2, &post2);
          CHECK(pre == pre2);
          CHECK(post == post2);
        } else if (k.text.find("pa\\u0063ks") != std::string::npos) {
          CHECK(after.compare(0, 16, "{\"pa\\u0063ks\": [") == 0 && has(after, "\"k\": 1}"));
        } else {   // inserted: the old text is still all there, in order
          CHECK(has(after, "\"packs\":"));
          for (const char* piece : {"only a note", "// c", "12345678901234567890", "// nothing yet"}) if (has(k.text, piece)) CHECK(has(after, piece));
        }
        // the whole old text minus the packs value must survive: check the pieces a lossy writer loses
        for (const char* piece : {"// top comment", "// after the brace", "// trailing", "// last line", "// after the object", "0.123456789", "1.50", "12345678901234567890",
                                  "1e-9", "-0.0", "\\ud83d\\ude00", "\xf0\x9f\x98\x80", "\"deep\"", "\"hand edited\"", "\xff\xfe\xc3", "\r\n\t\"b\":\t[1,2,\r\n3]\r\n}",
                                  "\xEF\xBB\xBF{"})
          if (has(k.text, piece)) CHECK(has(after, piece));
        std::string o2 = run({"list"}, &code);
        CHECK(code == 0 && !has(o2, "not valid"));
        // and the order really changed
        if (w[0] == "disable") CHECK(has(o2, "[off] bb") || has(o2, "[off] aa"));
        if (w[0] == "enable" && w[1] == "aa") CHECK(has(o2, "[on ] aa"));
      }
    }
    // refused: the old bytes stay, nothing is written, the reason says what would have been lost
    const std::pair<const char*, std::string> refused[] = {
        {"packs twice", "{\"packs\": [\"aa\"], \"x\": 1, \"packs\": [\"bb\"]}"},
        {"comment inside packs", "{\"packs\": [\"aa\", // keep me\n \"bb\"]}"},
        {"extra key in an entry", "{\"packs\": [{\"id\": \"aa\", \"enabled\": true, \"comment\": \"hand written\"}]}"},
        {"enabled is not a boolean", "{\"packs\": [{\"id\": \"aa\", \"enabled\": 1}]}"},
        {"entry without an id", "{\"packs\": [{\"enabled\": true}]}"},
        {"id is a number", "{\"packs\": [7]}"},
        {"surrogate escape in an id", "{\"packs\": [\"aa\", \"x\\ud83d\\ude00\"]}"},
        {"packs is an object", "{\"packs\": {\"aa\": true}}"},
        {"packs is null", "{\"packs\": null, \"n\": 1}"},
        {"byte order mark (the reader does not accept one)", "\xEF\xBB\xBF{\"n\": 1, \"packs\": [\"aa\"]}"},
    };
    for (const auto& r : refused) {
      for (const auto& w : writers) {
        put(m2 / "mods.json", r.second);
        std::string o = run(w, &code);
        CHECK(code != 0);
        CHECK(get(m2 / "mods.json") == r.second);
        CHECK(has(o, "mods.json") && (has(o, "left exactly as it is") || has(o, "was not changed")));
        CHECK(!has(o, "mods.json saved"));
        CHECK_EQ(tmp_files(m2), 0);
        if (code == 0) std::printf("    [%s] was not refused: %s", r.first, o.c_str());
      }
    }
    // a file mode survives
    if (geteuid() != 0) {
      put(m2 / "mods.json", "{\"packs\": [\"aa\"]}");
      fs::permissions(m2 / "mods.json", fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
      run({"disable", "aa"}, &code);
      CHECK(code == 0 && (fs::status(m2 / "mods.json").permissions() & fs::perms::all) == (fs::perms::owner_read | fs::perms::owner_write));
    }
  }

  // 6d. (N8) links, other kinds of file, leftovers, concurrent writers, a changed or vanished file
  {
    const fs::path m4 = base / "m4", out = base / "outside";
    setenv("SNAP_MODS_DIR", m4.c_str(), 1);
    reset_packs(m4);
    put(out / "real.json", "{\"packs\": [\"aa\"], \"note\": \"outside\"}");
    // a link to a valid file in the same folder, and to one outside it
    put(m4 / "inside.json", "{\"packs\": [\"aa\"]}");
    for (const char* target : {"inside.json", "outside"}) {
      fs::remove(m4 / "mods.json");
      fs::create_symlink(std::string(target) == "outside" ? out / "real.json" : fs::path("inside.json"), m4 / "mods.json");
      const std::string t0 = std::string(target) == "outside" ? get(out / "real.json") : get(m4 / "inside.json");
      for (const auto& w : writers) {
        std::string o = run(w, &code);
        CHECK(code != 0);
        CHECK(has(o, "symbolic link"));
        CHECK(fs::is_symlink(m4 / "mods.json"));
        CHECK((std::string(target) == "outside" ? get(out / "real.json") : get(m4 / "inside.json")) == t0);
        CHECK_EQ(tmp_files(m4), 0);
      }
      std::string o = run({"list"}, &code);   // reading through the link is fine
      CHECK(code == 0);
    }
    // a dangling link is a link, not "no file": nothing is created behind it
    fs::remove(m4 / "mods.json");
    fs::create_symlink(out / "does-not-exist.json", m4 / "mods.json");
    for (const auto& w : writers) {
      std::string o = run(w, &code);
      CHECK(code != 0 && has(o, "symbolic link"));
      CHECK(fs::is_symlink(m4 / "mods.json") && !fs::exists(out / "does-not-exist.json"));
    }
    // a directory, and a fixed-name leftover from an older version that must not be touched
    fs::remove(m4 / "mods.json");
    fs::create_directory(m4 / "mods.json");
    { std::string o = run({"enable", "aa"}, &code); CHECK(code != 0 && has(o, "not a regular file")); }
    fs::remove(m4 / "mods.json");
    put(m4 / "mods.json", "{\"packs\": [\"aa\"]}");
    put(m4 / "mods.json.tmp", "an old leftover");
    { std::string o = run({"disable", "aa"}, &code); CHECK(code == 0); }
    CHECK(get(m4 / "mods.json.tmp") == "an old leftover");
    fs::remove(m4 / "mods.json.tmp");
    // the file changes between being read and being replaced: refused, the other writer's bytes stand
    {
      static std::string g_other;
      g_other = "{\"packs\": [\"bb\"], \"by\": \"someone else, longer than the original\"}";
      static fs::path g_f;
      g_f = m4 / "mods.json";
      put(g_f, "{\"packs\": [\"aa\"]}");
      mods::set_test_hook_before_replace([](const std::string&) { std::ofstream(g_f, std::ios::binary | std::ios::trunc) << g_other; });
      std::string o = run({"disable", "aa"}, &code);
      mods::set_test_hook_before_replace(nullptr);
      CHECK(code != 0 && has(o, "changed while it was being edited"));
      CHECK(get(g_f) == g_other);
      CHECK_EQ(tmp_files(m4), 0);
    }
    // the replace fails (the finished temporary file is gone): the original stays, nothing is left, the command says so
    {
      const std::string orig = "{\"packs\": [\"aa\", \"bb\"], \"k\": 1}";
      put(m4 / "mods.json", orig);
      mods::set_test_hook_before_replace([](const std::string& tmp) { fs::remove(tmp); });
      std::string o = run({"disable", "aa"}, &code);
      mods::set_test_hook_before_replace(nullptr);
      CHECK(code != 0 && has(o, "could not replace"));
      CHECK(get(m4 / "mods.json") == orig);
      CHECK_EQ(tmp_files(m4), 0);
    }
    // concurrent writers: three processes edit the same file at once, 40 times each. Edits are serialized by the lock (6e), so every one of them succeeds;
    // the file is always whole JSON and no temporary file is left.
    {
      put(m4 / "mods.json", "{\"note\": \"concurrent\", \"packs\": [\"aa\", \"bb\"]}");
      std::fflush(nullptr);
      std::vector<pid_t> kids;
      for (int c = 0; c < 3; ++c) {
        const pid_t pid = fork();
        if (pid == 0) {
          int bad = 0;
          for (int i = 0; i < 40; ++i) {
            int rc = 0;
            const std::string o = run({(i + c) % 2 ? "enable" : "disable", c % 2 ? "aa" : "bb"}, &rc);
            if (rc != 0) ++bad;
          }
          _exit(bad ? 3 : 0);
        }
        kids.push_back(pid);
      }
      int failed = 0;
      for (pid_t k : kids) { int st = 0; waitpid(k, &st, 0); if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) ++failed; }
      CHECK_EQ(failed, 0);
      const std::string fin = get(m4 / "mods.json");
      hle::Json j; std::string pe;
      CHECK(hle::json_parse(fin, j, pe) && j.type == hle::Json::Obj && j.get("note") && j.get("packs") && j.get("packs")->a.size() == 2);
      CHECK_EQ(tmp_files(m4), 0);
    }
    // a folder that cannot be written to: refused, original intact, no leftover
    if (geteuid() != 0) {
      put(m4 / "mods.json", "{\"packs\": [\"aa\"]}");
      fs::permissions(m4, fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace);
      std::string o = run({"disable", "aa"}, &code);
      fs::permissions(m4, fs::perms::owner_all, fs::perm_options::replace);
      CHECK(code != 0 && get(m4 / "mods.json") == "{\"packs\": [\"aa\"]}");
      CHECK_EQ(tmp_files(m4), 0);
    }
    setenv("SNAP_MODS_DIR", (base / "m").c_str(), 1);
  }

  // 6e. (D1) one edit at a time: a lock file next to mods.json is held from the read to the rename, so no edit is lost
  {
    const fs::path m5 = base / "m5";
    setenv("SNAP_MODS_DIR", m5.c_str(), 1);
    const char* kHead = "// my notes\n{\"x\": 0.123456789, \"big\": 12345678901234567890, \"packs\": []}";
    auto setup = [&]() {
      fs::remove_all(m5);
      for (int i = 0; i < 6; ++i) put(m5 / ("p" + std::to_string(i)) / "pack.json", "{}");
      put(m5 / "mods.json", kHead);
    };
    auto lock_free = [&]() {   // nobody holds it: a second open file description can take it at once
      const int fd = ::open((m5 / "mods.json.lock").c_str(), O_RDONLY | O_CLOEXEC);
      const bool ok = fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) == 0;
      if (fd >= 0) ::close(fd);
      return ok;
    };
    // the audit's scenario: six writers, thirty enable/disable pairs each, plus a seventh that moves packs, repeated. Each writer owns one pack, so the final
    // flag of a pack is its writer's last command; the seventh only reorders. Every command must succeed (they wait for each other, they do not fail), the
    // last write of every writer must be in the file, every pack must appear once, and what the file holds outside "packs" must be untouched.
    const int kReps = 6;
    int total_ok = 0, total_ops = 0;
    for (int rep = 0; rep < kReps; ++rep) {
      setup();
      std::fflush(nullptr);
      std::vector<pid_t> kids;
      for (int w = 0; w < 7; ++w) {
        const pid_t pid = fork();
        if (pid == 0) {
          int bad = 0;
          for (int i = 0; i < 30; ++i) {
            for (int phase = 0; phase < 2; ++phase) {
              int rc = 0;
              std::vector<std::string> a;
              if (w < 6) a = {phase ? "enable" : "disable", "p" + std::to_string(w)};
              else a = phase ? std::vector<std::string>{"move", "p" + std::to_string(i % 6), "top"} : std::vector<std::string>{"order", "p5", "p4", "p3"};
              run(a, &rc);
              if (rc != 0) ++bad;
            }
          }
          _exit(bad > 100 ? 100 : bad);
        }
        kids.push_back(pid);
      }
      int failed_ops = 0;
      for (pid_t k : kids) { int st = 0; waitpid(k, &st, 0); failed_ops += WIFEXITED(st) ? WEXITSTATUS(st) : 100; }
      total_ops += 7 * 60;
      total_ok += 7 * 60 - failed_ops;
      CHECK_EQ(failed_ops, 0);
      const std::string fin = get(m5 / "mods.json");
      CHECK(fin.rfind("// my notes\n{\"x\": 0.123456789, \"big\": 12345678901234567890, \"packs\": [", 0) == 0);   // outside "packs": byte for byte
      hle::Json j; std::string pe;
      CHECK(hle::json_parse(fin, j, pe));
      const hle::Json* pk = j.get("packs");
      CHECK(pk && pk->a.size() == 6);
      int seen[6] = {0, 0, 0, 0, 0, 0};
      if (pk) for (const auto& e : pk->a) {
        const std::string id = e.get("id") ? e.get("id")->s : "";
        if (id.size() == 2 && id[0] == 'p' && id[1] >= '0' && id[1] <= '5') {
          ++seen[id[1] - '0'];
          CHECK(e.get("enabled") && e.get("enabled")->b == true);   // each writer's last command was "enable": a lost update would leave "false"
        }
      }
      for (int i = 0; i < 6; ++i) CHECK_EQ(seen[i], 1);
      CHECK_EQ(tmp_files(m5), 0);
      CHECK(lock_free());
    }
    std::printf("    mods lock stress: %d repetitions, %d of %d operations succeeded\n", kReps, total_ok, total_ops);

    // every writing command takes the same lock: while another process holds it, each one waits, gives up with a clear message, and leaves the file as it was
    setup();
    const std::string before = get(m5 / "mods.json");
    mods::set_test_lock_wait_ms(150);
    // Two pipes, one direction each (audit N2: with one shared pipe the holder could read its own "ready" byte back and both sides waited forever):
    // ready: holder -> parent ("I hold the lock"); release: parent -> holder ("let go"). Every wait is bounded, and the holder is always reaped.
    int ready[2], release[2];
    CHECK(::pipe(ready) == 0 && ::pipe(release) == 0);
    std::fflush(nullptr);
    const pid_t holder = fork();
    if (holder == 0) {
      ::close(ready[0]); ::close(release[1]);
      const int fd = ::open((m5 / "mods.json.lock").c_str(), O_RDONLY | O_CREAT | O_CLOEXEC, 0600);
      const bool ok = fd >= 0 && ::flock(fd, LOCK_EX) == 0;
      const char c = ok ? 'k' : 'n';
      (void)!::write(ready[1], &c, 1);
      struct pollfd pf = {release[0], POLLIN, 0};
      (void)::poll(&pf, 1, 60000);   // held until the parent says so (or 60 s: never forever)
      _exit(0);
    }
    ::close(ready[1]); ::close(release[0]);
    auto wait_byte = [](int fd, int ms, char* out) { struct pollfd pf = {fd, POLLIN, 0}; return ::poll(&pf, 1, ms) == 1 && ::read(fd, out, 1) == 1; };
    char c = 0;
    const bool holding = wait_byte(ready[0], 10000, &c) && c == 'k';
    CHECK(holding);
    if (holding) {
      for (const auto& w : std::vector<std::vector<std::string>>{{"enable", "p1"}, {"disable", "p1"}, {"order", "p2", "p1"}, {"move", "p1", "top"}}) {
        std::string o = run(w, &code);
        CHECK(code == 1);
        CHECK(has(o, "mods mods.json.lock") || has(o, "mods.json.lock"));
        CHECK(has(o, "another --mods command"));
        CHECK(get(m5 / "mods.json") == before);
        CHECK_EQ(tmp_files(m5), 0);
      }
    }
    (void)!::write(release[1], "x", 1);
    {   // reap it; if it does not end by itself it is killed, so a failed run leaves no process behind
      int st = 0;
      pid_t r = 0;
      for (int i = 0; i < 200 && r == 0; ++i) { r = waitpid(holder, &st, WNOHANG); if (r == 0) ::usleep(50000); }
      if (r == 0) { ::kill(holder, SIGKILL); waitpid(holder, &st, 0); CHECK(false); }
    }
    ::close(ready[0]); ::close(release[1]);
    mods::set_test_lock_wait_ms(30000);
    for (const auto& w : std::vector<std::vector<std::string>>{{"enable", "p1"}, {"disable", "p1"}, {"order", "p2", "p1"}, {"move", "p1", "top"}}) {
      run(w, &code);
      CHECK_EQ(code, 0);   // released: the same commands go through
    }
    CHECK(lock_free());

    // the lock is held while the new file replaces the old one (a second file description cannot take it from inside the hook), and not after
    {
      static bool g_seen_held = false;
      static fs::path g_lockp;
      g_lockp = m5 / "mods.json.lock";
      g_seen_held = false;
      mods::set_test_hook_before_replace([](const std::string&) {
        const int fd = ::open(g_lockp.c_str(), O_RDONLY | O_CLOEXEC);
        g_seen_held = fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK;
        if (fd >= 0) ::close(fd);
      });
      run({"disable", "p0"}, &code);
      mods::set_test_hook_before_replace(nullptr);
      CHECK_EQ(code, 0);
      CHECK(g_seen_held);
      CHECK(lock_free());
    }

    // lock file problems: refused with the reason, mods.json (and whatever a link pointed at) untouched, nothing left over
    {
      const std::string keep = get(m5 / "mods.json");
      const fs::path lk = m5 / "mods.json.lock";
      fs::remove(lk);
      put(base / "lock_target", "precious");
      fs::create_symlink(base / "lock_target", lk);
      std::string o = run({"disable", "p2"}, &code);
      CHECK(code == 1 && has(o, "lock file"));
      CHECK(get(base / "lock_target") == "precious" && get(m5 / "mods.json") == keep && fs::is_symlink(lk));
      fs::remove(lk);
      fs::create_symlink(base / "no_such_target", lk);   // dangling: must not be created through
      o = run({"disable", "p2"}, &code);
      CHECK(code == 1 && !fs::exists(base / "no_such_target") && get(m5 / "mods.json") == keep);
      fs::remove(lk);
      fs::create_directory(lk);
      o = run({"disable", "p2"}, &code);
      CHECK(code == 1 && get(m5 / "mods.json") == keep);
      fs::remove(lk);
      CHECK_EQ(tmp_files(m5), 0);
      // a malformed mods.json is refused, the lock is not left held, and the next command works at once
      put(m5 / "mods.json", "{not json");
      mods::set_test_lock_wait_ms(150);
      o = run({"disable", "p2"}, &code);
      CHECK(code == 1 && get(m5 / "mods.json") == "{not json" && lock_free());
      put(m5 / "mods.json", keep);
      run({"disable", "p2"}, &code);
      CHECK_EQ(code, 0);
      mods::set_test_lock_wait_ms(30000);
      struct stat sb;
      CHECK(::stat(lk.c_str(), &sb) == 0 && S_ISREG(sb.st_mode) && (sb.st_mode & 0777) == 0600);   // made by the first successful edit, private to the user
    }
    setenv("SNAP_MODS_DIR", (base / "m").c_str(), 1);
  }

  // 6f. (F-C) a lock file that is not a plain file is refused at once; (F-D) a mistyped command creates nothing
  {
    const fs::path m6 = base / "m6";
    setenv("SNAP_MODS_DIR", m6.c_str(), 1);
    // F-D: no mods folder at all
    fs::remove_all(m6);
    for (const auto& a : std::vector<std::vector<std::string>>{{"enable"}, {"disable"}, {"order"}, {"move"}, {"move", "aa"}, {"move", "aa", "sideways"}, {"move", "aa", "top", "extra"}, {"move", "aa", "123456"}}) {
      std::string o = run(a, &code);
      CHECK_EQ(code, 2);
      CHECK(has(o, "usage:"));
      CHECK(!fs::exists(m6));   // no folder, no lock file, no mods.json
    }
    for (const auto& a : std::vector<std::vector<std::string>>{{"enable", "aa"}, {"disable", "aa"}, {"order", "aa"}, {"move", "aa", "top"}}) {
      std::string o = run(a, &code);
      CHECK_EQ(code, 2);
      CHECK(has(o, "no such pack"));
      CHECK(!fs::exists(m6));
    }
    // F-D: a folder with packs and a mods.json: nothing is created or changed either
    reset_packs(m6);
    const std::string mj = "// keep\n{\"packs\": [\"aa\"], \"n\": 1.50}";
    put(m6 / "mods.json", mj);
    auto snapshot = [&]() { std::string r; std::vector<std::string> v; for (auto& e : fs::recursive_directory_iterator(m6)) v.push_back(e.path().string() + (e.is_regular_file() ? ":" + std::to_string(fs::file_size(e.path())) : "")); std::sort(v.begin(), v.end()); for (auto& x : v) r += x + "\n"; return r; };
    const std::string snap0 = snapshot();
    for (const auto& a : std::vector<std::vector<std::string>>{{"enable"}, {"disable"}, {"order"}, {"move"}, {"move", "aa"}, {"move", "aa", "sideways"}, {"move", "aa", "top", "x"}}) {
      std::string o = run(a, &code);
      CHECK_EQ(code, 2);
      CHECK(has(o, "usage:"));
      CHECK(snapshot() == snap0 && get(m6 / "mods.json") == mj);
      CHECK(!fs::exists(m6 / "mods.json.lock"));
    }
    // F-C: a pipe, a link, a folder and a plain file with the lock's name
    {
      const fs::path lk = m6 / "mods.json.lock";
      CHECK(::mkfifo(lk.c_str(), 0600) == 0);
      const auto t0 = std::chrono::steady_clock::now();
      std::string o = run({"disable", "aa"}, &code);
      const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
      CHECK(code == 1 && has(o, "lock") && secs < 5.0);
      CHECK(get(m6 / "mods.json") == mj);
      fs::remove(lk);
      fs::create_symlink(base / "no_target", lk);
      o = run({"disable", "aa"}, &code);
      CHECK(code == 1 && has(o, "lock file") && !fs::exists(base / "no_target") && get(m6 / "mods.json") == mj);
      fs::remove(lk);
      fs::create_directory(lk);
      o = run({"disable", "aa"}, &code);
      CHECK(code == 1 && get(m6 / "mods.json") == mj);
      fs::remove(lk);
      run({"disable", "aa"}, &code);   // a plain file (made by this run) works, with its private mode
      CHECK_EQ(code, 0);
      struct stat sb;
      CHECK(::stat(lk.c_str(), &sb) == 0 && S_ISREG(sb.st_mode) && (sb.st_mode & 0777) == 0600);
      // held: the wait ends with the documented message
      mods::set_test_lock_wait_ms(200);
      const int fd = ::open(lk.c_str(), O_RDONLY | O_CLOEXEC);
      CHECK(fd >= 0 && ::flock(fd, LOCK_EX) == 0);
      const std::string before = get(m6 / "mods.json");
      o = run({"enable", "aa"}, &code);
      CHECK(code == 1 && has(o, "another --mods command") && get(m6 / "mods.json") == before);
      ::close(fd);
      mods::set_test_lock_wait_ms(30000);
    }
    setenv("SNAP_MODS_DIR", (base / "m").c_str(), 1);
  }

  // 6g. (F-A) the in-game Mods tab writes through mods::save_order: same lock, same text-preserving write. Here the function it calls, with the staleness stamp,
  // and CLI writers mixed with writers that behave like the tab (read the list and the stamp, change one row, save with the stamp, repeat when told it changed).
  {
    const fs::path m7 = base / "m7";
    setenv("SNAP_MODS_DIR", m7.c_str(), 1);
    auto setup = [&]() {
      fs::remove_all(m7);
      for (int i = 0; i < 6; ++i) put(m7 / ("p" + std::to_string(i)) / "pack.json", "{}");
      put(m7 / "mods.json", "// head\n{\"x\": 0.123456789, \"big\": 12345678901234567890, \"packs\": []}");
    };
    // the stamp: a list read before a change cannot overwrite it
    setup();
    {
      const std::string root = m7.string();
      std::vector<std::string> warn;
      const std::string stamp = mods::file_stamp(root);
      auto rows = mods::list_order(root, warn);
      CHECK(rows.size() == 6);
      run({"enable", "p3"}, &code);                       // somebody else changes the file after the list was read
      CHECK_EQ(code, 0);
      const std::string after_other = get(m7 / "mods.json");
      rows[0].enabled = !rows[0].enabled;
      std::string err;
      CHECK(!mods::save_order(root, rows, &err, &stamp));
      CHECK(has(err.c_str(), "changed by something else"));
      CHECK(get(m7 / "mods.json") == after_other);       // the file is as the other change left it
      const std::string stamp2 = mods::file_stamp(root);
      auto rows2 = mods::list_order(root, warn);
      rows2[0].enabled = !rows2[0].enabled;
      CHECK(mods::save_order(root, rows2, &err, &stamp2));
      CHECK(get(m7 / "mods.json").rfind("// head\n{\"x\": 0.123456789, \"big\": 12345678901234567890, \"packs\": [", 0) == 0);   // outside "packs": the same bytes
      // a symlinked mods.json is refused through this path too, and nothing it points to changes
      fs::remove(m7 / "mods.json");
      put(base / "m7_target.json", "{\"packs\": []}");
      fs::create_symlink(base / "m7_target.json", m7 / "mods.json");
      CHECK(!mods::save_order(root, rows2, &err, nullptr) && has(err.c_str(), "symbolic link"));
      CHECK(get(base / "m7_target.json") == "{\"packs\": []}");
      // the lock: held by another process, the save waits, gives up, and writes nothing
      fs::remove(m7 / "mods.json");
      put(m7 / "mods.json", "{\"packs\": []}");
      mods::set_test_lock_wait_ms(150);
      const int fd = ::open((m7 / "mods.json.lock").c_str(), O_RDONLY | O_CREAT | O_CLOEXEC, 0600);
      CHECK(fd >= 0 && ::flock(fd, LOCK_EX) == 0);
      CHECK(!mods::save_order(root, rows2, &err, nullptr) && has(err.c_str(), "another --mods command"));
      CHECK(get(m7 / "mods.json") == "{\"packs\": []}");
      ::close(fd);
      mods::set_test_lock_wait_ms(30000);
    }
    // mixed writers: p0-p2 by the command line, p3-p5 the way the tab works. Every writer ends with "enable" of its own pack; the final file must say so for all six.
    int refusals_total = 0;
    const int kReps = 4;
    for (int rep = 0; rep < kReps; ++rep) {
      setup();
      std::fflush(nullptr);
      std::vector<pid_t> kids;
      int pfd[2];
      CHECK(::pipe(pfd) == 0);
      for (int w = 0; w < 6; ++w) {
        const pid_t pid = fork();
        if (pid == 0) {
          int bad = 0, refused = 0;
          const std::string id = "p" + std::to_string(w);
          for (int i = 0; i < 30; ++i) {
            for (int phase = 0; phase < 2; ++phase) {
              const bool want = phase == 1;
              if (w < 3) {
                int rc = 0;
                run({want ? "enable" : "disable", id}, &rc);
                if (rc != 0) ++bad;
              } else {
                bool done = false;
                for (int attempt = 0; attempt < 500 && !done; ++attempt) {
                  const std::string root = m7.string();
                  std::vector<std::string> warn;
                  const std::string stamp = mods::file_stamp(root);
                  auto rows = mods::list_order(root, warn);
                  for (auto& r : rows) if (r.id == id) r.enabled = want;
                  std::string err;
                  if (mods::save_order(root, rows, &err, &stamp)) done = true;
                  else if (err.find("changed by something else") != std::string::npos) ++refused;   // not silent: the tab says so and the player repeats
                  else { ++bad; break; }
                }
                if (!done) ++bad;
              }
            }
          }
          const int r2 = refused > 250 ? 250 : refused;
          (void)!::write(pfd[1], &r2, sizeof r2);
          _exit(bad > 100 ? 100 : bad);
        }
        kids.push_back(pid);
      }
      int failed = 0;
      for (pid_t k : kids) { int st = 0; waitpid(k, &st, 0); failed += WIFEXITED(st) ? WEXITSTATUS(st) : 100; }
      ::close(pfd[1]);   // every child is gone: a child that died without reporting gives end-of-file below, not a wait for ever
      for (int w = 0; w < 6; ++w) { int r2 = 0; if (::read(pfd[0], &r2, sizeof r2) == (ssize_t)sizeof r2) refusals_total += r2; }
      ::close(pfd[0]);
      CHECK_EQ(failed, 0);
      const std::string fin = get(m7 / "mods.json");
      CHECK(fin.rfind("// head\n{\"x\": 0.123456789, \"big\": 12345678901234567890, \"packs\": [", 0) == 0);
      hle::Json j; std::string pe;
      CHECK(hle::json_parse(fin, j, pe));
      const hle::Json* pk = j.get("packs");
      int seen[6] = {0, 0, 0, 0, 0, 0};
      CHECK(pk && pk->a.size() == 6);
      if (pk) for (const auto& e : pk->a) {
        const std::string id = e.get("id") ? e.get("id")->s : "";
        if (id.size() == 2 && id[1] >= '0' && id[1] <= '5') { ++seen[id[1] - '0']; CHECK(e.get("enabled") && e.get("enabled")->b); }
      }
      for (int i = 0; i < 6; ++i) CHECK_EQ(seen[i], 1);
      CHECK_EQ(tmp_files(m7), 0);
    }
    std::printf("    mixed CLI/tab writers: %d repetitions, tab saves refused as stale and repeated %d times, final state correct\n", kReps, refusals_total);
    setenv("SNAP_MODS_DIR", (base / "m").c_str(), 1);
  }

  // 7. case-sensitive collisions (this file system tells "foo" from "Foo"): refused, named, nothing written or lost
  {
    const fs::path m3 = base / "m3";
    setenv("SNAP_MODS_DIR", m3.c_str(), 1);
    put(m3 / "foo" / "pack.json", "{}");
    put(m3 / "Foo" / "pack.json", "{}");
    put(m3 / "zz" / "pack.json", "{}");
    const std::string mj3 = "{\"note\": \"n\", \"packs\": [{\"id\": \"foo\", \"enabled\": true}, {\"id\": \"zz\", \"enabled\": true}]}";
    put(m3 / "mods.json", mj3);
    for (const auto& w : writers_for_case()) {
      o = run(w, &code);
      CHECK(code != 0);
      CHECK(get(m3 / "mods.json") == mj3);
      CHECK(has(o, "\"foo\"") && has(o, "\"Foo\"") && has(o, "only in capitals") && has(o, "was not changed"));
      CHECK(!fs::exists(m3 / "mods.json.tmp"));
    }
    o = run({"list"}, &code);   // read-only: still lists, with the warning
    CHECK(code == 0 && has(o, "only in capitals"));
    // the same two ids written into mods.json by hand, with only one folder on disk
    fs::remove_all(m3 / "Foo");
    const std::string mj4 = "{\"packs\": [\"foo\", \"Foo\", \"zz\"]}";
    put(m3 / "mods.json", mj4);
    o = run({"disable", "zz"}, &code);
    CHECK(code != 0 && get(m3 / "mods.json") == mj4 && has(o, "only in capitals"));
    // with the collision gone the same command works
    put(m3 / "mods.json", mj3);
    o = run({"disable", "zz"}, &code);
    CHECK(code == 0 && has(get(m3 / "mods.json"), "\"note\""));
  }

  fs::remove_all(base);
  std::printf("mods_cli_linux_test: %d checks, %d failed\n", g_n, g_fail);
  return g_fail ? 1 : 0;
}
