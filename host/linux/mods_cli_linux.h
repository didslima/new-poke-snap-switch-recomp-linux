// SPDX-License-Identifier: MIT
// `--mods list|conflicts|order|move|enable|disable` on Linux (docs/mods.md): the order and conflicts of the mod packs in the mods folder.
// The logic is runtime/mods/mods_core.cpp (mods::cli), shared with the Windows launcher; this only picks the folder.
#pragma once
#include <functional>
#include <string>
#include <vector>

namespace snap_linux {

// The mods folder: SNAP_MODS_DIR, else <data folder>/mods (the data folder the saves and settings use; --data-dir moves it).
std::string mods_root();
// Prints through `say`; exit code 0 done, 1 a failed write, 2 a bad argument.
int run_mods_command(const std::vector<std::string>& args, const std::function<void(const std::string&)>& say);

}  // namespace snap_linux
