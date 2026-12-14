#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Builds MIT-licensed jakcron/nstool for Linux x86_64 from an exact pinned commit SHA and
# verified submodule revisions, enforcing the Linux release GLIBC <= 2.34 compatibility floor.
#
#   scripts/build-nstool.sh [output-binary]
#
# Modes / env vars:
#   SNAP_VERIFY_PIN_ONLY=1   Fetch and verify the pinned commit and submodule revisions, then exit.
#   SNAP_NSTOOL_MAX_GLIBC    Maximum allowed GLIBC symbol version (default: 2.34).
#   SNAP_ALLOW_NEW_GLIBC=1   Permit exceeding SNAP_NSTOOL_MAX_GLIBC (dev/non-release testing only).
#   SNAP_NSTOOL_WORK         Scratch build directory (default: build/nstool/work).
#
# Output default: build/nstool/nstool
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_BIN="${1:-${ROOT_DIR}/build/nstool/nstool}"
WORK_DIR="${SNAP_NSTOOL_WORK:-${ROOT_DIR}/build/nstool/work}"
NSTOOL_REPO="${SNAP_NSTOOL_REPO:-https://github.com/jakcron/nstool.git}"
MAX_GLIBC="${SNAP_NSTOOL_MAX_GLIBC:-2.34}"
VERIFY_ONLY="${SNAP_VERIFY_PIN_ONLY:-0}"

# ---- pinned jakcron/nstool v1.9.2 immutable commit and submodule revisions ----
NSTOOL_COMMIT="e89ea84bd70c11b67ebec9153fb4a446f18a9d3d"
PIN_SUBMODULES=(
  "deps/libfmt b03b081e026ceb1226b45de926babe629d6c0688"
  "deps/liblz4 561775a11e00cbd21a45031c64068cb5e1242608"
  "deps/libmbedtls 74346376dd035e9fbc161cdb80afc646b72fde86"
  "deps/libpietendo 5d50d02f8f3b8918bdfbbb599b8c4c1628660d89"
  "deps/libtoolchain 578d170f5b294e4a9feb3cc2d504896e846f204e"
)

die() { echo "build-nstool: error: $*" >&2; exit 1; }

[[ "$(uname -s)" == "Linux" && "$(uname -m)" == "x86_64" ]] || die "this builds linux-x86_64 nstool; run on Linux x86_64"
command -v git >/dev/null 2>&1 || die "'git' is required"

if [[ "${VERIFY_ONLY}" != "1" ]]; then
  command -v make >/dev/null 2>&1 || die "'make' is required"
  command -v python3 >/dev/null 2>&1 || die "'python3' is required for GLIBC symbol version verification"
  command -v objdump >/dev/null 2>&1 || die "'objdump' is required for GLIBC symbol version verification"
  if ! command -v g++ >/dev/null 2>&1 && ! command -v clang++ >/dev/null 2>&1; then
    die "a C++ compiler (g++ or clang++) is required"
  fi
fi

rm -rf "${WORK_DIR}"
mkdir -p "${WORK_DIR}/src"

echo "Fetching pinned jakcron/nstool (${NSTOOL_COMMIT})..."
git -C "${WORK_DIR}/src" init -q
git -C "${WORK_DIR}/src" remote add origin "${NSTOOL_REPO}"
git -C "${WORK_DIR}/src" fetch -q --depth 1 origin "${NSTOOL_COMMIT}" \
  || die "failed to fetch pinned commit ${NSTOOL_COMMIT} from ${NSTOOL_REPO}"
git -C "${WORK_DIR}/src" checkout -q --detach FETCH_HEAD

got_head="$(git -C "${WORK_DIR}/src" rev-parse HEAD)"
[[ "${got_head}" == "${NSTOOL_COMMIT}" ]] || die "HEAD mismatch: got ${got_head}, expected ${NSTOOL_COMMIT}"

# Verify every gitlink entry in the root tree matches the pinned submodule commit SHA.
for entry in "${PIN_SUBMODULES[@]}"; do
  sub_path="${entry% *}"
  want_sha="${entry#* }"
  tree_sha="$(git -C "${WORK_DIR}/src" ls-tree HEAD "${sub_path}" | awk '$2 == "commit" { print $3 }')"
  [[ "${tree_sha}" == "${want_sha}" ]] || die "submodule gitlink mismatch for ${sub_path}: got ${tree_sha:-missing}, expected ${want_sha}"
done

if [[ "${VERIFY_ONLY}" == "1" ]]; then
  echo "nstool pin verified: ${NSTOOL_COMMIT} (all ${#PIN_SUBMODULES[@]} submodule pins match)"
  rm -rf "${WORK_DIR}"
  exit 0
fi

echo "Fetching and verifying pinned submodules..."
git -C "${WORK_DIR}/src" submodule update --init --depth 1 --recursive
for entry in "${PIN_SUBMODULES[@]}"; do
  sub_path="${entry% *}"
  want_sha="${entry#* }"
  sub_head="$(git -C "${WORK_DIR}/src/${sub_path}" rev-parse HEAD 2>/dev/null || true)"
  [[ "${sub_head}" == "${want_sha}" ]] || die "checked-out submodule mismatch for ${sub_path}: got ${sub_head:-missing}, expected ${want_sha}"
done

echo "Building nstool..."
mkdir -p "$(dirname "${OUT_BIN}")"
make -C "${WORK_DIR}/src" -j"$(nproc 2>/dev/null || echo 4)" deps
make -C "${WORK_DIR}/src" -j"$(nproc 2>/dev/null || echo 4)"

BUILT="${WORK_DIR}/src/bin/nstool"
[[ -x "${BUILT}" ]] || die "expected built executable at ${BUILT}"

if command -v file >/dev/null 2>&1 && ! file -b "${BUILT}" | grep -q 'ELF 64-bit.*x86-64'; then
  die "${BUILT} is not a Linux x86-64 ELF executable"
fi

# Enforce GLIBC compatibility ceiling (default <= 2.34 for Ubuntu 22.04 / SteamOS / Debian 12 portability).
max_glibc="$(objdump -T "${BUILT}" 2>/dev/null | grep -oE 'GLIBC_[0-9]+(\.[0-9]+)+' | sed 's/^GLIBC_//' | sort -Vu | tail -1 || true)"
echo "Highest GLIBC symbol: ${max_glibc:-none} (limit: ${MAX_GLIBC})"
if [[ -n "${max_glibc}" && "${SNAP_ALLOW_NEW_GLIBC:-0}" != "1" ]]; then
  python3 - "${max_glibc}" "${MAX_GLIBC}" <<'PY' || die "built nstool requires GLIBC_${max_glibc}, exceeding release limit GLIBC_${MAX_GLIBC} (build inside an Ubuntu 22.04 container such as snap-recomp-u22)"
import sys
got = tuple(int(x) for x in sys.argv[1].split('.'))
lim = tuple(int(x) for x in sys.argv[2].split('.'))
sys.exit(0 if got <= lim else 1)
PY
fi

# Smoke-test that the built executable runs cleanly (nstool -h prints its usage banner and exits 1).
smoke_out="$("${BUILT}" -h 2>&1 || true)"
grep -q 'NSTool v1\.9\.2' <<< "${smoke_out}" || die "built nstool failed -h smoke test"

cp -a "${BUILT}" "${OUT_BIN}"
chmod 755 "${OUT_BIN}"

echo "Built nstool: ${OUT_BIN} (commit ${NSTOOL_COMMIT})"
ls -lh "${OUT_BIN}"
