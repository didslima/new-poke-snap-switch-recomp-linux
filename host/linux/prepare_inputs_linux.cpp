// SPDX-License-Identifier: MIT
#include "prepare_inputs_linux.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "../../runtime/util/sha256.h"
#include "preflight_linux.h"

namespace fs = std::filesystem;

namespace snap_linux {
namespace {

void progress(std::FILE *out, double v, const char *text) {
    if (!out) return;
    std::fprintf(out, "progress %.2f %s\n", v, text);
    std::fflush(out);
}

std::string json_escape(const std::string &s) {
    std::string r;
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { r += '\\'; r += (char)c; }
        else if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); r += b; }
        else r += (char)c;
    }
    return r;
}

struct Staged {
    const char *name;
    std::string source;   // canonical path of the picked file
    std::string sha256;
    uint64_t size = 0;
};

// Copies src to dst (which must not exist), hashing as it goes, and fsyncs. False with `why` set when anything goes wrong.
bool copy_hashed(const std::string &src, const std::string &dst, std::string *hex, uint64_t *size, std::string *why) {
    std::FILE *in = std::fopen(src.c_str(), "rb");
    if (!in) { *why = "cannot read " + src + ": " + std::strerror(errno); return false; }
    const int fd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) { *why = "cannot create " + dst + ": " + std::strerror(errno); std::fclose(in); return false; }
    snap_util::Sha256 h;
    static unsigned char buf[1 << 20];
    uint64_t total = 0;
    bool ok = true;
    size_t n;
    while (ok && (n = std::fread(buf, 1, sizeof buf, in)) > 0) {
        h.update(buf, n);
        total += n;
        for (size_t off = 0; off < n;) {
            const ssize_t w = ::write(fd, buf + off, n - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                *why = "cannot write " + dst + ": " + std::strerror(errno);   // a full disk lands here
                ok = false;
                break;
            }
            off += (size_t)w;
        }
    }
    if (ok && std::ferror(in)) { *why = "cannot read " + src + ": " + std::strerror(errno); ok = false; }
    if (ok && ::fsync(fd) != 0) { *why = "cannot flush " + dst + ": " + std::strerror(errno); ok = false; }
    if (::close(fd) != 0 && ok) { *why = "cannot close " + dst + ": " + std::strerror(errno); ok = false; }
    std::fclose(in);
    if (!ok) return false;
    *hex = h.finish_hex();
    *size = total;
    return true;
}

bool inside(const fs::path &child, const fs::path &dir) {
    auto c = child.begin();
    for (auto d = dir.begin(); d != dir.end(); ++d, ++c) {
        if (c == child.end() || *c != *d) return false;
    }
    return true;
}

}  // namespace

int run_prepare_inputs(const PrepareInputs &in, std::FILE *out, std::FILE *err) {
    auto fail = [&](int rc, const std::string &msg) { std::fprintf(err, "prepare-inputs: %s\n", msg.c_str()); return rc; };

    if (in.stage_dir.empty()) return fail(2, "--stage-dir <folder> is required");
    struct Need { const char *flag; const std::string *v; };
    for (const Need &n : {Need{"--main", &in.main_elf}, Need{"--sdk", &in.sdk_elf}, Need{"--main-lib", &in.main_lib},
                          Need{"--sdk-lib", &in.sdk_lib}, Need{"--romfs", &in.romfs}}) {
        if (n.v->empty()) return fail(2, std::string(n.flag) + " is required");
    }

    progress(out, 0.02, "Checking the game files");
    std::error_code ec;
    // The four files: the same preflight the game runs (guest ELF layout, AOT archive ABI and tables).
    const PreflightReport rep = run_preflight(in.main_elf, in.sdk_elf, in.main_lib, in.sdk_lib);
    if (rep.overall != PreflightStatus::Pass) {
        print_preflight_report(rep, err);
        return fail(2, "the game files did not pass the check; nothing was staged");
    }

    // The RomFS folder: it is only linked, and its contents are read by the game, so check what can be checked cheaply.
    const fs::path romfs_real = fs::canonical(fs::path(in.romfs), ec);
    if (ec || !fs::is_directory(romfs_real, ec)) return fail(2, "the RomFS folder '" + in.romfs + "' is not a folder");
    if (::access(romfs_real.c_str(), R_OK | X_OK) != 0) return fail(2, "the RomFS folder '" + romfs_real.string() + "' cannot be read (" + std::strerror(errno) + ")");
    if (fs::directory_iterator(romfs_real, ec) == fs::directory_iterator()) return fail(2, "the RomFS folder '" + romfs_real.string() + "' is empty");
    if (!fs::exists(romfs_real / "common", ec) && !fs::exists(romfs_real / "nx", ec) && !fs::exists(romfs_real / "resource", ec)) {
        std::fprintf(err, "prepare-inputs: warning: '%s' has none of the folders an extracted New Pokemon Snap RomFS has (common, nx, resource); is it the right folder?\n", romfs_real.string().c_str());
    }

    // Where it goes. The folder is built beside the final one and swapped in, so a failed or interrupted run leaves the old stage as it was.
    fs::path stage = fs::absolute(fs::path(in.stage_dir), ec).lexically_normal();
    if (stage.filename().empty()) stage = stage.parent_path();
    if (ec || stage.empty() || stage == stage.root_path()) return fail(2, "--stage-dir '" + in.stage_dir + "' is not a usable folder");
    const fs::path stage_weak = fs::weakly_canonical(stage, ec);
    if (!ec && inside(romfs_real, stage_weak)) return fail(2, "the RomFS folder is inside --stage-dir; replacing the stage would delete it");
    const fs::path parent = stage.parent_path();
    fs::create_directories(parent, ec);
    if (ec) return fail(3, "cannot create " + parent.string() + ": " + ec.message());
    const fs::path fresh = parent / (stage.filename().string() + ".new");
    const fs::path old = parent / (stage.filename().string() + ".old");
    fs::remove_all(fresh, ec);
    fs::remove_all(old, ec);   // leftovers of an interrupted run

    std::vector<Staged> files = {{kStageMainElf, in.main_elf}, {kStageSdkElf, in.sdk_elf}, {kStageMainLib, in.main_lib}, {kStageSdkLib, in.sdk_lib}};
    uint64_t need = 64u << 20;   // slack for stage.json and the file system
    for (Staged &f : files) {
        f.source = fs::canonical(fs::path(f.source), ec).string();
        const uintmax_t sz = ec ? 0 : fs::file_size(fs::path(f.source), ec);
        if (ec) return fail(2, "cannot read the size of '" + f.source + "': " + ec.message());
        need += sz;
    }
    const fs::space_info sp = fs::space(parent, ec);
    if (!ec && sp.available < need) {
        return fail(3, "not enough free disk space in " + parent.string() + ": " + std::to_string(need >> 20) + " MiB needed, " + std::to_string(sp.available >> 20) + " MiB free");
    }

    auto cleanup_fail = [&](const std::string &msg) { std::error_code e2; fs::remove_all(fresh, e2); return fail(3, msg); };
    fs::create_directories(fresh, ec);
    if (ec) return cleanup_fail("cannot create " + fresh.string() + ": " + ec.message());
    double step = 0.10;
    for (Staged &f : files) {
        progress(out, step, (std::string("Copying ") + f.name).c_str());
        std::string why;
        if (!copy_hashed(f.source, (fresh / f.name).string(), &f.sha256, &f.size, &why)) return cleanup_fail(why);
        step += 0.2;
    }
    progress(out, 0.92, "Linking the RomFS folder");
    fs::create_directory_symlink(romfs_real, fresh / kStageRomfs, ec);
    if (ec) return cleanup_fail("cannot link the RomFS folder: " + ec.message());

    // stage.json goes last, through a temporary name: a stage without it is not complete.
    std::string js = "{\n  \"format\": 1,\n  \"files\": {\n";
    for (size_t i = 0; i < files.size(); i++) {
        js += std::string("    \"") + files[i].name + "\": {\"size\": " + std::to_string(files[i].size) + ", \"sha256\": \"" + files[i].sha256 +
              "\", \"source\": \"" + json_escape(files[i].source) + "\"}" + (i + 1 < files.size() ? ",\n" : "\n");
    }
    js += "  },\n  \"romfs\": \"" + json_escape(romfs_real.string()) + "\"\n}\n";
    {
        const std::string tmp = (fresh / "stage.json.tmp").string();
        std::FILE *f = std::fopen(tmp.c_str(), "wb");
        if (!f) return cleanup_fail("cannot write stage.json: " + std::string(std::strerror(errno)));
        const bool ok = std::fwrite(js.data(), 1, js.size(), f) == js.size() && std::fflush(f) == 0 && ::fsync(fileno(f)) == 0;
        std::fclose(f);
        if (!ok) return cleanup_fail("cannot write stage.json");
        fs::rename(tmp, fresh / kStageManifest, ec);
        if (ec) return cleanup_fail("cannot finish stage.json: " + ec.message());
    }

    progress(out, 0.96, "Putting the staged files in place");
    const bool had_old = fs::exists(stage, ec) || fs::is_symlink(stage, ec);
    if (had_old) {
        fs::rename(stage, old, ec);
        if (ec) return cleanup_fail("cannot move the previous stage aside: " + ec.message());
    }
    fs::rename(fresh, stage, ec);
    if (ec) {
        const std::string why = ec.message();
        std::error_code e2;
        if (had_old) fs::rename(old, stage, e2);   // put the previous stage back
        return cleanup_fail("cannot put the new stage in place: " + why + (had_old && !e2 ? " (the previous stage was kept)" : ""));
    }
    fs::remove_all(old, ec);
    progress(out, 1.0, "Game files staged");
    std::fprintf(out, "staged %s\n", stage.string().c_str());
    std::fflush(out);
    return 0;
}

}  // namespace snap_linux
