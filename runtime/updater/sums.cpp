// SPDX-License-Identifier: MIT
#include "sums.h"

#include "version.h"

namespace snap_update {

const SumsEntry *ReleaseSums::find(const std::string &name) const {
    for (const SumsEntry &e : entries) if (e.name == name) return &e;
    return nullptr;
}

bool valid_asset_name(const std::string &n) {
    if (n.empty() || n.size() > 128) return false;
    if (!((n[0] >= 'a' && n[0] <= 'z') || (n[0] >= 'A' && n[0] <= 'Z') || (n[0] >= '0' && n[0] <= '9'))) return false;
    for (char c : n) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '+' || c == '-';
        if (!ok) return false;
    }
    return n.find("..") == std::string::npos;
}

bool parse_sums(const std::string &text, ReleaseSums *out, std::string *err) {
    auto fail = [&](const std::string &m) { if (err) *err = m; return false; };
    if (text.size() > kMaxSumsBytes) return fail("the checksum file is too large");
    if (text.empty() || text.back() != '\n') return fail("the checksum file does not end with a newline");
    for (unsigned char c : text) {
        if (c == '\r') return fail("the checksum file has a carriage return");
        if (c == 0 || (c < 0x20 && c != '\n') || c >= 0x7f) return fail("the checksum file has a control or non-ASCII byte");
    }
    ReleaseSums r;
    size_t pos = 0, line_no = 0;
    while (pos < text.size()) {
        const size_t nl = text.find('\n', pos);
        const std::string line = text.substr(pos, nl - pos);
        pos = nl + 1;
        line_no++;
        const std::string where = "line " + std::to_string(line_no) + ": ";
        if (line_no == 1) {
            static const std::string pre = "# snap-linux-release 2 tag=";
            if (line.compare(0, pre.size(), pre) != 0) return fail(where + "missing or unsupported header");
            const size_t sp = line.find(" prerelease=", pre.size());
            if (sp == std::string::npos) return fail(where + "the header has no prerelease flag");
            r.tag = line.substr(pre.size(), sp - pre.size());
            const size_t sc = line.find(" source=", sp + 12);
            if (sc == std::string::npos) return fail(where + "the header has no source commit");
            const std::string pf = line.substr(sp + 12, sc - (sp + 12));
            r.source = line.substr(sc + 8);
            if (r.source.size() != 40) return fail(where + "the source commit must be 40 lowercase hex digits");
            for (char c : r.source) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return fail(where + "the source commit must be 40 lowercase hex digits");
            Version v;
            if (!parse_version(r.tag, &v) || r.tag[0] != 'v') return fail(where + "the header tag '" + r.tag + "' is not a release tag");
            if (pf != "0" && pf != "1") return fail(where + "the prerelease flag must be 0 or 1");
            r.prerelease = pf == "1";
            if (r.prerelease != v.rc) return fail(where + "the header's prerelease flag does not match its tag");
            continue;
        }
        if (line.size() < 64 + 2 + 1) return fail(where + "malformed entry");
        const std::string hash = line.substr(0, 64);
        for (char c : hash) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return fail(where + "the hash is not 64 lowercase hex digits");
        if (line[64] != ' ' || line[65] != ' ') return fail(where + "the hash and the name must be separated by exactly two spaces");
        const std::string name = line.substr(66);
        if (!valid_asset_name(name)) return fail(where + "unexpected asset name '" + name + "'");
        if (r.find(name)) return fail(where + "duplicate asset name '" + name + "'");
        if (r.entries.size() >= kMaxSumsEntries) return fail("too many entries");
        r.entries.push_back({name, hash});
    }
    if (line_no == 0) return fail("empty checksum file");
    if (r.entries.empty()) return fail("the checksum file lists no assets");
    if (out) *out = std::move(r);
    return true;
}

}  // namespace snap_update
