// SPDX-License-Identifier: MIT
#include "version.h"

#include <cstring>

namespace snap_update {
namespace {

// Reads a decimal number (1..6 digits, no leading zero unless it is exactly "0") at s[pos]; advances pos.
bool number(const std::string &s, size_t &pos, int *out, bool allow_zero) {
    size_t start = pos;
    long v = 0;
    while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') { v = v * 10 + (s[pos] - '0'); pos++; if (pos - start > 6) return false; }
    const size_t len = pos - start;
    if (len == 0) return false;
    if (len > 1 && s[start] == '0') return false;
    if (!allow_zero && v == 0) return false;
    *out = (int)v;
    return true;
}
bool lit(const std::string &s, size_t &pos, const char *t) {
    const size_t n = std::strlen(t);
    if (s.compare(pos, n, t) != 0) return false;
    pos += n;
    return true;
}

}  // namespace

bool parse_version(const std::string &s, Version *out) {
    Version v;
    size_t p = 0;
    if (p < s.size() && s[p] == 'v') p++;
    if (!number(s, p, &v.major, true) || !lit(s, p, ".")) return false;
    if (!number(s, p, &v.minor, true) || !lit(s, p, ".")) return false;
    if (!number(s, p, &v.patch, true) || !lit(s, p, "-linux.")) return false;
    if (!number(s, p, &v.linux_rev, false)) return false;
    if (p < s.size()) {
        if (!lit(s, p, "-rc.") || !number(s, p, &v.rc_num, false)) return false;
        v.rc = true;
    }
    if (p != s.size()) return false;
    if (out) *out = v;
    return true;
}

int compare_versions(const Version &a, const Version &b) {
    const int x[4] = {a.major, a.minor, a.patch, a.linux_rev};
    const int y[4] = {b.major, b.minor, b.patch, b.linux_rev};
    for (int i = 0; i < 4; i++) if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    if (a.rc != b.rc) return a.rc ? -1 : 1;   // the RC precedes its stable release
    if (a.rc_num != b.rc_num) return a.rc_num < b.rc_num ? -1 : 1;
    return 0;
}

std::string version_tag(const Version &v) {
    std::string t = "v" + std::to_string(v.major) + "." + std::to_string(v.minor) + "." + std::to_string(v.patch) + "-linux." + std::to_string(v.linux_rev);
    if (v.rc) t += "-rc." + std::to_string(v.rc_num);
    return t;
}

}  // namespace snap_update
