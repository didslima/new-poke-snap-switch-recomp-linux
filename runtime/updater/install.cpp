// SPDX-License-Identifier: MIT
#include "install.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

namespace snap_update {
namespace {

std::string dir_of(const std::string &p) {
    const size_t s = p.rfind('/');
    return s == std::string::npos ? "." : (s == 0 ? "/" : p.substr(0, s));
}
std::string base_of(const std::string &p) { const size_t s = p.rfind('/'); return s == std::string::npos ? p : p.substr(s + 1); }

InstallResult err(InstallStatus s, const std::string &d) { InstallResult r; r.status = s; r.detail = d; return r; }
std::string errstr(const std::string &what) { return what + ": " + std::strerror(errno); }

bool copy_file_sync(const std::string &from, const std::string &to, mode_t mode, std::string *why) {
    const int in = ::open(from.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) { *why = errstr("cannot read " + from); return false; }
    const int out = ::open(to.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (out < 0) { *why = errstr("cannot create " + to); ::close(in); return false; }
    char buf[1 << 16];
    bool ok = true;
    ssize_t n;
    while (ok && (n = ::read(in, buf, sizeof buf)) > 0) {
        for (ssize_t off = 0; off < n;) {
            const ssize_t w = ::write(out, buf + off, (size_t)(n - off));
            if (w < 0) { if (errno == EINTR) continue; *why = errstr("cannot write " + to); ok = false; break; }
            off += w;
        }
    }
    if (ok && n < 0) { *why = errstr("cannot read " + from); ok = false; }
    if (ok && ::fsync(out) != 0) { *why = errstr("cannot flush " + to); ok = false; }
    ::close(in);
    if (::close(out) != 0 && ok) { *why = errstr("cannot close " + to); ok = false; }
    if (!ok) ::unlink(to.c_str());
    return ok;
}

void fsync_dir(const std::string &dir) {
    const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) { ::fsync(fd); ::close(fd); }
}

bool write_small(const std::string &path, const std::string &data) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    bool ok = ::write(fd, data.data(), data.size()) == (ssize_t)data.size() && ::fsync(fd) == 0;
    ok = (::close(fd) == 0) && ok;
    return ok;
}

}  // namespace

std::string previous_path(const std::string &t) { return t + ".previous"; }
std::string pending_path(const std::string &t) { return t + ".pending"; }
std::string download_path(const std::string &t) { return dir_of(t) + "/." + base_of(t) + ".download"; }

bool looks_like_appimage(const std::string &path, std::string *why) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) { if (why) *why = errstr("cannot read " + path); return false; }
    unsigned char h[16] = {};
    const ssize_t n = ::read(fd, h, sizeof h);
    ::close(fd);
    if (n != 16 || std::memcmp(h, "\x7f" "ELF", 4) != 0) { if (why) *why = "not an ELF file"; return false; }
    if (h[8] != 'A' || h[9] != 'I' || h[10] != 2) { if (why) *why = "not an AppImage (no type 2 marker)"; return false; }
    return true;
}

InstallState read_install_state(const std::string &target) {
    InstallState s;
    struct stat st;
    s.has_previous = ::lstat(previous_path(target).c_str(), &st) == 0 && S_ISREG(st.st_mode);
    if (std::FILE *f = std::fopen(pending_path(target).c_str(), "rb")) {
        char b[256] = {};
        const size_t n = std::fread(b, 1, sizeof b - 1, f);
        std::fclose(f);
        s.pending = true;
        s.pending_tag.assign(b, n);
        while (!s.pending_tag.empty() && (s.pending_tag.back() == '\n' || s.pending_tag.back() == ' ')) s.pending_tag.pop_back();
    }
    return s;
}

InstallResult install_update(const std::string &target, const std::string &staged, const std::string &new_tag, const std::string &running_tag,
                             const InstallFaults &faults) {
    auto cleanup_staged = [&] { ::unlink(staged.c_str()); };
    struct stat st;
    if (::lstat(target.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) { cleanup_staged(); return err(InstallStatus::NotRegularFile, target + " is not a regular file"); }
    const std::string dir = dir_of(target);
    if (::access(dir.c_str(), W_OK | X_OK) != 0) { cleanup_staged(); return err(InstallStatus::NotWritable, "cannot write to " + dir); }
    std::string why;
    if (!looks_like_appimage(staged, &why)) { cleanup_staged(); return err(InstallStatus::BadStaged, "the downloaded file is " + why); }

    const InstallState old = read_install_state(target);
    if (old.pending) {
        if (old.pending_tag == running_tag && !running_tag.empty()) ::unlink(pending_path(target).c_str());   // the new version has run: confirmed
        else { cleanup_staged(); return err(InstallStatus::Unconfirmed, "the update to " + old.pending_tag + " has not been run yet; run it, or roll back, before updating again"); }
    }

    const std::string tmp_prev = dir + "/." + base_of(target) + ".previous.tmp";
    ::unlink(tmp_prev.c_str());
    auto fail = [&](InstallStatus s, const std::string &d) {
        ::unlink(tmp_prev.c_str());
        ::unlink(pending_path(target).c_str());
        cleanup_staged();
        return err(s, d);
    };
    // 1: a second name (or a copy) for the file that is installed now
    if (faults.fail_step == 1) return fail(InstallStatus::Io, "injected failure at step 1");
    if (::link(target.c_str(), tmp_prev.c_str()) != 0) {
        if (!copy_file_sync(target, tmp_prev, st.st_mode & 0777, &why)) return fail(InstallStatus::Io, why);
    }
    // 2: it becomes .previous (the older generation, already confirmed, goes away only now that the new file is ready to go in)
    if (faults.fail_step == 2 || ::rename(tmp_prev.c_str(), previous_path(target).c_str()) != 0) return fail(InstallStatus::Io, faults.fail_step == 2 ? "injected failure at step 2" : errstr("cannot keep the previous version"));
    // 3: the marker
    if (faults.fail_step == 3 || !write_small(pending_path(target), new_tag + "\n")) return fail(InstallStatus::Io, faults.fail_step == 3 ? "injected failure at step 3" : errstr("cannot write the update marker"));
    // 4: the swap
    if (::chmod(staged.c_str(), (st.st_mode & 0777) | 0111) != 0) return fail(InstallStatus::Io, errstr("cannot make the new file executable"));
    {
        const int fd = ::open(staged.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd >= 0) { ::fsync(fd); ::close(fd); }
    }
    if (faults.fail_step == 4 || ::rename(staged.c_str(), target.c_str()) != 0) return fail(InstallStatus::Io, faults.fail_step == 4 ? "injected failure at step 4" : errstr("cannot put the new version in place"));
    fsync_dir(dir);
    return err(InstallStatus::Ok, "");
}

InstallResult rollback_update(const std::string &target) {
    struct stat st;
    if (::lstat(previous_path(target).c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return err(InstallStatus::NoPrevious, "there is no previous version to go back to");
    if (::lstat(target.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return err(InstallStatus::NotRegularFile, target + " is not a regular file");
    const std::string dir = dir_of(target);
    if (::access(dir.c_str(), W_OK | X_OK) != 0) return err(InstallStatus::NotWritable, "cannot write to " + dir);
    std::string why;
    if (!looks_like_appimage(previous_path(target), &why)) return err(InstallStatus::BadStaged, "the previous version is " + why);
    if (::rename(previous_path(target).c_str(), target.c_str()) != 0) return err(InstallStatus::Io, errstr("cannot restore the previous version"));
    ::unlink(pending_path(target).c_str());
    fsync_dir(dir);
    return err(InstallStatus::Ok, "");
}

}  // namespace snap_update
