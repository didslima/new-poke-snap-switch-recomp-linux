// SPDX-License-Identifier: MIT
// The Ed25519 public keys of the release signing key pair(s): 64 hex digits each, or "" for an unused slot. See docs/updates.md ("Key rotation").
// PUBLIC keys only. The private key never goes anywhere near this repository (it lives in the GitHub Environment `release-signing`).
//
// Both slots are empty until the maintainer generates the production key and commits its public half here (docs/release-signing-setup.md).
// With no key the updater refuses to install anything and says why.
#pragma once

namespace snap_update {

inline constexpr const char *kReleaseKeyCurrent = "e437d2c10366768169a40205911190ed48bd2585ee8d8bfb6630d211bc985731";
inline constexpr const char *kReleaseKeyNext = "c4f08aee84bcb032f8c7e41bba128a00f0138f059ce13d7324f4ad91128f14e3";

}  // namespace snap_update
