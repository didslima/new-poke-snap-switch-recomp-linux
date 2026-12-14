// SPDX-License-Identifier: MIT
#include "version_check_linux.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "nso2elf_linux.h"
#include "util/sha256.h"

namespace fs = std::filesystem;

namespace snap_linux {
namespace {

std::string to_lower_slashes(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c == '\\') out.push_back('/');
        else out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

struct RomfsEntry {
    std::string rel;
    uint64_t size = 0;
};

bool collect_romfs_listing(const fs::path &root, std::vector<RomfsEntry> &out, std::string &err) {
    out.clear();
    std::error_code ec;
    struct DirWork {
        fs::path dir;
        std::string rel;
    };
    std::vector<DirWork> stack;
    stack.push_back({root, ""});
    while (!stack.empty()) {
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
            if (ec) continue;
            if (fs::is_directory(st)) {
                stack.push_back({entry.path(), r + "/"});
            } else if (fs::is_regular_file(st)) {
                const uint64_t sz = entry.file_size(ec);
                if (!ec) {
                    out.push_back({r, sz});
                }
            }
        }
    }
    std::sort(out.begin(), out.end(), [](const RomfsEntry &a, const RomfsEntry &b) {
        return a.rel < b.rel;
    });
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
    std::string list_err;
    if (!collect_romfs_listing(fs::path(r.resolved_root), listing, list_err)) {
        r.problems.push_back(list_err);
        return r;
    }
    r.file_count = listing.size();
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
    res.romfs_listing_sha256 = pr.listing_sha256;
    for (const auto &p : pr.problems) res.problems.push_back(p);

    if (main_2_0) {
        res.notes.push_back("main matches both 2.0.0 and 2.0.1 (the binary is identical); RomFS verified as 2.0.1.");
    }
    res.ok = res.problems.empty();
    return res;
}

} // namespace snap_linux
