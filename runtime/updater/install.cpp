// SPDX-License-Identifier: MIT
#include "install.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace snap_update {
namespace {

std::string dir_of(const std::string &p) {
    const size_t s = p.rfind('/');
    return s == std::string::npos ? "." : (s == 0 ? "/" : p.substr(0, s));
}
std::string base_of(const std::string &p) { const size_t s = p.rfind('/'); return s == std::string::npos ? p : p.substr(s + 1); }

InstallResult err(InstallStatus s, const std::string &d) { InstallResult r; r.status = s; r.detail = d; return r; }
std::string errstr(const std::string &what) { return what + ": " + std::strerror(errno); }

bool copy_file_sync_at(int from_dir_fd, const char *from_name, int to_dir_fd, const char *to_name, mode_t mode, std::string *why) {
    const int in = ::openat(from_dir_fd, from_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (in < 0) { *why = errstr(std::string("cannot read ") + from_name); return false; }
    struct stat ist;
    if (::fstat(in, &ist) != 0 || !S_ISREG(ist.st_mode)) {
        ::close(in);
        *why = std::string(from_name) + " is not a regular file";
        return false;
    }
    const int out = ::openat(to_dir_fd, to_name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (out < 0) { *why = errstr(std::string("cannot create ") + to_name); ::close(in); return false; }
    char buf[1 << 16];
    bool ok = true;
    ssize_t n;
    while (ok && (n = ::read(in, buf, sizeof buf)) > 0) {
        for (ssize_t off = 0; off < n;) {
            const ssize_t w = ::write(out, buf + off, (size_t)(n - off));
            if (w < 0) { if (errno == EINTR) continue; *why = errstr(std::string("cannot write ") + to_name); ok = false; break; }
            off += w;
        }
    }
    if (ok && n < 0) { *why = errstr(std::string("cannot read ") + from_name); ok = false; }
    if (ok && ::fsync(out) != 0) { *why = errstr(std::string("cannot flush ") + to_name); ok = false; }
    ::close(in);
    if (::close(out) != 0 && ok) { *why = errstr(std::string("cannot close ") + to_name); ok = false; }
    if (!ok) ::unlinkat(to_dir_fd, to_name, 0);
    return ok;
}

bool write_small_at(int dir_fd, const char *name, const std::string &data) {
    const int fd = ::openat(dir_fd, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    size_t off = 0;
    bool ok = true;
    while (off < data.size()) {
        const ssize_t w = ::write(fd, data.data() + off, data.size() - off);
        if (w < 0) { if (errno == EINTR) continue; ok = false; break; }
        off += (size_t)w;
    }
    if (ok && ::fsync(fd) != 0) ok = false;
    if (::close(fd) != 0) ok = false;
    if (!ok) ::unlinkat(dir_fd, name, 0);
    return ok;
}

}  // namespace

DirLock::DirLock(DirLock &&o) noexcept : fd(o.fd), dev(o.dev), ino(o.ino) {
    o.fd = -1;
    o.dev = 0;
    o.ino = 0;
}

DirLock &DirLock::operator=(DirLock &&o) noexcept {
    if (this != &o) {
        release();
        fd = o.fd;
        dev = o.dev;
        ino = o.ino;
        o.fd = -1;
        o.dev = 0;
        o.ino = 0;
    }
    return *this;
}

DirLock::~DirLock() { release(); }

void DirLock::release() {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
        dev = 0;
        ino = 0;
    }
}

LockStatus acquire_dir_lock(const std::string &dir, bool nofollow, DirLock *out, std::string *err_out) {
    if (out) out->release();
    const int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | (nofollow ? O_NOFOLLOW : 0);
    const int fd = ::open(dir.c_str(), flags);
    if (fd < 0) {
        if (err_out) *err_out = errstr("cannot open " + dir);
        return LockStatus::Error;
    }
    struct stat st;
    if (::fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        if (err_out) *err_out = dir + " is not a directory";
        ::close(fd);
        return LockStatus::Error;
    }
    while (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (errno == EINTR) continue;
        const int e = errno;
        ::close(fd);
        if (e == EWOULDBLOCK || e == EAGAIN) {
            if (err_out) *err_out = "another update operation is already running";
            return LockStatus::Busy;
        }
        if (err_out) *err_out = std::string("cannot lock ") + dir + ": " + std::strerror(e);
        return LockStatus::Error;
    }
    if (out) {
        out->fd = fd;
        out->dev = st.st_dev;
        out->ino = st.st_ino;
    } else {
        ::close(fd);
    }
    return LockStatus::Ok;
}

bool ensure_private_dir(const std::string &dir, std::string *err_out) {
    if (dir.empty()) { if (err_out) *err_out = "update work folder path is empty"; return false; }
    std::string norm = dir;
    while (norm.size() > 1 && norm.back() == '/') norm.pop_back();
    // Create missing parent directories first (do not reject standard OS symlinks such as /home -> /var/home on ancestors).
    for (size_t i = 1; i < norm.size(); i++) {
        if (norm[i] == '/') {
            const std::string p = norm.substr(0, i);
            if (::mkdir(p.c_str(), 0700) != 0 && errno != EEXIST) {
                if (err_out) *err_out = errstr("cannot create " + p);
                return false;
            }
        }
    }
    if (::mkdir(norm.c_str(), 0700) != 0 && errno != EEXIST) {
        if (err_out) *err_out = errstr("cannot create " + norm);
        return false;
    }
    // Strictly validate the leaf directory itself: never a symlink, owned by current euid, mode 0700.
    const int fd = ::open(norm.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (err_out) {
            *err_out = (errno == ELOOP || errno == ENOTDIR)
                           ? ("update work folder is a symlink or not a directory: " + norm)
                           : errstr("cannot open " + norm);
        }
        return false;
    }
    struct stat st;
    if (::fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        ::close(fd);
        if (err_out) *err_out = "update work folder is not a directory: " + norm;
        return false;
    }
    if (st.st_uid != ::geteuid()) {
        ::close(fd);
        if (err_out) *err_out = "update work folder is not owned by the current user: " + norm;
        return false;
    }
    if ((st.st_mode & 0077) != 0) {
        if (::fchmod(fd, 0700) != 0 || ::fstat(fd, &st) != 0 || (st.st_mode & 0077) != 0) {
            ::close(fd);
            if (err_out) *err_out = "update work folder has unsafe permissions: " + norm;
            return false;
        }
    }
    ::close(fd);
    return true;
}

void remove_temp_dir(const std::string &dir) {
    if (dir.empty()) return;
    const int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd >= 0) {
        if (DIR *dp = ::fdopendir(dfd)) {
            while (dirent *e = ::readdir(dp)) {
                if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
                if (::unlinkat(::dirfd(dp), e->d_name, 0) != 0 && errno == EISDIR) {
                    ::unlinkat(::dirfd(dp), e->d_name, AT_REMOVEDIR);
                }
            }
            ::closedir(dp);   // also closes dfd
        } else {
            ::close(dfd);
        }
    }
    ::rmdir(dir.c_str());
}

std::string previous_path(const std::string &t) { return t + ".previous"; }
std::string pending_path(const std::string &t) { return t + ".pending"; }
std::string download_path(const std::string &t) { return dir_of(t) + "/." + base_of(t) + ".download"; }

bool looks_like_appimage_fd(int fd, std::string *why) {
    unsigned char h[16] = {};
    size_t got = 0;
    while (got < sizeof h) {
        const ssize_t n = ::pread(fd, h + got, sizeof h - got, (off_t)got);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (why) *why = errstr("cannot read staged file");
            return false;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    if (got != 16 || std::memcmp(h, "\x7f" "ELF", 4) != 0) { if (why) *why = "not an ELF file"; return false; }
    if (h[8] != 'A' || h[9] != 'I' || h[10] != 2) { if (why) *why = "not an AppImage (no type 2 marker)"; return false; }
    return true;
}

bool looks_like_appimage(const std::string &path, std::string *why) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) { if (why) *why = errstr("cannot read " + path); return false; }
    struct stat st;
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        if (why) *why = "not a regular file";
        return false;
    }
    const bool ok = looks_like_appimage_fd(fd, why);
    ::close(fd);
    return ok;
}

InstallState read_install_state(const std::string &target) {
    InstallState s;
    struct stat st;
    s.has_previous = ::lstat(previous_path(target).c_str(), &st) == 0 && S_ISREG(st.st_mode);
    const std::string pend = pending_path(target);
    if (::lstat(pend.c_str(), &st) == 0) {
        if (!S_ISREG(st.st_mode)) {
            s.pending_unsafe = true;
            return s;
        }
        const int fd = ::open(pend.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd >= 0) {
            struct stat fst;
            if (::fstat(fd, &fst) == 0 && S_ISREG(fst.st_mode)) {
                char b[256] = {};
                const ssize_t n = ::read(fd, b, sizeof b - 1);
                if (n >= 0) {
                    s.pending = true;
                    s.pending_tag.assign(b, (size_t)n);
                    while (!s.pending_tag.empty() && (s.pending_tag.back() == '\n' || s.pending_tag.back() == ' ')) s.pending_tag.pop_back();
                }
            }
            ::close(fd);
        }
    }
    return s;
}

InstallResult install_update_from_stage(const std::string &target, int target_dir_fd, int stage_dir_fd, const std::string &staged_name, int staged_fd,
                                        const std::string &new_tag, const std::string &running_tag, const InstallFaults &faults) {
    const std::string dir = dir_of(target);
    const std::string base = base_of(target);
    const std::string prev_base = base + ".previous";
    const std::string pend_base = base + ".pending";

    struct stat st;
    if (::fstatat(target_dir_fd, base.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) {
        return err(InstallStatus::NotRegularFile, target + " is not a regular file");
    }
    if (::access(dir.c_str(), W_OK | X_OK) != 0) {
        return err(InstallStatus::NotWritable, "cannot write to " + dir);
    }
    struct stat sst;
    if (staged_fd < 0 || ::fstat(staged_fd, &sst) != 0 || !S_ISREG(sst.st_mode) || sst.st_uid != ::geteuid()) {
        return err(InstallStatus::BadStaged, "the staged file is missing or not owned by the current user");
    }
    std::string why;
    if (!looks_like_appimage_fd(staged_fd, &why)) {
        return err(InstallStatus::BadStaged, "the downloaded file is " + why);
    }

    // Refuse symlinked or non-regular .previous / .pending markers beside the target.
    struct stat aux_st;
    if (::fstatat(target_dir_fd, prev_base.c_str(), &aux_st, AT_SYMLINK_NOFOLLOW) == 0 && !S_ISREG(aux_st.st_mode)) {
        return err(InstallStatus::Io, "the previous backup path is a symlink or not a regular file");
    }
    if (::fstatat(target_dir_fd, pend_base.c_str(), &aux_st, AT_SYMLINK_NOFOLLOW) == 0 && !S_ISREG(aux_st.st_mode)) {
        return err(InstallStatus::Io, "the update marker is a symlink or not a regular file");
    }

    const InstallState old = read_install_state(target);
    if (old.pending_unsafe) {
        return err(InstallStatus::Io, "the update marker is a symlink or not a regular file");
    }
    if (old.pending && (running_tag.empty() || old.pending_tag != running_tag)) {
        return err(InstallStatus::Unconfirmed, "the update to " + old.pending_tag + " has not been run yet; run it, or roll back, before updating again");
    }

    // Prepare permissions and durability directly on the verified open fd before swapping anything.
    if (::fchmod(staged_fd, (st.st_mode & 0777) | 0111) != 0) {
        return err(InstallStatus::Io, errstr("cannot make the new file executable"));
    }
    if (::fsync(staged_fd) != 0) {
        return err(InstallStatus::Io, errstr("cannot flush the new file"));
    }
    struct stat check_st;
    if (::fstatat(stage_dir_fd, staged_name.c_str(), &check_st, AT_SYMLINK_NOFOLLOW) != 0 ||
        check_st.st_dev != sst.st_dev || check_st.st_ino != sst.st_ino) {
        return err(InstallStatus::Io, "the staged file changed between verification and installation");
    }

    // Step 1: stage a backup (hard link or sync copy) of the currently installed AppImage inside the private stage dir.
    // Any existing X.AppImage.previous is NOT touched yet.
    if (faults.fail_step == 1) return err(InstallStatus::Io, "injected failure at step 1");
    if (::linkat(target_dir_fd, base.c_str(), stage_dir_fd, "previous", 0) != 0) {
        if (!copy_file_sync_at(target_dir_fd, base.c_str(), stage_dir_fd, "previous", st.st_mode & 0777, &why)) {
            return err(InstallStatus::Io, why);
        }
    }

    // Step 2: stage the new .pending marker inside the private stage dir (O_CREAT | O_EXCL | O_NOFOLLOW).
    if (faults.fail_step == 2 || !write_small_at(stage_dir_fd, "pending", new_tag + "\n")) {
        return err(InstallStatus::Io, faults.fail_step == 2 ? "injected failure at step 2" : errstr("cannot write the update marker"));
    }

    // Step 3: atomic swap of target AppImage from the private stage dir.
    if (faults.fail_step == 3 || ::renameat(stage_dir_fd, staged_name.c_str(), target_dir_fd, base.c_str()) != 0) {
        return err(InstallStatus::Io, faults.fail_step == 3 ? "injected failure at step 3" : errstr("cannot put the new version in place"));
    }

    // Step 4: promote .pending atomically. If this fails, roll target back immediately from stage_dir/previous; existing .previous is still untouched.
    if (faults.fail_step == 4 || ::renameat(stage_dir_fd, "pending", target_dir_fd, pend_base.c_str()) != 0) {
        const std::string detail = faults.fail_step == 4 ? "injected failure at step 4" : errstr("cannot promote the update marker");
        (void)::renameat(stage_dir_fd, "previous", target_dir_fd, base.c_str());
        (void)::fsync(target_dir_fd);
        return err(InstallStatus::Io, detail);
    }

    // Step 5: promote .previous atomically. Only here does the older confirmed .previous get replaced.
    // If this fails, roll target back from stage_dir/previous and remove the new .pending; existing .previous remains untouched.
    if (faults.fail_step == 5 || ::renameat(stage_dir_fd, "previous", target_dir_fd, prev_base.c_str()) != 0) {
        const std::string detail = faults.fail_step == 5 ? "injected failure at step 5" : errstr("cannot keep the previous version");
        (void)::renameat(stage_dir_fd, "previous", target_dir_fd, base.c_str());
        (void)::unlinkat(target_dir_fd, pend_base.c_str(), 0);
        (void)::fsync(target_dir_fd);
        return err(InstallStatus::Io, detail);
    }

    (void)::fsync(target_dir_fd);
    return err(InstallStatus::Ok, "");
}

InstallResult install_update(const std::string &target, const std::string &staged, const std::string &new_tag, const std::string &running_tag,
                             const InstallFaults &faults) {
    auto cleanup_staged = [&] { if (!staged.empty()) ::unlink(staged.c_str()); };
    struct stat st;
    if (::lstat(target.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        cleanup_staged();
        return err(InstallStatus::NotRegularFile, target + " is not a regular file");
    }
    const std::string dir = dir_of(target);
    DirLock lock;
    std::string lock_err;
    const LockStatus ls = acquire_dir_lock(dir, false, &lock, &lock_err);
    if (ls == LockStatus::Busy) { cleanup_staged(); return err(InstallStatus::Busy, lock_err); }
    if (ls != LockStatus::Ok) { cleanup_staged(); return err(InstallStatus::Io, lock_err); }
    if (::access(dir.c_str(), W_OK | X_OK) != 0) {
        cleanup_staged();
        return err(InstallStatus::NotWritable, "cannot write to " + dir);
    }

    std::string tmpl = dir + "/." + base_of(target) + ".stage.XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    if (!::mkdtemp(buf.data())) {
        cleanup_staged();
        return err(InstallStatus::Io, errstr("cannot create staging directory"));
    }
    const std::string stage_dir(buf.data());
    struct StageGuard {
        std::string path;
        int fd = -1;
        int sfd = -1;
        ~StageGuard() {
            if (sfd >= 0) ::close(sfd);
            if (fd >= 0) ::close(fd);
            remove_temp_dir(path);
        }
    } guard{stage_dir, -1, -1};

    guard.fd = ::open(stage_dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (guard.fd < 0) {
        cleanup_staged();
        return err(InstallStatus::Io, errstr("cannot open staging directory"));
    }

    // Move the caller-provided staged file into the private mode-0700 stage dir and open it with O_NOFOLLOW.
    const std::string staged_dst = stage_dir + "/appimage";
    struct stat sst;
    if (::lstat(staged.c_str(), &sst) != 0 || !S_ISREG(sst.st_mode)) {
        cleanup_staged();
        return err(InstallStatus::BadStaged, "the staged file is not a regular file");
    }
    if (::rename(staged.c_str(), staged_dst.c_str()) != 0) {
        cleanup_staged();
        return err(InstallStatus::Io, errstr("cannot move staged file into staging directory"));
    }
    guard.sfd = ::openat(guard.fd, "appimage", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (guard.sfd < 0) {
        return err(InstallStatus::BadStaged, errstr("cannot open staged file"));
    }
    return install_update_from_stage(target, lock.fd, guard.fd, "appimage", guard.sfd, new_tag, running_tag, faults);
}

InstallResult rollback_update(const std::string &target) {
    // Support broken-boot recovery: if invoked from `X.AppImage.previous` (when `X.AppImage.previous.previous` does not exist
    // and `X.AppImage` is a regular file), restore `X.AppImage` from `X.AppImage.previous`.
    std::string actual_target = target;
    static const std::string kPrevSuffix = ".previous";
    struct stat st;
    if (::lstat(previous_path(target).c_str(), &st) != 0 &&
        target.size() > kPrevSuffix.size() &&
        target.compare(target.size() - kPrevSuffix.size(), kPrevSuffix.size(), kPrevSuffix) == 0) {
        const std::string orig = target.substr(0, target.size() - kPrevSuffix.size());
        if (::lstat(orig.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            actual_target = orig;
        }
    }

    const std::string dir = dir_of(actual_target);
    const std::string base = base_of(actual_target);
    const std::string prev_base = base + ".previous";
    const std::string pend_base = base + ".pending";

    DirLock lock;
    std::string lock_err;
    const LockStatus ls = acquire_dir_lock(dir, false, &lock, &lock_err);
    if (ls == LockStatus::Busy) return err(InstallStatus::Busy, lock_err);
    if (ls != LockStatus::Ok) return err(InstallStatus::NotRegularFile, actual_target + " is not in an accessible directory");

    if (::fstatat(lock.fd, prev_base.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) {
        return err(InstallStatus::NoPrevious, "there is no previous version to go back to");
    }
    if (::fstatat(lock.fd, base.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) {
        return err(InstallStatus::NotRegularFile, actual_target + " is not a regular file");
    }
    if (::access(dir.c_str(), W_OK | X_OK) != 0) {
        return err(InstallStatus::NotWritable, "cannot write to " + dir);
    }
    std::string why;
    const int prev_fd = ::openat(lock.fd, prev_base.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (prev_fd < 0) {
        return err(InstallStatus::BadStaged, errstr("cannot read " + prev_base));
    }
    struct stat prev_fst;
    const bool prev_ok = (::fstat(prev_fd, &prev_fst) == 0 && S_ISREG(prev_fst.st_mode)) && looks_like_appimage_fd(prev_fd, &why);
    ::close(prev_fd);
    if (!prev_ok) {
        return err(InstallStatus::BadStaged, "the previous version is " + (why.empty() ? std::string("not a regular file") : why));
    }
    struct stat pend_st;
    const bool has_pend = ::fstatat(lock.fd, pend_base.c_str(), &pend_st, AT_SYMLINK_NOFOLLOW) == 0;
    if (has_pend && !S_ISREG(pend_st.st_mode)) {
        return err(InstallStatus::Io, "the update marker is a symlink or not a regular file");
    }
    if (::renameat(lock.fd, prev_base.c_str(), lock.fd, base.c_str()) != 0) {
        return err(InstallStatus::Io, errstr("cannot restore the previous version"));
    }
    if (has_pend) (void)::unlinkat(lock.fd, pend_base.c_str(), 0);
    (void)::fsync(lock.fd);
    return err(InstallStatus::Ok, "");
}

}  // namespace snap_update
