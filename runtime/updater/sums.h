// SPDX-License-Identifier: MIT
// The signed checksum file of a release (`SHA256SUMS`) and its strict parser.
//
// Format, byte for byte (the release workflow writes exactly this, scripts/release_sign.py sums):
//   # snap-linux-release 2 tag=<tag> prerelease=<0|1> source=<40 lowercase hex>\n
//   <64 lowercase hex>  <asset name>\n          (two spaces, one line per asset, LF only, the file ends with LF)
// The header line is part of what is signed, so a signed file cannot be replayed under another tag or prerelease flag, and it names the full commit the
// maintainer declares the AppImage was built from (a declaration the signature authenticates; it does not prove a reproducible build).
// The parser rejects anything ambiguous instead of guessing: a missing or second header, a different format number, a bad tag, uppercase or short hashes,
// `*name` binary markers, paths or directory parts in names, duplicate names, blank or comment lines, CR, NUL or non-ASCII bytes, no entries, too many entries.
#pragma once

#include <string>
#include <vector>

namespace snap_update {

struct SumsEntry {
    std::string name;
    std::string sha256;   // 64 lowercase hex
};

struct ReleaseSums {
    std::string tag;
    bool prerelease = false;
    std::string source;   // 40 lowercase hex: the declared source commit
    std::vector<SumsEntry> entries;
    const SumsEntry *find(const std::string &name) const;
};

constexpr size_t kMaxSumsBytes = 64 * 1024;
constexpr size_t kMaxSumsEntries = 64;

// An asset name the release may contain: starts with a letter or digit, then letters, digits and . _ + - (at most 128), no "..".
bool valid_asset_name(const std::string &n);

bool parse_sums(const std::string &text, ReleaseSums *out, std::string *err);

}  // namespace snap_update
