// SPDX-License-Identifier: MIT
#include "dump_extract_linux.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>

namespace fs = std::filesystem;

namespace snap_linux {
namespace {

constexpr int kScanMaxDepth = 3;
constexpr uint64_t kKeysMaxBytes = 4ull << 20;
constexpr uint64_t kMaxCnmtNcaBytes = 64ull << 20;

std::string to_lower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool is_safe_flat_filename(const std::string &name) {
    if (name.empty() || name == "." || name == ".." || name.size() > 255) return false;
    for (unsigned char c : name) {
        if (c < 0x20 || c == 0x7F || c == '/' || c == '\\') return false;
    }
    return true;
}

const ContainerMember *find_member_ci(const ContainerMemberMap &members, const std::string &want_name,
                                      std::string *matched_key_out = nullptr) {
    auto exact = members.find(want_name);
    if (exact != members.end()) {
        if (matched_key_out) *matched_key_out = exact->first;
        return &exact->second;
    }
    const std::string want_low = to_lower(want_name);
    for (const auto &kv : members) {
        if (to_lower(kv.first) == want_low) {
            if (matched_key_out) *matched_key_out = kv.first;
            return &kv.second;
        }
    }
    return nullptr;
}

void secure_zero_string(std::string &s) {
    if (!s.empty()) {
        ::explicit_bzero(s.data(), s.size());
        s.clear();
    }
}

std::string env_str(const char *k) {
    const char *v = std::getenv(k);
    return (v && *v) ? std::string(v) : std::string();
}

bool is_nso_magic(const fs::path &p) {
    FILE *f = std::fopen(p.c_str(), "rb");
    if (!f) return false;
    char magic[4]{};
    const size_t rd = std::fread(magic, 1, 4, f);
    std::fclose(f);
    return rd == 4 && std::memcmp(magic, "NSO0", 4) == 0;
}

std::vector<fs::path> collect_dirs_bfs(const fs::path &root, int max_depth) {
    std::vector<fs::path> out;
    struct Item { fs::path p; int depth; };
    std::vector<Item> stack;
    stack.push_back({root, 0});
    while (!stack.empty()) {
        Item cur = std::move(stack.back());
        stack.pop_back();
        out.push_back(cur.p);
        if (cur.depth >= max_depth) continue;
        std::error_code ec;
        for (const auto &entry : fs::directory_iterator(cur.p, ec)) {
            if (ec) break;
            if (!entry.is_symlink(ec) && entry.is_directory(ec)) {
                stack.push_back({entry.path(), cur.depth + 1});
            }
        }
    }
    std::sort(out.begin(), out.end(), [](const fs::path &a, const fs::path &b) {
        const auto ca = std::distance(a.begin(), a.end());
        const auto cb = std::distance(b.begin(), b.end());
        if (ca != cb) return ca < cb;
        return to_lower(a.string()) < to_lower(b.string());
    });
    return out;
}

int keys_filename_rank(const std::string &name) {
    const std::string low = to_lower(name);
    if (low == "prod.keys") return 0;
    static const char *kOthers[] = {"prod.keys.txt", "keys.txt", "prod.txt", "prod.keys.keys", "keys.keys"};
    for (int i = 0; i < 5; ++i) {
        if (low == kOthers[i]) return 1 + i;
    }
    if (low.rfind("prod", 0) == 0 && (low.size() >= 5 && (low.ends_with(".keys") || low.ends_with(".keys.txt")))) {
        return 6;
    }
    return -1;
}

std::string find_keys_in_folder(const fs::path &folder, int max_depth = 2) {
    int best_rank = 999;
    int best_depth = 999;
    std::string best_path;
    struct Item { fs::path p; int depth; };
    std::vector<Item> stack;
    stack.push_back({folder, 0});
    while (!stack.empty()) {
        Item cur = std::move(stack.back());
        stack.pop_back();
        std::error_code ec;
        std::vector<fs::directory_entry> entries;
        for (const auto &e : fs::directory_iterator(cur.p, ec)) {
            if (!ec) entries.push_back(e);
        }
        std::sort(entries.begin(), entries.end(), [](const fs::directory_entry &a, const fs::directory_entry &b) {
            return to_lower(a.path().filename().string()) < to_lower(b.path().filename().string());
        });
        for (const auto &e : entries) {
            if (e.is_regular_file(ec) && !ec) {
                const int r = keys_filename_rank(e.path().filename().string());
                if (r >= 0 && (r < best_rank || (r == best_rank && cur.depth < best_depth))) {
                    best_rank = r;
                    best_depth = cur.depth;
                    best_path = e.path().string();
                }
            } else if (!e.is_symlink(ec) && e.is_directory(ec) && cur.depth < max_depth) {
                stack.push_back({e.path(), cur.depth + 1});
            }
        }
    }
    return best_path;
}

std::string collapse_spaces(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    bool prev_ws = true;
    for (unsigned char c : s) {
        if (std::isspace(c)) {
            if (!prev_ws) {
                out.push_back(' ');
                prev_ws = true;
            }
        } else {
            out.push_back(static_cast<char>(c));
            prev_ws = false;
        }
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string replace_hex_runs(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        if (std::isxdigit(static_cast<unsigned char>(s[i]))) {
            size_t j = i;
            while (j < s.size() && std::isxdigit(static_cast<unsigned char>(s[j]))) ++j;
            if (j - i >= 24) {
                out += "<hex>";
            } else {
                out.append(s, i, j - i);
            }
            i = j;
        } else {
            out.push_back(s[i++]);
        }
    }
    return out;
}

std::string scrub_home_paths(std::string s) {
    const std::string home = env_str("HOME");
    if (!home.empty()) {
        size_t pos = 0;
        while ((pos = s.find(home, pos)) != std::string::npos) {
            s.replace(pos, home.size(), "~");
            pos += 1;
        }
    }
    return s;
}

bool dir_has_any_entry(const fs::path &p) {
    std::error_code ec;
    if (!fs::is_directory(p, ec) || ec) return false;
    auto it = fs::directory_iterator(p, ec);
    return !ec && it != fs::directory_iterator();
}

const CnmtContentEntry *find_program_nca(const CnmtTitleInfo &t) {
    for (const auto &c : t.contents) {
        if (c.type == "Program") return &c;
    }
    return nullptr;
}

} // namespace

bool KeysInspection::has(const std::string &name) const {
    auto it = key_hex_lengths.find(name);
    return it != key_hex_lengths.end() && it->second > 0;
}

bool KeysInspection::has_header_key() const {
    return has("header_key") || (has("header_kek_source") && has("header_key_source") && has("master_key_00"));
}

bool KeysInspection::has_generation(int index, bool titlekey) const {
    char hex[8];
    std::snprintf(hex, sizeof(hex), "%02x", index);
    return has(std::string("master_key_") + hex) ||
           has(std::string(titlekey ? "titlekek_" : "key_area_key_application_") + hex);
}

std::string KeysInspection::summary() const {
    int lo = -1, hi = -1;
    for (const auto &kv : key_hex_lengths) {
        if (kv.second == 0) continue;
        if (kv.first.size() == 13 && kv.first.rfind("master_key_", 0) == 0 &&
            std::isxdigit(static_cast<unsigned char>(kv.first[11])) &&
            std::isxdigit(static_cast<unsigned char>(kv.first[12]))) {
            const int g = static_cast<int>(std::strtol(kv.first.c_str() + 11, nullptr, 16));
            if (lo < 0 || g < lo) lo = g;
            if (hi < 0 || g > hi) hi = g;
        }
    }
    char span[64];
    if (lo >= 0) std::snprintf(span, sizeof(span), "master keys %02x to %02x", lo, hi);
    else std::snprintf(span, sizeof(span), "no master keys");
    std::string s = "Keys file \"" + fs::path(path).filename().string() + "\": " +
                    std::to_string(key_hex_lengths.size()) + " keys, " + span + ", header key " +
                    (has_header_key() ? "present" : "MISSING");
    if (!problem.empty()) s += ". " + problem;
    return s;
}

bool NstoolDiagnosis::about_keys() const {
    return code == "keys_unreadable" || code == "keys_not_keys" || code == "keys_bad_line" || code == "keys_generation";
}

std::string snap_version_display_name(uint32_t version) {
    switch (version) {
        case 0: return "1.0.0";
        case 65536: return "1.1.0";
        case 131072: return "1.2.0";
        case 196608: return "2.0.0";
        case 262144: return "2.0.1";
        default: return "v" + std::to_string(version);
    }
}

std::vector<std::string> discover_linux_emulator_keys() {
    std::vector<fs::path> cands;
    const std::string home = env_str("HOME");
    const std::string xdg_cfg = env_str("XDG_CONFIG_HOME");
    const std::string xdg_data = env_str("XDG_DATA_HOME");

    if (!xdg_cfg.empty()) {
        cands.push_back(fs::path(xdg_cfg) / "Ryujinx" / "system" / "prod.keys");
    }
    if (!xdg_data.empty()) {
        for (const char *emu : {"yuzu", "eden", "suyu", "sudachi", "citron"}) {
            cands.push_back(fs::path(xdg_data) / emu / "keys" / "prod.keys");
        }
    }
    if (!home.empty()) {
        const fs::path hp(home);
        cands.push_back(hp / ".config" / "Ryujinx" / "system" / "prod.keys");
        for (const char *emu : {"yuzu", "eden", "suyu", "sudachi", "citron"}) {
            cands.push_back(hp / ".local" / "share" / emu / "keys" / "prod.keys");
        }
        // Common Flatpak emulator locations (Bazzite / SteamOS / Fedora Silverblue)
        const fs::path flatpak_apps = hp / ".var" / "app";
        std::error_code ec;
        if (fs::is_directory(flatpak_apps, ec) && !ec) {
            for (const auto &app : fs::directory_iterator(flatpak_apps, ec)) {
                if (ec || !app.is_directory(ec)) continue;
                cands.push_back(app.path() / "config" / "Ryujinx" / "system" / "prod.keys");
                for (const char *emu : {"yuzu", "eden", "suyu", "sudachi", "citron"}) {
                    cands.push_back(app.path() / "data" / emu / "keys" / "prod.keys");
                }
            }
        }
        cands.push_back(hp / ".switch" / "prod.keys");
    }

    std::vector<std::string> res;
    std::set<std::string> seen;
    std::error_code ec;
    for (const auto &c : cands) {
        if (fs::is_regular_file(c, ec) && !ec && ::access(c.c_str(), R_OK) == 0) {
            const fs::path canon = fs::weakly_canonical(c, ec);
            const std::string s = (!ec && !canon.empty()) ? canon.string() : c.string();
            if (seen.insert(s).second) res.push_back(s);
        }
    }
    return res;
}

bool scan_game_source_folder(const std::string &folder, GameSourceScan &out, std::string &err) {
    out = GameSourceScan{};
    out.folder = folder;
    std::error_code ec;
    const fs::path root(folder);
    if (folder.empty() || !fs::exists(root, ec) || ec || !fs::is_directory(root, ec) || ec) {
        err = "the folder \"" + folder + "\" does not exist or is not accessible.";
        return false;
    }

    const auto dirs = collect_dirs_bfs(root, kScanMaxDepth);

    // 1. Check for extracted game files (NSO0 main + sdk, plus RomFS folder).
    std::vector<std::pair<fs::path, fs::path>> found_nsos;
    std::vector<fs::path> found_romfs;
    for (const auto &d : dirs) {
        for (const char *mn : {"main", "main.nso", "main.uncompressed.nso"}) {
            const fs::path mp = d / mn;
            if (fs::is_regular_file(mp, ec) && !ec && is_nso_magic(mp)) {
                for (const char *sn : {"sdk", "sdk.nso", "sdk.uncompressed.nso"}) {
                    const fs::path sp = d / sn;
                    if (fs::is_regular_file(sp, ec) && !ec && is_nso_magic(sp)) {
                        found_nsos.emplace_back(mp, sp);
                        break;
                    }
                }
                if (!found_nsos.empty()) break;
            }
        }
        std::set<std::string> subdirs;
        for (const auto &e : fs::directory_iterator(d, ec)) {
            if (!ec && !e.is_symlink(ec) && e.is_directory(ec)) {
                subdirs.insert(to_lower(e.path().filename().string()));
            }
        }
        if ((subdirs.count("nx") && subdirs.count("common")) ||
            (to_lower(d.filename().string()) == "romfs" && !subdirs.empty())) {
            found_romfs.push_back(d);
        }
    }

    if (!found_nsos.empty() && !found_romfs.empty()) {
        out.kind = "extracted";
        out.extracted_main_nso = found_nsos.front().first.string();
        out.extracted_sdk_nso = found_nsos.front().second.string();
        out.extracted_romfs = found_romfs.front().string();
    } else {
        if (found_nsos.empty()) out.partial_extracted_missing.push_back("the \"main\" and \"sdk\" NSO files");
        if (found_romfs.empty()) out.partial_extracted_missing.push_back("the extracted romfs folder");
    }

    // 2. Scan for raw .nsp / .xci dumps (and detect unsupported .nsz / .xcz).
    const auto dump_dirs = collect_dirs_bfs(root, kScanMaxDepth - 1);
    for (const auto &d : dump_dirs) {
        for (const auto &e : fs::directory_iterator(d, ec)) {
            if (ec || !e.is_regular_file(ec)) continue;
            const std::string ext = to_lower(e.path().extension().string());
            if (ext == ".nsp" || ext == ".xci") {
                DumpFileInfo di;
                di.path = e.path().string();
                di.name = e.path().filename().string();
                di.kind = ext.substr(1);
                di.size = e.file_size(ec);
                out.dumps.push_back(std::move(di));
            } else if (ext == ".nsz" || ext == ".xcz") {
                out.unsupported_compressed.push_back(e.path().string());
            }
        }
    }
    std::sort(out.dumps.begin(), out.dumps.end(), [](const DumpFileInfo &a, const DumpFileInfo &b) {
        return to_lower(a.name) < to_lower(b.name);
    });

    if (out.kind.empty() && !out.dumps.empty()) {
        out.kind = "dump";
    }

    out.keys_path = find_keys_in_folder(root);
    out.emulator_keys = discover_linux_emulator_keys();

    if (out.kind.empty()) {
        if (!out.unsupported_compressed.empty()) {
            out.notes.push_back("This folder contains compressed dumps (.nsz or .xcz). Decompress them to .nsp or .xci first.");
        } else {
            out.notes.push_back("No usable game files found here. Choose either an extracted folder (main, sdk, and romfs) or a folder containing .nsp/.xci files and prod.keys.");
        }
    }
    return true;
}

KeysInspection inspect_prod_keys(const std::string &keys_path) {
    KeysInspection info;
    info.path = keys_path;
    const std::string nm = fs::path(keys_path).filename().string();
    std::error_code ec;
    if (keys_path.empty() || !fs::exists(keys_path, ec) || ec) {
        info.code = "keys_unreadable";
        info.problem = "the keys file \"" + nm + "\" cannot be found.";
        return info;
    }
    if (fs::is_directory(keys_path, ec)) {
        info.code = "keys_unreadable";
        info.problem = "\"" + nm + "\" is a folder, not a keys file. Choose your prod.keys file.";
        return info;
    }
    const uint64_t sz = fs::file_size(keys_path, ec);
    if (ec || sz > kKeysMaxBytes) {
        info.code = "keys_not_keys";
        info.problem = "\"" + nm + "\" is too large to be a prod.keys file (expected a few KiB of text).";
        return info;
    }
    std::ifstream in(keys_path, std::ios::binary);
    if (!in.is_open()) {
        info.code = "keys_unreadable";
        info.problem = "the keys file \"" + nm + "\" cannot be opened.";
        return info;
    }
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();

    // Strip UTF-8 BOM if present; handle simple UTF-16LE/BE ASCII text cleanly too.
    std::string text;
    if (raw.size() >= 2 && static_cast<unsigned char>(raw[0]) == 0xFF && static_cast<unsigned char>(raw[1]) == 0xFE) {
        text.reserve(raw.size() / 2);
        for (size_t i = 2; i + 1 < raw.size(); i += 2) {
            if (raw[i + 1] == 0) text.push_back(raw[i]);
        }
    } else if (raw.size() >= 2 && static_cast<unsigned char>(raw[0]) == 0xFE && static_cast<unsigned char>(raw[1]) == 0xFF) {
        text.reserve(raw.size() / 2);
        for (size_t i = 2; i + 1 < raw.size(); i += 2) {
            if (raw[i] == 0) text.push_back(raw[i + 1]);
        }
    } else {
        size_t start = 0;
        if (raw.size() >= 3 &&
            static_cast<unsigned char>(raw[0]) == 0xEF &&
            static_cast<unsigned char>(raw[1]) == 0xBB &&
            static_cast<unsigned char>(raw[2]) == 0xBF) {
            start = 3;
        }
        text.assign(raw, start, std::string::npos);
    }
    // Zero out raw key buffer immediately without dead-store elimination.
    secure_zero_string(raw);

    static const std::regex kKeyLine(R"(^\s*([A-Za-z0-9_]+)\s*[=,]\s*([0-9A-Fa-f]*)\s*$)");
    static const std::regex kTitleLine(R"(^\s*[0-9A-Fa-f]{32}\s*[=,|])");

    int title_lines = 0;
    size_t pos = 0;
    while (pos <= text.size()) {
        const size_t nl = text.find('\n', pos);
        const size_t end = (nl == std::string::npos) ? text.size() : nl;
        std::string line(text, pos, end - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (std::regex_search(line, kTitleLine)) {
            ++title_lines;
        } else {
            std::smatch m;
            if (std::regex_match(line, m, kKeyLine)) {
                info.key_hex_lengths[to_lower(m[1].str())] = m[2].str().size();
            }
        }
        secure_zero_string(line);
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    secure_zero_string(text);

    if (info.key_hex_lengths.empty()) {
        info.code = "keys_not_keys";
        if (title_lines > 0) {
            info.problem = "\"" + nm + "\" holds title keys (looks like title.keys), not console keys. Choose your prod.keys file.";
        } else {
            info.problem = "\"" + nm + "\" contains no valid keys. Choose a complete prod.keys file.";
        }
        return info;
    }
    if (!info.has_header_key()) {
        info.code = "keys_not_keys";
        info.problem = "the keys file \"" + nm + "\" is missing \"header_key\". Use a complete prod.keys of your own.";
        return info;
    }
    return info;
}

std::string scrub_tool_output(const std::string &raw, size_t max_len) {
    std::string s = scrub_home_paths(raw);
    s = replace_hex_runs(s);
    s = collapse_spaces(s);
    if (s.size() > max_len) s.resize(max_len);
    return s;
}

NstoolDiagnosis diagnose_nstool_error(const std::string &output, const std::string &dump_name,
                                      const KeysInspection *keys, bool had_ticket) {
    NstoolDiagnosis d;
    d.scrubbed_reason = scrub_tool_output(output, 360);
    const std::string kn = keys ? ("\"" + fs::path(keys->path).filename().string() + "\"") : "you chose";

    std::smatch m;
    if (std::regex_search(output, m, std::regex(R"re(Key:\s*"([A-Za-z0-9_]+)"\s*has incorrect length)re"))) {
        d.code = "keys_bad_line";
        d.user_message = "One line of " + kn + " has an invalid key length (\"" + m[1].str() +
                         "\"). Fix that entry or use a clean copy of your own prod.keys.";
        return d;
    }
    if (output.find("Failed to load NCA Header Key") != std::string::npos) {
        if (keys && !keys->ok()) {
            d.code = keys->code;
            d.user_message = keys->problem;
            return d;
        }
        d.code = "keys_not_keys";
        d.user_message = "The keys file " + kn + " has no usable header_key. Choose a complete prod.keys.";
        return d;
    }
    if (output.find("No space left") != std::string::npos || output.find("Permission denied") != std::string::npos) {
        d.code = "work_folder";
        d.user_message = "Extraction failed while writing temporary files (disk full or permissions). This is not a keys problem.";
        return d;
    }
    int key_idx = -1;
    if (std::regex_search(output, m, std::regex(R"(Key Generation:\s*(\d+))"))) {
        const int gen = std::atoi(m[1].str().c_str());
        key_idx = std::max(0, gen - 1);
    }
    const bool rights = output.find("RightsId:") != std::string::npos;
    if (output.find("Key was not determined") != std::string::npos) {
        if (output.find("Personalised tickets are not supported") != std::string::npos) {
            d.code = "ticket_personalized";
            d.user_message = dump_name + " uses a personalized console ticket, which cannot be decrypted here. Re-dump with a common ticket.";
            return d;
        }
        const bool gen_missing = (key_idx >= 0 && keys && !keys->has_generation(key_idx, rights));
        if (gen_missing || output.find("Could not decrypt title key") != std::string::npos || !rights) {
            d.code = "keys_generation";
            if (key_idx >= 0) {
                char hex[8];
                std::snprintf(hex, sizeof(hex), "%02x", key_idx);
                d.user_message = "The keys file " + kn + " is missing master_key_" + hex + " (key generation " +
                                 std::to_string(key_idx + 1) + ") required by " + dump_name +
                                 ". Use a newer, complete prod.keys of your own.";
            } else {
                d.user_message = "The keys file does not have the key needed for " + dump_name +
                                 ". Use a complete, recent prod.keys of your own.";
            }
            return d;
        }
        if (had_ticket) {
            d.code = "ticket_mismatch";
            d.user_message = "The ticket inside " + dump_name + " does not match its content. Dump the game again.";
            return d;
        }
        d.code = "ticket_missing";
        d.user_message = dump_name + " requires a ticket (.tik), and none was found inside it. Re-dump with the ticket included.";
        return d;
    }
    if (output.find("failed hash verification") != std::string::npos) {
        d.code = "damaged";
        d.user_message = dump_name + " failed integrity verification (damaged dump). Re-copy or re-dump the file.";
        return d;
    }
    if (output.find("SubStream length is greater") != std::string::npos || output.find("is corrupted") != std::string::npos) {
        d.code = "cut_short";
        d.user_message = dump_name + " is incomplete or truncated. Re-copy or re-dump the file.";
        return d;
    }
    d.code = "unreadable";
    d.user_message = dump_name + " could not be read (" + (d.scrubbed_reason.empty() ? "unknown error" : d.scrubbed_reason) + ").";
    return d;
}

CnmtTitleInfo parse_cnmt_text(const std::string &text) {
    CnmtTitleInfo info;
    std::smatch m;
    if (std::regex_search(text, m, std::regex(R"(Version:\s+\S+\s+\(v(\d+)\))"))) {
        info.version = static_cast<uint32_t>(std::strtoul(m[1].str().c_str(), nullptr, 10));
        info.has_version = true;
    }
    if (std::regex_search(text, m, std::regex(R"(TitleId:\s+0x([0-9a-fA-F]+))"))) {
        info.title_id = to_lower(m[1].str());
    }
    if (std::regex_search(text, m, std::regex(R"(Type:\s+(\w+)\s*\(\d+\)\s*\n\s*Attributes)"))) {
        info.meta_type = m[1].str();
    }
    const std::regex content_re(
        R"(Type:\s+(\w+)\s*\(\d+\)\s+Id:\s+([0-9a-fA-F]{32})\s+Size:\s+0x([0-9a-fA-F]+)\s+Hash:\s+([0-9a-fA-F]{64}))");
    auto it = std::sregex_iterator(text.begin(), text.end(), content_re);
    auto end = std::sregex_iterator();
    for (; it != end; ++it) {
        CnmtContentEntry ce;
        ce.type = (*it)[1].str();
        ce.id = to_lower((*it)[2].str());
        ce.size = std::strtoull((*it)[3].str().c_str(), nullptr, 16);
        ce.sha256 = to_lower((*it)[4].str());
        info.contents.push_back(std::move(ce));
    }
    return info;
}

std::string find_nstool_binary(const std::string &exe_dir) {
    auto usable = [](const fs::path &p) {
        std::error_code ec;
        return !p.empty() && fs::is_regular_file(p, ec) && !ec && ::access(p.c_str(), X_OK) == 0;
    };
    const std::string env_p = env_str("SNAP_NSTOOL");
    if (!env_p.empty() && usable(env_p)) return env_p;

    if (!exe_dir.empty()) {
        const fs::path beside = fs::path(exe_dir) / "nstool";
        if (usable(beside)) return beside.string();
    }
    char self_buf[4096]{};
    const ssize_t n = ::readlink("/proc/self/exe", self_buf, sizeof(self_buf) - 1);
    if (n > 0) {
        self_buf[n] = '\0';
        const fs::path beside = fs::path(self_buf).parent_path() / "nstool";
        if (usable(beside)) return beside.string();
    }
    const std::string path_env = env_str("PATH");
    std::istringstream iss(path_env);
    std::string dir;
    while (std::getline(iss, dir, ':')) {
        if (dir.empty()) continue;
        const fs::path cand = fs::path(dir) / "nstool";
        if (usable(cand)) return cand.string();
    }
    return {};
}

bool run_nstool_cancellable(const std::string &nstool_bin,
                            const std::string &keys_path,
                            const std::vector<std::string> &args,
                            int &exit_code_out,
                            std::string &combined_output_out,
                            std::string &err,
                            const std::atomic<bool> *cancel_flag,
                            bool *cancelled_out) {
    exit_code_out = -1;
    combined_output_out.clear();
    if (cancelled_out) *cancelled_out = false;
    if (nstool_bin.empty()) {
        err = "the Linux Switch file reader (nstool) is not installed or bundled.";
        return false;
    }

    int pipefd[2]{-1, -1};
    if (::pipe(pipefd) != 0) {
        err = "cannot create pipe for nstool: " + std::string(std::strerror(errno));
        return false;
    }

    std::vector<std::string> argv_store;
    argv_store.push_back(nstool_bin);
    if (!keys_path.empty()) {
        argv_store.push_back("-k");
        argv_store.push_back(keys_path);
    }
    for (const auto &a : args) argv_store.push_back(a);
    std::vector<char *> argv_ptrs;
    argv_ptrs.reserve(argv_store.size() + 1);
    for (auto &s : argv_store) argv_ptrs.push_back(s.data());
    argv_ptrs.push_back(nullptr);

    std::fflush(nullptr);
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        err = "cannot spawn nstool: " + std::string(std::strerror(errno));
        return false;
    }
    if (pid == 0) {
        ::setpgid(0, 0);
        ::close(pipefd[0]);
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::dup2(pipefd[1], STDERR_FILENO);
        ::close(pipefd[1]);
        ::execv(nstool_bin.c_str(), argv_ptrs.data());
        _exit(127);
    }

    // Establish child process group from parent too to avoid the fork/setpgid race on early cancellation.
    (void)::setpgid(pid, pid);

    ::close(pipefd[1]);
    const int flags = ::fcntl(pipefd[0], F_GETFL, 0);
    if (flags >= 0) ::fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);

    bool cancelled = false;
    bool pipe_open = true;
    char buf[4096];
    while (pipe_open) {
        if (cancel_flag && cancel_flag->load(std::memory_order_acquire) && !cancelled) {
            cancelled = true;
            if (::kill(-pid, SIGTERM) != 0) {
                ::kill(pid, SIGTERM);
            }
            for (int tries = 0; tries < 30; ++tries) {
                int st = 0;
                if (::waitpid(pid, &st, WNOHANG) == pid) {
                    ::close(pipefd[0]);
                    if (cancelled_out) *cancelled_out = true;
                    err = "cancelled by user";
                    return false;
                }
                ::usleep(100000); // 100 ms
            }
            if (::kill(-pid, SIGKILL) != 0) {
                ::kill(pid, SIGKILL);
            }
            int st = 0;
            while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
            ::close(pipefd[0]);
            if (cancelled_out) *cancelled_out = true;
            err = "cancelled by user";
            return false;
        }
        struct pollfd pfd{};
        pfd.fd = pipefd[0];
        pfd.events = POLLIN;
        const int pr = ::poll(&pfd, 1, 100);
        if (pr > 0) {
            const ssize_t rd = ::read(pipefd[0], buf, sizeof(buf));
            if (rd > 0) {
                if (combined_output_out.size() < (1u << 20)) {
                    combined_output_out.append(buf, static_cast<size_t>(rd));
                }
            } else if (rd == 0) {
                pipe_open = false;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                pipe_open = false;
            }
        } else if (pr == 0) {
            int st = 0;
            const pid_t w = ::waitpid(pid, &st, WNOHANG);
            if (w == pid) {
                // Drain remaining bytes
                ssize_t rd;
                while ((rd = ::read(pipefd[0], buf, sizeof(buf))) > 0) {
                    if (combined_output_out.size() < (1u << 20)) {
                        combined_output_out.append(buf, static_cast<size_t>(rd));
                    }
                }
                ::close(pipefd[0]);
                exit_code_out = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
                return true;
            }
        }
    }
    ::close(pipefd[0]);
    int st = 0;
    while (::waitpid(pid, &st, 0) < 0) {
        if (errno == EINTR) continue;
        err = "waitpid failed for nstool";
        return false;
    }
    exit_code_out = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
    return true;
}

bool identify_dump_files(GameSourceScan &scan,
                         const std::string &nstool_bin,
                         const KeysInspection &keys,
                         const std::string &scratch_dir,
                         const std::function<void(const std::string &)> &log,
                         const std::atomic<bool> *cancel_flag,
                         bool *cancelled_out) {
    if (cancelled_out) *cancelled_out = false;
    if (log) log(keys.summary());

    std::error_code ec;
    const fs::path work = fs::path(scratch_dir) / "ident";
    for (auto &dump : scan.dumps) {
        if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
            if (cancelled_out) *cancelled_out = true;
            return false;
        }
        if (log) log("Inspecting " + dump.name + "...");
        dump.titles.clear();
        dump.error.clear();
        dump.error_code.clear();
        dump.scrubbed_reason.clear();

        std::string cerr;
        if (!read_container_members(dump.path, dump.members, cerr)) {
            dump.error = cerr;
            dump.error_code = "container";
            if (log) log(dump.name + ": " + cerr);
            continue;
        }

        fs::remove_all(work, ec);
        fs::create_directories(work, ec);

        // Select ticket deterministically (sorted by lowercase name; prefer Snap base/patch title IDs if multiple).
        std::vector<std::string> tiks;
        for (const auto &kv : dump.members) {
            if (is_safe_flat_filename(kv.first) && to_lower(kv.first).ends_with(".tik")) {
                tiks.push_back(kv.first);
            }
        }
        std::sort(tiks.begin(), tiks.end(), [](const std::string &a, const std::string &b) {
            const std::string la = to_lower(a), lb = to_lower(b);
            const bool a_snap = la.rfind(kSnapBaseTitleId, 0) == 0 || la.rfind(kSnapPatchTitleId, 0) == 0;
            const bool b_snap = lb.rfind(kSnapBaseTitleId, 0) == 0 || lb.rfind(kSnapPatchTitleId, 0) == 0;
            if (a_snap != b_snap) return a_snap;
            return la < lb;
        });

        std::string tik_name;
        std::string tik_path;
        if (!tiks.empty()) {
            tik_name = tiks.front();
            const auto &tm = dump.members.at(tik_name);
            tik_path = (work / tik_name).string();
            std::string t_err;
            if (!copy_container_member(dump.path, tm.offset, tm.size, tik_path, t_err, false, nullptr, nullptr, cancel_flag, cancelled_out)) {
                if (cancelled_out && *cancelled_out) {
                    fs::remove_all(work, ec);
                    return false;
                }
                dump.error = "failed extracting ticket from " + dump.name + ": " + t_err;
                dump.error_code = "container";
                if (log) log(dump.error);
                tik_path.clear();
                tik_name.clear();
                fs::remove_all(work, ec);
                continue;
            }
        }

        std::vector<std::string> cnmts;
        for (const auto &kv : dump.members) {
            if (is_safe_flat_filename(kv.first) && to_lower(kv.first).ends_with(".cnmt.nca")) {
                cnmts.push_back(kv.first);
            }
        }
        std::sort(cnmts.begin(), cnmts.end(), [](const std::string &a, const std::string &b) {
            return to_lower(a) < to_lower(b);
        });

        for (const auto &cname : cnmts) {
            const auto &cm = dump.members.at(cname);
            if (cm.size > kMaxCnmtNcaBytes) continue;
            const fs::path nca_dst = work / cname;
            std::string c_err;
            if (!copy_container_member(dump.path, cm.offset, cm.size, nca_dst.string(), c_err, false, nullptr, nullptr, cancel_flag, cancelled_out)) {
                if (cancelled_out && *cancelled_out) {
                    fs::remove_all(work, ec);
                    return false;
                }
                continue;
            }
            const fs::path part0 = work / (cname + ".d");
            fs::remove_all(part0, ec);
            std::vector<std::string> args;
            if (!tik_path.empty()) {
                args.push_back("--tik");
                args.push_back(tik_path);
            }
            args.push_back("--part0");
            args.push_back(part0.string());
            args.push_back(nca_dst.string());

            int rc = -1;
            std::string out_txt, run_err;
            if (!run_nstool_cancellable(nstool_bin, keys.path, args, rc, out_txt, run_err, cancel_flag, cancelled_out)) {
                fs::remove_all(work, ec);
                if (cancelled_out && *cancelled_out) return false;
                dump.error = run_err;
                dump.error_code = "nstool";
                return false;
            }

            fs::path cnmt_file;
            if (fs::is_directory(part0, ec)) {
                for (const auto &e : fs::directory_iterator(part0, ec)) {
                    if (!ec && e.is_regular_file(ec) && to_lower(e.path().extension().string()) == ".cnmt") {
                        cnmt_file = e.path();
                        break;
                    }
                }
            }
            if (rc != 0 || cnmt_file.empty()) {
                const auto diag = diagnose_nstool_error(out_txt, dump.name, &keys, !tik_path.empty());
                dump.error = diag.user_message;
                dump.error_code = diag.code;
                dump.scrubbed_reason = diag.scrubbed_reason;
                if (log) log(dump.name + ": could not read metadata (" + diag.code + "): " + diag.scrubbed_reason);
                continue;
            }

            std::string cnmt_txt;
            if (!run_nstool_cancellable(nstool_bin, keys.path, {"-t", "cnmt", cnmt_file.string()}, rc, cnmt_txt, run_err, cancel_flag, cancelled_out)) {
                fs::remove_all(work, ec);
                return false;
            }
            CnmtTitleInfo ti = parse_cnmt_text(cnmt_txt);
            if (!ti.title_id.empty() && ti.has_version) {
                ti.dump_file = dump.path;
                ti.cnmt_name = cname;
                ti.tik_name = tik_name;
                dump.titles.push_back(std::move(ti));
            }
        }
        fs::remove_all(work, ec);

        if (!dump.titles.empty()) {
            dump.error.clear();
            dump.error_code.clear();
        } else if (dump.error.empty() && cnmts.empty()) {
            dump.error = dump.name + " contains no content metadata (.cnmt.nca).";
            dump.error_code = "container";
        }
    }
    return true;
}

bool pick_v201_dump_plan(const GameSourceScan &scan, DumpExtractionPlan &plan_out,
                         std::string &err, std::string *err_code_out) {
    struct Entry {
        const DumpFileInfo *dump;
        const CnmtTitleInfo *title;
    };
    std::vector<Entry> bases;
    std::vector<Entry> patches;
    const DumpFileInfo *key_fail = nullptr;
    const DumpFileInfo *first_fail = nullptr;

    for (const auto &d : scan.dumps) {
        for (const auto &t : d.titles) {
            if (t.title_id == kSnapBaseTitleId) bases.push_back({&d, &t});
            else if (t.title_id == kSnapPatchTitleId) patches.push_back({&d, &t});
        }
        if (!d.error.empty() && d.titles.empty()) {
            if (!first_fail) first_fail = &d;
            if (!key_fail && (d.error_code == "keys_unreadable" || d.error_code == "keys_not_keys" ||
                              d.error_code == "keys_bad_line" || d.error_code == "keys_generation")) {
                key_fail = &d;
            }
        }
    }

    auto fail = [&](const std::string &msg, const std::string &code) {
        if (key_fail) {
            err = key_fail->error;
            if (err_code_out) *err_code_out = key_fail->error_code;
            return false;
        }
        if (first_fail && msg.empty()) {
            err = first_fail->error;
            if (err_code_out) *err_code_out = first_fail->error_code;
            return false;
        }
        err = first_fail ? (msg + " (" + first_fail->error + ")") : msg;
        if (err_code_out) *err_code_out = code;
        return false;
    };

    if (bases.empty() && patches.empty() && first_fail) {
        return fail("", "unreadable");
    }
    if (bases.empty()) {
        if (!patches.empty()) {
            return fail("Found the New Pokemon Snap update, but no base game (.nsp or .xci) in this folder.", "no_base");
        }
        return fail("No New Pokemon Snap base game dump (.nsp or .xci) was found in this folder.", "no_base");
    }
    if (patches.empty()) {
        return fail("Found only the base game (1.0.0). The 2.0.1 update (.nsp) is also required.", "no_update");
    }

    const Entry *best_patch = &patches.front();
    const Entry *wanted_patch = nullptr;
    for (const auto &p : patches) {
        if (p.title->version > best_patch->title->version) best_patch = &p;
        if (p.title->version == kSnapWantedUpdateVersion && !wanted_patch) wanted_patch = &p;
    }
    if (!wanted_patch) {
        const uint32_t v = best_patch->title->version;
        if (v < kSnapWantedUpdateVersion) {
            return fail("Found update " + snap_version_display_name(v) + ", but version 2.0.1 (v262144) is required.", "old_update");
        }
        return fail("Found update " + snap_version_display_name(v) + ", which is newer than supported version 2.0.1.", "new_update");
    }

    const Entry *chosen_base = &bases.front();
    for (const auto &b : bases) {
        if (b.title->version < chosen_base->title->version) chosen_base = &b;
    }

    const CnmtContentEntry *bprog = find_program_nca(*chosen_base->title);
    const CnmtContentEntry *pprog = find_program_nca(*wanted_patch->title);
    if (!bprog || !pprog) {
        return fail("The selected game dumps are missing their Program NCA entries.", "damaged");
    }

    plan_out = DumpExtractionPlan{};
    plan_out.base_dump = *chosen_base->dump;
    plan_out.base_title = *chosen_base->title;
    plan_out.patch_dump = *wanted_patch->dump;
    plan_out.patch_title = *wanted_patch->title;
    plan_out.base_program_nca = *bprog;
    plan_out.patch_program_nca = *pprog;
    return true;
}

bool extract_dump_plan(const DumpExtractionPlan &plan,
                       const std::string &nstool_bin,
                       const KeysInspection &keys,
                       const std::string &dest_stage_dir,
                       const std::string &scratch_dir,
                       DumpExtractOutput &out,
                       std::string &err,
                       const std::function<void(double frac, const std::string &detail)> &progress,
                       const std::function<void(const std::string &)> &log,
                       const std::atomic<bool> *cancel_flag,
                       bool *cancelled_out) {
    out = DumpExtractOutput{};
    if (cancelled_out) *cancelled_out = false;
    std::error_code ec;
    const fs::path dst(dest_stage_dir);
    const fs::path scratch(scratch_dir);
    const fs::path exefs = dst / "exefs";
    const fs::path romfs = dst / "romfs";

    fs::create_directories(dst, ec);
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch, ec);

    struct ScratchCleanup {
        fs::path dir;
        ~ScratchCleanup() {
            std::error_code e2;
            fs::remove_all(dir, e2);
        }
    } cleanup{scratch};

    auto report = [&](double f, const std::string &msg) {
        if (progress) progress(std::clamp(f, 0.0, 1.0), msg);
    };

    // 1. Copy update Program NCA + tickets (0% -> 10%)
    const std::string pnca_name = plan.patch_program_nca.id + ".nca";
    if (!is_safe_flat_filename(pnca_name)) {
        err = "update dump has an unsafe Program NCA name";
        return false;
    }
    const ContainerMember *pmem = find_member_ci(plan.patch_dump.members, pnca_name);
    if (!pmem) {
        err = "update dump is missing Program NCA \"" + pnca_name + "\"";
        return false;
    }
    if (log) log("Copying update program data (" + pnca_name + ")...");
    const fs::path pnca_dst = scratch / pnca_name;
    if (!copy_container_member(
            plan.patch_dump.path, pmem->offset, pmem->size, pnca_dst.string(), err, true,
            &out.update_program_nca_sha256,
            [&](uint64_t done, uint64_t total) {
                const double f = total ? static_cast<double>(done) / static_cast<double>(total) : 1.0;
                report(0.10 * f, "Copying update data");
            },
            cancel_flag, cancelled_out)) {
        return false;
    }

    std::string ptik_dst, btik_dst;
    if (!plan.patch_title.tik_name.empty()) {
        if (!is_safe_flat_filename(plan.patch_title.tik_name)) {
            err = "update dump has an unsafe ticket filename";
            return false;
        }
        if (const ContainerMember *tm = find_member_ci(plan.patch_dump.members, plan.patch_title.tik_name)) {
            ptik_dst = (scratch / ("patch_" + plan.patch_title.tik_name)).string();
            if (!copy_container_member(plan.patch_dump.path, tm->offset, tm->size, ptik_dst,
                                       err, false, nullptr, nullptr, cancel_flag, cancelled_out)) {
                return false;
            }
        }
    }
    if (!plan.base_title.tik_name.empty()) {
        if (!is_safe_flat_filename(plan.base_title.tik_name)) {
            err = "base dump has an unsafe ticket filename";
            return false;
        }
        if (const ContainerMember *tm = find_member_ci(plan.base_dump.members, plan.base_title.tik_name)) {
            btik_dst = (scratch / ("base_" + plan.base_title.tik_name)).string();
            if (!copy_container_member(plan.base_dump.path, tm->offset, tm->size, btik_dst,
                                       err, false, nullptr, nullptr, cancel_flag, cancelled_out)) {
                return false;
            }
        }
    }

    // 2. Extract ExeFS (main + sdk) from update NCA (10% -> 18%)
    report(0.12, "Extracting game binaries (main & sdk)");
    if (log) log("Extracting ExeFS (main & sdk)...");
    fs::remove_all(exefs, ec);
    {
        std::vector<std::string> args;
        if (!ptik_dst.empty()) { args.push_back("--tik"); args.push_back(ptik_dst); }
        args.push_back("--part0");
        args.push_back(exefs.string());
        args.push_back(pnca_dst.string());
        int rc = -1;
        std::string n_out;
        if (!run_nstool_cancellable(nstool_bin, keys.path, args, rc, n_out, err, cancel_flag, cancelled_out)) {
            return false;
        }
        if (rc != 0 || !fs::is_regular_file(exefs / "main", ec) || !fs::is_regular_file(exefs / "sdk", ec)) {
            const auto diag = diagnose_nstool_error(n_out, plan.patch_dump.name, &keys, !ptik_dst.empty());
            err = diag.user_message;
            if (log) log("ExeFS extraction failed: " + diag.scrubbed_reason);
            return false;
        }
    }
    report(0.18, "Extracted main & sdk");

    // 3. Copy base Program NCA (~7.5 GiB) (18% -> 65%)
    const std::string bnca_name = plan.base_program_nca.id + ".nca";
    if (!is_safe_flat_filename(bnca_name)) {
        err = "base dump has an unsafe Program NCA name";
        return false;
    }
    const ContainerMember *bmem = find_member_ci(plan.base_dump.members, bnca_name);
    if (!bmem) {
        err = "base dump is missing Program NCA \"" + bnca_name + "\"";
        return false;
    }
    if (log) log("Copying base game data (" + bnca_name + ")...");
    const fs::path bnca_dst = scratch / bnca_name;
    if (!copy_container_member(
            plan.base_dump.path, bmem->offset, bmem->size, bnca_dst.string(), err, true,
            &out.base_program_nca_sha256,
            [&](uint64_t done, uint64_t total) {
                const double f = total ? static_cast<double>(done) / static_cast<double>(total) : 1.0;
                report(0.18 + 0.47 * f, "Copying base game data");
            },
            cancel_flag, cancelled_out)) {
        return false;
    }

    // 4. Extract BKTR-patched RomFS (65% -> 100%)
    report(0.68, "Extracting patched game assets (RomFS)");
    if (log) log("Extracting patched RomFS...");
    fs::remove_all(romfs, ec);
    {
        std::vector<std::string> args;
        if (!ptik_dst.empty()) { args.push_back("--tik"); args.push_back(ptik_dst); }
        if (!btik_dst.empty()) { args.push_back("--tik"); args.push_back(btik_dst); }
        args.push_back("--basenca");
        args.push_back(bnca_dst.string());
        args.push_back("--part1");
        args.push_back(romfs.string());
        args.push_back(pnca_dst.string());
        int rc = -1;
        std::string n_out;
        if (!run_nstool_cancellable(nstool_bin, keys.path, args, rc, n_out, err, cancel_flag, cancelled_out)) {
            return false;
        }
        if (rc != 0 || !dir_has_any_entry(romfs)) {
            const auto diag = diagnose_nstool_error(n_out, plan.base_dump.name + " / " + plan.patch_dump.name,
                                                    &keys, !ptik_dst.empty() || !btik_dst.empty());
            err = diag.user_message;
            if (log) log("RomFS extraction failed: " + diag.scrubbed_reason);
            return false;
        }
    }
    report(1.0, "Game data extracted");

    out.main_nso = (exefs / "main").string();
    out.sdk_nso = (exefs / "sdk").string();
    out.romfs_dir = romfs.string();
    return true;
}

} // namespace snap_linux
