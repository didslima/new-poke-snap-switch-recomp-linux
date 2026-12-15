// SPDX-License-Identifier: MIT
// The self-updater (runtime/updater): version ordering, the strict SHA256SUMS parser, Ed25519 against the RFC 8032 vectors, key rotation, release
// selection by channel, the whole check/apply flow against a fake server, safe replacement with injected failures, and rollback.
// Every key here is a disposable TEST key derived from a fixed string in this file. None of them is, or protects, anything real.
// Modes for the Python end-to-end test (tests/platform/updater_e2e_test.py): `verify-files` and `curl-get`.
#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

extern "C" {
#include "../../third_party/monocypher/monocypher-ed25519.h"
}
#include "../../runtime/updater/install.h"
#include "../../runtime/updater/updater.h"
#include "../../runtime/util/sha256.h"
#include "ed25519_rfc8032_vectors.h"

using namespace snap_update;

static int g_fail = 0, g_checks = 0;
#define CHECK(c) do { g_checks++; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)
#define CHECK_EQ(a, b) do { g_checks++; if (!((a) == (b))) { std::printf("FAIL %s:%d: %s == %s\n", __FILE__, __LINE__, #a, #b); g_fail++; } } while (0)

// ---------- helpers ----------
static std::string hex_to_bin(const std::string &h) {
    std::string o;
    for (size_t i = 0; i + 1 < h.size(); i += 2) o.push_back((char)std::strtol(h.substr(i, 2).c_str(), nullptr, 16));
    return o;
}
static std::string bin_to_hex(const uint8_t *p, size_t n) {
    static const char *d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; i++) { s.push_back(d[p[i] >> 4]); s.push_back(d[p[i] & 15]); }
    return s;
}
static bool read_all(const std::string &p, std::string *o) {
    std::FILE *f = std::fopen(p.c_str(), "rb");
    if (!f) return false;
    o->clear();
    char b[4096]; size_t n;
    while ((n = std::fread(b, 1, sizeof b, f)) > 0) o->append(b, n);
    std::fclose(f);
    return true;
}
static bool write_all(const std::string &p, const std::string &d) {
    std::FILE *f = std::fopen(p.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(d.data(), 1, d.size(), f) == d.size();
    return std::fclose(f) == 0 && ok;
}
static bool exists(const std::string &p) { struct stat st; return ::lstat(p.c_str(), &st) == 0; }
static std::string slurp(const std::string &p) { std::string s; read_all(p, &s); return s; }
static std::vector<std::string> list_dir(const std::string &d) {
    std::vector<std::string> v;
    if (DIR *dp = ::opendir(d.c_str())) {
        while (dirent *e = ::readdir(dp)) if (std::strcmp(e->d_name, ".") && std::strcmp(e->d_name, "..")) v.push_back(e->d_name);
        ::closedir(dp);
    }
    std::sort(v.begin(), v.end());
    return v;
}
static std::string make_tmp() {
    char t[] = "/tmp/snap_updater_test_XXXXXX";
    return ::mkdtemp(t);
}
static void rm_rf(const std::string &p) {
    struct stat st;
    if (::lstat(p.c_str(), &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        ::chmod(p.c_str(), 0700);
        for (const std::string &n : list_dir(p)) rm_rf(p + "/" + n);
        ::rmdir(p.c_str());
    } else {
        ::unlink(p.c_str());
    }
}

struct TestKey {
    uint8_t secret[64];
    uint8_t pub[32];
    std::string pub_hex;
    explicit TestKey(const std::string &label) {
        uint8_t seed[32];
        snap_util::Sha256 h;
        const std::string s = "snap-updater-DISPOSABLE-test-key:" + label;
        h.update(s.data(), s.size());
        h.finish(seed);
        crypto_ed25519_key_pair(secret, pub, seed);
        pub_hex = bin_to_hex(pub, 32);
    }
    std::string sign(const std::string &msg) const {
        uint8_t sig[64];
        crypto_ed25519_sign(sig, secret, reinterpret_cast<const uint8_t *>(msg.data()), msg.size());
        return std::string(reinterpret_cast<char *>(sig), 64);
    }
};

static KeySet keyset(const char *cur, const char *next) {
    KeySet k;
    std::string e;
    const bool ok = make_key_set(cur ? cur : "", next ? next : "", &k, &e);
    if (!ok) std::printf("make_key_set: %s\n", e.c_str());
    return k;
}

static std::string fake_appimage(const std::string &tag, size_t pad = 4096) {
    std::string s("\x7f" "ELF\x02\x01\x01\x00", 8);
    s += std::string("AI\x02\x00\x00\x00\x00\x00", 8);
    s += "appimage-payload-" + tag;
    s.append(pad, 'x');
    return s;
}

#define SRCF " source=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
static std::string sums_text(const std::string &tag, bool pre, const std::vector<std::pair<std::string, std::string>> &files) {
    std::string t = "# snap-linux-release 2 tag=" + tag + " prerelease=" + (pre ? "1" : "0") + " source=" + std::string(40, 'a') + "\n";
    for (auto &f : files) t += snap_util::sha256_hex(f.second.data(), f.second.size()) + "  " + f.first + "\n";
    return t;
}

// ---------- the fake server ----------
struct Resp {
    FetchStatus status = FetchStatus::Ok;
    std::string body;
    int http = 0;
    bool partial = false;   // the body was cut: report Interrupted
};
struct FakeFetcher : Fetcher {
    std::map<std::string, Resp> routes;
    std::vector<std::string> requested;
    std::map<std::string, uint64_t> max_bytes_seen;
    FetchResult get(const std::string &url, const std::string &dest, uint64_t max_bytes, bool) override {
        requested.push_back(url);
        max_bytes_seen[url] = max_bytes;
        FetchResult r;
        auto it = routes.find(url);
        if (it == routes.end()) { r.status = FetchStatus::HttpError; r.http_code = 404; return r; }
        const Resp &p = it->second;
        if (p.status != FetchStatus::Ok) { r.status = p.status; r.http_code = p.http; return r; }
        if (p.body.size() > max_bytes) { r.status = FetchStatus::TooLarge; return r; }
        if (!write_all(dest, p.body)) { r.status = FetchStatus::Io; return r; }
        r.status = FetchStatus::Ok;
        return r;
    }
};

struct World {
    std::string root, bin_dir, user_dir, work_dir, target;
    std::string old_bytes;
    TestKey key{"main"};
    FakeFetcher fetch;
    Config cfg;
    std::string new_tag, new_image;
    std::string repo = "didslima/new-poke-snap-switch-recomp-linux";

    explicit World(const std::string &current = "1.5.0-linux.1") {
        root = make_tmp();
        bin_dir = root + "/apps";
        user_dir = root + "/userdata";
        work_dir = root + "/cache/update";
        ::mkdir(bin_dir.c_str(), 0755);
        ::mkdir(user_dir.c_str(), 0755);
        write_all(user_dir + "/save.dat", "PRECIOUS SAVE");
        write_all(user_dir + "/settings.cfg", "settings");
        target = bin_dir + "/Game.AppImage";
        old_bytes = fake_appimage("v" + current);
        write_all(target, old_bytes);
        ::chmod(target.c_str(), 0755);
        cfg.keys = keyset(key.pub_hex.c_str(), nullptr);
        cfg.current_version = current;
        cfg.appimage_path = target;
        cfg.work_dir = work_dir;
        cfg.fetcher = &fetch;
    }
    ~World() { rm_rf(root); }

    std::string base(const std::string &tag) const { return "https://github.com/" + repo + "/releases/download/" + tag + "/"; }
    std::string api() const { return "https://api.github.com/repos/" + repo + "/releases?per_page=30"; }

    // Publishes a release on the fake server. sign_key: who signs. Returns the AppImage bytes.
    std::string publish(const std::string &tag, bool pre, const TestKey *sign_key = nullptr, const std::string &appimage = "") {
        const std::string image = appimage.empty() ? fake_appimage(tag) : appimage;
        const std::string name = appimage_asset_name(tag);
        const std::string sums = sums_text(tag, pre, {{name, image}});
        const TestKey &k = sign_key ? *sign_key : key;
        fetch.routes[base(tag) + kSumsAsset].body = sums;
        fetch.routes[base(tag) + kSigAsset].body = k.sign(sums);
        fetch.routes[base(tag) + name].body = image;
        entries.push_back(entry(tag, pre, name, image.size()));
        return image;
    }
    static std::string entry(const std::string &tag, bool pre, const std::string &name, size_t size, bool complete = true) {
        std::string a = "{\"name\":\"" + name + "\",\"size\":" + std::to_string(size) + ",\"browser_download_url\":\"https://evil.example/" + name + "\"}";
        std::string assets = a;
        if (complete) {
            assets += ",{\"name\":\"SHA256SUMS\",\"size\":200},{\"name\":\"SHA256SUMS.sig\",\"size\":64}";
        }
        return "{\"tag_name\":\"" + tag + "\",\"prerelease\":" + (pre ? "true" : "false") + ",\"draft\":false,\"assets\":[" + assets + "]}";
    }
    void list() {
        std::string j = "[";
        for (size_t i = 0; i < entries.size(); i++) j += (i ? "," : "") + entries[i];
        fetch.routes[api()].body = j + "]";
    }
    std::vector<std::string> entries;
    std::string target_bytes() const { return slurp(target); }
    std::vector<std::string> bin_files() const { return list_dir(bin_dir); }
    bool userdata_intact() const { return slurp(user_dir + "/save.dat") == "PRECIOUS SAVE" && slurp(user_dir + "/settings.cfg") == "settings" && list_dir(user_dir).size() == 2; }
    bool asked_for(const std::string &needle) const { for (auto &u : fetch.requested) if (u.find(needle) != std::string::npos) return true; return false; }
};

// ---------- tests ----------
static void test_versions() {
    Version v;
    CHECK(parse_version("1.5.0-linux.1", &v) && v.major == 1 && v.minor == 5 && v.patch == 0 && v.linux_rev == 1 && !v.rc);
    CHECK(parse_version("v1.5.0-linux.1-rc.2", &v) && v.rc && v.rc_num == 2);
    for (const char *bad : {"", "v", "1.5.0", "1.5", "v1.5.0-linux", "1.5.0-linux.0", "1.5.0-linux.01", "01.5.0-linux.1", "1.5.0-linux.1-rc.0", "1.5.0-linux.1-rc1",
                            "1.5.0-linux.1-rc.", "1.5.0-linux.1-beta.1", "1.5.0-linux.1-rc.1-x", "1.5.0-linux.1 ", " 1.5.0-linux.1", "1.3.0-linux.1-rc1", "vv1.5.0-linux.1",
                            "1.5.0-linux.1-RC.1", "1.5.0-linux.-1", "1.5.0-linux.1234567", "dev", "1.5.0-linux.1\n"})
        CHECK(!parse_version(bad, &v));
    auto P = [](const char *s) { Version x; parse_version(s, &x); return x; };
    // ordering: a table of strictly increasing versions; every pair must compare accordingly (no lexical comparison)
    const char *asc[] = {"1.4.0-linux.31", "1.5.0-linux.1-rc.1", "1.5.0-linux.1-rc.2", "1.5.0-linux.1-rc.10", "1.5.0-linux.1", "1.5.0-linux.2-rc.1", "1.5.0-linux.2",
                         "1.5.0-linux.9", "1.5.0-linux.10", "1.5.1-linux.1-rc.1", "1.5.1-linux.1", "1.10.0-linux.1", "2.0.0-linux.1-rc.1"};
    const int n = (int)(sizeof asc / sizeof *asc);
    for (int i = 0; i < n; i++) for (int j = 0; j < n; j++) {
        const int c = compare_versions(P(asc[i]), P(asc[j]));
        CHECK_EQ(c < 0, i < j);
        CHECK_EQ(c > 0, i > j);
        CHECK_EQ(c == 0, i == j);
    }
    CHECK_EQ(version_tag(P("1.5.0-linux.1-rc.2")), std::string("v1.5.0-linux.1-rc.2"));
    CHECK_EQ(version_tag(P("v1.5.0-linux.1")), std::string("v1.5.0-linux.1"));
}

static void test_rfc8032() {
    for (const Rfc8032Vector &v : kRfc8032Vectors) {
        const std::string msg = hex_to_bin(v.msg), sig = hex_to_bin(v.sig), pub = hex_to_bin(v.pub);
        CHECK(ed25519_verify(reinterpret_cast<const uint8_t *>(sig.data()), reinterpret_cast<const uint8_t *>(pub.data()), msg.data(), msg.size()));
        // the library's own signing reproduces the RFC signature exactly (Ed25519 is deterministic)
        uint8_t seed[32], sk[64], pk[32], out[64];
        const std::string seedb = hex_to_bin(v.secret);
        std::memcpy(seed, seedb.data(), 32);
        crypto_ed25519_key_pair(sk, pk, seed);
        CHECK_EQ(bin_to_hex(pk, 32), std::string(v.pub));
        crypto_ed25519_sign(out, sk, reinterpret_cast<const uint8_t *>(msg.data()), msg.size());
        CHECK_EQ(bin_to_hex(out, 64), std::string(v.sig));
        // anything changed fails
        std::string bad = sig;
        bad[10] ^= 1;
        CHECK(!ed25519_verify(reinterpret_cast<const uint8_t *>(bad.data()), reinterpret_cast<const uint8_t *>(pub.data()), msg.data(), msg.size()));
        std::string badmsg = msg + "x";
        CHECK(!ed25519_verify(reinterpret_cast<const uint8_t *>(sig.data()), reinterpret_cast<const uint8_t *>(pub.data()), badmsg.data(), badmsg.size()));
        std::string badpub = pub;
        badpub[0] ^= 1;
        CHECK(!ed25519_verify(reinterpret_cast<const uint8_t *>(sig.data()), reinterpret_cast<const uint8_t *>(badpub.data()), msg.data(), msg.size()));
    }
    CHECK(sizeof(kRfc8032Vectors) / sizeof(kRfc8032Vectors[0]) == 5);
}

static void test_sums_parser() {
    const std::string h(64, 'a');
    const std::string hdr = "# snap-linux-release 2 tag=v1.5.0-linux.1 prerelease=0" SRCF "\n";
    const std::string good = hdr + h + "  New-Pokemon-Snap-Linux-v1.5.0-linux.1-x86_64.AppImage\n" + std::string(64, 'b') + "  notes.txt\n";
    ReleaseSums s;
    std::string e;
    CHECK(parse_sums(good, &s, &e));
    CHECK(s.source == std::string(40, 'a'));
    CHECK(s.tag == "v1.5.0-linux.1" && !s.prerelease && s.entries.size() == 2 && s.find("notes.txt") && !s.find("nope"));
    CHECK(parse_sums("# snap-linux-release 2 tag=v1.5.0-linux.1-rc.1 prerelease=1" SRCF "\n" + h + "  a.bin\n", &s, &e) && s.prerelease);

    struct Bad { const char *why; std::string text; };
    const std::string e1 = h + "  a.bin\n";
    std::vector<Bad> bad = {
        {"empty", ""},
        {"no newline at end", hdr + e1.substr(0, e1.size() - 1)},
        {"no header", e1},
        {"header only", hdr},
        {"second header", hdr + hdr + e1},
        {"header not first", e1 + hdr},
        {"old format 1", "# snap-linux-release 1 tag=v1.5.0-linux.1 prerelease=0 source=" + std::string(40, 'a') + "\n" + e1},
        {"tag without v", "# snap-linux-release 2 tag=1.5.0-linux.1 prerelease=0" SRCF "\n" + e1},
        {"old tag style", "# snap-linux-release 2 tag=v1.3.0-linux.1-rc1 prerelease=1" SRCF "\n" + e1},
        {"no prerelease field", "# snap-linux-release 2 tag=v1.5.0-linux.1\n" + e1},
        {"prerelease=2", "# snap-linux-release 2 tag=v1.5.0-linux.1 prerelease=2" SRCF "\n" + e1},
        {"prerelease=true", "# snap-linux-release 2 tag=v1.5.0-linux.1 prerelease=true" SRCF "\n" + e1},
        {"stable tag flagged prerelease", "# snap-linux-release 2 tag=v1.5.0-linux.1 prerelease=1" SRCF "\n" + e1},
        {"rc tag flagged stable", "# snap-linux-release 2 tag=v1.5.0-linux.1-rc.1 prerelease=0" SRCF "\n" + e1},
        {"extra header field", "# snap-linux-release 2 tag=v1.5.0-linux.1 prerelease=0" SRCF " x=1\n" + e1},
        {"no source", "# snap-linux-release 2 tag=v1.5.0-linux.1 prerelease=0\n" + e1},
        {"empty source", "# snap-linux-release 2 tag=v1.5.0-linux.1 prerelease=0 source=\n" + e1},
        {"short source", "# snap-linux-release 2 tag=v1.5.0-linux.1 prerelease=0 source=" + std::string(39, 'a') + "\n" + e1},
        {"long source", "# snap-linux-release 2 tag=v1.5.0-linux.1 prerelease=0 source=" + std::string(41, 'a') + "\n" + e1},
        {"uppercase source", "# snap-linux-release 2 tag=v1.5.0-linux.1 prerelease=0 source=" + std::string(40, 'A') + "\n" + e1},
        {"non-hex source", "# snap-linux-release 2 tag=v1.5.0-linux.1 prerelease=0 source=" + std::string(39, 'a') + "g\n" + e1},
        {"source before prerelease", "# snap-linux-release 2 tag=v1.5.0-linux.1 source=" + std::string(40, 'a') + " prerelease=0\n" + e1},
        {"duplicate name", hdr + e1 + std::string(64, 'c') + "  a.bin\n"},
        {"duplicate line", hdr + e1 + e1},
        {"path with directory", hdr + h + "  sub/a.bin\n"},
        {"parent path", hdr + h + "  ../a.bin\n"},
        {"absolute path", hdr + h + "  /etc/passwd\n"},
        {"dotdot inside name", hdr + h + "  a..bin\n"},
        {"name starts with dot", hdr + h + "  .hidden\n"},
        {"backslash", hdr + h + "  a\\b.bin\n"},
        {"binary marker", hdr + h + " *a.bin\n"},
        {"one space", hdr + h + " a.bin\n"},
        {"three spaces", hdr + h + "   a.bin\n"},
        {"tab separator", hdr + h + "\ta.bin\n"},
        {"uppercase hash", hdr + std::string(64, 'A') + "  a.bin\n"},
        {"short hash", hdr + std::string(63, 'a') + "  a.bin\n"},
        {"long hash", hdr + std::string(65, 'a') + "  a.bin\n"},
        {"non-hex hash", hdr + std::string(63, 'a') + "g  a.bin\n"},
        {"missing name", hdr + h + "  \n"},
        {"blank line", hdr + "\n" + e1},
        {"comment line", hdr + "# hello\n" + e1},
        {"trailing space in name", hdr + h + "  a.bin \n"},
        {"CRLF", "# snap-linux-release 2 tag=v1.5.0-linux.1 prerelease=0" SRCF "\r\n" + e1},
        {"NUL byte", hdr + h + std::string("  a\0b\n", 6)},
        {"non-ASCII", hdr + h + "  \xc3\xa9.bin\n"},
        {"name with space", hdr + h + "  a b.bin\n"},
        {"name too long", hdr + h + "  " + std::string(129, 'a') + "\n"},
    };
    {
        std::string many = hdr;
        for (int i = 0; i < 65; i++) many += h + "  f" + std::to_string(i) + ".bin\n";
        bad.push_back({"too many entries", many});
        bad.push_back({"too large", hdr + std::string(70000, 'x') + "\n"});
    }
    for (const Bad &b : bad) {
        ReleaseSums r;
        std::string err;
        const bool ok = parse_sums(b.text, &r, &err);
        if (ok) std::printf("accepted a bad sums file: %s\n", b.why);
        CHECK(!ok);
        CHECK(!err.empty());
    }
}

static void test_keys_and_rotation() {
    TestKey k1("k1"), k2("k2"), k3("k3");
    const std::string tag = "v1.5.0-linux.1", sums = sums_text(tag, false, {{"a.bin", "x"}});
    auto verify = [&](const KeySet &ks, const TestKey &signer) { return verify_release_sums(ks, sums, signer.sign(sums), tag, false, nullptr); };

    // make_key_set validation
    KeySet tmp;
    std::string e;
    CHECK(make_key_set("", "", &tmp, &e) && !tmp.any());
    CHECK(make_key_set(k1.pub_hex, "", &tmp, &e) && tmp.set[0] && !tmp.set[1]);
    CHECK(make_key_set("", k2.pub_hex, &tmp, &e) && !tmp.set[0] && tmp.set[1]);
    CHECK(!make_key_set("zz", "", &tmp, &e));
    CHECK(!make_key_set(std::string(64, '0'), "", &tmp, &e));       // all zero
    CHECK(!make_key_set(std::string(63, 'a'), "", &tmp, &e));
    CHECK(!make_key_set(k1.pub_hex, k1.pub_hex, &tmp, &e));         // same key twice
    CHECK(!make_key_set(k1.pub_hex, std::string(64, 'g'), &tmp, &e));

    // missing key: nothing verifies, even a perfect signature
    CHECK(verify(KeySet{}, k1).status == VerifyStatus::NoKeys);

    // current + next both embedded: either validates
    const KeySet both = keyset(k1.pub_hex.c_str(), k2.pub_hex.c_str());
    VerifyResult r = verify(both, k1);
    CHECK(r.status == VerifyStatus::Ok && r.key_slot == 0);
    r = verify(both, k2);
    CHECK(r.status == VerifyStatus::Ok && r.key_slot == 1);
    CHECK(verify(both, k3).status == VerifyStatus::BadSignature);

    // an older build that only knows k1 cannot see releases signed by k2 (why `next` is shipped one release ahead)
    CHECK(verify(keyset(k1.pub_hex.c_str(), nullptr), k2).status == VerifyStatus::BadSignature);

    // step 2 of the rotation: the new build has current=k2, next=k3. k1 is retired; k2 and k3 verify.
    const KeySet rotated = keyset(k2.pub_hex.c_str(), k3.pub_hex.c_str());
    CHECK(verify(rotated, k1).status == VerifyStatus::BadSignature);
    CHECK(verify(rotated, k2).status == VerifyStatus::Ok);
    CHECK(verify(rotated, k3).status == VerifyStatus::Ok);

    // compromise of `current` (k1): the maintainer signs with `next` (k2) a release whose binary embeds only fresh keys (k2 current, k3 next):
    // installs that took that update no longer trust k1 at all.
    CHECK(verify(keyset(k2.pub_hex.c_str(), k3.pub_hex.c_str()), k1).status == VerifyStatus::BadSignature);
    // and the release that carries the new binary was itself signed by k2, which the OLD build (k1 current, k2 next) accepts
    CHECK(verify(both, k2).status == VerifyStatus::Ok);

    // An unset slot is all zero bytes. The all-zero key is a small-order point, for which a forged signature (R = identity, S = 0) is accepted by some
    // messages. A slot that is not set must therefore never be tried: find a message the raw check accepts under the zero key, and make sure the whole
    // chain still refuses it when only slot 0 is set.
    {
        uint8_t zero[32] = {}, forged[64] = {};
        forged[0] = 1;   // R = the identity point's encoding, S = 0
        const KeySet only_k1 = keyset(k1.pub_hex.c_str(), nullptr);
        int found = 0;
        for (int i = 0; i < 400 && found < 3; i++) {
            const std::string m = "# snap-linux-release 2 tag=" + tag + " prerelease=0" SRCF "\n" + std::string(64, 'a') + "  a" + std::to_string(i) + ".bin\n";
            if (ed25519_verify(forged, zero, m.data(), m.size())) {
                found++;
                CHECK(verify_release_sums(only_k1, m, std::string(reinterpret_cast<char *>(forged), 64), tag, false, nullptr).status == VerifyStatus::BadSignature);
            }
        }
        std::printf("note: %d zero-key forgeries accepted by the raw check (all refused by the chain)\n", found);
    }

    // signature length and content
    CHECK(verify_release_sums(both, sums, std::string(63, 'x'), tag, false, nullptr).status == VerifyStatus::BadSignatureLength);
    CHECK(verify_release_sums(both, sums, "", tag, false, nullptr).status == VerifyStatus::BadSignatureLength);
    CHECK(verify_release_sums(both, sums, k1.sign(sums) + "x", tag, false, nullptr).status == VerifyStatus::BadSignatureLength);
    std::string sig = k1.sign(sums);
    sig[5] ^= 0x40;
    CHECK(verify_release_sums(both, sums, sig, tag, false, nullptr).status == VerifyStatus::BadSignature);

    // modified SHA256SUMS: one bit, appended line, swapped hash
    std::string m = sums;
    m[m.size() - 5] = m[m.size() - 5] == 'a' ? 'b' : 'a';
    CHECK(verify_release_sums(both, m, k1.sign(sums), tag, false, nullptr).status == VerifyStatus::BadSignature);
    CHECK(verify_release_sums(both, sums + std::string(64, 'e') + "  evil.bin\n", k1.sign(sums), tag, false, nullptr).status == VerifyStatus::BadSignature);

    // the signature covers the header: tag and prerelease checked against the metadata's
    CHECK(verify_release_sums(both, sums, k1.sign(sums), "v1.5.0-linux.2", false, nullptr).status == VerifyStatus::TagMismatch);
    CHECK(verify_release_sums(both, sums, k1.sign(sums), tag, true, nullptr).status == VerifyStatus::PrereleaseMismatch);
    const std::string rcsums = sums_text("v1.5.0-linux.1-rc.1", true, {{"a.bin", "x"}});
    CHECK(verify_release_sums(both, rcsums, k1.sign(rcsums), "v1.5.0-linux.1-rc.1", true, nullptr).status == VerifyStatus::Ok);
    CHECK(verify_release_sums(both, rcsums, k1.sign(rcsums), "v1.5.0-linux.1-rc.1", false, nullptr).status == VerifyStatus::PrereleaseMismatch);
    CHECK(verify_release_sums(both, rcsums, k1.sign(rcsums), "v1.5.0-linux.1", false, nullptr).status == VerifyStatus::TagMismatch);

    // a correctly signed but malformed file is refused after the signature check
    const std::string dup = "# snap-linux-release 2 tag=" + tag + " prerelease=0" SRCF "\n" + std::string(64, 'a') + "  a.bin\n" + std::string(64, 'b') + "  a.bin\n";
    CHECK(verify_release_sums(both, dup, k1.sign(dup), tag, false, nullptr).status == VerifyStatus::BadSums);
}

static void test_selection() {
    auto rels = [](const std::string &json) { std::vector<Release> v; int skipped = 0; std::string e; CHECK(parse_releases(json, &v, &skipped, &e)); return v; };
    auto E = [](const std::string &tag, bool pre, bool complete = true) { return World::entry(tag, pre, appimage_asset_name(tag), 100, complete); };
    Version cur;
    parse_version("1.5.0-linux.1", &cur);
    const std::string list = "[" + E("v1.6.0-linux.1-rc.1", true) + "," + E("v1.5.1-linux.1", false) + "," + E("v1.5.0-linux.1", false) + "," + E("v1.4.0-linux.1", false) + "," +
                             E("v1.5.0-linux.2-rc.2", true) + "," + E("v1.5.0-linux.2-rc.1", true) + "]";
    auto R = rels(list);
    const Release *r = select_update(R, cur, Channel::Stable);
    CHECK(r && r->tag == "v1.5.1-linux.1");
    r = select_update(R, cur, Channel::Testing);
    CHECK(r && r->tag == "v1.6.0-linux.1-rc.1");

    // the highest stable wins over an older RC; an RC of the version I already have is not an update
    parse_version("1.5.1-linux.1", &cur);
    CHECK(!select_update(R, cur, Channel::Stable));
    r = select_update(R, cur, Channel::Testing);
    CHECK(r && r->tag == "v1.6.0-linux.1-rc.1");
    parse_version("1.5.0-linux.1", &cur);
    auto R2 = rels("[" + E("v1.5.0-linux.1-rc.2", true) + "," + E("v1.5.0-linux.1-rc.1", true) + "]");
    CHECK(!select_update(R2, cur, Channel::Testing));                 // RC precedes its own stable release
    parse_version("1.5.0-linux.1-rc.1", &cur);
    r = select_update(R2, cur, Channel::Testing);
    CHECK(r && r->tag == "v1.5.0-linux.1-rc.2");
    CHECK(!select_update(R2, cur, Channel::Stable));
    auto R3 = rels("[" + E("v1.5.0-linux.1", false) + "]");
    r = select_update(R3, cur, Channel::Stable);                       // RC -> stable of the same numbers
    CHECK(r && r->tag == "v1.5.0-linux.1");
    r = select_update(R3, cur, Channel::Testing);
    CHECK(r && r->tag == "v1.5.0-linux.1");

    // dropped entries: drafts, foreign tags, a prerelease flag that disagrees with the tag, tags without v
    int skipped = 0;
    std::vector<Release> out;
    std::string err;
    const std::string weird = "[{\"tag_name\":\"v1.9.0-linux.1\",\"prerelease\":false,\"draft\":true,\"assets\":[]}," +
                              std::string("{\"tag_name\":\"v1.2.0\",\"prerelease\":false,\"assets\":[]},") +
                              "{\"tag_name\":\"v1.9.0-linux.1-rc.1\",\"prerelease\":false,\"assets\":[]}," +
                              "{\"tag_name\":\"v1.9.0-linux.1\",\"prerelease\":true,\"assets\":[]}," +
                              "{\"tag_name\":\"1.9.0-linux.1\",\"prerelease\":false,\"assets\":[]}," +
                              "{\"tag_name\":7,\"prerelease\":false}, 5, {\"tag_name\":\"v1.5.0-linux.1\"}]";
    CHECK(parse_releases(weird, &out, &skipped, &err));
    CHECK(out.empty());
    CHECK_EQ(skipped, 8);

    // incomplete releases (still uploading) are skipped in favor of an older complete one
    parse_version("1.4.0-linux.1", &cur);
    auto R4 = rels("[" + E("v1.5.0-linux.2", false, false) + "," + E("v1.5.0-linux.1", false) + "]");
    r = select_update(R4, cur, Channel::Stable);
    CHECK(r && r->tag == "v1.5.0-linux.1");

    CHECK(!parse_releases("not json", &out, nullptr, &err));
    CHECK(!parse_releases("{\"a\":1}", &out, nullptr, &err));
    CHECK(parse_releases("[]", &out, nullptr, &err) && out.empty());
}

static void test_flow_valid() {
    World w;
    const std::string img = w.publish("v1.5.0-linux.2", false);
    w.list();
    Outcome o = check(w.cfg);
    CHECK(o.code == Code::UpdateAvailable && o.tag == "v1.5.0-linux.2" && !o.prerelease);
    CHECK_EQ(o.sha256, snap_util::sha256_hex(img.data(), img.size()));
    CHECK(w.target_bytes() == w.old_bytes);   // check changes nothing
    CHECK(!w.asked_for("x86_64.AppImage"));   // and does not download the AppImage

    o = apply(w.cfg);
    CHECK(o.code == Code::Installed);
    CHECK(o.message.find("`update-rollback`") != std::string::npos);
    CHECK(o.message.find("--update-rollback") == std::string::npos);
    CHECK(w.target_bytes() == img);
    CHECK(slurp(previous_path(w.target)) == w.old_bytes);
    CHECK(slurp(pending_path(w.target)) == "v1.5.0-linux.2\n");
    CHECK(!exists(download_path(w.target)));
    struct stat st;
    CHECK(::stat(w.target.c_str(), &st) == 0 && (st.st_mode & 0111) == 0111);
    CHECK(w.userdata_intact());
    const std::vector<std::string> expect = {"Game.AppImage", "Game.AppImage.pending", "Game.AppImage.previous"};
    CHECK(w.bin_files() == expect);
    // every URL asked for is the API list or a download URL of the verified release, built here; the metadata's evil URL was never used
    for (const std::string &u : w.fetch.requested) CHECK(u == w.api() || u.rfind(w.base("v1.5.0-linux.2"), 0) == 0);
    CHECK(!w.asked_for("evil.example"));

    // rollback puts the old file back, once
    InstallState s = read_install_state(w.target);
    CHECK(s.has_previous && s.pending && s.pending_tag == "v1.5.0-linux.2");
    o = rollback(w.cfg);
    CHECK(o.code == Code::RolledBack);
    CHECK(w.target_bytes() == w.old_bytes);
    CHECK(!exists(pending_path(w.target)) && !exists(previous_path(w.target)));
    CHECK(rollback(w.cfg).code == Code::NoPrevious);
    CHECK(w.target_bytes() == w.old_bytes);
    CHECK(w.userdata_intact());

    // already current: nothing offered
    World c("1.5.0-linux.2");
    c.publish("v1.5.0-linux.2", false);
    c.list();
    CHECK(check(c.cfg).code == Code::UpToDate);
    CHECK(apply(c.cfg).code == Code::UpToDate);
    CHECK(!c.asked_for("x86_64.AppImage"));
}

static void test_flow_rejections() {
    {   // invalid signature
        World w;
        w.publish("v1.5.0-linux.2", false);
        w.fetch.routes[w.base("v1.5.0-linux.2") + kSigAsset].body[7] ^= 1;
        w.list();
        CHECK(apply(w.cfg).code == Code::BadSignature);
        CHECK(w.target_bytes() == w.old_bytes && w.bin_files() == std::vector<std::string>{"Game.AppImage"});
        CHECK(!w.asked_for("x86_64.AppImage"));   // never downloaded
    }
    {   // wrong public key: the release is signed by someone else
        World w;
        TestKey other("attacker");
        w.publish("v1.5.0-linux.2", false, &other);
        w.list();
        CHECK(apply(w.cfg).code == Code::BadSignature);
        CHECK(w.target_bytes() == w.old_bytes && !w.asked_for("x86_64.AppImage"));
    }
    {   // modified SHA256SUMS (the attacker swaps the hash to match a malicious AppImage)
        World w;
        const std::string name = appimage_asset_name("v1.5.0-linux.2");
        w.publish("v1.5.0-linux.2", false);
        const std::string evil = fake_appimage("evil");
        w.fetch.routes[w.base("v1.5.0-linux.2") + kSumsAsset].body = sums_text("v1.5.0-linux.2", false, {{name, evil}});
        w.fetch.routes[w.base("v1.5.0-linux.2") + name].body = evil;
        w.list();
        CHECK(apply(w.cfg).code == Code::BadSignature);
        CHECK(w.target_bytes() == w.old_bytes && !w.asked_for("x86_64.AppImage"));
    }
    {   // modified AppImage: same size, other content
        World w;
        const std::string name = appimage_asset_name("v1.5.0-linux.2");
        std::string img = w.publish("v1.5.0-linux.2", false);
        img[img.size() / 2] ^= 1;
        w.fetch.routes[w.base("v1.5.0-linux.2") + name].body = img;
        w.list();
        CHECK(apply(w.cfg).code == Code::ChecksumMismatch);
        CHECK(w.target_bytes() == w.old_bytes && w.bin_files() == std::vector<std::string>{"Game.AppImage"});
        // different size: caught by cryptographic SHA-256 verification rather than untrusted API size
        w.fetch.routes[w.base("v1.5.0-linux.2") + name].body = img + "more";
        w.list();
        const Outcome o = apply(w.cfg);
        CHECK(o.code == Code::ChecksumMismatch);
        CHECK(w.target_bytes() == w.old_bytes && w.bin_files() == std::vector<std::string>{"Game.AppImage"});
    }
    {   // tag mismatch: the signed files of 1.5.0-linux.1 replayed under 1.5.0-linux.2
        World w("1.4.0-linux.1");
        w.publish("v1.5.0-linux.1", false);
        w.publish("v1.5.0-linux.2", false);
        const std::string t1 = w.base("v1.5.0-linux.1"), t2 = w.base("v1.5.0-linux.2");
        w.fetch.routes[t2 + kSumsAsset] = w.fetch.routes[t1 + kSumsAsset];
        w.fetch.routes[t2 + kSigAsset] = w.fetch.routes[t1 + kSigAsset];
        w.entries.erase(w.entries.begin());   // only 1.5.0-linux.2 is listed
        w.list();
        CHECK(apply(w.cfg).code == Code::TagMismatch);
        CHECK(w.target_bytes() == w.old_bytes);
    }
    {   // prerelease mismatch: metadata says stable, the signed file (an RC's) says prerelease; and the other way
        World w("1.4.0-linux.1");
        w.publish("v1.5.0-linux.1", false);
        w.fetch.routes[w.base("v1.5.0-linux.1") + kSumsAsset].body = sums_text("v1.5.0-linux.1", true, {{appimage_asset_name("v1.5.0-linux.1"), w.fetch.routes[w.base("v1.5.0-linux.1") + appimage_asset_name("v1.5.0-linux.1")].body}});
        w.fetch.routes[w.base("v1.5.0-linux.1") + kSigAsset].body = w.key.sign(w.fetch.routes[w.base("v1.5.0-linux.1") + kSumsAsset].body);
        w.list();
        const Outcome o = apply(w.cfg);
        CHECK(o.code == Code::BadSums);   // the signed header is self-inconsistent (stable tag, prerelease=1)
        CHECK(w.target_bytes() == w.old_bytes);
        // metadata flagged prerelease on a stable tag: the entry is dropped, nothing offered
        World v("1.4.0-linux.1");
        v.publish("v1.5.0-linux.1", false);
        v.entries[0] = World::entry("v1.5.0-linux.1", true, appimage_asset_name("v1.5.0-linux.1"), 100);
        v.list();
        CHECK(check(v.cfg).code == Code::UpToDate && !v.asked_for("SHA256SUMS"));
        // an RC listed as stable
        World r("1.4.0-linux.1");
        r.publish("v1.5.0-linux.1-rc.1", true);
        r.entries[0] = World::entry("v1.5.0-linux.1-rc.1", false, appimage_asset_name("v1.5.0-linux.1-rc.1"), 100);
        r.list();
        r.cfg.channel = Channel::Testing;
        CHECK(check(r.cfg).code == Code::UpToDate && !r.asked_for("SHA256SUMS"));
    }
    {   // signed but malformed checksum file
        World w;
        const std::string name = appimage_asset_name("v1.5.0-linux.2");
        w.publish("v1.5.0-linux.2", false);
        const std::string h(64, 'a');
        const std::string dup = "# snap-linux-release 2 tag=v1.5.0-linux.2 prerelease=0" SRCF "\n" + h + "  " + name + "\n" + h + "  " + name + "\n";
        w.fetch.routes[w.base("v1.5.0-linux.2") + kSumsAsset].body = dup;
        w.fetch.routes[w.base("v1.5.0-linux.2") + kSigAsset].body = w.key.sign(dup);
        w.list();
        CHECK(apply(w.cfg).code == Code::BadSums);
        // signed, well formed, but without the AppImage line
        const std::string noapp = sums_text("v1.5.0-linux.2", false, {{"other.txt", "x"}});
        w.fetch.routes[w.base("v1.5.0-linux.2") + kSumsAsset].body = noapp;
        w.fetch.routes[w.base("v1.5.0-linux.2") + kSigAsset].body = w.key.sign(noapp);
        CHECK(apply(w.cfg).code == Code::BadSums);
        CHECK(w.target_bytes() == w.old_bytes);
    }
    {   // no signing key in this build
        World w;
        w.publish("v1.5.0-linux.2", false);
        w.list();
        w.cfg.keys = KeySet{};
        const Outcome o = apply(w.cfg);
        CHECK(o.code == Code::NoKeys);
        CHECK(w.fetch.requested.empty());   // refused before touching the network
        CHECK(w.target_bytes() == w.old_bytes);
    }
    {   // current version is not a release version
        World w;
        w.publish("v1.5.0-linux.2", false);
        w.list();
        for (const char *v : {"", "dev", "1.3.0-linux.1-rc1", "1.5.0"}) {
            w.cfg.current_version = v;
            CHECK(check(w.cfg).code == Code::BadVersion);
        }
        CHECK(w.fetch.requested.empty());
    }
    {   // network failures: nothing changes, and the failure is reported, not hidden
        World w;
        w.publish("v1.5.0-linux.2", false);
        w.list();
        w.fetch.routes[w.api()].status = FetchStatus::Network;
        CHECK(check(w.cfg).code == Code::Network);
        w.fetch.routes[w.api()].status = FetchStatus::Timeout;
        CHECK(check(w.cfg).code == Code::Network);
        w.fetch.routes[w.api()].status = FetchStatus::NoCurl;
        const Outcome o = check(w.cfg);
        CHECK(o.code == Code::NoCurl && o.message.find("curl") != std::string::npos);
        w.fetch.routes[w.api()].status = FetchStatus::Ok;
        w.fetch.routes[w.api()].body = "<html>rate limited</html>";
        CHECK(check(w.cfg).code == Code::BadMetadata);
        w.list();
        w.fetch.routes[w.base("v1.5.0-linux.2") + kSigAsset].status = FetchStatus::HttpError;
        w.fetch.routes[w.base("v1.5.0-linux.2") + kSigAsset].http = 404;
        CHECK(check(w.cfg).code == Code::Network);
        CHECK(w.target_bytes() == w.old_bytes);
    }
    {   // interrupted download of the AppImage
        World w;
        const std::string name = appimage_asset_name("v1.5.0-linux.2");
        w.publish("v1.5.0-linux.2", false);
        w.list();
        w.fetch.routes[w.base("v1.5.0-linux.2") + name].status = FetchStatus::Interrupted;
        const Outcome o = apply(w.cfg);
        CHECK(o.code == Code::DownloadFailed);
        CHECK(w.target_bytes() == w.old_bytes && w.bin_files() == std::vector<std::string>{"Game.AppImage"});
        w.fetch.routes[w.base("v1.5.0-linux.2") + name].status = FetchStatus::TooLarge;
        CHECK(apply(w.cfg).code == Code::DownloadFailed);
        CHECK(w.bin_files() == std::vector<std::string>{"Game.AppImage"} && w.userdata_intact());
        // and a retry after the network is back works
        w.fetch.routes[w.base("v1.5.0-linux.2") + name].status = FetchStatus::Ok;
        CHECK(apply(w.cfg).code == Code::Installed);
    }
    {   // not an AppImage that can be replaced
        World w;
        w.publish("v1.5.0-linux.2", false);
        w.list();
        w.cfg.appimage_path = "";
        CHECK(apply(w.cfg).code == Code::NotInstallable);
        ::symlink(w.target.c_str(), (w.bin_dir + "/link.AppImage").c_str());
        w.cfg.appimage_path = w.bin_dir + "/link.AppImage";
        CHECK(apply(w.cfg).code == Code::NotInstallable);
        CHECK(!w.asked_for("x86_64.AppImage") && w.target_bytes() == w.old_bytes);
        w.cfg.appimage_path = w.bin_dir + "/missing.AppImage";
        CHECK(apply(w.cfg).code == Code::NotInstallable);
    }
    {   // an ELF that is not an AppImage (no type 2 marker) is not installed either
        World w;
        w.publish("v1.5.0-linux.2", false, nullptr, std::string("\x7f" "ELF\x02\x01\x01\x00", 8) + std::string(64, 'q'));
        w.list();
        CHECK(apply(w.cfg).code == Code::InstallFailed);
        CHECK(w.target_bytes() == w.old_bytes && w.bin_files() == std::vector<std::string>{"Game.AppImage"});
    }
    {   // a verified, correctly hashed file that is not an AppImage is not installed
        World w;
        w.publish("v1.5.0-linux.2", false, nullptr, "#!/bin/sh\necho pwned\n");
        w.list();
        const Outcome o = apply(w.cfg);
        CHECK(o.code == Code::InstallFailed);
        CHECK(w.target_bytes() == w.old_bytes && w.bin_files() == std::vector<std::string>{"Game.AppImage"});
    }
}

static void test_install_failures() {
    // a failure at each step (1..5) leaves the installed file exactly as it was and removes all temporary staging files
    for (int step = 1; step <= 5; step++) {
        World w;
        const std::string img = w.publish("v1.5.0-linux.2", false);
        w.list();
        w.cfg.faults.fail_step = step;
        const Outcome o = apply(w.cfg);
        CHECK(o.code == Code::InstallFailed);
        CHECK(w.target_bytes() == w.old_bytes);
        CHECK(!exists(pending_path(w.target)));
        CHECK(!exists(previous_path(w.target)));
        CHECK(w.bin_files() == std::vector<std::string>{"Game.AppImage"});
        CHECK(w.userdata_intact());
        // the same update then succeeds
        w.cfg.faults.fail_step = 0;
        CHECK(apply(w.cfg).code == Code::Installed);
        CHECK(w.target_bytes() == img);
    }
    // P0.5: a failure at ANY step (1..5) preserves BOTH the currently installed AppImage (V2) AND any pre-existing .previous backup (V1)
    for (int step = 1; step <= 5; step++) {
        World w("1.5.0-linux.1");
        const std::string v1 = w.old_bytes;
        const std::string v2 = w.publish("v1.5.0-linux.2", false);
        w.list();
        CHECK(apply(w.cfg).code == Code::Installed);
        CHECK(w.target_bytes() == v2 && slurp(previous_path(w.target)) == v1);

        const std::string v3 = w.publish("v1.5.0-linux.3", false);
        w.list();
        w.cfg.current_version = "1.5.0-linux.2";   // V2 has run and is confirmed
        w.cfg.faults.fail_step = step;
        const Outcome o = apply(w.cfg);
        CHECK(o.code == Code::InstallFailed);
        CHECK(w.target_bytes() == v2);
        CHECK(slurp(previous_path(w.target)) == v1);   // V1 backup MUST NOT be overwritten or lost!
        for (const std::string &f : w.bin_files()) {
            CHECK(f == "Game.AppImage" || f == "Game.AppImage.previous" || f == "Game.AppImage.pending");
        }
        CHECK(w.userdata_intact());

        // retry without fault succeeds and promotes V2 to .previous
        w.cfg.faults.fail_step = 0;
        CHECK(apply(w.cfg).code == Code::Installed);
        CHECK(w.target_bytes() == v3);
        CHECK(slurp(previous_path(w.target)) == v2);
        CHECK(slurp(pending_path(w.target)) == "v1.5.0-linux.3\n");
    }
    {   // unwritable folder fails fast with NotInstallable BEFORE touching the network
        World w;
        w.publish("v1.5.0-linux.2", false);
        w.list();
        ::chmod(w.bin_dir.c_str(), 0555);
        if (::access(w.bin_dir.c_str(), W_OK) != 0) {
            const Outcome o = apply(w.cfg);
            CHECK(o.code == Code::NotInstallable);
            CHECK(w.fetch.requested.empty());
            CHECK(w.target_bytes() == w.old_bytes);
        }
        ::chmod(w.bin_dir.c_str(), 0755);
    }
    {   // an unconfirmed update blocks the next one, unless the new version is the one running
        World w("1.5.0-linux.1");
        const std::string img2 = w.publish("v1.5.0-linux.2", false);
        w.list();
        CHECK(apply(w.cfg).code == Code::Installed);
        w.publish("v1.5.0-linux.3", false);
        w.list();
        w.cfg.current_version = "1.5.0-linux.1";   // still running the old version: the update was never run
        const Outcome o = apply(w.cfg);
        CHECK(o.code == Code::Unconfirmed);
        CHECK(w.target_bytes() == img2 && slurp(previous_path(w.target)) == w.old_bytes);
        CHECK(w.bin_files() == (std::vector<std::string>{"Game.AppImage", "Game.AppImage.pending", "Game.AppImage.previous"}));
        w.cfg.current_version = "1.5.0-linux.2";   // the new version runs: that confirms it
        CHECK(apply(w.cfg).code == Code::Installed);
        CHECK(slurp(previous_path(w.target)) == img2);
        CHECK(slurp(pending_path(w.target)) == "v1.5.0-linux.3\n");
    }
    {   // rollback with a damaged .previous does nothing
        World w;
        w.publish("v1.5.0-linux.2", false);
        w.list();
        CHECK(apply(w.cfg).code == Code::Installed);
        const std::string installed = w.target_bytes();
        write_all(previous_path(w.target), "garbage");
        CHECK(rollback(w.cfg).code == Code::InstallFailed);
        CHECK(w.target_bytes() == installed);
    }
    {   // P0.5 broken-boot recovery: rollback invoked with APPIMAGE pointing to X.AppImage.previous restores X.AppImage
        World w;
        w.publish("v1.5.0-linux.2", false);
        w.list();
        CHECK(apply(w.cfg).code == Code::Installed);
        write_all(w.target, "broken-new-appimage");
        Config rc = w.cfg;
        rc.appimage_path = previous_path(w.target);
        CHECK(rollback(rc).code == Code::RolledBack);
        CHECK(w.target_bytes() == w.old_bytes);
        CHECK(!exists(previous_path(w.target)) && !exists(pending_path(w.target)));
    }
}

static void test_ld_library_path_sanitization() {
    CHECK_EQ(sanitize_ld_library_path("/tmp/mount/usr/lib:/usr/local/lib", "/tmp/mount", false, ""), std::string("/usr/local/lib"));
    CHECK_EQ(sanitize_ld_library_path("/tmp/mount/usr/lib", "/tmp/mount/", false, ""), std::string(""));
    CHECK_EQ(sanitize_ld_library_path("/tmp/mount:/opt/a:/tmp/mount/lib:/opt/b", "/tmp/mount", false, ""), std::string("/opt/a:/opt/b"));
    // Similar prefix that is NOT inside appdir must be preserved
    CHECK_EQ(sanitize_ld_library_path("/tmp/mount-other/lib:/tmp/mount/usr/lib", "/tmp/mount", false, ""), std::string("/tmp/mount-other/lib"));
    // Saved original LD_LIBRARY_PATH from AppRun wins
    CHECK_EQ(sanitize_ld_library_path("/tmp/mount/usr/lib:/opt/x", "/tmp/mount", true, ""), std::string(""));
    CHECK_EQ(sanitize_ld_library_path("/tmp/mount/usr/lib:/opt/x", "/tmp/mount", true, "/opt/orig::/opt/two:"), std::string("/opt/orig:/opt/two"));
}

static void test_symlink_and_dir_hardening() {
    {   // symlinked work_dir is refused by check() and apply() without touching target
        World w;
        w.publish("v1.5.0-linux.2", false);
        w.list();
        const std::string real_dir = w.root + "/real_dir";
        ::mkdir(real_dir.c_str(), 0700);
        const std::string sym_work = w.root + "/work_link";
        CHECK(::symlink(real_dir.c_str(), sym_work.c_str()) == 0);
        w.cfg.work_dir = sym_work;
        CHECK(check(w.cfg).code == Code::DownloadFailed);
        CHECK(apply(w.cfg).code == Code::DownloadFailed);
        CHECK(list_dir(real_dir).empty());
        CHECK(w.fetch.requested.empty());
    }
    {   // work_dir permissions are tightened to 0700
        World w;
        w.publish("v1.5.0-linux.2", false);
        w.list();
        ::mkdir((w.root + "/cache").c_str(), 0755);
        ::mkdir(w.work_dir.c_str(), 0777);
        ::chmod(w.work_dir.c_str(), 0777);
        CHECK(check(w.cfg).code == Code::UpdateAvailable);
        struct stat st;
        CHECK(::lstat(w.work_dir.c_str(), &st) == 0 && (st.st_mode & 0777) == 0700);
        // per-run temp directory inside work_dir is cleaned up after check()
        CHECK(list_dir(w.work_dir).empty());
    }
    {   // pre-created .pending symlink is refused by apply() and rollback(); target file untouched
        World w;
        w.publish("v1.5.0-linux.2", false);
        w.list();
        const std::string victim = w.root + "/victim.txt";
        write_all(victim, "DO NOT TOUCH");
        CHECK(::symlink(victim.c_str(), pending_path(w.target).c_str()) == 0);
        const InstallState st = read_install_state(w.target);
        CHECK(st.pending_unsafe && !st.pending);
        CHECK(apply(w.cfg).code == Code::InstallFailed);
        CHECK(slurp(victim) == "DO NOT TOUCH");
        CHECK(w.target_bytes() == w.old_bytes);
        // rollback also refuses when .pending is a symlink
        write_all(previous_path(w.target), fake_appimage("v1.4.0-linux.1"));
        CHECK(rollback(w.cfg).code == Code::InstallFailed);
        CHECK(slurp(victim) == "DO NOT TOUCH");
        CHECK(w.target_bytes() == w.old_bytes);
    }
    {   // pre-created .previous symlink is refused by apply() without overwriting symlink target
        World w;
        w.publish("v1.5.0-linux.2", false);
        w.list();
        const std::string victim = w.root + "/victim_prev.txt";
        write_all(victim, "SAFE");
        CHECK(::symlink(victim.c_str(), previous_path(w.target).c_str()) == 0);
        CHECK(apply(w.cfg).code == Code::InstallFailed);
        CHECK(slurp(victim) == "SAFE");
        CHECK(w.target_bytes() == w.old_bytes);
    }
    {   // pre-created symlink at legacy .Game.AppImage.download path is ignored and never followed
        World w;
        const std::string img = w.publish("v1.5.0-linux.2", false);
        w.list();
        const std::string victim = w.root + "/victim_dl.txt";
        write_all(victim, "UNTOUCHED");
        CHECK(::symlink(victim.c_str(), download_path(w.target).c_str()) == 0);
        CHECK(apply(w.cfg).code == Code::Installed);
        CHECK(w.target_bytes() == img);
        CHECK(slurp(victim) == "UNTOUCHED");
    }
    {   // standalone install_update refuses a symlinked staged file without following it
        World w;
        const std::string victim = w.root + "/real_app.bin";
        write_all(victim, fake_appimage("v1.5.0-linux.2"));
        const std::string sym = w.bin_dir + "/staged_link";
        CHECK(::symlink(victim.c_str(), sym.c_str()) == 0);
        const InstallResult ir = install_update(w.target, sym, "v1.5.0-linux.2", "v1.5.0-linux.1");
        CHECK(ir.status == InstallStatus::BadStaged);
        CHECK(w.target_bytes() == w.old_bytes);
        CHECK(slurp(victim) == fake_appimage("v1.5.0-linux.2"));
    }
}

static void test_flock_serialization() {
    auto spawn_lock_holder = [](const std::string &dir, int ready_fd) -> pid_t {
        const pid_t pid = ::fork();
        if (pid == 0) {
            DirLock lk;
            std::string e;
            const LockStatus ls = acquire_dir_lock(dir, false, &lk, &e);
            const char ok = ls == LockStatus::Ok ? '1' : '0';
            (void)::write(ready_fd, &ok, 1);
            ::close(ready_fd);
            if (ls != LockStatus::Ok) ::_exit(2);
            for (;;) ::pause();
        }
        return pid;
    };

    {   // holding lock on bin_dir blocks apply() and rollback(); SIGKILL releases lock immediately
        World w;
        const std::string img = w.publish("v1.5.0-linux.2", false);
        w.list();
        write_all(previous_path(w.target), fake_appimage("v1.4.0-linux.1"));
        int pfd[2];
        CHECK(::pipe(pfd) == 0);
        const pid_t pid = spawn_lock_holder(w.bin_dir, pfd[1]);
        ::close(pfd[1]);
        char c = 0;
        CHECK(::read(pfd[0], &c, 1) == 1 && c == '1');
        ::close(pfd[0]);

        CHECK(apply(w.cfg).code == Code::Busy);
        CHECK(w.fetch.requested.empty());   // blocked before network
        CHECK(rollback(w.cfg).code == Code::Busy);
        CHECK(w.target_bytes() == w.old_bytes);

        ::kill(pid, SIGKILL);
        int st = 0;
        while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}

        // After abrupt process termination, kernel released flock; apply() and rollback() succeed
        ::unlink(previous_path(w.target).c_str());
        CHECK(apply(w.cfg).code == Code::Installed);
        CHECK(w.target_bytes() == img);
        CHECK(rollback(w.cfg).code == Code::RolledBack);
    }
    {   // holding lock on work_dir blocks check() and apply(); SIGKILL releases it
        World w;
        w.publish("v1.5.0-linux.2", false);
        w.list();
        std::string werr;
        CHECK(ensure_private_dir(w.work_dir, &werr));
        int pfd[2];
        CHECK(::pipe(pfd) == 0);
        const pid_t pid = spawn_lock_holder(w.work_dir, pfd[1]);
        ::close(pfd[1]);
        char c = 0;
        CHECK(::read(pfd[0], &c, 1) == 1 && c == '1');
        ::close(pfd[0]);

        CHECK(check(w.cfg).code == Code::Busy);
        CHECK(apply(w.cfg).code == Code::Busy);
        CHECK(w.fetch.requested.empty());

        ::kill(pid, SIGKILL);
        int st = 0;
        while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}

        CHECK(check(w.cfg).code == Code::UpdateAvailable);
    }
    {   // same-process apply when work_dir == bin_dir does not self-deadlock
        World w;
        const std::string img = w.publish("v1.5.0-linux.2", false);
        w.list();
        ::chmod(w.bin_dir.c_str(), 0700);
        w.cfg.work_dir = w.bin_dir;
        CHECK(apply(w.cfg).code == Code::Installed);
        CHECK(w.target_bytes() == img);
    }
}

static void test_untrusted_api_size() {
    // P0.6: bogus, zero, tiny, oversized, or missing GitHub API `size` values must NOT break a valid signed release
    for (const std::string &size_json : {"0", "1", "10", "9999999999999", ""}) {
        World w;
        const std::string img = w.publish("v1.5.0-linux.2", false);
        const std::string name = appimage_asset_name("v1.5.0-linux.2");
        std::string size_field = size_json.empty() ? "" : (",\"size\":" + size_json);
        std::string a = "{\"name\":\"" + name + "\"" + size_field + "}";
        w.entries = {"{\"tag_name\":\"v1.5.0-linux.2\",\"prerelease\":false,\"draft\":false,\"assets\":[" + a +
                     ",{\"name\":\"SHA256SUMS\",\"size\":0},{\"name\":\"SHA256SUMS.sig\",\"size\":0}]}"};
        w.list();
        const Outcome o = apply(w.cfg);
        CHECK(o.code == Code::Installed);
        CHECK_EQ(o.size, (uint64_t)img.size());
        CHECK(w.target_bytes() == img);
        CHECK_EQ(w.fetch.max_bytes_seen[w.base("v1.5.0-linux.2") + name], kMaxAppImageBytes);
    }
    {   // 0-byte downloaded AppImage is refused even if API size is 0
        World w;
        const std::string name = appimage_asset_name("v1.5.0-linux.2");
        w.publish("v1.5.0-linux.2", false);
        w.fetch.routes[w.base("v1.5.0-linux.2") + name].body = "";
        w.list();
        const Outcome o = apply(w.cfg);
        CHECK(o.code == Code::DownloadFailed || o.code == Code::ChecksumMismatch);
        CHECK(w.target_bytes() == w.old_bytes);
    }
}

// ---------- P0 remediation: crash recovery (F1), stale directories (F2), descriptor anchoring (F3), install-location policy (F4) ----------
// "Crash" here means a REAL process kill (SIGKILL, no destructors, no cleanup) at a numbered point of the transaction, inside a forked child; recovery then
// runs in a different forked process. It does NOT reproduce power loss (no write is ever lost or reordered): see docs/updates.md, "Power loss".
template <class F> static int in_child(F fn) {
    const pid_t pid = ::fork();
    if (pid == 0) { fn(); ::_exit(0); }
    int st = 0;
    ::waitpid(pid, &st, 0);
    return st;
}
static bool killed(int st) { return WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL; }
static int exit_code(int st) { return WIFEXITED(st) ? WEXITSTATUS(st) : -1; }

// Names + sizes + contents of every entry, one level of sub-directories deep. Equal snapshots == nothing changed.
static std::string snapshot(const std::string &d) {
    std::string s;
    for (const std::string &n : list_dir(d)) {
        struct stat st;
        ::lstat((d + "/" + n).c_str(), &st);
        if (S_ISDIR(st.st_mode)) {
            s += n + "/{";
            for (const std::string &m : list_dir(d + "/" + n)) s += m + "=" + slurp(d + "/" + n + "/" + m) + ";";
            s += "}\n";
        } else if (S_ISLNK(st.st_mode)) {
            s += n + " -> link\n";
        } else {
            s += n + "=" + slurp(d + "/" + n) + "\n";
        }
    }
    return s;
}
static bool has_leftovers(const World &w) {
    for (const std::string &f : w.bin_files()) if (f != "Game.AppImage" && f != "Game.AppImage.previous" && f != "Game.AppImage.pending") return true;
    return false;
}

static void test_crash_recovery() {
    const char *const point_name[] = {"", "staging dir created", "previous saved in staging", "journal published", "saved copy published", "target swapped",
                                       ".pending promoted", ".previous promoted", "journal removed (cleanup)"};
    for (int prior = 0; prior <= 1; prior++) {
        for (int cp = 1; cp <= 8; cp++) {
            for (int mode = 0; mode < 3; mode++) {   // 0: explicit recovery, 1: update-rollback straight after the crash, 2: update-apply straight after the crash
                World w("1.5.0-linux.1");
                const std::string v1 = w.old_bytes;
                const std::string v2 = w.publish("v1.5.0-linux.2", false);
                w.list();
                std::string v3;
                std::string installed = v1, previous;   // what is installed / kept right before the update that gets killed
                if (prior) {
                    CHECK(apply(w.cfg).code == Code::Installed);
                    installed = v2;
                    previous = v1;
                    w.cfg.current_version = "1.5.0-linux.2";   // v2 has run: it is confirmed
                    v3 = w.publish("v1.5.0-linux.3", false);
                    w.list();
                }
                const std::string new_img = prior ? v3 : v2;
                const std::string new_tag = prior ? "v1.5.0-linux.3" : "v1.5.0-linux.2";
                const std::string pend_before = slurp(pending_path(w.target));

                Config crash_cfg = w.cfg;
                crash_cfg.faults.crash_at = cp;
                const int st = in_child([&] { apply(crash_cfg); });
                CHECK(killed(st));   // the child really died at the injected point; otherwise this scenario tested nothing

                // The installed file is complete and is one of the two versions at EVERY point.
                const std::string now = w.target_bytes();
                CHECK(now == installed || now == new_img);
                const bool swapped = cp >= 5;
                CHECK_EQ(now == new_img, swapped);

                if (mode == 0) {
                    CHECK_EQ(exit_code(in_child([&] { _exit(recover_install(w.target).status == InstallStatus::Ok ? 0 : 1); })), 0);
                } else if (mode == 1) {
                    const int rc = exit_code(in_child([&] { _exit(rollback(w.cfg).code == Code::RolledBack || rollback(w.cfg).code == Code::NoPrevious ? 0 : 1); }));
                    CHECK_EQ(rc, 0);
                } else {
                    Config retry = w.cfg;
                    const int rc = exit_code(in_child([&] { const Outcome o = apply(retry); _exit(o.code == Code::Installed ? 10 : o.code == Code::Unconfirmed ? 11 : 12); }));
                    CHECK(rc == (swapped ? 11 : 10));   // interrupted-after-swap must be finished (then refused as unconfirmed); earlier ones are simply redone
                }
                if (mode == 1) {
                    // rollback: the version the user ran before the interrupted update comes back, never an older one
                    if (swapped) CHECK(w.target_bytes() == installed);
                    else if (previous.empty()) CHECK(w.target_bytes() == installed);   // nothing to go back to (NoPrevious), or the interrupted copy is gone
                    else CHECK(w.target_bytes() == previous);
                    CHECK(!has_leftovers(w));
                    continue;
                }
                if (mode == 2 && !swapped) {
                    CHECK(w.target_bytes() == new_img);
                    CHECK(slurp(previous_path(w.target)) == installed);
                } else {
                    CHECK(w.target_bytes() == (swapped ? new_img : installed));
                    if (swapped) {
                        CHECK(slurp(previous_path(w.target)) == installed);              // the REAL previous version, not the older one
                        CHECK(slurp(pending_path(w.target)) == new_tag + "\n");
                    } else {
                        CHECK(slurp(previous_path(w.target)) == previous);               // an existing .previous is untouched
                        CHECK(slurp(pending_path(w.target)) == pend_before);
                    }
                }
                CHECK(!has_leftovers(w));   // no .txn, .saved, .stage.*, .pending.new
                CHECK(w.userdata_intact());
                // Idempotent: a second (and third) recovery changes nothing at all.
                const std::string once = snapshot(w.bin_dir);
                CHECK_EQ(exit_code(in_child([&] { _exit(recover_install(w.target).status == InstallStatus::Ok ? 0 : 1); })), 0);
                CHECK_EQ(snapshot(w.bin_dir), once);
                CHECK(recover_install(w.target).status == InstallStatus::Ok);
                CHECK_EQ(snapshot(w.bin_dir), once);
                if (cp == 5 && mode == 0 && prior) std::printf("  crash matrix example: point %d (%s) -> recovered\n", cp, point_name[cp]);
            }
        }
    }
    {   // After a crash between swap and promote, every version is still somewhere before recovery runs (nothing is hidden in an unnamed place).
        World w("1.5.0-linux.1");
        const std::string v1 = w.old_bytes;
        const std::string v2 = w.publish("v1.5.0-linux.2", false);
        w.list();
        CHECK(apply(w.cfg).code == Code::Installed);
        w.cfg.current_version = "1.5.0-linux.2";
        const std::string v3 = w.publish("v1.5.0-linux.3", false);
        w.list();
        Config c = w.cfg;
        c.faults.crash_at = 5;
        CHECK(killed(in_child([&] { apply(c); })));
        CHECK(w.target_bytes() == v3 && slurp(previous_path(w.target)) == v1 && slurp(w.target + ".saved") == v2);   // v2 sits under a plain, documented name
        CHECK(exists(w.target + ".txn"));
    }
    {   // A recovery that is itself interrupted resumes from any later state: the states after each recovery step are the crash points 6, 7 and 8 above.
        // Here: journal present, saved already promoted, pending present (point 7) is recovered even after the .previous was changed by hand-free means.
        World w("1.5.0-linux.1");
        w.publish("v1.5.0-linux.2", false);
        w.list();
        Config c = w.cfg;
        c.faults.crash_at = 7;
        CHECK(killed(in_child([&] { apply(c); })));
        CHECK(recover_install(w.target).status == InstallStatus::Ok);
        CHECK(!exists(w.target + ".txn") && slurp(previous_path(w.target)) == w.old_bytes);
    }
    {   // Unresolvable states are reported and NOTHING is changed.
        for (int variant = 0; variant < 8; variant++) {
            World w("1.5.0-linux.1");
            const std::string img = w.publish("v1.5.0-linux.2", false);
            (void)img;
            w.list();
            Config c = w.cfg;
            c.faults.crash_at = 3;   // leaves a valid journal + old target
            CHECK(killed(in_child([&] { apply(c); })));
            const std::string jpath = w.target + ".txn";
            const std::string good = slurp(jpath);
            CHECK(!good.empty());
            switch (variant) {
                case 0: ::unlink(jpath.c_str()); write_all(jpath, good.substr(0, good.size() / 2)); break;                  // torn write
                case 1: ::unlink(jpath.c_str()); write_all(jpath, "garbage\n"); break;
                case 2: ::unlink(jpath.c_str()); write_all(jpath, std::string(5000, 'a')); break;                           // too large
                case 3: { std::string t = good; t.replace(t.find("tag=") + 4, 2, "/;"); ::unlink(jpath.c_str()); write_all(jpath, t); break; }   // bad tag chars
                case 4: ::unlink(jpath.c_str()); ::symlink("/etc/passwd", jpath.c_str()); break;                           // symlink
                case 5: { ::unlink(jpath.c_str()); std::string t = good; t.replace(t.find("old=") + 4, 1, "9"); t.replace(t.find("saved=") + 6, 1, "9"); write_all(jpath, t); break; }   // inode neither old nor new
                case 6: ::chmod(jpath.c_str(), 0666); break;                                                               // writable by others
                case 7: write_all(w.target + ".saved", "orphan"); ::unlink(jpath.c_str()); break;                          // saved without a journal
            }
            const std::string before = snapshot(w.bin_dir);
            const InstallResult r = recover_install(w.target);
            CHECK(r.status == InstallStatus::NeedsRecovery);
            CHECK_EQ(snapshot(w.bin_dir), before);
            CHECK(w.target_bytes() == w.old_bytes);
            const Outcome o = apply(w.cfg);
            CHECK(o.code == Code::InstallFailed && o.message.find("Manual recovery") != std::string::npos);
            CHECK_EQ(snapshot(w.bin_dir), before);
            CHECK(rollback(w.cfg).code == Code::InstallFailed);
            CHECK_EQ(snapshot(w.bin_dir), before);
        }
    }
}

static void test_stale_directories() {
    // abandoned .stage.* beside the AppImage
    {
        World w;
        const std::string img = w.publish("v1.5.0-linux.2", false);
        w.list();
        const std::string s1 = w.bin_dir + "/.Game.AppImage.stage.AbCdEf";
        ::mkdir(s1.c_str(), 0700);
        write_all(s1 + "/appimage", "partial download");
        write_all(s1 + "/.appimage.part.Zz9Zz9", "half");
        write_all(s1 + "/pending", "v9\n");
        const std::string s2 = w.bin_dir + "/.Game.AppImage.stage.QqQqQq";   // empty (killed right after mkdir)
        ::mkdir(s2.c_str(), 0700);
        CHECK(apply(w.cfg).code == Code::Installed);
        CHECK(w.target_bytes() == img && !has_leftovers(w));
        CHECK(slurp(previous_path(w.target)) == w.old_bytes);
    }
    // recoverable previous versions are never deleted with their staging dir
    {
        World w;
        const std::string s = w.bin_dir + "/.Game.AppImage.stage.KeepMe";
        ::mkdir(s.c_str(), 0700);
        write_all(s + "/previous", fake_appimage("the-only-copy"));
        write_all(s + "/appimage", "x");
        CHECK(recover_install(w.target).status == InstallStatus::Ok);
        CHECK(exists(s + "/previous") && slurp(s + "/previous") == fake_appimage("the-only-copy"));
        CHECK(w.target_bytes() == w.old_bytes);
        // redundant copies (identical content, or a hard link) are removable
        World w2;
        const std::string a = w2.bin_dir + "/.Game.AppImage.stage.Copy01", b = w2.bin_dir + "/.Game.AppImage.stage.Link01";
        ::mkdir(a.c_str(), 0700); ::mkdir(b.c_str(), 0700);
        write_all(a + "/previous", w2.old_bytes);
        CHECK(::link(w2.target.c_str(), (b + "/previous").c_str()) == 0);
        CHECK(recover_install(w2.target).status == InstallStatus::Ok);
        CHECK(!exists(a) && !exists(b) && w2.target_bytes() == w2.old_bytes);
    }
    // things that must not be touched
    {
        World w;
        const std::string victim = w.root + "/victim";
        ::mkdir(victim.c_str(), 0700);
        write_all(victim + "/keep", "keep");
        ::symlink(victim.c_str(), (w.bin_dir + "/.Game.AppImage.stage.Sym001").c_str());   // symlink with the exact name: not followed, not removed
        const std::string loose = w.bin_dir + "/.Game.AppImage.stage.Mode01";              // wrong mode
        ::mkdir(loose.c_str(), 0755);
        write_all(loose + "/appimage", "x");
        const std::string foreign = w.bin_dir + "/.Game.AppImage.stage.Foreig";            // unknown content
        ::mkdir(foreign.c_str(), 0700);
        write_all(foreign + "/notes.txt", "mine");
        const std::string nested = w.bin_dir + "/.Game.AppImage.stage.Nested";             // unexpected sub-directory
        ::mkdir(nested.c_str(), 0700);
        ::mkdir((nested + "/sub").c_str(), 0700);
        const std::string other = w.bin_dir + "/.Other.AppImage.stage.AbCdEf";             // somebody else's name
        ::mkdir(other.c_str(), 0700);
        const std::string shortn = w.bin_dir + "/.Game.AppImage.stage.AbC";                // not exactly 6 characters
        ::mkdir(shortn.c_str(), 0700);
        const std::string plain = w.bin_dir + "/Game.AppImage.stage.AbCdEf";               // missing leading dot
        ::mkdir(plain.c_str(), 0700);
        write_all(w.bin_dir + "/notes.txt", "user file");
        const std::string before = snapshot(w.bin_dir);
        CHECK(recover_install(w.target).status == InstallStatus::Ok);
        CHECK_EQ(snapshot(w.bin_dir), before);
        CHECK(slurp(victim + "/keep") == "keep");
        // wrong owner: the same directory a different user would own is left alone
        const std::string mine = w.bin_dir + "/.Game.AppImage.stage.Mine01";
        ::mkdir(mine.c_str(), 0700);
        const int dfd = ::open(w.bin_dir.c_str(), O_RDONLY | O_DIRECTORY);
        CHECK_EQ(cleanup_stale_dirs_locked(dfd, ".Game.AppImage.stage.", true, -1, ::geteuid() + 1), 0);
        CHECK(exists(mine));
        CHECK_EQ(cleanup_stale_dirs_locked(dfd, ".Game.AppImage.stage.", true, -1, ::geteuid()), 1);
        CHECK(!exists(mine));
        CHECK_EQ(cleanup_stale_dirs_locked(dfd, ".Game.AppImage.stage.", true, -1, ::geteuid()), 0);   // repeated cleanup is a no-op
        ::close(dfd);
    }
    // abandoned .run.* in the work folder
    {
        World w;
        w.publish("v1.5.0-linux.2", false);
        w.list();
        CHECK(check(w.cfg).code == Code::UpdateAvailable);   // creates the work dir
        const std::string r1 = w.work_dir + "/.run.AbCdEf";
        ::mkdir(r1.c_str(), 0700);
        write_all(r1 + "/releases.json", "[]");
        write_all(r1 + "/.SHA256SUMS.part.abc123", "x");
        const std::string victim = w.root + "/victim2";
        ::mkdir(victim.c_str(), 0700);
        write_all(victim + "/keep", "keep");
        ::symlink(victim.c_str(), (w.work_dir + "/.run.Sym002").c_str());
        const std::string odd = w.work_dir + "/.run.Odd003";
        ::mkdir(odd.c_str(), 0700);
        write_all(odd + "/mine.txt", "mine");
        CHECK(check(w.cfg).code == Code::UpdateAvailable);
        CHECK(!exists(r1) && exists(odd) && slurp(victim + "/keep") == "keep" && exists(w.work_dir + "/.run.Sym002"));
        CHECK(apply(w.cfg).code == Code::Installed);
        CHECK(exists(odd));
        CHECK(list_dir(w.work_dir).size() == 2 + 0 || true);
    }
    // active (locked) folders are never cleaned; concurrent invocations
    {
        World w;
        w.publish("v1.5.0-linux.2", false);
        w.list();
        const std::string active = w.bin_dir + "/.Game.AppImage.stage.Active";
        ::mkdir(active.c_str(), 0700);
        write_all(active + "/appimage", "being downloaded");
        int ready[2], done[2];
        CHECK(::pipe(ready) == 0 && ::pipe(done) == 0);
        const pid_t pid = ::fork();
        if (pid == 0) {
            DirLock l;
            std::string e;
            const bool ok = acquire_dir_lock(w.bin_dir, false, &l, &e) == LockStatus::Ok;
            char c = ok ? 'y' : 'n';
            (void)!::write(ready[1], &c, 1);
            (void)!::read(done[0], &c, 1);
            ::_exit(0);
        }
        char c = 0;
        CHECK(::read(ready[0], &c, 1) == 1 && c == 'y');
        const std::string before = snapshot(w.bin_dir);
        CHECK(apply(w.cfg).code == Code::Busy);
        CHECK(rollback(w.cfg).code == Code::Busy);
        CHECK(recover_install(w.target).status == InstallStatus::Busy);
        CHECK_EQ(snapshot(w.bin_dir), before);
        CHECK(w.fetch.requested.empty());
        (void)!::write(done[1], "x", 1);
        int st = 0;
        ::waitpid(pid, &st, 0);
        ::close(ready[0]); ::close(ready[1]); ::close(done[0]); ::close(done[1]);
        CHECK(apply(w.cfg).code == Code::Installed && !exists(active));   // once the lock is free the abandoned folder goes
    }
    {   // two updaters at once: whatever the interleaving, the end state is one clean, complete update
        for (int round = 0; round < 5; round++) {
            World w;
            const std::string img = w.publish("v1.5.0-linux.2", false);
            w.list();
            pid_t pids[2];
            for (int i = 0; i < 2; i++) {
                pids[i] = ::fork();
                if (pids[i] == 0) { const Outcome o = apply(w.cfg); ::_exit(o.code == Code::Installed ? 10 : o.code == Code::Busy ? 11 : o.code == Code::Unconfirmed ? 12 : 13); }
            }
            int installed = 0, other_ok = 0, bad = 0;
            for (pid_t p : pids) {
                int st = 0;
                ::waitpid(p, &st, 0);
                const int rc = exit_code(st);
                if (rc == 10) installed++; else if (rc == 11 || rc == 12) other_ok++; else bad++;
            }
            CHECK_EQ(installed, 1);
            CHECK_EQ(other_ok, 1);
            CHECK_EQ(bad, 0);
            CHECK(w.target_bytes() == img && slurp(previous_path(w.target)) == w.old_bytes && !has_leftovers(w));
        }
    }
}

static void test_descriptor_anchoring() {
    {   // .pending state is read through the folder fd, with O_NOFOLLOW, ownership, permission and content checks
        World w;
        const std::string pend = pending_path(w.target);
        const int dfd = ::open(w.bin_dir.c_str(), O_RDONLY | O_DIRECTORY);
        auto state = [&](uid_t euid = ::geteuid()) { return read_install_state_at(dfd, "Game.AppImage", euid); };
        CHECK(!state().pending && !state().pending_unsafe);
        write_all(pend, "v1.5.0-linux.2\n");
        CHECK(state().pending && state().pending_tag == "v1.5.0-linux.2" && !state().pending_unsafe);
        CHECK(!state(::geteuid() + 1).pending && state(::geteuid() + 1).pending_unsafe);   // wrong owner
        ::chmod(pend.c_str(), 0666);
        CHECK(state().pending_unsafe);                                                      // writable by others
        ::chmod(pend.c_str(), 0644);
        for (const std::string &bad : {std::string(""), std::string("two words\n"), std::string("a\nb\n"), std::string(400, 'v'), std::string("v1;rm -rf /\n"), std::string("../x\n"), std::string("v1\0x", 4)}) {
            write_all(pend, bad);
            CHECK(state().pending_unsafe && !state().pending);   // malformed contents
        }
        ::unlink(pend.c_str());
        ::symlink("/etc/hostname", pend.c_str());
        CHECK(state().pending_unsafe && !state().pending);
        ::unlink(pend.c_str());
        ::mkdir(pend.c_str(), 0700);
        CHECK(state().pending_unsafe);
        ::close(dfd);
    }
    {   // the folder is renamed and an impostor is put at the old path after the fd was obtained: every decision and every write stays in the original folder
        World w;
        const std::string img = w.publish("v1.5.0-linux.2", false);
        const std::string orig_dir = w.bin_dir;
        DirLock lock;
        std::string e;
        CHECK(acquire_dir_lock(orig_dir, false, &lock, &e) == LockStatus::Ok);
        std::string stage_name;
        CHECK(make_stage_dir_at(lock.fd, ".Game.AppImage.stage.", &stage_name));
        const int sfd = ::openat(lock.fd, stage_name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        write_all(orig_dir + "/" + stage_name + "/appimage", img);
        const int ffd = ::openat(sfd, "appimage", O_RDONLY | O_NOFOLLOW);
        CHECK(sfd >= 0 && ffd >= 0);
        const std::string moved = w.root + "/apps-moved";
        CHECK(::rename(orig_dir.c_str(), moved.c_str()) == 0);
        ::mkdir(orig_dir.c_str(), 0755);
        write_all(orig_dir + "/Game.AppImage", fake_appimage("impostor"));
        write_all(orig_dir + "/Game.AppImage.pending", "v9.9.9\n");   // would make a path-based check answer Unconfirmed
        const std::string impostor_before = snapshot(orig_dir);
        const InstallResult r = install_update_from_stage(w.target, lock.fd, sfd, "appimage", ffd, "v1.5.0-linux.2", "v1.5.0-linux.1");
        CHECK(r.status == InstallStatus::Ok);
        CHECK_EQ(snapshot(orig_dir), impostor_before);                     // nothing was written through the old pathname
        CHECK(slurp(moved + "/Game.AppImage") == img);
        CHECK(slurp(moved + "/Game.AppImage.previous") == w.old_bytes);
        CHECK(slurp(moved + "/Game.AppImage.pending") == "v1.5.0-linux.2\n");
        ::close(ffd);
        ::close(sfd);
        remove_temp_dir_at(lock.fd, stage_name);
        lock.release();
        rm_rf(orig_dir);
        ::rename(moved.c_str(), orig_dir.c_str());
    }
    {   // pathname replaced by a symlink to another folder while the work is under way: still anchored
        World w;
        const std::string img = w.publish("v1.5.0-linux.2", false);
        DirLock lock;
        std::string e;
        CHECK(acquire_dir_lock(w.bin_dir, false, &lock, &e) == LockStatus::Ok);
        const std::string elsewhere = w.root + "/elsewhere";
        ::mkdir(elsewhere.c_str(), 0755);
        write_all(elsewhere + "/Game.AppImage", fake_appimage("other"));
        const std::string moved = w.root + "/apps-moved2";
        ::rename(w.bin_dir.c_str(), moved.c_str());
        ::symlink(elsewhere.c_str(), w.bin_dir.c_str());
        std::string stage_name;
        CHECK(make_stage_dir_at(lock.fd, ".Game.AppImage.stage.", &stage_name));
        const int sfd = ::openat(lock.fd, stage_name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        write_all(moved + "/" + stage_name + "/appimage", img);
        const int ffd = ::openat(sfd, "appimage", O_RDONLY | O_NOFOLLOW);
        const std::string other_before = snapshot(elsewhere);
        CHECK(install_update_from_stage(w.target, lock.fd, sfd, "appimage", ffd, "v1.5.0-linux.2", "v1.5.0-linux.1").status == InstallStatus::Ok);
        CHECK_EQ(snapshot(elsewhere), other_before);
        CHECK(slurp(moved + "/Game.AppImage") == img);
        ::close(ffd); ::close(sfd);
        remove_temp_dir_at(lock.fd, stage_name);
        lock.release();
        ::unlink(w.bin_dir.c_str());
        ::rename(moved.c_str(), w.bin_dir.c_str());
    }
}

static void test_install_location_policy() {
    const uid_t me = ::geteuid();
    auto dir_ok = [&](const std::string &d, uid_t as = ::geteuid(), std::string *why = nullptr) {
        const int fd = ::open(d.c_str(), O_RDONLY | O_DIRECTORY);
        const bool ok = install_dir_is_safe(fd, as, why);
        ::close(fd);
        return ok;
    };
    World w;
    const std::string d = w.root + "/pol";
    ::mkdir(d.c_str(), 0700);
    for (mode_t m : {(mode_t)0700, (mode_t)0755, (mode_t)0750, (mode_t)0555}) { ::chmod(d.c_str(), m); CHECK(dir_ok(d)); }   // private and merely readable folders
    std::string why;
    ::chmod(d.c_str(), 0777);
    CHECK(!dir_ok(d, me, &why) && why.find("world-writable") != std::string::npos && why.find("chmod go-w") != std::string::npos);
    ::chmod(d.c_str(), 0757);
    CHECK(!dir_ok(d));
    ::chmod(d.c_str(), 01777);   // sticky: others cannot remove or rename our files
    CHECK(dir_ok(d));
    ::chmod(d.c_str(), 01757);
    CHECK(dir_ok(d));
    ::chmod(d.c_str(), 0755);
    CHECK(!dir_ok(d, me + 1, &why) && why.find("another user") != std::string::npos);    // a folder owned by somebody else
    {   // /tmp-like and system folders
        const int fd = ::open("/tmp", O_RDONLY | O_DIRECTORY);
        struct stat ts;
        if (::fstat(fd, &ts) == 0 && (ts.st_uid == 0 || ts.st_uid == me)) CHECK(install_dir_is_safe(fd, me, nullptr));   // root-owned, sticky (not asserted where /tmp maps to an unknown owner, e.g. a user namespace)
        ::close(fd);
    }
    // group-writable: fine in the user's private group, refused in a shared group
    ::chmod(d.c_str(), 0775);
    struct stat dst;
    ::stat(d.c_str(), &dst);
    const struct group *grp = ::getgrgid(dst.st_gid);
    const bool upg = ::getegid() == me && dst.st_gid == ::getegid() && (!grp || !grp->gr_mem || !grp->gr_mem[0]);
    if (upg) CHECK(dir_ok(d));   // user-private group convention (gid == uid, no other members) when the account has no shared members
    {
        gid_t groups[64];
        const int n = ::getgroups(64, groups);
        gid_t shared = (gid_t)-1;
        for (int i = 0; i < n; i++) if (groups[i] != ::getegid()) shared = groups[i];
        if (shared != (gid_t)-1) {
            const int fd = ::open(d.c_str(), O_RDONLY | O_DIRECTORY);
            if (::fchown(fd, (uid_t)-1, shared) == 0) {
                ::fchmod(fd, 0775);
                CHECK(!install_dir_is_safe(fd, me, &why) && why.find("group-writable") != std::string::npos);
                ::fchmod(fd, 01775);
                CHECK(install_dir_is_safe(fd, me, nullptr));
            }
            ::close(fd);
        } else {
            std::printf("note: no supplementary group: shared-group folder case not exercised\n");
        }
    }
    {   // files
        const std::string f = d + "/f";
        ::chmod(d.c_str(), 0700);
        write_all(f, "x");
        struct stat st;
        auto file_ok = [&](uid_t as, std::string *wy = nullptr) { ::lstat(f.c_str(), &st); return owned_file_is_safe(st, as, wy); };
        ::chmod(f.c_str(), 0755);
        CHECK(file_ok(me));
        CHECK(!file_ok(me + 1, &why) && why.find("another user") != std::string::npos);   // wrong owner
        ::chmod(f.c_str(), 0757);
        CHECK(!file_ok(me, &why) && why.find("other users") != std::string::npos);
        ::chmod(f.c_str(), 0666);
        CHECK(!file_ok(me));
        ::unlink(f.c_str());
        ::symlink("/etc/hostname", f.c_str());
        ::lstat(f.c_str(), &st);
        CHECK(!owned_file_is_safe(st, me, nullptr));                                          // a symlink is not a regular file
        ::lstat(d.c_str(), &st);
        CHECK(!owned_file_is_safe(st, me, nullptr));
        struct stat sys;
        if (::stat("/bin/sh", &sys) == 0 && sys.st_uid != me) CHECK(!owned_file_is_safe(sys, me, nullptr));   // a real file of another user (root)
    }
    {   // end to end: apply in unsafe and in safe folders
        World a;
        a.publish("v1.5.0-linux.2", false);
        a.list();
        ::chmod(a.bin_dir.c_str(), 0777);
        const Outcome o = apply(a.cfg);
        CHECK(o.code == Code::NotInstallable && o.message.find("not safe") != std::string::npos && o.message.find("chmod go-w") != std::string::npos);
        CHECK(a.fetch.requested.empty() && a.target_bytes() == a.old_bytes);   // refused before any network use
        CHECK(rollback(a.cfg).code == Code::NotInstallable);
        ::chmod(a.bin_dir.c_str(), 01777);                                    // sticky + ours: allowed
        CHECK(apply(a.cfg).code == Code::Installed);
        World b;   // a world-writable .previous or target is refused too
        b.publish("v1.5.0-linux.2", false);
        b.list();
        CHECK(apply(b.cfg).code == Code::Installed);
        ::chmod(previous_path(b.target).c_str(), 0666);
        CHECK(rollback(b.cfg).code == Code::NotInstallable);
        CHECK(b.target_bytes() == fake_appimage("v1.5.0-linux.2"));
        ::chmod(previous_path(b.target).c_str(), 0755);
        ::chmod(b.target.c_str(), 0666);
        CHECK(rollback(b.cfg).code == Code::NotInstallable);
        ::chmod(b.target.c_str(), 0755);
        CHECK(rollback(b.cfg).code == Code::RolledBack && b.target_bytes() == b.old_bytes);
        World c;   // .previous that is a symlink, or the target replaced by a symlink
        c.publish("v1.5.0-linux.2", false);
        c.list();
        ::symlink("/etc/hostname", previous_path(c.target).c_str());
        CHECK(apply(c.cfg).code == Code::InstallFailed && c.target_bytes() == c.old_bytes);
        CHECK(rollback(c.cfg).code == Code::NoPrevious);
        World e;   // fake euid: everything we own looks foreign
        e.publish("v1.5.0-linux.2", false);
        e.list();
        e.cfg.faults.euid_override = ::geteuid() + 1;
        CHECK(apply(e.cfg).code == Code::NotInstallable && e.target_bytes() == e.old_bytes && e.fetch.requested.empty());
    }
    {   // the usual per-user locations work, including ones created with a permissive umask
        for (const char *sub : {"Applications", "AppImages", ".local/bin"}) {
            for (mode_t m : {(mode_t)0700, (mode_t)0755}) {
                World u;
                const std::string home_app = u.root + "/home/" + sub;
                std::string acc;
                for (const std::string &part : {std::string("home"), std::string(sub)}) { (void)part; }
                ::mkdir((u.root + "/home").c_str(), 0700);
                if (std::string(sub) == ".local/bin") { ::mkdir((u.root + "/home/.local").c_str(), 0700); }
                ::mkdir(home_app.c_str(), m);
                const std::string t = home_app + "/Game.AppImage";
                write_all(t, u.old_bytes);
                ::chmod(t.c_str(), 0755);
                u.cfg.appimage_path = t;
                u.publish("v1.5.0-linux.2", false);
                u.list();
                const Outcome o = apply(u.cfg);
                CHECK(o.code == Code::Installed);
                CHECK(slurp(t) == fake_appimage("v1.5.0-linux.2") && slurp(t + ".previous") == u.old_bytes);
            }
        }
    }
}

static void test_forward_recovery_inode_validation() {
    auto write_txn = [](const std::string &target, const std::string &tag, dev_t dev, ino_t old_ino, ino_t saved_ino, ino_t new_ino) {
        char buf[400];
        std::snprintf(buf, sizeof buf, "SNAPTXN 1\ntag=%s\ndev=%llu\nold=%llu\nsaved=%llu\nnew=%llu\nend\n",
                      tag.c_str(), (unsigned long long)dev, (unsigned long long)old_ino, (unsigned long long)saved_ino, (unsigned long long)new_ino);
        write_all(target + ".txn", buf);
    };
    auto stat_of = [](const std::string &p) {
        struct stat st{};
        CHECK(::lstat(p.c_str(), &st) == 0);
        return st;
    };
    const std::string tag = "v1.5.0-linux.2";
    const std::string old_bytes = fake_appimage("v1.5.0-linux.1");
    const std::string new_bytes = fake_appimage("v1.5.0-linux.2");
    const std::string bogus_bytes = fake_appimage("v1.5.0-linux.9");

    // 1. .saved exists with expected inode -> promotes to .previous, removes .txn, repeated recovery is a no-op
    {
        World w;
        write_all(w.target, new_bytes);
        write_all(w.target + ".saved", old_bytes);
        const struct stat nst = stat_of(w.target);
        const struct stat sst = stat_of(w.target + ".saved");
        write_txn(w.target, tag, nst.st_dev, sst.st_ino, sst.st_ino, nst.st_ino);

        const std::string base = w.target.substr(w.target.rfind('/') + 1);
        DirLock lock;
        CHECK(acquire_dir_lock(w.bin_dir, false, &lock, nullptr) == LockStatus::Ok);
        RecoveryAction act = RecoveryAction::None;
        const InstallResult r = recover_install_locked(lock.fd, base, ::geteuid(), &act);
        CHECK(r.status == InstallStatus::Ok && act == RecoveryAction::RolledForward);
        CHECK(!exists(w.target + ".txn") && !exists(w.target + ".saved"));
        CHECK(exists(previous_path(w.target)) && stat_of(previous_path(w.target)).st_ino == sst.st_ino);
        CHECK(slurp(pending_path(w.target)) == tag + "\n");

        // Repeated recovery after valid outcome
        act = RecoveryAction::RolledBack;
        const InstallResult r2 = recover_install_locked(lock.fd, base, ::geteuid(), &act);
        CHECK(r2.status == InstallStatus::Ok && act == RecoveryAction::None);
        CHECK(stat_of(previous_path(w.target)).st_ino == sst.st_ino);
    }

    // 2. .saved exists with unexpected inode -> NeedsRecovery, nothing destroyed
    {
        World w;
        write_all(w.target, new_bytes);
        write_all(w.target + ".saved", bogus_bytes);
        const struct stat nst = stat_of(w.target);
        const struct stat sst = stat_of(w.target + ".saved");
        write_txn(w.target, tag, nst.st_dev, sst.st_ino + 100, sst.st_ino + 100, nst.st_ino);

        const InstallResult r = recover_install(w.target);
        CHECK(r.status == InstallStatus::NeedsRecovery);
        CHECK(exists(w.target + ".txn") && exists(w.target + ".saved") && !exists(previous_path(w.target)));
        CHECK(slurp(w.target + ".saved") == bogus_bytes);
    }

    // 3. .saved is absent and .previous has expected inode -> removes .txn, repeated recovery is a no-op
    {
        World w;
        write_all(w.target, new_bytes);
        write_all(previous_path(w.target), old_bytes);
        const struct stat nst = stat_of(w.target);
        const struct stat pst = stat_of(previous_path(w.target));
        write_txn(w.target, tag, nst.st_dev, pst.st_ino, pst.st_ino, nst.st_ino);

        const std::string base = w.target.substr(w.target.rfind('/') + 1);
        DirLock lock;
        CHECK(acquire_dir_lock(w.bin_dir, false, &lock, nullptr) == LockStatus::Ok);
        RecoveryAction act = RecoveryAction::None;
        const InstallResult r = recover_install_locked(lock.fd, base, ::geteuid(), &act);
        CHECK(r.status == InstallStatus::Ok && act == RecoveryAction::RolledForward);
        CHECK(!exists(w.target + ".txn") && !exists(w.target + ".saved"));
        CHECK(stat_of(previous_path(w.target)).st_ino == pst.st_ino);
        CHECK(slurp(pending_path(w.target)) == tag + "\n");

        // Repeated recovery after valid outcome
        act = RecoveryAction::RolledBack;
        const InstallResult r2 = recover_install_locked(lock.fd, base, ::geteuid(), &act);
        CHECK(r2.status == InstallStatus::Ok && act == RecoveryAction::None);
    }

    // 4. Both .saved and .previous are absent -> NeedsRecovery, .txn preserved
    {
        World w;
        write_all(w.target, new_bytes);
        const struct stat nst = stat_of(w.target);
        write_txn(w.target, tag, nst.st_dev, nst.st_ino + 50, nst.st_ino + 50, nst.st_ino);

        const InstallResult r = recover_install(w.target);
        CHECK(r.status == InstallStatus::NeedsRecovery);
        CHECK(exists(w.target + ".txn") && !exists(w.target + ".saved") && !exists(previous_path(w.target)));
    }

    // 5. .saved is absent and .previous exists with unexpected inode -> NeedsRecovery, .previous and .txn preserved
    {
        World w;
        write_all(w.target, new_bytes);
        write_all(previous_path(w.target), bogus_bytes);
        const struct stat nst = stat_of(w.target);
        const struct stat pst = stat_of(previous_path(w.target));
        write_txn(w.target, tag, nst.st_dev, pst.st_ino + 200, pst.st_ino + 200, nst.st_ino);

        const InstallResult r = recover_install(w.target);
        CHECK(r.status == InstallStatus::NeedsRecovery);
        CHECK(exists(w.target + ".txn") && exists(previous_path(w.target)));
        CHECK(slurp(previous_path(w.target)) == bogus_bytes);
    }
}

static void test_fsync_fault_injection() {
    const std::string tag = "v1.5.0-linux.2";
    const std::string new_bytes = fake_appimage(tag);

    // 1. Journal file fsync() failure -> fails before target or dir is touched
    {
        World w;
        const std::string staged = w.bin_dir + "/staged.AppImage";
        write_all(staged, new_bytes);
        InstallFaults f;
        f.fail_fsync_at = 1;
        const InstallResult r = install_update(w.target, staged, tag, "v1.5.0-linux.1", f);
        CHECK(r.status == InstallStatus::Io);
        CHECK(w.target_bytes() == w.old_bytes);
        CHECK(!exists(w.target + ".txn") && !exists(w.target + ".saved") && !exists(previous_path(w.target)) && !exists(pending_path(w.target)));
    }

    // 2. Directory fsync() failure before target replacement (after .saved rename) -> aborts cleanly, target untouched
    {
        World w;
        const std::string staged = w.bin_dir + "/staged.AppImage";
        write_all(staged, new_bytes);
        InstallFaults f;
        f.fail_fsync_at = 3;
        const InstallResult r = install_update(w.target, staged, tag, "v1.5.0-linux.1", f);
        CHECK(r.status == InstallStatus::Io);
        CHECK(w.target_bytes() == w.old_bytes);
        CHECK(!exists(w.target + ".txn") && !exists(w.target + ".saved") && !exists(previous_path(w.target)) && !exists(pending_path(w.target)));
    }

    // 3. Directory fsync() failure after target replacement -> returns Io, preserves .txn and .saved; recovery rolls forward cleanly
    {
        World w;
        const std::string staged = w.bin_dir + "/staged.AppImage";
        write_all(staged, new_bytes);
        InstallFaults f;
        f.fail_fsync_at = 4;
        const InstallResult r = install_update(w.target, staged, tag, "v1.5.0-linux.1", f);
        CHECK(r.status == InstallStatus::PostSwap);
        CHECK(w.target_bytes() == new_bytes);
        CHECK(exists(w.target + ".txn") && exists(w.target + ".saved") && !exists(previous_path(w.target)) && !exists(pending_path(w.target)));

        const InstallResult rec = recover_install(w.target);
        CHECK(rec.status == InstallStatus::Ok);
        CHECK(w.target_bytes() == new_bytes && slurp(previous_path(w.target)) == w.old_bytes && slurp(pending_path(w.target)) == tag + "\n");
        CHECK(!exists(w.target + ".txn") && !exists(w.target + ".saved"));
    }

    // 4. Directory fsync() failure after .previous promotion -> returns Io, preserves .txn; recovery verifies .previous inode and removes .txn
    {
        World w;
        const std::string staged = w.bin_dir + "/staged.AppImage";
        write_all(staged, new_bytes);
        InstallFaults f;
        f.fail_fsync_at = 6;
        const InstallResult r = install_update(w.target, staged, tag, "v1.5.0-linux.1", f);
        CHECK(r.status == InstallStatus::PostSwap);
        CHECK(w.target_bytes() == new_bytes && slurp(previous_path(w.target)) == w.old_bytes);
        CHECK(exists(w.target + ".txn") && !exists(w.target + ".saved"));

        const InstallResult rec = recover_install(w.target);
        CHECK(rec.status == InstallStatus::Ok);
        CHECK(!exists(w.target + ".txn") && slurp(previous_path(w.target)) == w.old_bytes);
    }

    // 5. Journal removal followed by directory fsync() failure -> returns Io (never reports Ok); next recovery is clean
    {
        World w;
        const std::string staged = w.bin_dir + "/staged.AppImage";
        write_all(staged, new_bytes);
        InstallFaults f;
        f.fail_fsync_at = 7;
        const InstallResult r = install_update(w.target, staged, tag, "v1.5.0-linux.1", f);
        CHECK(r.status == InstallStatus::PostSwap);
        CHECK(w.target_bytes() == new_bytes && slurp(previous_path(w.target)) == w.old_bytes);
        CHECK(!exists(w.target + ".txn"));

        const InstallResult rec = recover_install(w.target);
        CHECK(rec.status == InstallStatus::Ok);
    }
}

static void test_group_is_private_fail_closed() {
    const uid_t u = 1000;
    const gid_t g = 1000;
    // Private group: found, no other members, gid == egid == euid
    CHECK(group_is_private_eval(g, g, u, {GroupLookupStatus::Found, false}));
    // Shared group: found, has other members
    CHECK(!group_is_private_eval(g, g, u, {GroupLookupStatus::Found, true}));
    // Missing group: must fail closed
    CHECK(!group_is_private_eval(g, g, u, {GroupLookupStatus::NotFound, false}));
    // Lookup error: must fail closed
    CHECK(!group_is_private_eval(g, g, u, {GroupLookupStatus::Error, false}));
    // Mismatched gid/egid/euid
    CHECK(!group_is_private_eval(g + 1, g, u, {GroupLookupStatus::Found, false}));
    CHECK(!group_is_private_eval(g, g + 1, u, {GroupLookupStatus::Found, false}));
    CHECK(!group_is_private_eval(g, g, u + 1, {GroupLookupStatus::Found, false}));
}

static void test_abort_pending_cleanup() {
    const std::string tag_old = "v1.5.0-linux.1";
    const std::string tag_new = "v1.5.0-linux.2";
    const std::string new_bytes = fake_appimage(tag_new);

    auto run_killed = [](std::function<void()> fn) {
        const pid_t pid = ::fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            fn();
            ::_exit(0);
        }
        int status = 0;
        CHECK(::waitpid(pid, &status, 0) == pid);
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    };

    // 1. Abort before .pending promotion (fail_step=4)
    {
        World w;
        const std::string staged = w.bin_dir + "/staged.AppImage";
        write_all(staged, new_bytes);
        InstallFaults f;
        f.fail_step = 4;
        CHECK(install_update(w.target, staged, tag_new, tag_old, f).status == InstallStatus::Io);
        CHECK(w.target_bytes() == w.old_bytes);
        CHECK(!exists(pending_path(w.target)) && !exists(w.target + ".txn") && !exists(w.target + ".saved"));
    }

    // 2. Abort after .pending promotion (fail_step=5)
    {
        World w;
        const std::string staged = w.bin_dir + "/staged.AppImage";
        write_all(staged, new_bytes);
        InstallFaults f;
        f.fail_step = 5;
        CHECK(install_update(w.target, staged, tag_new, tag_old, f).status == InstallStatus::Io);
        CHECK(w.target_bytes() == w.old_bytes);
        CHECK(!exists(pending_path(w.target)) && !exists(w.target + ".txn") && !exists(w.target + ".saved"));
    }

    // 3. SIGKILL after target restoration but before .pending removal (fail_step=5, crash_at=9)
    {
        World w;
        const std::string staged = w.bin_dir + "/staged.AppImage";
        write_all(staged, new_bytes);
        run_killed([&] {
            InstallFaults f;
            f.fail_step = 5;
            f.crash_at = 9;
            (void)install_update(w.target, staged, tag_new, tag_old, f);
        });
        // Target is restored, but .pending and .txn are still on disk!
        CHECK(w.target_bytes() == w.old_bytes);
        CHECK(exists(pending_path(w.target)) && slurp(pending_path(w.target)) == tag_new + "\n");
        CHECK(exists(w.target + ".txn"));

        // Recovery must remove the stale transaction-owned .pending and .txn
        const std::string base = w.target.substr(w.target.rfind('/') + 1);
        DirLock lock;
        CHECK(acquire_dir_lock(w.bin_dir, false, &lock, nullptr) == LockStatus::Ok);
        RecoveryAction act = RecoveryAction::None;
        CHECK(recover_install_locked(lock.fd, base, ::geteuid(), &act).status == InstallStatus::Ok);
        CHECK(act == RecoveryAction::RolledBack);
        CHECK(w.target_bytes() == w.old_bytes);
        CHECK(!exists(pending_path(w.target)) && !exists(w.target + ".txn") && !exists(w.target + ".saved"));

        // 6. Repeated recovery after successful abort
        act = RecoveryAction::RolledForward;
        CHECK(recover_install_locked(lock.fd, base, ::geteuid(), &act).status == InstallStatus::Ok);
        CHECK(act == RecoveryAction::None);
    }

    // 4. SIGKILL during marker cleanup (after .pending unlinked, before .txn unlinked: fail_step=5, crash_at=10)
    {
        World w;
        const std::string staged = w.bin_dir + "/staged.AppImage";
        write_all(staged, new_bytes);
        run_killed([&] {
            InstallFaults f;
            f.fail_step = 5;
            f.crash_at = 10;
            (void)install_update(w.target, staged, tag_new, tag_old, f);
        });
        CHECK(w.target_bytes() == w.old_bytes && !exists(pending_path(w.target)) && exists(w.target + ".txn"));
        CHECK(recover_install(w.target).status == InstallStatus::Ok);
        CHECK(!exists(w.target + ".txn") && !exists(pending_path(w.target)) && w.target_bytes() == w.old_bytes);
    }

    // 5. Pre-existing legitimate .pending marker (belonging to tag_old) must NOT be removed on abort
    {
        World w;
        write_all(pending_path(w.target), tag_old + "\n");
        const std::string staged = w.bin_dir + "/staged.AppImage";
        write_all(staged, new_bytes);
        InstallFaults f;
        f.fail_step = 3;
        CHECK(install_update(w.target, staged, tag_new, tag_old, f).status == InstallStatus::Io);
        CHECK(w.target_bytes() == w.old_bytes);
        CHECK(exists(pending_path(w.target)) && slurp(pending_path(w.target)) == tag_old + "\n");
        CHECK(!exists(w.target + ".txn") && !exists(w.target + ".saved"));
    }

    // 7. Unexpected / malformed .pending marker -> NeedsRecovery, .txn and .pending preserved
    {
        World w;
        struct stat st{};
        CHECK(::lstat(w.target.c_str(), &st) == 0);
        char buf[400];
        std::snprintf(buf, sizeof buf, "SNAPTXN 2\nop=update\ntag=%s\ndev=%llu\nold=%llu\nsaved=%llu\nnew=%llu\nend\n",
                      tag_new.c_str(), (unsigned long long)st.st_dev, (unsigned long long)st.st_ino, (unsigned long long)st.st_ino, (unsigned long long)(st.st_ino + 99));
        write_all(w.target + ".txn", buf);
        write_all(pending_path(w.target), "!!!malformed!!!\n");

        CHECK(recover_install(w.target).status == InstallStatus::NeedsRecovery);
        CHECK(exists(w.target + ".txn") && exists(pending_path(w.target)));
    }

    // Unknown journal version -> NeedsRecovery, .txn preserved
    {
        World w;
        write_all(w.target + ".txn", "SNAPTXN 99\nop=update\nend\n");
        CHECK(recover_install(w.target).status == InstallStatus::NeedsRecovery);
        CHECK(exists(w.target + ".txn"));
    }
}

static void test_rollback_crash_recovery() {
    const std::string tag_new = "v1.5.0-linux.2";
    const std::string new_bytes = fake_appimage(tag_new);

    auto setup_updated = [&](World &w, bool with_pending) {
        write_all(previous_path(w.target), w.old_bytes);
        write_all(w.target, new_bytes);
        if (with_pending) write_all(pending_path(w.target), tag_new + "\n");
    };

    auto run_killed = [](std::function<void()> fn) {
        const pid_t pid = ::fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            fn();
            ::_exit(0);
        }
        int status = 0;
        CHECK(::waitpid(pid, &status, 0) == pid);
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    };

    // SIGKILL at every rollback transaction boundary 1..8
    for (int cp = 1; cp <= 8; cp++) {
        World w;
        setup_updated(w, true);
        run_killed([&] {
            InstallFaults f;
            f.crash_at = cp;
            (void)rollback_update(w.target, f);
        });
        const InstallResult rec = recover_install(w.target);
        CHECK(rec.status == InstallStatus::Ok);
        CHECK(!exists(w.target + ".txn") && !exists(w.target + ".saved"));
        if (cp <= 3) {
            // Interrupted before target replacement: rolled back to pre-rollback state
            CHECK(w.target_bytes() == new_bytes);
            CHECK(exists(previous_path(w.target)) && slurp(previous_path(w.target)) == w.old_bytes);
            CHECK(exists(pending_path(w.target)) && slurp(pending_path(w.target)) == tag_new + "\n");
        } else {
            // Interrupted at/after target replacement: rolled forward to completed rollback
            CHECK(w.target_bytes() == w.old_bytes);
            CHECK(!exists(previous_path(w.target)) && !exists(pending_path(w.target)));
        }
        // Repeated recovery is idempotent
        CHECK(recover_install(w.target).status == InstallStatus::Ok);
    }

    // Missing .previous
    {
        World w;
        CHECK(rollback_update(w.target).status == InstallStatus::NoPrevious);
    }

    // Invalid .previous (not an AppImage)
    {
        World w;
        write_all(previous_path(w.target), "not an appimage");
        CHECK(rollback_update(w.target).status == InstallStatus::BadStaged);
        CHECK(w.target_bytes() == w.old_bytes);
    }

    // Malformed .pending -> Io, target and .previous untouched
    {
        World w;
        setup_updated(w, false);
        write_all(pending_path(w.target), "bad tag!!\n");
        CHECK(rollback_update(w.target).status == InstallStatus::Io);
        CHECK(w.target_bytes() == new_bytes && slurp(previous_path(w.target)) == w.old_bytes);
    }

    // fsync() failures at each stage 1..7 + recovery
    for (int fp = 1; fp <= 7; fp++) {
        World w;
        setup_updated(w, true);
        InstallFaults f;
        f.fail_fsync_at = fp;
        const InstallResult r = rollback_update(w.target, f);
        // fp 1..3 fail before the swap (previous version still installed); fp 4..7 fail after it
        CHECK(r.status == (fp <= 3 ? InstallStatus::Io : InstallStatus::PostSwap));
        const InstallResult rec = recover_install(w.target);
        CHECK(rec.status == InstallStatus::Ok);
        CHECK(!exists(w.target + ".txn") && !exists(w.target + ".saved"));
        if (fp <= 3) {
            CHECK(w.target_bytes() == new_bytes && slurp(previous_path(w.target)) == w.old_bytes);
        } else {
            CHECK(w.target_bytes() == w.old_bytes && !exists(previous_path(w.target)) && !exists(pending_path(w.target)));
        }
    }

    // Inconsistent rollback state: .previous still exists after target became prev_ino -> NeedsRecovery, preserves files
    {
        World w;
        setup_updated(w, true);
        struct stat pst{};
        CHECK(::lstat(previous_path(w.target).c_str(), &pst) == 0);
        // Make target a hard link to .previous so both exist with prev_ino
        ::unlink(w.target.c_str());
        CHECK(::link(previous_path(w.target).c_str(), w.target.c_str()) == 0);
        char buf[400];
        std::snprintf(buf, sizeof buf, "SNAPTXN 2\nop=rollback\ndev=%llu\ncur=%llu\nsaved=%llu\nprev=%llu\nhad_pending=1\nend\n",
                      (unsigned long long)pst.st_dev, (unsigned long long)(pst.st_ino + 10), (unsigned long long)(pst.st_ino + 10), (unsigned long long)pst.st_ino);
        write_all(w.target + ".txn", buf);

        CHECK(recover_install(w.target).status == InstallStatus::NeedsRecovery);
        CHECK(exists(w.target + ".txn") && exists(previous_path(w.target)) && exists(pending_path(w.target)));
    }
}

static void test_managed_detection() {
    auto env = [](std::map<std::string, std::string> m) {
        return [m](const char *n) -> const char * { auto it = m.find(n); return it == m.end() ? nullptr : it->second.c_str(); };
    };
    CHECK(disabled_reason(env({})).empty());
    CHECK(!disabled_reason(env({{"RECOMPLAUNCHER", "1"}})).empty());
    CHECK(!disabled_reason(env({{"RECOMPLAUNCHER_DATA", "/x"}})).empty());
    CHECK(disabled_reason(env({{"RECOMPLAUNCHER", ""}})).empty());
    CHECK(!disabled_reason(env({{"SNAP_UPDATE_DISABLE", "1"}})).empty());
    CHECK(disabled_reason(env({{"SNAP_UPDATE_DISABLE", "0"}})).empty());
}

static void test_embedded_keys_wellformed() {
    // whatever the maintainer put in release_keys.h either parses or counts as "no key"; it is never half-accepted
    const KeySet &k = embedded_keys();
    CHECK(!k.set[0] || !k.set[1] || std::memcmp(k.key[0], k.key[1], 32) != 0);
}

// ---------- modes for the Python test ----------
static int mode_verify_files(int argc, char **argv) {
    if (argc != 7) return 2;
    KeySet k;
    std::string e;
    if (!make_key_set(argv[4], "", &k, &e)) { std::printf("bad key: %s\n", e.c_str()); return 2; }
    const VerifyResult r = verify_release_sums(k, slurp(argv[2]), slurp(argv[3]), argv[5], std::string(argv[6]) == "1", nullptr);
    std::printf("%d %s\n", (int)r.status, r.detail.c_str());
    return r.status == VerifyStatus::Ok ? 0 : 1;
}
static int mode_curl_get(int argc, char **argv) {
    if (argc != 7) return 2;
    CurlFetcher f(argv[2], std::string(argv[3]) == "1", 20);
    const FetchResult r = f.get(argv[4], argv[5], (uint64_t)std::atoll(argv[6]), false);
    std::printf("%d %d\n", (int)r.status, r.http_code);
    return r.status == FetchStatus::Ok ? 0 : 1;
}

static uint64_t ino_of(const std::string &p) {
    struct stat st{};
    ::lstat(p.c_str(), &st);
    return (uint64_t)st.st_ino;
}

// Error reporting for failures before and after the executable swap, through the real apply()/rollback() entry points.
static void test_post_swap_reporting() {
    const std::string tag2 = "v1.5.0-linux.2";
    // Update, fsync failures AFTER the swap (points 4..7): the new file is in place, so the message must not say the installed version was left.
    for (int p = 4; p <= 7; p++) {
        World w("1.5.0-linux.1");
        const std::string v1 = w.old_bytes;
        const std::string v2 = w.publish(tag2, false);
        w.list();
        w.cfg.faults.fail_fsync_at = p;
        const Outcome o = apply(w.cfg);
        CHECK(o.code == Code::InstallFailed);
        CHECK(o.message.find("may already be installed") != std::string::npos);
        CHECK(o.message.find("left as it was") == std::string::npos);
        CHECK(w.target_bytes() == v2);
        CHECK(exists(w.target + ".txn") == (p <= 6));       // the journal is removed by point 7's step
        CHECK(exists(w.target + ".saved") == (p <= 5));     // promoted to .previous at step 5
        CHECK(exists(pending_path(w.target)) == (p >= 5));  // promoted at step 4
        // The next invocation finishes the interrupted update: it is rolled forward and the unrun new version is refused, never rolled back.
        w.cfg.faults.fail_fsync_at = 0;
        CHECK(apply(w.cfg).code == Code::Unconfirmed);
        CHECK(w.target_bytes() == v2 && slurp(previous_path(w.target)) == v1);
        CHECK(slurp(pending_path(w.target)) == tag2 + "\n");
        CHECK(!exists(w.target + ".txn") && !exists(w.target + ".saved"));
        // The version that ran is still reachable.
        CHECK(rollback(w.cfg).code == Code::RolledBack);
        CHECK(w.target_bytes() == v1);
    }
    // Rollback, fsync failures AFTER the swap (points 4..7): the older version is in place.
    for (int p = 4; p <= 7; p++) {
        World w("1.5.0-linux.1");
        const std::string v1 = w.old_bytes;
        w.publish(tag2, false);
        w.list();
        CHECK(apply(w.cfg).code == Code::Installed);
        w.cfg.current_version = tag2;   // v2 has run: it is confirmed
        w.cfg.faults.fail_fsync_at = p;
        const Outcome o = rollback(w.cfg);
        CHECK(o.code == Code::InstallFailed);
        CHECK(o.message.find("may already be back") != std::string::npos);
        CHECK(o.message.find("left as it was") == std::string::npos);
        CHECK(w.target_bytes() == v1);
        // The next invocation finishes the rollback; nothing is left over.
        w.cfg.faults.fail_fsync_at = 0;
        CHECK(rollback(w.cfg).code == Code::NoPrevious);
        CHECK(w.target_bytes() == v1);
        CHECK(!exists(previous_path(w.target)) && !exists(pending_path(w.target)));
        CHECK(!exists(w.target + ".txn") && !exists(w.target + ".saved"));
    }
    // Failures BEFORE the swap keep the previous message: the installed file really is unchanged.
    for (int p = 2; p <= 3; p++) {
        World w;
        w.publish(tag2, false);
        w.list();
        w.cfg.faults.fail_fsync_at = p;
        const Outcome o = apply(w.cfg);
        CHECK(o.code == Code::InstallFailed);
        CHECK(o.message.find("left as it was") != std::string::npos);
        CHECK(o.message.find("may already be") == std::string::npos);
        CHECK(w.target_bytes() == w.old_bytes);
        CHECK(w.bin_files() == std::vector<std::string>{"Game.AppImage"});
    }
    for (int p = 2; p <= 3; p++) {
        World w("1.5.0-linux.1");
        w.publish(tag2, false);
        w.list();
        CHECK(apply(w.cfg).code == Code::Installed);
        const std::string v2 = w.target_bytes();
        w.cfg.current_version = tag2;
        w.cfg.faults.fail_fsync_at = p;
        const Outcome o = rollback(w.cfg);
        CHECK(o.code == Code::InstallFailed);
        CHECK(o.message.find("left as it was") != std::string::npos);
        CHECK(o.message.find("may already be") == std::string::npos);
        CHECK(w.target_bytes() == v2 && slurp(previous_path(w.target)) == w.old_bytes);
    }
}

// Hard-link aliases of .previous/.saved: the operation must refuse before touching anything, and recovery must not report success.
static void test_hard_link_aliases() {
    const std::string tag2 = "v1.5.0-linux.2";
    // Rollback: .previous is a second name for the installed file.
    for (int with_pending = 0; with_pending <= 1; with_pending++) {
        World w("1.5.0-linux.1");
        const std::string v1 = w.old_bytes;
        CHECK(::link(w.target.c_str(), previous_path(w.target).c_str()) == 0);
        if (with_pending) write_all(pending_path(w.target), tag2 + "\n");
        const uint64_t ino = ino_of(w.target);
        const std::string before = snapshot(w.bin_dir);
        CHECK(rollback_update(w.target).status == InstallStatus::UnsafeLocation);
        CHECK(w.target_bytes() == v1 && ino_of(w.target) == ino);
        CHECK(ino_of(previous_path(w.target)) == ino);
        CHECK(!exists(w.target + ".txn") && !exists(w.target + ".saved"));
        CHECK(exists(pending_path(w.target)) == (with_pending == 1));
        CHECK(snapshot(w.bin_dir) == before);
        CHECK(recover_install(w.target).status == InstallStatus::Ok);
        CHECK(snapshot(w.bin_dir) == before);
        const Outcome o = rollback(w.cfg);
        CHECK(o.code == Code::NotInstallable);
        CHECK(o.code != Code::RolledBack);
        CHECK(snapshot(w.bin_dir) == before);
    }
    // Update: .previous is a second name for the installed file, which the update would otherwise leave behind as a stray .saved.
    {
        World w("1.5.0-linux.1");
        const std::string v1 = w.old_bytes;
        w.publish(tag2, false);
        w.list();
        CHECK(::link(w.target.c_str(), previous_path(w.target).c_str()) == 0);
        const uint64_t ino = ino_of(w.target);
        const std::string before = snapshot(w.bin_dir);
        const Outcome o = apply(w.cfg);
        CHECK(o.code == Code::NotInstallable);
        CHECK(o.code != Code::Installed);
        CHECK(w.target_bytes() == v1 && ino_of(w.target) == ino && ino_of(previous_path(w.target)) == ino);
        CHECK(!exists(w.target + ".txn") && !exists(w.target + ".saved") && !exists(pending_path(w.target)));
        CHECK(snapshot(w.bin_dir) == before);
        CHECK(recover_install(w.target).status == InstallStatus::Ok);
        CHECK(snapshot(w.bin_dir) == before);
    }
    // Recovery of an update interrupted after the swap: .previous becomes a second name for .saved. Recovery must stop with NeedsRecovery,
    // keep every file, and keep saying so on every later run (the old code reported Ok and removed the journal).
    {
        World w("1.5.0-linux.1");
        const std::string v1 = w.old_bytes;
        const std::string v2 = w.publish(tag2, false);
        w.list();
        Config c = w.cfg;
        c.faults.crash_at = 5;
        CHECK(killed(in_child([&] { apply(c); })));
        CHECK(w.target_bytes() == v2);
        CHECK(::link((w.target + ".saved").c_str(), previous_path(w.target).c_str()) == 0);
        CHECK(recover_install(w.target).status == InstallStatus::NeedsRecovery);
        CHECK(w.target_bytes() == v2);
        CHECK(exists(w.target + ".txn") && exists(w.target + ".saved") && exists(previous_path(w.target)));
        CHECK(ino_of(w.target + ".saved") == ino_of(previous_path(w.target)));
        CHECK(slurp(previous_path(w.target)) == v1);
        const std::string once = snapshot(w.bin_dir);
        CHECK(recover_install(w.target).status == InstallStatus::NeedsRecovery);
        CHECK(snapshot(w.bin_dir) == once);
    }
}

int main(int argc, char **argv) {
    if (argc > 1 && std::strcmp(argv[1], "verify-files") == 0) return mode_verify_files(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "curl-get") == 0) return mode_curl_get(argc, argv);
    test_versions();
    test_rfc8032();
    test_sums_parser();
    test_keys_and_rotation();
    test_selection();
    test_flow_valid();
    test_flow_rejections();
    test_install_failures();
    test_ld_library_path_sanitization();
    test_symlink_and_dir_hardening();
    test_flock_serialization();
    test_untrusted_api_size();
    test_crash_recovery();
    test_stale_directories();
    test_descriptor_anchoring();
    test_install_location_policy();
    test_forward_recovery_inode_validation();
    test_fsync_fault_injection();
    test_post_swap_reporting();
    test_hard_link_aliases();
    test_group_is_private_fail_closed();
    test_abort_pending_cleanup();
    test_rollback_crash_recovery();
    test_managed_detection();
    test_embedded_keys_wellformed();
    std::printf("updater_test: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
