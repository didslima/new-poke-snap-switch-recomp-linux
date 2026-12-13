#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Gives a fresh checkout the two generated files CMake lists, so CI can configure, build and test without any game file.
#   generated/boot/nvn_bridge.cpp   made from the repository alone (host/gen_nvn_bridge.py), same as a normal build.
#   generated/unimplemented.cpp     normally one logging stub per nn:: import of the real game binary (a list derived from the user's own game files, and
#                                   git-ignored); CI uses an EMPTY stub table. Tests that need real stubs are not part of CI and say so in docs/ci.md.
# Never used for a release: release builds are made locally from the user's files (docs/release-process.md). Refuses to overwrite existing files.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
mkdir -p generated/boot
if [[ -e generated/unimplemented.cpp || -e generated/boot/nvn_bridge.cpp ]]; then
  echo "error: generated/ already has files; this script is for a fresh CI checkout only" >&2
  exit 1
fi
cat > generated/unimplemented.cpp <<'CPP'
// CI placeholder (scripts/ci-prepare-generated.sh): an empty table. The real file is derived from the game binary and is not in the repository.
#include "../runtime/hle/hle.h"

namespace {
const hle::StubEntry kStubs[] = {{nullptr, nullptr}};
struct Install { Install() { hle::set_generated_stubs(kStubs, sizeof kStubs / sizeof kStubs[0] - 1); } } g_install;
}  // namespace
CPP
python3 -I host/gen_nvn_bridge.py
