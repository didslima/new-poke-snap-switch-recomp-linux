// SPDX-License-Identifier: MIT
#include "install.h"

#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <sys/random.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cinttypes>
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

int fsync_checked(int fd, const InstallFaults &f, int point) {
    if (point > 0 && f.fail_fsync_at == point) {
        errno = EIO;
        return -1;
    }
    return ::fsync(fd);
}

bool write_small_at(int dir_fd, const char *name, const std::string &data, bool fail_fsync = false) {
    const int fd = ::openat(dir_fd, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    size_t off = 0;
    bool ok = true;
    while (off < data.size()) {
        const ssize_t w = ::write(fd, data.data() + off, data.size() - off);
        if (w < 0) { if (errno == EINTR) continue; ok = false; break; }
        off += (size_t)w;
    }
    if (ok) {
        if (fail_fsync) { errno = EIO; ok = false; }
        else if (::fsync(fd) != 0) ok = false;
    }
    const int saved_errno = errno;
    if (::close(fd) != 0 && ok) ok = false;
    if (!ok) {
        ::unlinkat(dir_fd, name, 0);
        errno = saved_errno;
    }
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


// ---------------------------------------------------------------------------------------------------------------------------------------------
// Install-location policy (F4)
// ---------------------------------------------------------------------------------------------------------------------------------------------

namespace {

// The "user private group" convention (gid == uid, group has no other members) makes a group-writable file or folder as private as a 0755 one.
// Fails closed if the group cannot be looked up or does not exist.
GroupInfo lookup_group(gid_t gid) {
    GroupInfo info;
    size_t bufsz = 1024;
    for (;;) {
        std::vector<char> buf(bufsz);
        struct group grp;
        struct group *res = nullptr;
        const int rc = ::getgrgid_r(gid, &grp, buf.data(), buf.size(), &res);
        if (rc == ERANGE && bufsz < (1u << 20)) {
            bufsz *= 2;
            continue;
        }
        if (rc != 0) {
            info.status = GroupLookupStatus::Error;
            return info;
        }
        if (!res) {
            info.status = GroupLookupStatus::NotFound;
            return info;
        }
        info.status = GroupLookupStatus::Found;
        info.has_other_members = (res->gr_mem && res->gr_mem[0] != nullptr);
        return info;
    }
}

bool group_is_private(gid_t gid, uid_t euid) {
    const gid_t egid = ::getegid();
    if (gid != egid || (uid_t)gid != euid) return false;
    return group_is_private_eval(gid, egid, euid, lookup_group(gid));
}

uid_t euid_of(const InstallFaults &f) { return f.euid_override == (uid_t)-1 ? ::geteuid() : f.euid_override; }

bool valid_tag(const std::string &t) {
    if (t.empty() || t.size() > 64) return false;
    for (char c : t) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == '_' || c == '+')) return false;
    }
    return true;
}

// Opens `name` (O_NOFOLLOW) in dir_fd, requires a safe regular file owned by `euid`, and reads at most 512 bytes. ENOENT is reported as *missing.
bool read_small_at(int dir_fd, const std::string &name, uid_t euid, std::string *out, bool *missing, std::string *why) {
    if (missing) *missing = false;
    const int fd = ::openat(dir_fd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT && missing) { *missing = true; return false; }
        if (why) *why = name + (errno == ELOOP ? " is a symbolic link" : std::string(": ") + std::strerror(errno));
        return false;
    }
    struct stat st;
    if (::fstat(fd, &st) != 0) { ::close(fd); if (why) *why = errstr("cannot inspect " + name); return false; }
    std::string w;
    if (!owned_file_is_safe(st, euid, &w)) { ::close(fd); if (why) *why = name + " " + w; return false; }
    if (st.st_size > 512) { ::close(fd); if (why) *why = name + " is too large to be an update record"; return false; }
    char b[513];
    size_t got = 0;
    for (;;) {
        const ssize_t n = ::read(fd, b + got, sizeof b - got);
        if (n < 0) { if (errno == EINTR) continue; ::close(fd); if (why) *why = errstr("cannot read " + name); return false; }
        if (n == 0) break;
        got += (size_t)n;
        if (got > 512) { ::close(fd); if (why) *why = name + " is too large to be an update record"; return false; }
    }
    ::close(fd);
    out->assign(b, got);
    return true;
}

// ----- transaction journal: written (atomically, via rename) before the target is touched, removed last -----
enum class JournalOp { Update, Rollback };
struct Journal {
    JournalOp op = JournalOp::Update;
    std::string tag;                                   // Update only
    uint64_t dev = 0, old_ino = 0, saved_ino = 0, new_ino = 0;   // Update: old/saved/new; Rollback: cur(old_ino)/saved/prev(new_ino)
    bool had_pending = false;                          // Rollback only
};

std::string serialize_journal(const Journal &j) {
    char b[440];
    if (j.op == JournalOp::Update) {
        std::snprintf(b, sizeof b,
                      "SNAPTXN 2\nop=update\ntag=%s\ndev=%" PRIu64 "\nold=%" PRIu64 "\nsaved=%" PRIu64 "\nnew=%" PRIu64 "\nend\n",
                      j.tag.c_str(), j.dev, j.old_ino, j.saved_ino, j.new_ino);
    } else {
        std::snprintf(b, sizeof b,
                      "SNAPTXN 2\nop=rollback\ndev=%" PRIu64 "\ncur=%" PRIu64 "\nsaved=%" PRIu64 "\nprev=%" PRIu64 "\nhad_pending=%d\nend\n",
                      j.dev, j.old_ino, j.saved_ino, j.new_ino, j.had_pending ? 1 : 0);
    }
    return b;
}

bool parse_u64(const std::string &s, uint64_t *v) {
    if (s.empty() || s.size() > 20) return false;
    uint64_t r = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        const uint64_t d = (uint64_t)(c - '0');
        if (r > (UINT64_MAX - d) / 10) return false;
        r = r * 10 + d;
    }
    *v = r;
    return true;
}

bool parse_journal(const std::string &text, Journal *j) {
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) return false;   // every line must be terminated: a torn write is rejected
        lines.push_back(text.substr(pos, nl - pos));
        pos = nl + 1;
    }
    *j = Journal();
    // Backward compatibility: SNAPTXN 1 is always an update journal.
    if (lines.size() == 7 && lines[0] == "SNAPTXN 1" && lines[6] == "end") {
        const char *keys[] = {"tag=", "dev=", "old=", "saved=", "new="};
        std::string val[5];
        for (int i = 0; i < 5; i++) {
            const std::string &l = lines[(size_t)i + 1];
            if (l.compare(0, std::strlen(keys[i]), keys[i]) != 0) return false;
            val[i] = l.substr(std::strlen(keys[i]));
        }
        if (!valid_tag(val[0])) return false;
        j->op = JournalOp::Update;
        j->tag = val[0];
        return parse_u64(val[1], &j->dev) && parse_u64(val[2], &j->old_ino) && parse_u64(val[3], &j->saved_ino) && parse_u64(val[4], &j->new_ino);
    }
    // SNAPTXN 2: explicit op=update or op=rollback. Any other version or op is rejected.
    if (lines.size() == 8 && lines[0] == "SNAPTXN 2" && lines[7] == "end") {
        if (lines[1] == "op=update") {
            const char *keys[] = {"tag=", "dev=", "old=", "saved=", "new="};
            std::string val[5];
            for (int i = 0; i < 5; i++) {
                const std::string &l = lines[(size_t)i + 2];
                if (l.compare(0, std::strlen(keys[i]), keys[i]) != 0) return false;
                val[i] = l.substr(std::strlen(keys[i]));
            }
            if (!valid_tag(val[0])) return false;
            j->op = JournalOp::Update;
            j->tag = val[0];
            return parse_u64(val[1], &j->dev) && parse_u64(val[2], &j->old_ino) && parse_u64(val[3], &j->saved_ino) && parse_u64(val[4], &j->new_ino);
        }
        if (lines[1] == "op=rollback") {
            const char *keys[] = {"dev=", "cur=", "saved=", "prev=", "had_pending="};
            std::string val[5];
            for (int i = 0; i < 5; i++) {
                const std::string &l = lines[(size_t)i + 2];
                if (l.compare(0, std::strlen(keys[i]), keys[i]) != 0) return false;
                val[i] = l.substr(std::strlen(keys[i]));
            }
            if (val[4] != "0" && val[4] != "1") return false;
            j->op = JournalOp::Rollback;
            j->had_pending = (val[4] == "1");
            return parse_u64(val[0], &j->dev) && parse_u64(val[1], &j->old_ino) && parse_u64(val[2], &j->saved_ino) && parse_u64(val[3], &j->new_ino);
        }
    }
    return false;
}

void crash_point(const InstallFaults &f, int n) {
    if (f.crash_at == n) ::raise(SIGKILL);   // tests only: an uncatchable kill with no destructor or cleanup running
}

// True when the two names (relative to dir_fd, never followed) are one inode. rename(2) between two names of the same inode succeeds and changes
// nothing, so the renames that move .previous/.saved check this first. A missing name is not an alias: the rename then fails on its own.
bool names_same_inode(int dir_fd, const std::string &a, const std::string &b) {
    struct stat sa, sb;
    if (::fstatat(dir_fd, a.c_str(), &sa, AT_SYMLINK_NOFOLLOW) != 0) return false;
    if (::fstatat(dir_fd, b.c_str(), &sb, AT_SYMLINK_NOFOLLOW) != 0) return false;
    return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

bool unlink_if_owned_regular(int dir_fd, const std::string &name, uid_t euid, std::string *why) {
    struct stat st;
    if (::fstatat(dir_fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) return errno == ENOENT;
    if (!S_ISREG(st.st_mode) || st.st_uid != euid) { if (why) *why = name + " is not a regular file owned by you"; return false; }
    return ::unlinkat(dir_fd, name.c_str(), 0) == 0;
}

// Reads the .txn journal. Returns 0 = none, 1 = valid (in *j), -1 = present but unusable (reason in *why).
int load_journal(int dir_fd, const std::string &base, uid_t euid, Journal *j, std::string *why) {
    std::string text, w;
    bool missing = false;
    if (!read_small_at(dir_fd, base + ".txn", euid, &text, &missing, &w)) {
        if (missing) return 0;
        if (why) *why = "the update journal " + w;
        return -1;
    }
    if (!parse_journal(text, j)) { if (why) *why = "the update journal " + base + ".txn is damaged"; return -1; }
    return 1;
}

// Validates .pending during abort/rollback: returns 0 if absent, 1 if valid (trimmed tag in *tag_out), -1 if unsafe or malformed (reason in *why).
int inspect_pending_marker(int dir_fd, const std::string &base, uid_t euid, std::string *tag_out, std::string *why) {
    std::string cur, w;
    bool missing = false;
    if (!read_small_at(dir_fd, base + ".pending", euid, &cur, &missing, &w)) {
        if (missing) return 0;
        if (why) *why = "the update marker " + w;
        return -1;
    }
    std::string trimmed = cur;
    while (!trimmed.empty() && (trimmed.back() == '\n' || trimmed.back() == ' ')) trimmed.pop_back();
    if (!valid_tag(trimmed)) {
        if (why) *why = "the update marker " + base + ".pending is malformed";
        return -1;
    }
    if (tag_out) *tag_out = trimmed;
    return 1;
}

// Undo of an unfinished update transaction: target is (or is made again) the previous file; transaction-owned .pending, saved copy and journal are removed.
// `target_is_new`: the swap already happened, so saved is renamed back over the target (the new file is dropped; it can be downloaded again).
bool abort_txn(int dir_fd, const std::string &base, const Journal &j, bool target_is_new, uid_t euid, std::string *why, const InstallFaults &faults = InstallFaults()) {
    const std::string saved = base + ".saved";
    struct stat st;
    const bool has_saved = ::fstatat(dir_fd, saved.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0;
    if (!has_saved && errno != ENOENT) {
        if (why) *why = errstr("cannot inspect " + saved);
        return false;
    }
    if (has_saved) {
        if (!S_ISREG(st.st_mode) || st.st_uid != euid) {
            if (why) *why = saved + " is not a regular file owned by you";
            return false;
        }
        if ((uint64_t)st.st_dev != j.dev || (uint64_t)st.st_ino != j.saved_ino) {
            if (why) *why = saved + " does not match the backup recorded in the update journal";
            return false;
        }
    }
    if (target_is_new) {
        if (!has_saved) { if (why) *why = saved + " is missing"; return false; }
        if (::renameat(dir_fd, saved.c_str(), dir_fd, base.c_str()) != 0) { if (why) *why = errstr("cannot restore the previous version"); return false; }
        crash_point(faults, 9);
    } else if (has_saved) {
        if (::unlinkat(dir_fd, saved.c_str(), 0) != 0) { if (why) *why = errstr("cannot remove " + saved); return false; }
    }
    // Remove .pending ONLY if it belongs to this aborted transaction; preserve any legitimate pre-existing marker; fail closed on unsafe/malformed markers.
    std::string pend_tag;
    const int ps = inspect_pending_marker(dir_fd, base, euid, &pend_tag, why);
    if (ps < 0) return false;
    if (ps == 1 && pend_tag == j.tag) {
        if (::unlinkat(dir_fd, (base + ".pending").c_str(), 0) != 0 && errno != ENOENT) {
            if (why) *why = errstr("cannot remove the update marker");
            return false;
        }
        crash_point(faults, 10);
    }
    (void)::unlinkat(dir_fd, (base + ".pending.new").c_str(), 0);
    if (::fsync(dir_fd) != 0) { if (why) *why = errstr("cannot flush the folder"); return false; }
    if (::unlinkat(dir_fd, (base + ".txn").c_str(), 0) != 0 && errno != ENOENT) { if (why) *why = errstr("cannot remove the update journal"); return false; }
    if (::fsync(dir_fd) != 0) { if (why) *why = errstr("cannot flush the folder"); return false; }
    return true;
}

// Undo of an unfinished rollback transaction (before target was replaced): verify .previous is still intact, remove .saved and .txn.
bool abort_rollback_txn(int dir_fd, const std::string &base, const Journal &j, uid_t euid, std::string *why) {
    const std::string saved = base + ".saved", prev = base + ".previous";
    struct stat pst;
    if (::fstatat(dir_fd, prev.c_str(), &pst, AT_SYMLINK_NOFOLLOW) != 0 ||
        !S_ISREG(pst.st_mode) || pst.st_uid != euid ||
        (uint64_t)pst.st_dev != j.dev || (uint64_t)pst.st_ino != j.new_ino) {
        if (why) *why = prev + " does not match the rollback journal";
        return false;
    }
    struct stat st;
    if (::fstatat(dir_fd, saved.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISREG(st.st_mode) || st.st_uid != euid ||
            (uint64_t)st.st_dev != j.dev || (uint64_t)st.st_ino != j.saved_ino) {
            if (why) *why = saved + " does not match the rollback journal";
            return false;
        }
        if (::unlinkat(dir_fd, saved.c_str(), 0) != 0) {
            if (why) *why = errstr("cannot remove " + saved);
            return false;
        }
    } else if (errno != ENOENT) {
        if (why) *why = errstr("cannot inspect " + saved);
        return false;
    }
    if (::fsync(dir_fd) != 0) { if (why) *why = errstr("cannot flush the folder"); return false; }
    if (::unlinkat(dir_fd, (base + ".txn").c_str(), 0) != 0 && errno != ENOENT) { if (why) *why = errstr("cannot remove the rollback journal"); return false; }
    if (::fsync(dir_fd) != 0) { if (why) *why = errstr("cannot flush the folder"); return false; }
    return true;
}

// Roll an interrupted, already-swapped rollback transaction forward: remove .pending (if recorded), remove .saved, drop .txn.
bool finish_rollback_forward(int dir_fd, const std::string &base, const Journal &j, uid_t euid, std::string *why) {
    const std::string saved = base + ".saved", prev = base + ".previous";
    struct stat pst;
    if (::fstatat(dir_fd, prev.c_str(), &pst, AT_SYMLINK_NOFOLLOW) == 0) {
        if (why) *why = prev + " still exists after target replacement";
        return false;
    } else if (errno != ENOENT) {
        if (why) *why = errstr("cannot inspect " + prev);
        return false;
    }
    if (j.had_pending) {
        std::string pend_tag;
        const int ps = inspect_pending_marker(dir_fd, base, euid, &pend_tag, why);
        if (ps < 0) return false;
        if (ps == 1) {
            if (::unlinkat(dir_fd, (base + ".pending").c_str(), 0) != 0 && errno != ENOENT) {
                if (why) *why = errstr("cannot remove the update marker");
                return false;
            }
            if (::fsync(dir_fd) != 0) { if (why) *why = errstr("cannot flush the folder"); return false; }
        }
    }
    struct stat st;
    if (::fstatat(dir_fd, saved.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISREG(st.st_mode) || st.st_uid != euid ||
            (uint64_t)st.st_dev != j.dev || (uint64_t)st.st_ino != j.saved_ino) {
            if (why) *why = saved + " does not match the rollback journal";
            return false;
        }
        if (::unlinkat(dir_fd, saved.c_str(), 0) != 0) {
            if (why) *why = errstr("cannot remove " + saved);
            return false;
        }
        if (::fsync(dir_fd) != 0) { if (why) *why = errstr("cannot flush the folder"); return false; }
    } else if (errno != ENOENT) {
        if (why) *why = errstr("cannot inspect " + saved);
        return false;
    }
    if (::unlinkat(dir_fd, (base + ".txn").c_str(), 0) != 0 && errno != ENOENT) {
        if (why) *why = errstr("cannot remove the rollback journal");
        return false;
    }
    if (::fsync(dir_fd) != 0) { if (why) *why = errstr("cannot flush the folder"); return false; }
    return true;
}

// Roll an interrupted, already-swapped transaction forward: ensure .pending, verify and promote the saved previous version, drop the journal.
// Every step validates against the journal and is conditional, so running it again after any interruption is safe and idempotent.
bool finish_forward(int dir_fd, const std::string &base, const Journal &j, uid_t euid, std::string *why) {
    const std::string pend = base + ".pending", saved = base + ".saved", prev = base + ".previous";
    struct stat st;
    // .pending
    std::string cur, w;
    bool missing = false;
    const bool have = read_small_at(dir_fd, pend, euid, &cur, &missing, &w);
    if (!have && !missing) { if (why) *why = "the update marker " + w; return false; }
    if (!have || cur != j.tag + "\n") {
        const std::string tmp = pend + ".new";
        if (!unlink_if_owned_regular(dir_fd, tmp, euid, why)) return false;
        if (!write_small_at(dir_fd, tmp.c_str(), j.tag + "\n")) { if (why) *why = errstr("cannot write the update marker"); return false; }
        if (::renameat(dir_fd, tmp.c_str(), dir_fd, pend.c_str()) != 0) { if (why) *why = errstr("cannot promote the update marker"); (void)::unlinkat(dir_fd, tmp.c_str(), 0); return false; }
        if (::fsync(dir_fd) != 0) { if (why) *why = errstr("cannot flush the folder"); return false; }
    }
    // .saved -> .previous (verify backup inode against the journal in every case)
    if (::fstatat(dir_fd, saved.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISREG(st.st_mode) || st.st_uid != euid) { if (why) *why = saved + " is not a regular file owned by you"; return false; }
        if ((uint64_t)st.st_dev != j.dev || (uint64_t)st.st_ino != j.saved_ino) {
            if (why) *why = saved + " does not match the backup recorded in the update journal";
            return false;
        }
        struct stat pst;
        if (::fstatat(dir_fd, prev.c_str(), &pst, AT_SYMLINK_NOFOLLOW) == 0) {
            if (!S_ISREG(pst.st_mode) || pst.st_uid != euid) {
                if (why) *why = prev + " is not a regular file owned by you";
                return false;
            }
        } else if (errno != ENOENT) {
            if (why) *why = errstr("cannot inspect " + prev);
            return false;
        }
        if (names_same_inode(dir_fd, saved, prev)) {
            if (why) *why = prev + " is the same file as " + saved + " (a hard link), so it cannot be promoted; nothing was removed";
            return false;
        }
        if (::renameat(dir_fd, saved.c_str(), dir_fd, prev.c_str()) != 0) { if (why) *why = errstr("cannot keep the previous version"); return false; }
        if (::fsync(dir_fd) != 0) { if (why) *why = errstr("cannot flush the folder"); return false; }
    } else if (errno != ENOENT) {
        if (why) *why = errstr("cannot inspect " + saved);
        return false;
    } else {
        // .saved is absent: only valid if it was already promoted to .previous with the exact recorded (dev, saved_ino).
        struct stat pst;
        if (::fstatat(dir_fd, prev.c_str(), &pst, AT_SYMLINK_NOFOLLOW) != 0) {
            if (why) *why = (errno == ENOENT) ? (saved + " and " + prev + " are both missing") : errstr("cannot inspect " + prev);
            return false;
        }
        if (!S_ISREG(pst.st_mode) || pst.st_uid != euid) {
            if (why) *why = prev + " is not a regular file owned by you";
            return false;
        }
        if ((uint64_t)pst.st_dev != j.dev || (uint64_t)pst.st_ino != j.saved_ino) {
            if (why) *why = prev + " does not match the backup recorded in the update journal";
            return false;
        }
    }
    if (::unlinkat(dir_fd, (base + ".txn").c_str(), 0) != 0 && errno != ENOENT) { if (why) *why = errstr("cannot remove the update journal"); return false; }
    if (::fsync(dir_fd) != 0) { if (why) *why = errstr("cannot flush the folder"); return false; }
    return true;
}

bool same_content(int a, int b) {
    struct stat sa, sb;
    if (::fstat(a, &sa) != 0 || ::fstat(b, &sb) != 0 || sa.st_size != sb.st_size) return false;
    static thread_local char ba[1 << 16], bb[1 << 16];
    off_t off = 0;
    for (;;) {
        const ssize_t na = ::pread(a, ba, sizeof ba, off);
        if (na < 0) { if (errno == EINTR) continue; return false; }
        size_t got = 0;
        while (got < (size_t)na) {
            const ssize_t nb = ::pread(b, bb + got, (size_t)na - got, off + (off_t)got);
            if (nb < 0) { if (errno == EINTR) continue; return false; }
            if (nb == 0) return false;
            got += (size_t)nb;
        }
        if (std::memcmp(ba, bb, (size_t)na) != 0) return false;
        if (na == 0) return true;
        off += na;
    }
}

bool is_token6(const char *s) {
    if (std::strlen(s) != 6) return false;
    for (const char *p = s; *p; ++p) if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z'))) return false;
    return true;
}

bool is_part_name(const std::string &n) {   // ".<name>.part.XXXXXX" made by CurlFetcher
    const size_t k = n.rfind(".part.");
    return n.size() > 7 && n[0] == '.' && k != std::string::npos && k > 1 && is_token6(n.c_str() + k + 6);
}

}  // namespace

bool group_is_private_eval(gid_t gid, gid_t egid, uid_t euid, const GroupInfo &info) {
    if (gid != egid || (uid_t)gid != euid) return false;
    if (info.status != GroupLookupStatus::Found) return false;
    return !info.has_other_members;
}

bool install_dir_is_safe(int dir_fd, uid_t euid, std::string *why) {
    struct stat st;
    if (::fstat(dir_fd, &st) != 0 || !S_ISDIR(st.st_mode)) { if (why) *why = "it is not a folder"; return false; }
    if (st.st_uid != euid && st.st_uid != 0) {
        if (why) *why = "the folder belongs to another user, who could swap the AppImage. Move the AppImage to a folder you own (for example ~/Applications)";
        return false;
    }
    const bool other_w = (st.st_mode & S_IWOTH) != 0;
    const bool group_w = (st.st_mode & S_IWGRP) != 0 && !group_is_private(st.st_gid, euid);
    if ((other_w || group_w) && !(st.st_mode & S_ISVTX)) {
        if (why) *why = std::string("the folder can be changed by other users (") + (other_w ? "world" : "group") + "-writable without the sticky bit), so they could replace the AppImage. "
                        "Run `chmod go-w` on it, or move the AppImage to a folder you own (for example ~/Applications)";
        return false;
    }
    return true;
}

bool owned_file_is_safe(const struct stat &st, uid_t euid, std::string *why) {
    if (!S_ISREG(st.st_mode)) { if (why) *why = "is not a regular file"; return false; }
    if (st.st_uid != euid) { if (why) *why = "belongs to another user"; return false; }
    if ((st.st_mode & S_IWOTH) || ((st.st_mode & S_IWGRP) && !group_is_private(st.st_gid, euid))) {
        if (why) *why = "can be modified by other users";
        return false;
    }
    return true;
}

bool make_stage_dir_at(int dir_fd, const std::string &prefix, std::string *name) {
    static const char kAlpha[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    for (int attempt = 0; attempt < 100; attempt++) {
        unsigned char r[6];
        size_t got = 0;
        while (got < sizeof r) {
            const ssize_t n = ::getrandom(r + got, sizeof r - got, 0);
            if (n < 0) { if (errno == EINTR) continue; return false; }
            got += (size_t)n;
        }
        std::string n = prefix;
        for (unsigned char c : r) n.push_back(kAlpha[c % 62]);
        if (::mkdirat(dir_fd, n.c_str(), 0700) == 0) { *name = n; return true; }
        if (errno != EEXIST) return false;
    }
    errno = EEXIST;
    return false;
}

void remove_temp_dir_at(int parent_fd, const std::string &name) {
    const int dfd = ::openat(parent_fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd >= 0) {
        if (DIR *dp = ::fdopendir(dfd)) {
            while (dirent *e = ::readdir(dp)) {
                if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
                if (::unlinkat(::dirfd(dp), e->d_name, 0) != 0 && errno == EISDIR) ::unlinkat(::dirfd(dp), e->d_name, AT_REMOVEDIR);
            }
            ::closedir(dp);
        } else {
            ::close(dfd);
        }
    }
    ::unlinkat(parent_fd, name.c_str(), AT_REMOVEDIR);
}

InstallState read_install_state_at(int dir_fd, const std::string &base, uid_t euid) {
    InstallState s;
    struct stat st;
    s.has_previous = ::fstatat(dir_fd, (base + ".previous").c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode);
    std::string text, why;
    bool missing = false;
    if (!read_small_at(dir_fd, base + ".pending", euid, &text, &missing, &why)) {
        if (!missing) s.pending_unsafe = true;   // symlink, wrong owner, writable by others, not a regular file, unreadable
        return s;
    }
    while (!text.empty() && (text.back() == '\n' || text.back() == ' ')) text.pop_back();
    if (!valid_tag(text)) { s.pending_unsafe = true; return s; }   // malformed contents
    s.pending = true;
    s.pending_tag = text;
    return s;
}

InstallState read_install_state(const std::string &target) {
    InstallState s;
    const int fd = ::open(dir_of(target).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return s;
    s = read_install_state_at(fd, base_of(target), ::geteuid());
    ::close(fd);
    return s;
}

InstallResult recover_install_locked(int dir_fd, const std::string &base, uid_t euid, RecoveryAction *action) {
    if (action) *action = RecoveryAction::None;
    Journal j;
    std::string why;
    const int jl = load_journal(dir_fd, base, euid, &j, &why);
    struct stat st;
    if (jl == 0) {
        if (::fstatat(dir_fd, (base + ".saved").c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
            return err(InstallStatus::NeedsRecovery, base + ".saved exists without an update journal; it may be a previous version. Nothing was changed. See docs/updates.md, \"Manual recovery\"");
        }
        std::string w;
        (void)unlink_if_owned_regular(dir_fd, base + ".pending.new", euid, &w);
        return err(InstallStatus::Ok, "");
    }
    if (jl < 0) return err(InstallStatus::NeedsRecovery, why + ". Nothing was changed. See docs/updates.md, \"Manual recovery\"");
    if (::fstatat(dir_fd, base.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode) || (uint64_t)st.st_dev != j.dev) {
        return err(InstallStatus::NeedsRecovery, "an interrupted update was found, but " + base + " is missing or changed. Nothing was changed. See docs/updates.md, \"Manual recovery\"");
    }
    if (j.op == JournalOp::Rollback) {
        if ((uint64_t)st.st_ino == j.new_ino) {   // .previous is now installed: complete the rollback
            if (!finish_rollback_forward(dir_fd, base, j, euid, &why)) return err(InstallStatus::NeedsRecovery, "cannot complete an interrupted rollback (" + why + "). Nothing was lost; see docs/updates.md, \"Manual recovery\"");
            if (action) *action = RecoveryAction::RolledForward;
            return err(InstallStatus::Ok, "");
        }
        if ((uint64_t)st.st_ino == j.old_ino) {   // still the current file: undo the incomplete rollback
            if (!abort_rollback_txn(dir_fd, base, j, euid, &why)) return err(InstallStatus::NeedsRecovery, "cannot clean up an interrupted rollback (" + why + "). Nothing was lost; see docs/updates.md, \"Manual recovery\"");
            if (action) *action = RecoveryAction::RolledBack;
            return err(InstallStatus::Ok, "");
        }
        return err(InstallStatus::NeedsRecovery, "an interrupted rollback was found, but " + base + " is neither the current nor the previous version it recorded. Nothing was changed. See docs/updates.md, \"Manual recovery\"");
    }
    if ((uint64_t)st.st_ino == j.new_ino) {   // the new file is installed: complete the update
        if (!finish_forward(dir_fd, base, j, euid, &why)) return err(InstallStatus::NeedsRecovery, "cannot complete an interrupted update (" + why + "). Nothing was lost; see docs/updates.md, \"Manual recovery\"");
        if (action) *action = RecoveryAction::RolledForward;
        return err(InstallStatus::Ok, "");
    }
    if ((uint64_t)st.st_ino == j.old_ino || (uint64_t)st.st_ino == j.saved_ino) {   // still (or again) the old file: drop the half-made backup
        if (!abort_txn(dir_fd, base, j, false, euid, &why)) return err(InstallStatus::NeedsRecovery, "cannot clean up an interrupted update (" + why + "). Nothing was lost; see docs/updates.md, \"Manual recovery\"");
        if (action) *action = RecoveryAction::RolledBack;
        return err(InstallStatus::Ok, "");
    }
    return err(InstallStatus::NeedsRecovery, "an interrupted update was found, but " + base + " is neither the old nor the new version it recorded. Nothing was changed. See docs/updates.md, \"Manual recovery\"");
}

int cleanup_stale_dirs_locked(int dir_fd, const std::string &prefix, bool is_stage, int target_fd, uid_t euid) {
    // Collect names first: removing entries while iterating the same directory stream is not well defined.
    std::vector<std::string> names;
    const int dup_fd = ::fcntl(dir_fd, F_DUPFD_CLOEXEC, 3);
    if (dup_fd < 0) return 0;
    DIR *dp = ::fdopendir(dup_fd);
    if (!dp) { ::close(dup_fd); return 0; }
    ::rewinddir(dp);
    while (dirent *e = ::readdir(dp)) {
        const std::string n = e->d_name;
        if (n.size() == prefix.size() + 6 && n.compare(0, prefix.size(), prefix) == 0 && is_token6(n.c_str() + prefix.size())) names.push_back(n);
    }
    ::closedir(dp);

    int removed = 0;
    for (const std::string &n : names) {
        struct stat st;
        if (::fstatat(dir_fd, n.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != euid || (st.st_mode & 0077) != 0) continue;
        const int sd = ::openat(dir_fd, n.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (sd < 0) continue;
        struct stat sst;
        if (::fstat(sd, &sst) != 0 || sst.st_dev != st.st_dev || sst.st_ino != st.st_ino) { ::close(sd); continue; }
        std::vector<std::string> files;
        bool removable = true;
        const int dd = ::fcntl(sd, F_DUPFD_CLOEXEC, 3);
        if (DIR *ep = dd >= 0 ? ::fdopendir(dd) : nullptr) {
            while (dirent *e = ::readdir(ep)) {
                const std::string f = e->d_name;
                if (f == "." || f == "..") continue;
                struct stat fs;
                if (::fstatat(sd, f.c_str(), &fs, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(fs.st_mode) || fs.st_uid != euid) { removable = false; break; }
                bool known = is_part_name(f);
                if (is_stage) known = known || f == "appimage" || f == "pending" || f == "txn" || f == "previous" || f == "saved";
                else known = known || f == "releases.json" || f == "SHA256SUMS" || f == "SHA256SUMS.sig";
                if (!known) { removable = false; break; }
                if (is_stage && (f == "previous" || f == "saved")) {
                    // Only a redundant copy of the installed file may be deleted. Anything else could be the one recoverable copy of a previous version.
                    bool redundant = false;
                    if (target_fd >= 0) {
                        struct stat ts;
                        const int pf = ::openat(sd, f.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
                        if (pf >= 0) {
                            redundant = ::fstat(target_fd, &ts) == 0 && ((ts.st_dev == fs.st_dev && ts.st_ino == fs.st_ino) || same_content(target_fd, pf));
                            ::close(pf);
                        }
                    }
                    if (!redundant) { removable = false; break; }
                }
                files.push_back(f);
            }
            ::closedir(ep);
        } else {
            removable = false;
            if (dd >= 0) ::close(dd);
        }
        if (removable) {
            for (const std::string &f : files) ::unlinkat(sd, f.c_str(), 0);
        }
        ::close(sd);
        if (removable && ::unlinkat(dir_fd, n.c_str(), AT_REMOVEDIR) == 0) removed++;
    }
    return removed;
}

InstallResult recover_and_cleanup_locked(int dir_fd, const std::string &base, uid_t euid) {
    const InstallResult r = recover_install_locked(dir_fd, base, euid, nullptr);   // recovery always runs before any cleanup
    if (r.status != InstallStatus::Ok) return r;
    const int tfd = ::openat(dir_fd, base.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    cleanup_stale_dirs_locked(dir_fd, "." + base + ".stage.", true, tfd, euid);
    if (tfd >= 0) ::close(tfd);
    return err(InstallStatus::Ok, "");
}

InstallResult install_update_from_stage(const std::string &target, int target_dir_fd, int stage_dir_fd, const std::string &staged_name, int staged_fd,
                                        const std::string &new_tag, const std::string &running_tag, const InstallFaults &faults) {
    const std::string base = base_of(target);
    const std::string prev_base = base + ".previous";
    const std::string pend_base = base + ".pending";
    const uid_t euid = euid_of(faults);

    std::string why;
    if (!install_dir_is_safe(target_dir_fd, euid, &why)) return err(InstallStatus::UnsafeLocation, "the AppImage folder is not safe to update in: " + why);
    struct stat st;
    if (::fstatat(target_dir_fd, base.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) {
        return err(InstallStatus::NotRegularFile, target + " is not a regular file");
    }
    if (!owned_file_is_safe(st, euid, &why)) return err(InstallStatus::UnsafeLocation, target + " " + why);
    if (::faccessat(target_dir_fd, ".", W_OK | X_OK, AT_EACCESS) != 0) {
        return err(InstallStatus::NotWritable, "cannot write to the folder of " + target);
    }
    struct stat sst;
    if (staged_fd < 0 || ::fstat(staged_fd, &sst) != 0 || !S_ISREG(sst.st_mode) || sst.st_uid != euid) {
        return err(InstallStatus::BadStaged, "the staged file is missing or not owned by the current user");
    }
    if (!looks_like_appimage_fd(staged_fd, &why)) {
        return err(InstallStatus::BadStaged, "the downloaded file is " + why);
    }

    // Finish or undo anything an earlier run left half-done before looking at .previous / .pending.
    const InstallResult rec = recover_install_locked(target_dir_fd, base, euid, nullptr);
    if (rec.status != InstallStatus::Ok) return rec;
    // The recovery may have replaced the target (roll forward does not, but re-read to be certain of the file being backed up).
    if (::fstatat(target_dir_fd, base.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) {
        return err(InstallStatus::NotRegularFile, target + " is not a regular file");
    }

    // Refuse symlinked, foreign or non-regular .previous / .pending markers beside the target.
    struct stat aux_st;
    if (::fstatat(target_dir_fd, prev_base.c_str(), &aux_st, AT_SYMLINK_NOFOLLOW) == 0 && !owned_file_is_safe(aux_st, euid, &why)) {
        return err(InstallStatus::Io, "the previous backup path " + why + " (symlink, other owner or not a regular file)");
    }
    // A .previous that is a second name for the installed file would make the step-5 rename a silent no-op (the old copy would stay behind as .saved).
    if (names_same_inode(target_dir_fd, base, prev_base)) {
        return err(InstallStatus::UnsafeLocation, prev_base + " is the same file as " + target + " (a hard link), so it cannot be kept as the backup; remove the extra link");
    }
    const InstallState old = read_install_state_at(target_dir_fd, base, euid);
    if (old.pending_unsafe) {
        return err(InstallStatus::Io, "the update marker is a symlink, belongs to another user, is writable by others, or is damaged");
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

    // Transaction (see docs/updates.md "Replacing the file"). States are recognised after a crash by the journal and the inode now behind X.AppImage:
    //   S0 nothing           no .txn
    //   S1 prepared          .txn (+ maybe .saved); X.AppImage is still the old inode   -> recovery rolls BACK (drops .saved and .txn)
    //   S2 swapped           .txn + .saved; X.AppImage is the new inode                 -> recovery rolls FORWARD (.pending, .saved -> .previous, drop .txn)
    //   S3 committed         .previous replaced, .txn removed (leftover empty stage dir is cleaned later)
    // Step 1: save the installed file inside the private stage dir (hard link, or a synced copy). The existing .previous is not touched.
    if (faults.fail_step == 1) return err(InstallStatus::Io, "injected failure at step 1");
    if (::linkat(target_dir_fd, base.c_str(), stage_dir_fd, "previous", 0) != 0) {
        if (!copy_file_sync_at(target_dir_fd, base.c_str(), stage_dir_fd, "previous", st.st_mode & 0777, &why)) {
            return err(InstallStatus::Io, why);
        }
    }
    struct stat saved_st;
    if (::fstatat(stage_dir_fd, "previous", &saved_st, AT_SYMLINK_NOFOLLOW) != 0) return err(InstallStatus::Io, errstr("cannot inspect the saved previous version"));
    crash_point(faults, 2);

    // Step 2: stage the new .pending marker (not visible yet).
    if (faults.fail_step == 2 || !write_small_at(stage_dir_fd, "pending", new_tag + "\n")) {
        return err(InstallStatus::Io, faults.fail_step == 2 ? "injected failure at step 2" : errstr("cannot write the update marker"));
    }

    // Journal: complete and fsynced before it becomes visible by rename, then the saved copy becomes visible next to the target. Both are made durable
    // (directory fsync) before the target is touched, so after power loss the swap can never be visible without them.
    Journal j;
    j.tag = new_tag;
    j.dev = (uint64_t)st.st_dev;
    j.old_ino = (uint64_t)st.st_ino;
    j.saved_ino = (uint64_t)saved_st.st_ino;
    j.new_ino = (uint64_t)sst.st_ino;
    if (!valid_tag(new_tag)) return err(InstallStatus::Io, "the release tag is not usable in an update record");
    if (!write_small_at(stage_dir_fd, "txn", serialize_journal(j), faults.fail_fsync_at == 1)) return err(InstallStatus::Io, errstr("cannot write the update journal"));
    if (::renameat(stage_dir_fd, "txn", target_dir_fd, (base + ".txn").c_str()) != 0) return err(InstallStatus::Io, errstr("cannot publish the update journal"));
    if (fsync_checked(target_dir_fd, faults, 2) != 0) {
        const std::string d = errstr("cannot flush the folder after publishing the update journal");
        (void)abort_txn(target_dir_fd, base, j, false, euid, nullptr);
        return err(InstallStatus::Io, d);
    }
    crash_point(faults, 3);
    if (::renameat(stage_dir_fd, "previous", target_dir_fd, (base + ".saved").c_str()) != 0) {
        const std::string d = errstr("cannot keep the previous version");
        (void)abort_txn(target_dir_fd, base, j, false, euid, nullptr);
        return err(InstallStatus::Io, d);
    }
    if (fsync_checked(target_dir_fd, faults, 3) != 0) {
        const std::string d = errstr("cannot flush the folder");
        (void)abort_txn(target_dir_fd, base, j, false, euid, nullptr);
        return err(InstallStatus::Io, d);
    }
    crash_point(faults, 4);

    // Step 3: atomic swap of the target from the private stage dir.
    if (faults.fail_step == 3 || ::renameat(stage_dir_fd, staged_name.c_str(), target_dir_fd, base.c_str()) != 0) {
        const std::string d = faults.fail_step == 3 ? "injected failure at step 3" : errstr("cannot put the new version in place");
        (void)abort_txn(target_dir_fd, base, j, false, euid, nullptr);
        return err(InstallStatus::Io, d);
    }
    if (fsync_checked(target_dir_fd, faults, 4) != 0) {
        // The swap rename succeeded, so do not advance or delete .txn/.saved; next recovery inspects actual filesystem state.
        return err(InstallStatus::PostSwap, errstr("cannot flush the folder after replacing the AppImage"));
    }
    crash_point(faults, 5);

    // Step 4: promote .pending atomically. On failure restore the target from .saved; the existing .previous is still untouched.
    if (faults.fail_step == 4 || ::renameat(stage_dir_fd, "pending", target_dir_fd, pend_base.c_str()) != 0) {
        const std::string d = faults.fail_step == 4 ? "injected failure at step 4" : errstr("cannot promote the update marker");
        std::string undo_why;
        if (!abort_txn(target_dir_fd, base, j, true, euid, &undo_why, faults)) {
            return err(InstallStatus::PostSwap, d + "; restoring the previous version also failed (" + undo_why + ")");   // the new file may still be in place
        }
        return err(InstallStatus::Io, d);
    }
    if (fsync_checked(target_dir_fd, faults, 5) != 0) {
        // Do not advance to replacing .previous; preserve .txn/.saved so next recovery resolves actual filesystem state.
        return err(InstallStatus::PostSwap, errstr("cannot flush the folder after promoting the update marker"));
    }
    crash_point(faults, 6);

    // Step 5: promote .saved to .previous. Only here does the older confirmed .previous get replaced. On failure restore the target and drop the new .pending.
    if (names_same_inode(target_dir_fd, base + ".saved", prev_base)) {
        // rename(2) onto an alias is a silent no-op: stop here, change nothing, and leave the journal for recovery to report.
        return err(InstallStatus::NeedsRecovery, prev_base + " became the same file as the saved copy (a hard link) during the update; nothing was removed");
    }
    if (faults.fail_step == 5 || ::renameat(target_dir_fd, (base + ".saved").c_str(), target_dir_fd, prev_base.c_str()) != 0) {
        const std::string d = faults.fail_step == 5 ? "injected failure at step 5" : errstr("cannot keep the previous version");
        std::string undo_why;
        if (!abort_txn(target_dir_fd, base, j, true, euid, &undo_why, faults)) {
            return err(InstallStatus::PostSwap, d + "; restoring the previous version also failed (" + undo_why + ")");   // the new file may still be in place
        }
        return err(InstallStatus::Io, d);
    }
    if (fsync_checked(target_dir_fd, faults, 6) != 0) {
        // Do not remove .txn; next recovery verifies .previous matches saved_ino and removes .txn.
        return err(InstallStatus::PostSwap, errstr("cannot flush the folder after promoting the previous version"));
    }
    crash_point(faults, 7);

    // Commit: the journal goes last. Do not report Ok if unlinking or flushing the journal removal fails.
    if (::unlinkat(target_dir_fd, (base + ".txn").c_str(), 0) != 0 && errno != ENOENT) {
        return err(InstallStatus::PostSwap, errstr("cannot remove the update journal"));
    }
    if (fsync_checked(target_dir_fd, faults, 7) != 0) {
        return err(InstallStatus::PostSwap, errstr("cannot flush the folder after removing the update journal"));
    }
    crash_point(faults, 8);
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
    const uid_t euid = euid_of(faults);
    DirLock lock;
    std::string lock_err;
    const LockStatus ls = acquire_dir_lock(dir, false, &lock, &lock_err);
    if (ls == LockStatus::Busy) { cleanup_staged(); return err(InstallStatus::Busy, lock_err); }
    if (ls != LockStatus::Ok) { cleanup_staged(); return err(InstallStatus::Io, lock_err); }
    std::string why;
    if (!install_dir_is_safe(lock.fd, euid, &why)) { cleanup_staged(); return err(InstallStatus::UnsafeLocation, "the AppImage folder is not safe to update in: " + why); }
    if (::faccessat(lock.fd, ".", W_OK | X_OK, AT_EACCESS) != 0) {
        cleanup_staged();
        return err(InstallStatus::NotWritable, "cannot write to " + dir);
    }
    const InstallResult rec = recover_and_cleanup_locked(lock.fd, base_of(target), euid);
    if (rec.status != InstallStatus::Ok) { cleanup_staged(); return rec; }

    std::string stage_name;
    if (!make_stage_dir_at(lock.fd, "." + base_of(target) + ".stage.", &stage_name)) {
        cleanup_staged();
        return err(InstallStatus::Io, errstr("cannot create staging directory"));
    }
    struct StageGuard {
        int parent;
        std::string name;
        int fd = -1;
        int sfd = -1;
        ~StageGuard() {
            if (sfd >= 0) ::close(sfd);
            if (fd >= 0) ::close(fd);
            remove_temp_dir_at(parent, name);
        }
    } guard{lock.fd, stage_name};

    guard.fd = ::openat(lock.fd, stage_name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (guard.fd < 0) {
        cleanup_staged();
        return err(InstallStatus::Io, errstr("cannot open staging directory"));
    }

    // Move the caller-provided staged file into the private mode-0700 stage dir and open it with O_NOFOLLOW.
    struct stat sst;
    if (::lstat(staged.c_str(), &sst) != 0 || !S_ISREG(sst.st_mode)) {
        cleanup_staged();
        return err(InstallStatus::BadStaged, "the staged file is not a regular file");
    }
    if (::rename(staged.c_str(), (dir + "/" + stage_name + "/appimage").c_str()) != 0) {
        cleanup_staged();
        return err(InstallStatus::Io, errstr("cannot move staged file into staging directory"));
    }
    guard.sfd = ::openat(guard.fd, "appimage", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (guard.sfd < 0) {
        return err(InstallStatus::BadStaged, errstr("cannot open staged file"));
    }
    return install_update_from_stage(target, lock.fd, guard.fd, "appimage", guard.sfd, new_tag, running_tag, faults);
}

InstallResult rollback_update(const std::string &target, const InstallFaults &faults) {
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
    const uid_t euid = euid_of(faults);

    DirLock lock;
    std::string lock_err;
    const LockStatus ls = acquire_dir_lock(dir, false, &lock, &lock_err);
    if (ls == LockStatus::Busy) return err(InstallStatus::Busy, lock_err);
    if (ls != LockStatus::Ok) return err(InstallStatus::NotRegularFile, actual_target + " is not in an accessible directory");

    std::string why;
    if (!install_dir_is_safe(lock.fd, euid, &why)) return err(InstallStatus::UnsafeLocation, "the AppImage folder is not safe to roll back in: " + why);
    // Finish or undo an interrupted update first, so that .previous is the version the user actually ran before.
    const InstallResult rec = recover_and_cleanup_locked(lock.fd, base, euid);
    if (rec.status != InstallStatus::Ok) return rec;

    struct stat prev_st;
    if (::fstatat(lock.fd, prev_base.c_str(), &prev_st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(prev_st.st_mode)) {
        return err(InstallStatus::NoPrevious, "there is no previous version to go back to");
    }
    if (!owned_file_is_safe(prev_st, euid, &why)) return err(InstallStatus::UnsafeLocation, prev_base + " " + why);
    struct stat cur_st;
    if (::fstatat(lock.fd, base.c_str(), &cur_st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(cur_st.st_mode)) {
        return err(InstallStatus::NotRegularFile, actual_target + " is not a regular file");
    }
    if (!owned_file_is_safe(cur_st, euid, &why)) return err(InstallStatus::UnsafeLocation, actual_target + " " + why);
    if (cur_st.st_dev != prev_st.st_dev) {
        return err(InstallStatus::Io, "the previous version is not on the same filesystem");
    }
    // A .previous that is a second name for the installed file: restoring it would be a rename onto itself (a silent no-op), so refuse before anything changes.
    if (names_same_inode(lock.fd, prev_base, base)) {
        return err(InstallStatus::UnsafeLocation, prev_base + " is the same file as " + actual_target + " (a hard link), so it is not a version to go back to; remove the extra link. Nothing was changed");
    }
    if (::faccessat(lock.fd, ".", W_OK | X_OK, AT_EACCESS) != 0) {
        return err(InstallStatus::NotWritable, "cannot write to " + dir);
    }
    const int prev_fd = ::openat(lock.fd, prev_base.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (prev_fd < 0) {
        return err(InstallStatus::BadStaged, errstr("cannot read " + prev_base));
    }
    struct stat prev_fst;
    why.clear();
    const bool prev_ok = (::fstat(prev_fd, &prev_fst) == 0 && S_ISREG(prev_fst.st_mode) &&
                          prev_fst.st_dev == prev_st.st_dev && prev_fst.st_ino == prev_st.st_ino) &&
                         looks_like_appimage_fd(prev_fd, &why);
    ::close(prev_fd);
    if (!prev_ok) {
        return err(InstallStatus::BadStaged, "the previous version is " + (why.empty() ? std::string("not a regular file") : why));
    }
    std::string pend_tag;
    const int ps = inspect_pending_marker(lock.fd, base, euid, &pend_tag, &why);
    if (ps < 0) {
        return err(InstallStatus::Io, why);
    }
    const bool has_pend = (ps == 1);

    // Crash-recoverable rollback transaction (SNAPTXN 2, op=rollback):
    //   R0 before journal    no .txn
    //   R1 journal published .txn present, target == cur_ino                      -> recovery rolls BACK (removes .saved and .txn)
    //   R2 current preserved .txn + .saved, target == cur_ino                     -> recovery rolls BACK (removes .saved and .txn)
    //   R3 target replaced   .txn + .saved, target == prev_ino, .previous gone    -> recovery rolls FORWARD (removes .pending, .saved, .txn)
    //   R4..R7               sync / .pending / .saved / .txn removal              -> recovery rolls FORWARD (idempotent)
    crash_point(faults, 1);

    std::string stage_name;
    if (!make_stage_dir_at(lock.fd, "." + base + ".stage.", &stage_name)) {
        return err(InstallStatus::Io, errstr("cannot create staging directory"));
    }
    struct RollbackStageGuard {
        int parent;
        std::string name;
        int fd = -1;
        ~RollbackStageGuard() {
            if (fd >= 0) ::close(fd);
            remove_temp_dir_at(parent, name);
        }
    } guard{lock.fd, stage_name};

    guard.fd = ::openat(lock.fd, stage_name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (guard.fd < 0) {
        return err(InstallStatus::Io, errstr("cannot open staging directory"));
    }

    // Preserve the current AppImage inside staging (hard link or synced copy) before publishing the journal.
    if (::linkat(lock.fd, base.c_str(), guard.fd, "saved", 0) != 0) {
        if (!copy_file_sync_at(lock.fd, base.c_str(), guard.fd, "saved", cur_st.st_mode & 0777, &why)) {
            return err(InstallStatus::Io, why);
        }
    }
    struct stat saved_st;
    if (::fstatat(guard.fd, "saved", &saved_st, AT_SYMLINK_NOFOLLOW) != 0) {
        return err(InstallStatus::Io, errstr("cannot inspect the preserved current version"));
    }

    Journal j;
    j.op = JournalOp::Rollback;
    j.dev = (uint64_t)cur_st.st_dev;
    j.old_ino = (uint64_t)cur_st.st_ino;
    j.saved_ino = (uint64_t)saved_st.st_ino;
    j.new_ino = (uint64_t)prev_st.st_ino;
    j.had_pending = has_pend;

    if (!write_small_at(guard.fd, "txn", serialize_journal(j), faults.fail_fsync_at == 1)) {
        return err(InstallStatus::Io, errstr("cannot write the rollback journal"));
    }
    if (::renameat(guard.fd, "txn", lock.fd, (base + ".txn").c_str()) != 0) {
        return err(InstallStatus::Io, errstr("cannot publish the rollback journal"));
    }
    if (fsync_checked(lock.fd, faults, 2) != 0) {
        const std::string d = errstr("cannot flush the folder after publishing the rollback journal");
        (void)abort_rollback_txn(lock.fd, base, j, euid, nullptr);
        return err(InstallStatus::Io, d);
    }
    crash_point(faults, 2);

    if (::renameat(guard.fd, "saved", lock.fd, (base + ".saved").c_str()) != 0) {
        const std::string d = errstr("cannot preserve the current version");
        (void)abort_rollback_txn(lock.fd, base, j, euid, nullptr);
        return err(InstallStatus::Io, d);
    }
    if (fsync_checked(lock.fd, faults, 3) != 0) {
        const std::string d = errstr("cannot flush the folder after preserving the current version");
        (void)abort_rollback_txn(lock.fd, base, j, euid, nullptr);
        return err(InstallStatus::Io, d);
    }
    crash_point(faults, 3);

    // Atomic replacement of target with .previous.
    if (names_same_inode(lock.fd, prev_base, base)) {
        // Never rename onto an alias: rename(2) would succeed and change nothing. Journal and .saved stay for recovery to report.
        return err(InstallStatus::NeedsRecovery, prev_base + " became the same file as " + actual_target + " (a hard link) during the rollback; nothing was removed");
    }
    if (::renameat(lock.fd, prev_base.c_str(), lock.fd, base.c_str()) != 0) {
        const std::string d = errstr("cannot restore the previous version");
        (void)abort_rollback_txn(lock.fd, base, j, euid, nullptr);
        return err(InstallStatus::Io, d);
    }
    crash_point(faults, 4);
    // Every failure from here on is after the swap: the older version is already in place.
    if (fsync_checked(lock.fd, faults, 4) != 0) {
        // Rename succeeded; preserve .txn/.saved so next recovery inspects actual filesystem state.
        return err(InstallStatus::PostSwap, errstr("cannot flush the folder after restoring the previous version"));
    }
    crash_point(faults, 5);

    if (has_pend) {
        if (::unlinkat(lock.fd, pend_base.c_str(), 0) != 0 && errno != ENOENT) {
            return err(InstallStatus::PostSwap, errstr("cannot remove the update marker"));
        }
        if (fsync_checked(lock.fd, faults, 5) != 0) {
            return err(InstallStatus::PostSwap, errstr("cannot flush the folder after removing the update marker"));
        }
    }
    crash_point(faults, 6);

    if (::unlinkat(lock.fd, (base + ".saved").c_str(), 0) != 0 && errno != ENOENT) {
        return err(InstallStatus::PostSwap, errstr("cannot remove the preserved current version"));
    }
    if (fsync_checked(lock.fd, faults, 6) != 0) {
        return err(InstallStatus::PostSwap, errstr("cannot flush the folder after removing the preserved current version"));
    }
    crash_point(faults, 7);

    if (::unlinkat(lock.fd, (base + ".txn").c_str(), 0) != 0 && errno != ENOENT) {
        return err(InstallStatus::PostSwap, errstr("cannot remove the rollback journal"));
    }
    crash_point(faults, 8);
    if (fsync_checked(lock.fd, faults, 7) != 0) {
        return err(InstallStatus::PostSwap, errstr("cannot flush the folder after removing the rollback journal"));
    }
    return err(InstallStatus::Ok, "");
}

InstallResult recover_install(const std::string &target, const InstallFaults &faults) {
    const std::string dir = dir_of(target);
    const uid_t euid = euid_of(faults);
    DirLock lock;
    std::string lock_err;
    const LockStatus ls = acquire_dir_lock(dir, false, &lock, &lock_err);
    if (ls == LockStatus::Busy) return err(InstallStatus::Busy, lock_err);
    if (ls != LockStatus::Ok) return err(InstallStatus::Io, lock_err);
    std::string why;
    if (!install_dir_is_safe(lock.fd, euid, &why)) return err(InstallStatus::UnsafeLocation, "the AppImage folder is not safe to update in: " + why);
    return recover_and_cleanup_locked(lock.fd, base_of(target), euid);
}

}  // namespace snap_update
