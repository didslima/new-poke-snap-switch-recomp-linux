// SPDX-License-Identifier: MIT
#include "mods_cli_linux.h"

#include <cstdlib>

#include "hle/hle_config.h"
#include "mods/mods_core.h"

namespace snap_linux {

std::string mods_root() {
  if (const char* e = std::getenv("SNAP_MODS_DIR"); e && *e) return e;
  hle::load_config("");
  return hle::config().data_root + "/mods";
}

int run_mods_command(const std::vector<std::string>& args, const std::function<void(const std::string&)>& say) {
  int code = 0;
  const std::string text = mods::cli(mods_root(), args, &code);
  say(text);
  return code;
}

}  // namespace snap_linux
