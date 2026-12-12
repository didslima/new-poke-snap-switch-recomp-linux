// SPDX-License-Identifier: MIT
// `snap_release_verify SHA256SUMS SHA256SUMS.sig TAG PRERELEASE(0|1)`: the app's own verification (embedded public keys, strict parser, tag and prerelease
// checks), run by the release workflow on the signature it just produced and before anything is published (docs/updates.md).
// Exit 0 verified; 1 not verified; 2 usage. Not part of the game.
#include <cstdio>
#include <cstring>
#include <string>

#include "../runtime/updater/verify.h"

static bool slurp(const char *p, std::string *o) {
    std::FILE *f = std::fopen(p, "rb");
    if (!f) return false;
    char b[4096];
    size_t n;
    while ((n = std::fread(b, 1, sizeof b, f)) > 0) o->append(b, n);
    std::fclose(f);
    return true;
}

int main(int argc, char **argv) {
    if (argc != 5 || (std::strcmp(argv[4], "0") && std::strcmp(argv[4], "1"))) {
        std::fprintf(stderr, "usage: snap_release_verify SHA256SUMS SHA256SUMS.sig TAG 0|1\n");
        return 2;
    }
    std::string sums, sig;
    if (!slurp(argv[1], &sums) || !slurp(argv[2], &sig)) { std::fprintf(stderr, "cannot read the input files\n"); return 1; }
    snap_update::ReleaseSums parsed;
    const snap_update::VerifyResult r = snap_update::verify_release_sums(snap_update::embedded_keys(), sums, sig, argv[3], argv[4][0] == '1', &parsed);
    if (r.status != snap_update::VerifyStatus::Ok) { std::fprintf(stderr, "NOT VERIFIED: %s\n", r.detail.c_str()); return 1; }
    std::printf("verified: %s (%s key), %zu assets\n", parsed.tag.c_str(), r.key_slot == 0 ? "current" : "next", parsed.entries.size());
    return 0;
}
