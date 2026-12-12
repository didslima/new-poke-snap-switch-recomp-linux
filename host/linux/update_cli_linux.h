// SPDX-License-Identifier: MIT
// `snap_boot_linux update-check | update-apply | update-rollback | update-status` (docs/updates.md). Nothing here runs by itself: no automatic check, no
// network use unless the user asks. The channel comes from --update-channel stable|testing (SNAP_UPDATE_CHANNEL).
#pragma once

#include <cstdio>
#include <string>

namespace snap_linux {

bool is_update_command(const std::string &cmd);

// Exit codes: 0 done / up to date; 10 (update-check only) an update is available; 1 failed (nothing was changed); 3 not available here
// (RecompLauncher-managed, SNAP_UPDATE_DISABLE, not an AppImage, a development version, no signing key in this build).
int run_update_command(const std::string &cmd, std::FILE *out, std::FILE *err);

}  // namespace snap_linux
