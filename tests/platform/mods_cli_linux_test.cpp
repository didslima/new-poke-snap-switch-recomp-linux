// SPDX-License-Identifier: MIT
// `--mods` on Linux (host/linux/mods_cli_linux.cpp over runtime/mods/mods_core.cpp): the folder it picks, and the behaviours that only exist on a
// case-sensitive file system. The command's own logic (list/conflicts/order/move/enable/disable) is covered by tests/mods/mods_tests.cpp.
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "linux/mods_cli_linux.h"
#include "hle/hle_config.h"
#include "mods/mods_core.h"

namespace fs = std::filesystem;
extern "C" void os_get_stats(void*) {}
static int g_n = 0, g_fail = 0;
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
  {
    const fs::path m2 = base / "m2";
    setenv("SNAP_MODS_DIR", m2.c_str(), 1);
    for (const char* id : {"aa", "bb"}) put(m2 / id / "pack.json", std::string("{\"name\":\"Pack ") + id + "\"}");
    const std::string valid =
        "// a note\n{\"note\": \"keep me\", \"extra\": {\"k\": [1, 2, 3]}, \"packs\": [{\"id\":\"aa\",\"enabled\":true,\"comment\":\"x\"}, \"bb\"]}";
    // 6a. valid file: modified, other keys kept, status 0
    put(m2 / "mods.json", valid);
    o = run({"disable", "aa"}, &code);
    CHECK(code == 0);
    std::string after = get(m2 / "mods.json");
    CHECK(has(after, "\"note\": \"keep me\"") && has(after, "\"extra\"") && has(after, "[1, 2, 3]"));   // unknown keys and the note survive
    CHECK(has(after, "\"id\": \"aa\"") && has(after, "\"enabled\": false") && has(after, "\"id\": \"bb\""));
    CHECK(!fs::exists(m2 / "mods.json.tmp"));
    o = run({"list"}, &code);
    CHECK(code == 0 && has(o, "[off] aa") && has(o, "[on ] bb"));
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
    const std::vector<std::string> writers[] = {{"enable", "aa"}, {"disable", "bb"}, {"order", "bb", "aa"}, {"move", "bb", "top"}};
    for (const auto& b : bad) {
      for (const auto& w : writers) {
        put(m2 / "mods.json", b.second);
        o = run(w, &code);
        CHECK(code != 0);                                          // nonzero status
        CHECK(get(m2 / "mods.json") == b.second);                  // byte for byte
        CHECK(has(o, "mods.json") && (has(o, "not valid JSON") || has(o, "not an object")));   // names the file and the problem
        CHECK(has(o, "was not changed"));
        CHECK(!has(o, "mods.json saved"));                         // never reports success
        CHECK(!fs::exists(m2 / "mods.json.tmp"));
      }
      put(m2 / "mods.json", b.second);
      o = run({"list"}, &code);                                    // a read-only command still works, and says what is wrong
      CHECK(code == 0);
      CHECK(get(m2 / "mods.json") == b.second);
    }
    put(m2 / "mods.json", bad[0].second);
    o = run({"enable", "aa"}, &code);
    CHECK(has(o, "offset"));                                       // where the parser stopped
    // 6c. a file that exists but cannot be read is refused too (not treated as "absent")
    if (geteuid() != 0) {
      put(m2 / "mods.json", valid);
      fs::permissions(m2 / "mods.json", fs::perms::none, fs::perm_options::replace);
      o = run({"disable", "aa"}, &code);
      CHECK(code != 0);
      fs::permissions(m2 / "mods.json", fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
      CHECK(get(m2 / "mods.json") == valid);
    }
    // 6d. no mods.json at all: it is created
    fs::remove(m2 / "mods.json");
    o = run({"enable", "aa"}, &code);
    CHECK(code == 0 && fs::exists(m2 / "mods.json"));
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
