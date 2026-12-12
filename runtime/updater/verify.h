// SPDX-License-Identifier: MIT
// Release signature verification: Ed25519 (RFC 8032) over the exact bytes of SHA256SUMS, with two embedded public keys.
//
// Trust: the only keys that can make a release valid are the ones compiled into the binary (release_keys.h, through embedded_keys()). Nothing downloaded
// (release metadata, the checksum file, a manifest, a key file) can add, replace or override a key. The verifier takes a KeySet argument only so tests can
// use disposable keys; no command line flag or environment variable reaches it.
//
// Key slots: `current` signs releases today; `next` is the key the maintainer will move to. Either one validates a release. Rotation is documented in
// docs/updates.md ("Key rotation").
#pragma once

#include <cstdint>
#include <string>

#include "sums.h"

namespace snap_update {

struct KeySet {
    uint8_t key[2][32] = {};
    bool set[2] = {false, false};   // [0] current, [1] next
    bool any() const { return set[0] || set[1]; }
};

// "" or 64 hex digits per slot. False when a non-empty slot is not 64 hex digits or is the all-zero key.
bool make_key_set(const std::string &current_hex, const std::string &next_hex, KeySet *out, std::string *err);

// The keys compiled into this build (empty until the maintainer sets them in release_keys.h: then no update can verify, and the updater says so).
const KeySet &embedded_keys();

// Raw RFC 8032 verification of one signature by one key.
bool ed25519_verify(const uint8_t sig[64], const uint8_t pub[32], const void *msg, size_t n);

enum class VerifyStatus { Ok, NoKeys, BadSignatureLength, BadSignature, BadSums, TagMismatch, PrereleaseMismatch };

struct VerifyResult {
    VerifyStatus status = VerifyStatus::BadSignature;
    int key_slot = -1;   // 0 current, 1 next, when Ok
    std::string detail;
};

// The whole chain for a downloaded release: the signature over `sums_text` (exactly 64 raw bytes in `sig`) must verify under an embedded key BEFORE the
// text is parsed; the parsed header must name `expected_tag` and `expected_prerelease` (what the release metadata says).
VerifyResult verify_release_sums(const KeySet &keys, const std::string &sums_text, const std::string &sig, const std::string &expected_tag,
                                 bool expected_prerelease, ReleaseSums *out);

}  // namespace snap_update
