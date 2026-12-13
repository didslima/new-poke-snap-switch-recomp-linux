// SPDX-License-Identifier: MIT
#include "verify.h"

#include <cstring>

#include "release_keys.h"

extern "C" {
#include "../../third_party/monocypher/monocypher-ed25519.h"
}

namespace snap_update {
namespace {

int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool slot_from_hex(const std::string &h, uint8_t out[32], bool *set, std::string *err, const char *which) {
    *set = false;
    if (h.empty()) return true;
    if (h.size() != 64) { *err = std::string("the ") + which + " key is not 64 hex digits"; return false; }
    uint8_t any = 0;
    for (int i = 0; i < 32; i++) {
        const int a = hexv(h[i * 2]), b = hexv(h[i * 2 + 1]);
        if (a < 0 || b < 0) { *err = std::string("the ") + which + " key is not hex"; return false; }
        out[i] = (uint8_t)(a << 4 | b);
        any |= out[i];
    }
    if (!any) { *err = std::string("the ") + which + " key is all zero"; return false; }
    *set = true;
    return true;
}

}  // namespace

bool make_key_set(const std::string &current_hex, const std::string &next_hex, KeySet *out, std::string *err) {
    KeySet k;
    std::string e;
    if (!slot_from_hex(current_hex, k.key[0], &k.set[0], &e, "current") || !slot_from_hex(next_hex, k.key[1], &k.set[1], &e, "next")) {
        if (err) *err = e;
        return false;
    }
    if (k.set[0] && k.set[1] && std::memcmp(k.key[0], k.key[1], 32) == 0) { if (err) *err = "the current and next keys are the same"; return false; }
    *out = k;
    return true;
}

const KeySet &embedded_keys() {
    static const KeySet k = [] {
        KeySet s;
        std::string e;
        if (!make_key_set(kReleaseKeyCurrent, kReleaseKeyNext, &s, &e)) s = KeySet{};   // a malformed embedded key counts as no key
        return s;
    }();
    return k;
}

bool ed25519_verify(const uint8_t sig[64], const uint8_t pub[32], const void *msg, size_t n) {
    return crypto_ed25519_check(sig, pub, static_cast<const uint8_t *>(msg), n) == 0;
}

VerifyResult verify_release_sums(const KeySet &keys, const std::string &sums_text, const std::string &sig, const std::string &expected_tag,
                                 bool expected_prerelease, ReleaseSums *out) {
    VerifyResult r;
    if (!keys.any()) { r.status = VerifyStatus::NoKeys; r.detail = "this build has no release signing key, so no update can be verified"; return r; }
    if (sig.size() != 64) { r.status = VerifyStatus::BadSignatureLength; r.detail = "the signature is not 64 bytes"; return r; }
    int slot = -1;
    for (int i = 0; i < 2 && slot < 0; i++) {
        if (keys.set[i] && ed25519_verify(reinterpret_cast<const uint8_t *>(sig.data()), keys.key[i], sums_text.data(), sums_text.size())) slot = i;
    }
    if (slot < 0) { r.status = VerifyStatus::BadSignature; r.detail = "the signature does not match any trusted key"; return r; }
    ReleaseSums parsed;
    std::string err;
    if (!parse_sums(sums_text, &parsed, &err)) { r.status = VerifyStatus::BadSums; r.detail = err; return r; }
    if (parsed.tag != expected_tag) {
        r.status = VerifyStatus::TagMismatch;
        r.detail = "the signed file is for " + parsed.tag + ", not " + expected_tag;
        return r;
    }
    if (parsed.prerelease != expected_prerelease) {
        r.status = VerifyStatus::PrereleaseMismatch;
        r.detail = std::string("the signed file says prerelease=") + (parsed.prerelease ? "1" : "0") + " but the release is " + (expected_prerelease ? "a prerelease" : "stable");
        return r;
    }
    r.status = VerifyStatus::Ok;
    r.key_slot = slot;
    if (out) *out = std::move(parsed);
    return r;
}

}  // namespace snap_update
