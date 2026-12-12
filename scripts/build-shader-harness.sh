#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Builds the NVN ShaderHarness for Linux x86_64 as a self-contained .NET publish (no .NET install is needed to run it).
#
#   scripts/build-shader-harness.sh [output-dir]
#
# The runtime looks for <exe dir>/shader_harness/ShaderHarness.exe (runtime/nvn/nvn_shader.cpp RunHarness) and starts it directly with
# execvp, so the output holds the .NET apphost (an ELF despite the name) plus the runtime files next to it. build-appimage.sh packages
# this folder and refuses to build an AppImage without it.
#
# The translator source is pinned to one upstream commit (RYUJINX_COMMIT below, the Ryubing fork of Ryujinx). The build never uses whatever
# tree happens to be under tools/ref:
#   - when RYUJINX_DIR (default tools/ref/ryubing-ryujinx) does not exist, the pinned commit is fetched into it (depth 1, by full SHA);
#   - when it exists it must be a git checkout whose translator folders (src/Ryujinx.Graphics.Shader, src/Ryujinx.Common, src/Spv.Generator)
#     and Directory.Build.props / Directory.Packages.props have exactly the pinned git object ids and no local changes. A later commit with
#     the same folders passes; any difference fails with a message. The folders are copied first, so the checkout is never written to.
#   SNAP_VERIFY_PIN_ONLY=1 fetches/verifies the pinned source and stops (no .NET needed, nothing built): what CI runs to check the pin still exists upstream.
# Other inputs:
#   DOTNET        the dotnet command (default: dotnet). The .NET 10 SDK is needed to build; the result needs none.
# Output: build/shader_harness/publish (default). SNAP_SHADER_HARNESS_WORK overrides the scratch folder (default build/shader_harness/work).
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RYUJINX_DIR="${RYUJINX_DIR:-${ROOT_DIR}/tools/ref/ryubing-ryujinx}"
DOTNET="${DOTNET:-dotnet}"
OUT_DIR="${1:-${ROOT_DIR}/build/shader_harness/publish}"
WORK_DIR="${SNAP_SHADER_HARNESS_WORK:-${ROOT_DIR}/build/shader_harness/work}"
SRC_DIR="${ROOT_DIR}/scripts/shader_harness"

die() { echo "build-shader-harness: error: $*" >&2; exit 1; }

[[ "$(uname -s)" == "Linux" && "$(uname -m)" == "x86_64" ]] || die "this builds the linux-x64 harness; run it on Linux x86_64"
VERIFY_ONLY="${SNAP_VERIFY_PIN_ONLY:-0}"
[[ "${VERIFY_ONLY}" == "1" ]] || command -v "${DOTNET}" >/dev/null 2>&1 || die "'${DOTNET}' not found. Install the .NET 10 SDK (Fedora: dnf install dotnet-sdk-10.0; Microsoft's installer or packages elsewhere) or set DOTNET=<path>."
sdk_ver="$("${DOTNET}" --version 2>/dev/null || true)"
[[ "${VERIFY_ONLY}" == "1" || "${sdk_ver}" == 10.* ]] || die "the .NET 10 SDK is required (ShaderHarness.csproj targets net10.0); found '${sdk_ver:-none}'"

# ---- pinned translator source: Ryubing fork of Ryujinx, master commit of 2026-11-11 ("Fix : Controller selection reverting to keyboard ...")
RYUJINX_URL="https://git.ryujinx.app/projects/Ryubing/"
RYUJINX_COMMIT="4d5a19d3311b0980fe91ba17dcce9033f57fd280"
# git object ids (trees and blobs) of what the harness build reads, at that commit
PIN_OBJECTS=(
  "src/Ryujinx.Graphics.Shader 3cdc5c1aeacb4d02f1b70d7959be0f3cdf94a897"
  "src/Ryujinx.Common 68456c60d814c348f25b94e51ad6eaee21005c25"
  "src/Spv.Generator cdae25d81c7c09423016aa7df28d132577a738fd"
  "Directory.Build.props b80d1a8870effc093f7ba9d614d76879b90892a6"
  "Directory.Packages.props 6bf619dd3071b14e4a0b0c7e5b20f58e5d4a15ea"
)
command -v git >/dev/null 2>&1 || die "git is required to fetch and verify the pinned translator source (${RYUJINX_COMMIT})"
if [[ ! -e "${RYUJINX_DIR}" ]]; then
  echo "Fetching translator source ${RYUJINX_COMMIT} from ${RYUJINX_URL} into ${RYUJINX_DIR}..."
  mkdir -p "${RYUJINX_DIR}"
  { git -C "${RYUJINX_DIR}" init -q \
    && git -C "${RYUJINX_DIR}" remote add origin "${RYUJINX_URL}" \
    && git -C "${RYUJINX_DIR}" fetch -q --depth 1 origin "${RYUJINX_COMMIT}" \
    && git -C "${RYUJINX_DIR}" checkout -q --detach FETCH_HEAD; } \
    || { rm -rf "${RYUJINX_DIR}"; die "could not fetch ${RYUJINX_COMMIT} from ${RYUJINX_URL} (network or access). Clone it by hand to ${RYUJINX_DIR} or set RYUJINX_DIR."; }
fi
git -C "${RYUJINX_DIR}" rev-parse --git-dir >/dev/null 2>&1 || die "${RYUJINX_DIR} is not a git checkout, so its revision cannot be verified. Use a checkout of ${RYUJINX_URL} at ${RYUJINX_COMMIT}."
checkout_head="$(git -C "${RYUJINX_DIR}" rev-parse HEAD 2>/dev/null)" || die "${RYUJINX_DIR} has no commit checked out"
pin_paths=()
for entry in "${PIN_OBJECTS[@]}"; do
  path="${entry% *}"; want="${entry#* }"; pin_paths+=("${path}")
  have="$(git -C "${RYUJINX_DIR}" rev-parse -q --verify "HEAD:${path}" 2>/dev/null || true)"
  [[ "${have}" == "${want}" ]] || die "translator source mismatch: ${path} is ${have:-missing} in ${RYUJINX_DIR} (HEAD ${checkout_head}), the pin ${RYUJINX_COMMIT} has ${want}. Check out ${RYUJINX_COMMIT} (git -C ${RYUJINX_DIR} fetch --depth 1 origin ${RYUJINX_COMMIT} && git -C ${RYUJINX_DIR} checkout --detach FETCH_HEAD)."
done
[[ -z "$(git -C "${RYUJINX_DIR}" status --porcelain -- "${pin_paths[@]}")" ]] || die "${RYUJINX_DIR} has local changes under the translator folders; the build needs them exactly as in ${RYUJINX_COMMIT}"

if [[ "${VERIFY_ONLY}" == "1" ]]; then
  echo "translator pin verified: ${RYUJINX_COMMIT} (checkout HEAD ${checkout_head})"
  exit 0
fi

for x in Ryujinx.Graphics.Shader Ryujinx.Common Spv.Generator; do
  [[ -d "${RYUJINX_DIR}/src/${x}" ]] || die "translator source missing: ${RYUJINX_DIR}/src/${x}. Clone the Ryubing Ryujinx tree to tools/ref/ryubing-ryujinx (README.md, shader harness step) or set RYUJINX_DIR."
done
for f in Program.cs Directory.Packages.props ShaderHarness.csproj; do [[ -f "${SRC_DIR}/${f}" ]] || die "missing ${SRC_DIR}/${f}"; done

translator_rev="${RYUJINX_COMMIT} (checkout HEAD ${checkout_head}; translator folders verified identical to the pin)"

rm -rf "${WORK_DIR}" "${OUT_DIR}"
mkdir -p "${WORK_DIR}/ryujinx/src" "${WORK_DIR}/h"
for x in Ryujinx.Graphics.Shader Ryujinx.Common Spv.Generator; do cp -r "${RYUJINX_DIR}/src/${x}" "${WORK_DIR}/ryujinx/src/"; done
cp "${RYUJINX_DIR}"/Directory.* "${WORK_DIR}/ryujinx/"
rm -rf "${WORK_DIR}"/ryujinx/src/*/obj "${WORK_DIR}"/ryujinx/src/*/bin
cp "${SRC_DIR}/Program.cs" "${SRC_DIR}/Directory.Packages.props" "${WORK_DIR}/h/"
# our own project copy without the baked output folders (the same step as builder/release_harness.py and scripts/xlate_build.ps1)
grep -v -e '<BaseOutputPath' -e '<BaseIntermediateOutputPath' "${SRC_DIR}/ShaderHarness.csproj" > "${WORK_DIR}/h/ShaderHarness.csproj"

# InvariantGlobalization: no libicu is needed on the player's machine, and number formatting stays culture-independent.
# SatelliteResourceLanguages=en: the translator's string packages ship about 60 languages the harness never uses.
DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1 "${DOTNET}" publish "${WORK_DIR}/h/ShaderHarness.csproj" -c Release \
  -r linux-x64 --self-contained true -p:PublishSingleFile=false -p:DebugType=none -p:DebugSymbols=false \
  -p:InvariantGlobalization=true -p:SatelliteResourceLanguages=en -p:RyujinxDir="${WORK_DIR}/ryujinx" \
  -o "${OUT_DIR}" --nologo -v q

[[ -f "${OUT_DIR}/ShaderHarness" && -f "${OUT_DIR}/ShaderHarness.dll" ]] || die "publish produced no ShaderHarness apphost or dll in ${OUT_DIR}"
# The runtime tries ShaderHarness.exe first (the name the Windows release uses). A renamed apphost still finds ShaderHarness.dll next to it.
cp -p "${OUT_DIR}/ShaderHarness" "${OUT_DIR}/ShaderHarness.exe"
chmod 755 "${OUT_DIR}/ShaderHarness" "${OUT_DIR}/ShaderHarness.exe"

[[ -f "${RYUJINX_DIR}/LICENSE.txt" ]] && cp "${RYUJINX_DIR}/LICENSE.txt" "${OUT_DIR}/LICENSE-Ryujinx.txt"
cp "${ROOT_DIR}/LICENSE" "${OUT_DIR}/LICENSE-SnapRecomp.txt"
cp "${ROOT_DIR}/LICENSE-MIT" "${OUT_DIR}/LICENSE-SnapRecomp-MIT.txt"
cat > "${OUT_DIR}/NOTICE.txt" <<EOF
This folder holds a self-contained linux-x64 build of Snap Recomp's shader harness.
Our harness code is GPL-3.0 with the section 7 DLSS/Streamline/XeSS permission (LICENSE-SnapRecomp.txt); releases up to v1.1.0 were MIT (LICENSE-SnapRecomp-MIT.txt).
It links the Ryubing fork of the Ryujinx shader translator (Ryujinx.Graphics.Shader), MIT license, kept in LICENSE-Ryujinx.txt.
The .NET runtime files are Microsoft's (MIT license, https://github.com/dotnet/runtime).
Translator source (Ryubing fork of Ryujinx, ${RYUJINX_URL}): ${translator_rev}
.NET SDK: ${sdk_ver}
EOF

# Fail here, not at the player's first shader: the harness must be a Linux x86-64 ELF and start.
if command -v file >/dev/null 2>&1; then
  file -b "${OUT_DIR}/ShaderHarness.exe" | grep -q 'ELF 64-bit.*x86-64' || die "${OUT_DIR}/ShaderHarness.exe is not a Linux x86-64 executable"
fi
rc=0
"${OUT_DIR}/ShaderHarness.exe" >/dev/null 2>&1 || rc=$?
[[ "${rc}" -eq 2 ]] || die "ShaderHarness.exe did not start (exit ${rc}; the no-argument usage exit is 2)"

echo "Built ShaderHarness: ${OUT_DIR}"
echo "  translator: ${translator_rev}"
echo "  files: $(find "${OUT_DIR}" -type f | wc -l), $(du -sh "${OUT_DIR}" | cut -f1)"
