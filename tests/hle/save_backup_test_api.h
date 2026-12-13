// SPDX-License-Identifier: MIT
// Test-only entry points of runtime/hle/save_backup.cpp. They are not part of the production header (audit N7); a test declares them by including this file.
#pragma once
#include <string>

namespace hle::savebackup {
// The retention step of make() on its own (as another process would run it), without a "fresh" backup.
void prune_for_test(const std::string& save_root, int keep, bool safety_kind);
// Makes every backup-folder lock fail with this errno (0 = the real flock). For the "filesystem without flock" cases.
void set_test_lock_errno(int e);
}  // namespace hle::savebackup
