// SPDX-License-Identifier: MIT
#include "version_check_linux.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "nso2elf_linux.h"
#include "util/sha256.h"

namespace fs = std::filesystem;

namespace snap_linux {
namespace {

constexpr size_t kRomfsHashChunkBytes = 4u << 20; // 4 MiB streaming chunks for responsive cancellation

std::string to_lower_slashes(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c == '\\') out.push_back('/');
        else out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool is_valid_sha256_hex_lower(const std::string &s) {
    if (s.size() != 64) return false;
    for (unsigned char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

bool is_safe_manifest_rel_path(const std::string &rel) {
    if (rel.empty() || rel[0] == '/' || rel[0] == '\\') return false;
    size_t pos = 0;
    while (pos < rel.size()) {
        const size_t slash = rel.find('/', pos);
        const std::string seg = (slash == std::string::npos) ? rel.substr(pos) : rel.substr(pos, slash - pos);
        if (seg.empty() || seg == "." || seg == ".." || seg.size() > 255) return false;
        for (unsigned char c : seg) {
            if (c < 0x20 || c == 0x7F || c == '\\' || c == '\t' || c == '\r' || c == '\n') return false;
        }
        if (slash == std::string::npos) break;
        pos = slash + 1;
        if (pos == rel.size()) return false;
    }
    return true;
}

struct RomfsEntry {
    fs::path full_path;
    std::string rel;
    uint64_t size = 0;
};

bool collect_romfs_listing(const fs::path &root, std::vector<RomfsEntry> &out, uint64_t &total_bytes_out,
                           bool reject_symlinks, std::string &err,
                           const std::atomic<bool> *cancel_flag = nullptr, bool *cancelled_out = nullptr) {
    out.clear();
    total_bytes_out = 0;
    if (cancelled_out) *cancelled_out = false;
    std::error_code ec;
    struct DirWork {
        fs::path dir;
        std::string rel;
    };
    std::vector<DirWork> stack;
    stack.push_back({root, ""});
    while (!stack.empty()) {
        if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
            if (cancelled_out) *cancelled_out = true;
            err = "RomFS scan cancelled by user.";
            return false;
        }
        DirWork cur = std::move(stack.back());
        stack.pop_back();
        fs::directory_iterator it(cur.dir, ec);
        if (ec) {
            err = "cannot read RomFS directory \"" + cur.dir.string() + "\": " + ec.message();
            return false;
        }
        for (; it != fs::directory_iterator(); it.increment(ec)) {
            if (ec) {
                err = "error iterating RomFS directory \"" + cur.dir.string() + "\": " + ec.message();
                return false;
            }
            const auto &entry = *it;
            const std::string name_low = to_lower_slashes(entry.path().filename().string());
            const std::string r = cur.rel + name_low;
            const fs::file_status st = entry.symlink_status(ec);
            if (ec) {
                err = "cannot stat RomFS entry \"" + r + "\": " + ec.message();
                return false;
            }
            if (fs::is_symlink(st)) {
                if (reject_symlinks) {
                    err = "unexpected symlink inside RomFS at \"" + r + "\"";
                    return false;
                }
                continue;
            }
            if (fs::is_directory(st)) {
                stack.push_back({entry.path(), r + "/"});
            } else if (fs::is_regular_file(st)) {
                const uint64_t sz = entry.file_size(ec);
                if (ec) {
                    err = "cannot read size of RomFS file \"" + r + "\": " + ec.message();
                    return false;
                }
                if (sz > std::numeric_limits<uint64_t>::max() - total_bytes_out) {
                    err = "RomFS total size overflowed";
                    return false;
                }
                total_bytes_out += sz;
                out.push_back({entry.path(), r, sz});
            }
        }
    }
    std::sort(out.begin(), out.end(), [](const RomfsEntry &a, const RomfsEntry &b) {
        return a.rel < b.rel;
    });
    for (size_t i = 1; i < out.size(); ++i) {
        if (out[i].rel == out[i - 1].rel) {
            err = "RomFS contains case-colliding duplicate relative path \"" + out[i].rel + "\"";
            return false;
        }
    }
    return true;
}

std::string compute_listing_sha256(const std::vector<RomfsEntry> &listing) {
    snap_util::Sha256 h;
    for (const auto &e : listing) {
        std::string line = e.rel + "\t" + std::to_string(e.size) + "\n";
        h.update(line.data(), line.size());
    }
    return h.finish_hex();
}

bool hash_file_cancellable(const fs::path &p, uint64_t expected_size, std::vector<uint8_t> &buf,
                           std::string &sha256_out, uint64_t &bytes_hashed_accum, uint64_t total_bytes,
                           uint64_t done_files, uint64_t total_files,
                           const std::function<void(uint64_t, uint64_t, uint64_t, uint64_t)> &progress,
                           const std::atomic<bool> *cancel_flag, bool &cancelled_out, std::string &err) {
    cancelled_out = false;
    sha256_out.clear();
    FILE *f = std::fopen(p.c_str(), "rb");
    if (!f) {
        err = "cannot open RomFS file \"" + p.filename().string() + "\": " + std::strerror(errno);
        return false;
    }
    snap_util::Sha256 h;
    uint64_t read_total = 0;
    for (;;) {
        if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
            std::fclose(f);
            cancelled_out = true;
            err = "RomFS verification cancelled by user.";
            return false;
        }
        const size_t n = std::fread(buf.data(), 1, buf.size(), f);
        if (n > 0) {
            h.update(buf.data(), n);
            read_total += n;
            bytes_hashed_accum += n;
            if (progress) progress(bytes_hashed_accum, total_bytes, done_files, total_files);
        }
        if (n < buf.size()) {
            if (std::ferror(f)) {
                std::fclose(f);
                err = "I/O error reading RomFS file \"" + p.filename().string() + "\"";
                return false;
            }
            break;
        }
    }
    std::fclose(f);
    if (read_total != expected_size) {
        err = "RomFS file \"" + p.filename().string() + "\" changed size while hashing";
        return false;
    }
    sha256_out = h.finish_hex();
    return true;
}

} // namespace

const VersionTable &default_v201_version_table() {
    static const VersionTable kTable = []() {
        VersionTable t;
        t.game_version = "2.0.1 (v262144)";
        t.main_nso = {
            "DDB900FF04A912ED42430508389853CFAF1ACCCE",
            "98a8aec5b031b07211e06c675201021ba6019a87c2dab05505a586716e5c3be5",
        };
        t.sdk_nso = {
            "0617F669301F922A811886048DD7B41A249CC1B3",
            "5cb178e1c25699023db11f4a8e2ee3a63c86a7cfe9411b715d038f910f50e90c",
        };
        t.known_versions = {
            {"1.0.0 (v0)",      "7B30946B60D3C9BBA659466497377C5A7659A783", "0617F669301F922A811886048DD7B41A249CC1B3"},
            {"1.1.0 (v65536)",  "B8301424493B656B5CC76ADFACB0B68EA812C7AF", "0617F669301F922A811886048DD7B41A249CC1B3"},
            {"1.2.0 (v131072)", "3147ADD387266F362EA788979086AEECF2707F8E", "0617F669301F922A811886048DD7B41A249CC1B3"},
            {"2.0.0 (v196608)", "DDB900FF04A912ED42430508389853CFAF1ACCCE", "0617F669301F922A811886048DD7B41A249CC1B3"},
            {"2.0.1 (v262144)", "DDB900FF04A912ED42430508389853CFAF1ACCCE", "0617F669301F922A811886048DD7B41A249CC1B3"},
        };
        t.romfs_file_count = 3310;
        t.romfs_total_bytes = 7316024056ull;
        t.romfs_listing_sha256 = "e7b427e9a4c32a30c7fec676583fb29d12d632f53093ca1fab76c29e5d456e0f";
        t.romfs_sentinels = {
            {"b1b7d89861989ea656419a322bb14a286c6b7e34774af021656fb541b16299b5", 203932},
            {"df193a71046b9e20e7b89d013ad2e60493c19e0db7c4873e93113104b36c83ad", 124440},
            {"63f79d2500dff0d9244cf8c19e37e8883db9563181f6a55c467f21b9c45e2956", 54916},
            {"988f7d247ed4f00d9964d22dba6a7e0339bfa400b9017e408b7d9cdbf5bcd296", 2931116},
            {"5fe3b529f0f369d5287c3b8b3cd5ca867d4a58e102d3919929b21e336f58c925", 3512788},
            {"ae7ed5124170296755357ad634af038480259b40e640bacbdb31b8704ad551f6", 2695640},
            {"12f8da1a435fcc955f38fa37ca9d04af09d8fd0c69f43d814f9c9a9086ebacf6", 1620},
            {"1e0ff7d90d0f7c194a74a8bf1c39b212421a6f28833ef291f5bb9f0bd368c6c1", 1772},
            {"4b45c36ef5f08409c80e4e44bd910649ba0033a99532ddf520c806e379a39d78", 55216},
            {"6f97c3462f6a0f586d20d9403374176476958e3bfc83e8870b55a02e14726b83", 10324},
            {"4d58ca579fed551af2325a6ddaf54c114d51c4c0728c0862928cd6682ade8cb2", 32716},
            {"6bb89512618d55a4d5862cb564e27f2eac04ea0bb204e7d5673ad41b2cf8d4d8", 24580},
            {"84c4ddd9a8b5f2d7cc52c7b2d3cb768e8e9e3580a649108936b04ef8e90757f6", 36498},
            {"09c44e14b22358b681d997a74c447e8a25a4772e28120931b4826db9664dd2ef", 178960},
            {"c750fb94366f5c2b24336194bc85b5aeaff9220fe0157092b70a34feb42c5b3d", 304048},
            {"80aa228daeb8144af2b72de8756f83c3223760a801d70fcd9977b716546738e0", 16087828},
            {"c07a97303b1496d4ffe6a9e1baacf99c0f3bfa3debaa0bc26d7037e2bf2d0591", 22240},
            {"5c6b95ad5f4f6ff1d5ec32757249c3200806ddbade5fd4646a27ca54174f0001", 38764},
            {"69488526d2372253d9dcbfeae39dfaf15df5450d501f0c452b996ab3e34f8a53", 42400},
            {"9ec8217f169565b7b5a7084d2ff761422126904d53356e0543468de2d51a65cd", 22276},
            {"7bc5770afdd3eaa31e5e090be8a4570f723ec24edcb9be23cff63ead88b4251c", 24904},
            {"dd7c07214bf53296f22d2ec985448dc1601f413067395045c1a64673fb4349ce", 12340},
            {"606b8c5e1f6a95cdb494d5764c5c852e4d46cf835ed7d285d8fef5cf64e20ff9", 22708},
            {"3e4495075ecd18ae8523384fdb743ab6ad2a73492491df5b6763047d6a8d04e0", 19252},
            {"232d1c1c12b02e539968407e842236dc8e41266af43b3e560d056e46fc3f3708", 106876},
            {"f624375dbdf7609a6e2ea2e7e93dc60f2438bf80a9844659f3e0cc33c3910a21", 21628},
            {"9bfaa7194791509f3da89122fa74d466a6005233ede049cf3079fb7b17b9007c", 9784},
            {"fc42ee3ed30022cccc705e8e262c218bf3b6293206af6f83aed745122ff024fc", 127072},
            {"ba4fcfc1b3bc86ffdc524ad8e54f1bfb0e6fc22aef51394b935fe2109f3e27e0", 11044},
            {"7fef75e8b6110720a615c841751e7a6940a5167d90835924bbe8cf1651ac934d", 106480},
            {"2f036a87da3f2e800bc83571d25b9934b122d4f3c5a4faeb69e9f231ebde24f6", 102808},
            {"6940f299225b6d7f12b4fb7fc9f53af7a919a7d08bdf4dc56a80eb7468305999", 119908},
        };
        return t;
    }();
    return kTable;
}

std::string romfs_path_key(const std::string &rel_path) {
    const std::string norm = to_lower_slashes(rel_path);
    return snap_util::sha256_hex(norm.data(), norm.size());
}

std::string resolve_romfs_root(const std::string &path) {
    std::error_code ec;
    const fs::path p(path);
    if (!fs::is_directory(p, ec) || ec) return path;
    const fs::path nested = p / "romfs";
    if (!fs::is_directory(nested, ec) || ec) return path;
    bool has_top_file = false;
    for (const auto &entry : fs::directory_iterator(p, ec)) {
        if (!ec && entry.is_regular_file(ec)) {
            has_top_file = true;
            break;
        }
    }
    if (!has_top_file) {
        auto it = fs::directory_iterator(nested, ec);
        if (!ec && it != fs::directory_iterator()) {
            return nested.string();
        }
    }
    return path;
}

NsoCheckResult check_nso_version(const std::string &path, const std::string &role, const VersionTable &table) {
    NsoCheckResult r;
    const std::string label = role + " file";
    const NsoExpectation &exp = (role == "main") ? table.main_nso : table.sdk_nso;

    NsoHeader hdr;
    NsoErrorInfo nerr;
    if (!read_nso_header(path, hdr, nerr)) {
        if (nerr.code == "not_found") {
            r.problems.push_back(label + " not found at \"" + path + "\": check the path.");
        } else {
            r.problems.push_back(label + ": " + nerr.message + ".");
        }
        return r;
    }
    r.build_id = hdr.build_id_hex;

    std::vector<std::string> matched_old;
    for (const auto &kv : table.known_versions) {
        const std::string &want_id = (role == "main") ? kv.main_build_id : kv.sdk_build_id;
        if (want_id == hdr.build_id_hex) {
            if (kv.name.rfind("2.0.0", 0) == 0) r.matches_2_0_0 = true;
            if (kv.name != table.game_version) matched_old.push_back(kv.name);
            else r.matched_version = kv.name;
        }
    }

    if (hdr.build_id_hex != exp.build_id) {
        if (!matched_old.empty()) {
            std::string joined;
            for (size_t i = 0; i < matched_old.size(); ++i) {
                if (i > 0) joined += " or ";
                joined += matched_old[i];
            }
            r.problems.push_back(label + " is from game version " + joined + ". Expected " + table.game_version +
                                 ". Update the game to 2.0.1 and try again.");
        } else {
            r.problems.push_back(label + " is not from game version " + table.game_version +
                                 ": its build ID does not match a known New Pokemon Snap build.");
        }
        return r;
    }

    if (!compute_nso_image_digest(path, hdr, r.image_sha256, nerr)) {
        r.problems.push_back(label + ": " + nerr.message + ".");
        return r;
    }

    if (r.image_sha256 != exp.image_sha256) {
        r.problems.push_back(label + " has the 2.0.1 build ID, but its contents do not match the unmodified file (modified or damaged).");
        return r;
    }

    r.ok = true;
    r.matched_version = table.game_version;
    return r;
}

RomfsCheckResult check_romfs_version(const std::string &path, const VersionTable &table,
                                     bool main_is_2_0_x, bool verify_full_listing) {
    RomfsCheckResult r;
    std::error_code ec;
    const fs::path p(path);
    if (!fs::exists(p, ec) || ec) {
        r.problems.push_back("RomFS folder not found at \"" + path + "\".");
        return r;
    }
    if (!fs::is_directory(p, ec) || ec) {
        r.problems.push_back("RomFS path \"" + path + "\" is not a folder.");
        return r;
    }

    r.resolved_root = resolve_romfs_root(path);
    std::vector<RomfsEntry> listing;
    uint64_t total_bytes = 0;
    std::string list_err;
    if (!collect_romfs_listing(fs::path(r.resolved_root), listing, total_bytes, false, list_err)) {
        r.problems.push_back(list_err);
        return r;
    }
    r.file_count = listing.size();
    r.total_bytes = total_bytes;
    if (listing.empty()) {
        r.problems.push_back("RomFS folder \"" + r.resolved_root + "\" contains no files.");
        return r;
    }

    std::unordered_map<std::string, uint64_t> by_key;
    by_key.reserve(listing.size() * 2);
    for (const auto &e : listing) {
        by_key.emplace(romfs_path_key(e.rel), e.size);
    }

    size_t missing = 0;
    size_t wrong = 0;
    for (const auto &s : table.romfs_sentinels) {
        auto it = by_key.find(s.path_sha256);
        if (it == by_key.end()) ++missing;
        else if (it->second != s.size) ++wrong;
    }
    const size_t n = table.romfs_sentinels.size();
    const std::string hint = main_is_2_0_x
                                 ? " Note: main is identical between 2.0.0 and 2.0.1, so a 2.0.0 RomFS produces this error."
                                 : "";

    if (n > 0 && missing == n) {
        r.problems.push_back("This folder does not look like an extracted New Pokemon Snap RomFS (" +
                             std::to_string(listing.size()) + " files found, none of the " + std::to_string(n) +
                             " expected check files present).");
        return r;
    }
    if (missing > 0 || wrong > 0) {
        r.problems.push_back("RomFS is not version 2.0.1: " + std::to_string(missing) + " of " + std::to_string(n) +
                             " check files are missing and " + std::to_string(wrong) + " have the wrong size (" +
                             std::to_string(listing.size()) + " files found, " + std::to_string(table.romfs_file_count) +
                             " expected)." + hint);
        return r;
    }

    if (verify_full_listing) {
        if (table.romfs_file_count > 0 && listing.size() != table.romfs_file_count) {
            r.problems.push_back("RomFS file count mismatch (" + std::to_string(listing.size()) + " files found, " +
                                 std::to_string(table.romfs_file_count) + " expected): extra or missing files.");
            return r;
        }
        r.listing_sha256 = compute_listing_sha256(listing);
        if (!table.romfs_listing_sha256.empty() && r.listing_sha256 != table.romfs_listing_sha256) {
            r.problems.push_back("RomFS has the 2.0.1 check files, but its complete file listing differs from 2.0.1 (" +
                                 std::to_string(listing.size()) + " files found, " + std::to_string(table.romfs_file_count) +
                                 " expected): extra, missing, or resized files.");
            return r;
        }
    }

    r.ok = true;
    return r;
}

GameVersionCheckResult check_game_version_all(const std::string &main_nso_path,
                                              const std::string &sdk_nso_path,
                                              const std::string &romfs_path,
                                              const VersionTable &table) {
    GameVersionCheckResult res;
    res.game_version = table.game_version;
    const NsoCheckResult pm = check_nso_version(main_nso_path, "main", table);
    const NsoCheckResult ps = check_nso_version(sdk_nso_path, "sdk", table);
    for (const auto &p : pm.problems) res.problems.push_back(p);
    for (const auto &p : ps.problems) res.problems.push_back(p);
    res.main_image_sha256 = pm.image_sha256;
    res.sdk_image_sha256 = ps.image_sha256;

    const bool main_2_0 = pm.ok && pm.matches_2_0_0;
    const RomfsCheckResult pr = check_romfs_version(romfs_path, table, main_2_0, true);
    res.resolved_romfs = pr.resolved_root;
    res.romfs_file_count = pr.file_count;
    res.romfs_total_bytes = pr.total_bytes;
    res.romfs_listing_sha256 = pr.listing_sha256;
    for (const auto &p : pr.problems) res.problems.push_back(p);

    if (main_2_0) {
        res.notes.push_back("main matches both 2.0.0 and 2.0.1 (the binary is identical); RomFS verified as 2.0.1.");
    }
    res.ok = res.problems.empty();
    return res;
}

RomfsContentManifestResult compute_romfs_content_manifest(
    const std::string &path,
    const std::function<void(uint64_t done_bytes, uint64_t total_bytes, uint64_t done_files, uint64_t total_files)> &progress,
    const std::atomic<bool> *cancel_flag) {
    RomfsContentManifestResult r;
    std::error_code ec;
    const fs::path p(path);
    if (!fs::exists(p, ec) || ec || !fs::is_directory(p, ec) || ec) {
        r.problems.push_back("RomFS folder not found or not a directory at \"" + path + "\".");
        return r;
    }

    r.resolved_root = resolve_romfs_root(path);
    std::vector<RomfsEntry> listing;
    uint64_t total_bytes = 0;
    std::string list_err;
    bool cancelled = false;
    if (!collect_romfs_listing(fs::path(r.resolved_root), listing, total_bytes, true, list_err, cancel_flag, &cancelled)) {
        r.cancelled = cancelled;
        r.problems.push_back(list_err);
        return r;
    }
    if (listing.empty()) {
        r.problems.push_back("RomFS folder \"" + r.resolved_root + "\" contains no files.");
        return r;
    }

    r.file_count = listing.size();
    r.total_bytes = total_bytes;
    r.listing_sha256 = compute_listing_sha256(listing);
    r.entries.reserve(listing.size());

    std::vector<uint8_t> buf(kRomfsHashChunkBytes);
    snap_util::Sha256 manifest_hasher;
    uint64_t bytes_done = 0;
    const uint64_t total_files = listing.size();

    for (uint64_t i = 0; i < total_files; ++i) {
        const auto &e = listing[static_cast<size_t>(i)];
        std::string file_sha, herr;
        if (!hash_file_cancellable(e.full_path, e.size, buf, file_sha, bytes_done, total_bytes,
                                   i, total_files, progress, cancel_flag, cancelled, herr)) {
            r.cancelled = cancelled;
            r.problems.push_back(herr);
            return r;
        }
        std::string line = e.rel + "\t" + std::to_string(e.size) + "\t" + file_sha + "\n";
        manifest_hasher.update(line.data(), line.size());
        r.entries.push_back({e.rel, e.size, std::move(file_sha)});
        if (progress) progress(bytes_done, total_bytes, i + 1, total_files);
    }

    r.content_sha256 = manifest_hasher.finish_hex();
    r.ok = true;
    return r;
}

std::string serialize_romfs_content_manifest(const std::vector<RomfsContentEntry> &entries) {
    std::string out;
    out.reserve(entries.size() * 96);
    for (const auto &e : entries) {
        out += e.rel_path;
        out.push_back('\t');
        out += std::to_string(e.size);
        out.push_back('\t');
        out += e.sha256;
        out.push_back('\n');
    }
    return out;
}

bool parse_romfs_content_manifest(const std::string &text,
                                  std::vector<RomfsContentEntry> &entries_out,
                                  std::string &content_sha256_out,
                                  std::string &err) {
    entries_out.clear();
    content_sha256_out.clear();
    err.clear();

    if (text.empty()) {
        err = "RomFS content manifest is empty";
        return false;
    }

    size_t pos = 0;
    size_t line_no = 0;
    std::string prev_rel;
    while (pos < text.size()) {
        ++line_no;
        const size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) {
            err = "RomFS content manifest is truncated (missing trailing newline at line " + std::to_string(line_no) + ")";
            entries_out.clear();
            return false;
        }
        const std::string line = text.substr(pos, nl - pos);
        pos = nl + 1;

        const size_t t1 = line.find('\t');
        const size_t t2 = (t1 == std::string::npos) ? std::string::npos : line.find('\t', t1 + 1);
        if (t1 == std::string::npos || t2 == std::string::npos || line.find('\t', t2 + 1) != std::string::npos) {
            err = "RomFS content manifest has malformed record at line " + std::to_string(line_no);
            entries_out.clear();
            return false;
        }
        const std::string rel = line.substr(0, t1);
        const std::string sz_s = line.substr(t1 + 1, t2 - t1 - 1);
        const std::string sha = line.substr(t2 + 1);

        if (!is_safe_manifest_rel_path(rel)) {
            err = "RomFS content manifest contains unsafe path at line " + std::to_string(line_no);
            entries_out.clear();
            return false;
        }
        if (!prev_rel.empty() && rel <= prev_rel) {
            err = "RomFS content manifest is unsorted or contains duplicate paths at line " + std::to_string(line_no);
            entries_out.clear();
            return false;
        }
        prev_rel = rel;

        if (sz_s.empty()) {
            err = "RomFS content manifest has missing size at line " + std::to_string(line_no);
            entries_out.clear();
            return false;
        }
        for (unsigned char c : sz_s) {
            if (!std::isdigit(c)) {
                err = "RomFS content manifest has invalid size at line " + std::to_string(line_no);
                entries_out.clear();
                return false;
            }
        }
        errno = 0;
        char *endp = nullptr;
        const unsigned long long sz_val = std::strtoull(sz_s.c_str(), &endp, 10);
        if (errno != 0 || !endp || *endp != '\0') {
            err = "RomFS content manifest has out-of-range size at line " + std::to_string(line_no);
            entries_out.clear();
            return false;
        }
        if (!is_valid_sha256_hex_lower(sha)) {
            err = "RomFS content manifest has invalid SHA-256 at line " + std::to_string(line_no);
            entries_out.clear();
            return false;
        }
        entries_out.push_back({rel, static_cast<uint64_t>(sz_val), sha});
    }

    if (entries_out.empty()) {
        err = "RomFS content manifest contains no file records";
        return false;
    }
    content_sha256_out = snap_util::sha256_hex(text.data(), text.size());
    return true;
}

RomfsContentManifestResult verify_romfs_content_manifest(const std::string &path,
                                                         const std::vector<RomfsContentEntry> &expected_entries,
                                                         const std::string &expected_content_sha256,
                                                         const std::atomic<bool> *cancel_flag) {
    RomfsContentManifestResult r;
    if (expected_entries.empty() || !is_valid_sha256_hex_lower(expected_content_sha256)) {
        r.problems.push_back("Cached RomFS content manifest is missing or invalid.");
        return r;
    }

    r = compute_romfs_content_manifest(path, nullptr, cancel_flag);
    if (!r.ok) {
        return r;
    }
    r.ok = false;

    std::unordered_map<std::string, const RomfsContentEntry *> exp_map;
    exp_map.reserve(expected_entries.size() * 2);
    for (const auto &e : expected_entries) {
        exp_map.emplace(e.rel_path, &e);
    }

    size_t missing = 0;
    size_t extra = 0;
    size_t resized = 0;
    size_t content_mismatch = 0;

    std::unordered_map<std::string, bool> seen;
    seen.reserve(r.entries.size() * 2);
    for (const auto &cur : r.entries) {
        auto it = exp_map.find(cur.rel_path);
        if (it == exp_map.end()) {
            ++extra;
        } else {
            seen[cur.rel_path] = true;
            if (cur.size != it->second->size) {
                ++resized;
            } else if (cur.sha256 != it->second->sha256) {
                ++content_mismatch;
            }
        }
    }
    for (const auto &e : expected_entries) {
        if (seen.find(e.rel_path) == seen.end()) ++missing;
    }

    if (missing > 0) {
        r.problems.push_back("RomFS content verification failed: " + std::to_string(missing) + " expected file(s) are missing.");
    }
    if (extra > 0) {
        r.problems.push_back("RomFS content verification failed: " + std::to_string(extra) + " unexpected extra file(s) were found.");
    }
    if (resized > 0) {
        r.problems.push_back("RomFS content verification failed: " + std::to_string(resized) + " file(s) have a different size.");
    }
    if (content_mismatch > 0) {
        r.problems.push_back("RomFS content verification failed: " + std::to_string(content_mismatch) +
                             " file(s) failed SHA-256 content verification (same-size modification or corruption detected).");
    }
    if (r.problems.empty() && r.content_sha256 != expected_content_sha256) {
        r.problems.push_back("RomFS content manifest digest mismatch.");
    }
    r.ok = r.problems.empty();
    return r;
}

} // namespace snap_linux
