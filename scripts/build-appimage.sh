#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Reproducible x86_64 AppImage builder for New Pokemon Snap Recomp (Linux).
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# An inherited GIT_DIR / GIT_WORK_TREE / GIT_INDEX_FILE ... would point every git call below at some other repository, past the checks that
# decide which commit gets recorded. Drop all of git's repository-location variables; git then discovers the repository from ROOT_DIR alone.
unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_COMMON_DIR GIT_OBJECT_DIRECTORY GIT_ALTERNATE_OBJECT_DIRECTORIES GIT_NAMESPACE GIT_PREFIX GIT_CEILING_DIRECTORIES GIT_DISCOVERY_ACROSS_FILESYSTEM GIT_CONFIG GIT_CONFIG_PARAMETERS GIT_CONFIG_COUNT GIT_REPLACE_REF_BASE GIT_GRAFT_FILE GIT_SHALLOW_FILE GIT_IMPLICIT_WORK_TREE GIT_NO_REPLACE_OBJECTS GIT_QUARANTINE_PATH
VERSION="${SNAP_LINUX_PORT_VERSION:-${SNAP_VERSION:-1.5.0-linux.1}}"
BUILD_DIR="${SNAP_BUILD_DIR:-${ROOT_DIR}/build/cmake-partb}"
OUT_DIR="${SNAP_DIST_DIR:-${ROOT_DIR}/dist}"
# A release AppImage must carry a version the updater understands (vX.Y.Z-linux.N or -rc.M) and the workflow expects in its file name
# (.github/workflows/release.yml). Test builds that are not releases say so with SNAP_DEV_BUILD=1 and any version text.
RELEASE_VERSION_RE='^(0|[1-9][0-9]{0,5})\.(0|[1-9][0-9]{0,5})\.(0|[1-9][0-9]{0,5})-linux\.[1-9][0-9]{0,5}(-rc\.[1-9][0-9]{0,5})?$'
if [[ "${SNAP_DEV_BUILD:-0}" != "1" && ! "${VERSION}" =~ ${RELEASE_VERSION_RE} ]]; then
  echo "error: version '${VERSION}' is not a release version (X.Y.Z-linux.N or X.Y.Z-linux.N-rc.M). Set SNAP_LINUX_PORT_VERSION, or SNAP_DEV_BUILD=1 for a test build." >&2
  exit 2
fi

# Release-mode override restrictions (F5): in release mode (SNAP_DEV_BUILD != 1),
# development environment variables must never bypass the pinned nstool build or
# relax the Linux ELF ABI compatibility ceilings.
RELEASE_MAX_GLIBC="2.35"
RELEASE_MAX_GLIBCXX="3.4.30"
RELEASE_MAX_CXXABI="1.3.13"
EFFECTIVE_MAX_GLIBC="${RELEASE_MAX_GLIBC}"
EFFECTIVE_MAX_GLIBCXX="${RELEASE_MAX_GLIBCXX}"
EFFECTIVE_MAX_CXXABI="${RELEASE_MAX_CXXABI}"

if [[ "${SNAP_DEV_BUILD:-0}" != "1" ]]; then
  if [[ -n "${SNAP_NSTOOL_BIN:-}" ]]; then
    echo "error: SNAP_NSTOOL_BIN cannot be used in release mode (it would bypass the pinned nstool build). Unset SNAP_NSTOOL_BIN or set SNAP_DEV_BUILD=1 for a test build." >&2
    exit 2
  fi
  if [[ -n "${SNAP_ALLOW_NEW_GLIBC:-}" && "${SNAP_ALLOW_NEW_GLIBC}" != "0" ]]; then
    echo "error: SNAP_ALLOW_NEW_GLIBC cannot be enabled in release mode (it would bypass the ELF ABI ceiling). Unset SNAP_ALLOW_NEW_GLIBC or set SNAP_DEV_BUILD=1 for a test build." >&2
    exit 2
  fi
  if [[ -n "${SNAP_NSTOOL_MAX_GLIBC:-}" ]]; then
    command -v python3 >/dev/null 2>&1 || { echo "error: python3 is required to validate SNAP_NSTOOL_MAX_GLIBC" >&2; exit 2; }
    if ! python3 - "${SNAP_NSTOOL_MAX_GLIBC}" "${RELEASE_MAX_GLIBC}" <<'PY'
import re, sys
ver_re = re.compile(r'^[0-9]+(?:\.[0-9]+)+$')
if not ver_re.match(sys.argv[1]) or not ver_re.match(sys.argv[2]):
    sys.exit(2)
got = tuple(int(x) for x in sys.argv[1].split('.'))
lim = tuple(int(x) for x in sys.argv[2].split('.'))
sys.exit(0 if got <= lim else 1)
PY
    then
      echo "error: SNAP_NSTOOL_MAX_GLIBC='${SNAP_NSTOOL_MAX_GLIBC}' cannot raise the release GLIBC ceiling (${RELEASE_MAX_GLIBC}). Set SNAP_DEV_BUILD=1 for a test build." >&2
      exit 2
    fi
    EFFECTIVE_MAX_GLIBC="${SNAP_NSTOOL_MAX_GLIBC}"
  fi
else
  if [[ -n "${SNAP_NSTOOL_MAX_GLIBC:-}" ]]; then
    EFFECTIVE_MAX_GLIBC="${SNAP_NSTOOL_MAX_GLIBC}"
  fi
  if [[ "${SNAP_ALLOW_NEW_GLIBC:-0}" == "1" ]]; then
    EFFECTIVE_MAX_GLIBC="999.999"
    EFFECTIVE_MAX_GLIBCXX="999.999"
    EFFECTIVE_MAX_CXXABI="999.999"
  fi
fi
OUT_NAME="New-Pokemon-Snap-Linux-v${VERSION}-x86_64.AppImage"
OUT_FILE="${OUT_DIR}/${OUT_NAME}"
WORK_DIR="${ROOT_DIR}/build/appimage"
APP_DIR="${WORK_DIR}/New-Pokemon-Snap-Recomp.AppDir"
BIN_SRC="${BUILD_DIR}/snap_boot_linux"

if [[ -z "${SOURCE_DATE_EPOCH:-}" ]] && command -v git >/dev/null 2>&1 && git -C "${ROOT_DIR}" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
  SOURCE_DATE_EPOCH="$(git -C "${ROOT_DIR}" log -1 --format=%ct)"
  export SOURCE_DATE_EPOCH
fi

if [[ ! -x "${BIN_SRC}" ]]; then
  echo "error: missing executable ${BIN_SRC} (build snap_boot_linux first)" >&2
  exit 1
fi

# The source commit this AppImage is built from, recorded inside it (snap-source-commit) so the release workflow can check that the commit it is told
# about is the one the file declares. It is the checkout's HEAD at packaging time; the script does not rebuild the binary it packages, so building from that commit is the maintainer's job. A release build must come from a clean TRACKED tree (untracked files such as test-environment/ are ignored): a
# dirty tree has no commit that describes it. A dev build (SNAP_DEV_BUILD=1) may be dirty, and then records nothing, so it can never be released.
# The checkout must BE the project: git's top level has to be this script's project root. A project folder nested inside some other repository would otherwise
# be stamped with the outer repository's HEAD (and the outer repository's status would hide the project's own changes).
SOURCE_COMMIT=""
GIT_TOP="$(git -C "${ROOT_DIR}" rev-parse --show-toplevel 2>/dev/null || true)"
if [[ -n "${GIT_TOP}" && "$(cd "${GIT_TOP}" && pwd -P)" == "$(cd "${ROOT_DIR}" && pwd -P)" ]]; then
  if [[ -z "$(git -C "${ROOT_DIR}" status --porcelain --untracked-files=no)" ]]; then
    SOURCE_COMMIT="$(git -C "${ROOT_DIR}" rev-parse HEAD)"
  fi
elif [[ -n "${GIT_TOP}" ]]; then
  echo "error: ${ROOT_DIR} is inside another git repository (${GIT_TOP}); a release AppImage must be built from a checkout whose top level is the project itself." >&2
  [[ "${SNAP_DEV_BUILD:-0}" == "1" ]] || exit 2
fi
if [[ ! "${SOURCE_COMMIT}" =~ ^[0-9a-f]{40}$ ]]; then
  SOURCE_COMMIT=""
  if [[ "${SNAP_DEV_BUILD:-0}" != "1" ]]; then
    echo "error: a release AppImage must be built from a git checkout with no modified tracked files (it records the full source commit). Commit or discard the changes, or set SNAP_DEV_BUILD=1 for a test build." >&2
    exit 2
  fi
fi

# appimagetool is run on the maintainer's machine and makes the file that gets signed, so it is a fixed, published release checked against a SHA-256
# before it is ever executed (the old "continuous" download changed under us and was not checked). The digest is the one GitHub publishes for the
# 1.9.1 asset; to move to another release, change both lines below together. APPIMAGETOOL=/path/to/tool is an explicit choice and is used as given.
APPIMAGETOOL_VERSION="1.9.1"
APPIMAGETOOL_SHA256="ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0"
if [[ -n "${APPIMAGETOOL:-}" ]]; then
  [[ -x "${APPIMAGETOOL}" ]] || { echo "error: APPIMAGETOOL=${APPIMAGETOOL} is not an executable file" >&2; exit 2; }
  echo "Using appimagetool from APPIMAGETOOL (not checked against the pinned ${APPIMAGETOOL_VERSION} digest): ${APPIMAGETOOL}"
else
  APPIMAGETOOL="${HOME}/.cache/snap-appimage/appimagetool-${APPIMAGETOOL_VERSION}-x86_64.AppImage"
  if [[ -e "${APPIMAGETOOL}" ]]; then
    got="$(sha256sum "${APPIMAGETOOL}" | cut -d' ' -f1)"
    [[ "${got}" == "${APPIMAGETOOL_SHA256}" ]] || { echo "error: ${APPIMAGETOOL} has SHA-256 ${got}, not the pinned ${APPIMAGETOOL_SHA256}. Delete it to download it again." >&2; exit 2; }
  else
    echo "Downloading appimagetool ${APPIMAGETOOL_VERSION} to ${APPIMAGETOOL}..."
    mkdir -p "$(dirname "${APPIMAGETOOL}")"
    tmp="$(mktemp "${APPIMAGETOOL}.XXXXXX")"
    curl -fsSL -L "https://github.com/AppImage/appimagetool/releases/download/${APPIMAGETOOL_VERSION}/appimagetool-x86_64.AppImage" -o "${tmp}"
    got="$(sha256sum "${tmp}" | cut -d' ' -f1)"
    if [[ "${got}" != "${APPIMAGETOOL_SHA256}" ]]; then
      rm -f "${tmp}"
      echo "error: the downloaded appimagetool has SHA-256 ${got}, not the pinned ${APPIMAGETOOL_SHA256}; not using it." >&2
      exit 2
    fi
    chmod +x "${tmp}"
    mv "${tmp}" "${APPIMAGETOOL}"
  fi
  [[ -x "${APPIMAGETOOL}" ]] || chmod +x "${APPIMAGETOOL}"
fi

rm -rf "${APP_DIR}"
mkdir -p "${APP_DIR}/usr/bin" "${APP_DIR}/usr/lib" \
         "${APP_DIR}/usr/share/applications" \
         "${APP_DIR}/usr/share/icons/hicolor/256x256/apps" \
         "${OUT_DIR}"

if [[ -n "${SOURCE_COMMIT}" ]]; then
  printf '%s\n' "${SOURCE_COMMIT}" > "${APP_DIR}/snap-source-commit"
  chmod 644 "${APP_DIR}/snap-source-commit"
fi
cp -a "${BIN_SRC}" "${APP_DIR}/usr/bin/snap_boot_linux"
chmod 755 "${APP_DIR}/usr/bin/snap_boot_linux"

# Bundle libSDL3.so.0 (all other runtime deps: libvulkan.so.1, glibc, libstdc++, NVIDIA/Mesa drivers come from the host).
SDL3_PATH="${SNAP_SDL3_PATH:-}"
if [[ -z "${SDL3_PATH}" ]]; then
  for cand in /usr/local/lib/libSDL3.so.0 /opt/sdl3/lib/libSDL3.so.0 /usr/lib64/libSDL3.so.0 /lib64/libSDL3.so.0 /usr/lib/x86_64-linux-gnu/libSDL3.so.0; do
    if [[ -e "${cand}" ]]; then
      SDL3_PATH="$(readlink -f "${cand}")"
      break
    fi
  done
fi
if [[ -z "${SDL3_PATH}" ]] && command -v podman >/dev/null 2>&1 && podman container exists snap-recomp-u22 2>/dev/null; then
  SDL3_TMP="${WORK_DIR}/libSDL3.so.0"
  if podman cp snap-recomp-u22:/usr/local/lib/libSDL3.so.0.4.20 "${SDL3_TMP}" 2>/dev/null || \
     podman cp snap-recomp-u22:/opt/sdl3/lib/libSDL3.so.0.4.20 "${SDL3_TMP}" 2>/dev/null; then
    SDL3_PATH="${SDL3_TMP}"
  fi
fi
if [[ -z "${SDL3_PATH}" ]] && command -v distrobox >/dev/null 2>&1; then
  SDL3_TMP="${WORK_DIR}/libSDL3.so.0"
  if distrobox enter snap-recomp-linux -- bash -c 'cp -L /usr/lib64/libSDL3.so.0 "$1"' _ "${SDL3_TMP}" 2>/dev/null; then
    SDL3_PATH="${SDL3_TMP}"
  fi
fi
if [[ -z "${SDL3_PATH}" || ! -f "${SDL3_PATH}" ]]; then
  echo "error: could not locate libSDL3.so.0 to bundle" >&2
  exit 1
fi
cp -L "${SDL3_PATH}" "${APP_DIR}/usr/lib/libSDL3.so.0"
chmod 755 "${APP_DIR}/usr/lib/libSDL3.so.0"

# Bundle the ShaderHarness. The game translates its shaders at run time through <exe dir>/shader_harness/ShaderHarness.exe
# (runtime/nvn/nvn_shader.cpp RunHarness), so an AppImage without it shows a black screen. Required: the build stops when it is missing.
#   SNAP_SHADER_HARNESS_DIR  a published self-contained harness folder (from scripts/build-shader-harness.sh); default build/shader_harness/publish,
#                            which this script builds when it is absent (needs the .NET 10 SDK and git; the translator source is fetched at its pinned commit).
HARNESS_DIR="${SNAP_SHADER_HARNESS_DIR:-${ROOT_DIR}/build/shader_harness/publish}"
if [[ -z "${SNAP_SHADER_HARNESS_DIR:-}" && ! -f "${HARNESS_DIR}/ShaderHarness.exe" ]]; then
  echo "ShaderHarness not built yet; running scripts/build-shader-harness.sh..."
  "${ROOT_DIR}/scripts/build-shader-harness.sh" "${HARNESS_DIR}" || {
    echo "error: building the ShaderHarness failed; an AppImage without it cannot translate shaders. See scripts/build-shader-harness.sh." >&2
    exit 1
  }
fi
if [[ ! -f "${HARNESS_DIR}/ShaderHarness.exe" || ! -f "${HARNESS_DIR}/ShaderHarness.dll" || ! -f "${HARNESS_DIR}/libcoreclr.so" ]]; then
  echo "error: ${HARNESS_DIR} is not a self-contained linux-x64 ShaderHarness (needs ShaderHarness.exe, ShaderHarness.dll and libcoreclr.so)." >&2
  echo "       Build it with scripts/build-shader-harness.sh or point SNAP_SHADER_HARNESS_DIR at one." >&2
  exit 1
fi
mkdir -p "${APP_DIR}/usr/bin/shader_harness"
cp -a "${HARNESS_DIR}/." "${APP_DIR}/usr/bin/shader_harness/"
chmod 755 "${APP_DIR}/usr/bin/shader_harness/ShaderHarness" "${APP_DIR}/usr/bin/shader_harness/ShaderHarness.exe"

# Bundle Linux x86_64 nstool (MIT + submodules), enabling in-launcher NSP/XCI extraction.
# Required: a release AppImage must never silently ship without pinned nstool.
NSTOOL_BIN="${ROOT_DIR}/build/nstool/nstool"
if [[ "${SNAP_DEV_BUILD:-0}" == "1" && -n "${SNAP_NSTOOL_BIN:-}" ]]; then
  NSTOOL_BIN="${SNAP_NSTOOL_BIN}"
fi
if [[ ! -x "${NSTOOL_BIN}" ]]; then
  if [[ "${SNAP_DEV_BUILD:-0}" == "1" && -n "${SNAP_NSTOOL_BIN:-}" ]]; then
    echo "error: missing executable SNAP_NSTOOL_BIN at ${NSTOOL_BIN}" >&2
    exit 1
  fi
  echo "nstool not built yet; running scripts/build-nstool.sh..."
  "${ROOT_DIR}/scripts/build-nstool.sh" "${NSTOOL_BIN}" || {
    echo "error: building nstool failed; an AppImage without it cannot extract NSP/XCI game dumps. See scripts/build-nstool.sh." >&2
    exit 1
  }
fi
if [[ ! -x "${NSTOOL_BIN}" ]]; then
  echo "error: missing executable nstool at ${NSTOOL_BIN}. Build it with scripts/build-nstool.sh." >&2
  exit 1
fi
cp -a "${NSTOOL_BIN}" "${APP_DIR}/usr/bin/nstool"
chmod 755 "${APP_DIR}/usr/bin/nstool"

# Bundle third-party notices and full license texts (F6: MIT, BSD-2-Clause, Apache-2.0).
DOC_DIR="${APP_DIR}/usr/share/doc/snap-recomp"
mkdir -p "${DOC_DIR}/licenses"
[[ -s "${ROOT_DIR}/THIRD_PARTY_NOTICES.md" ]] || { echo "error: missing ${ROOT_DIR}/THIRD_PARTY_NOTICES.md" >&2; exit 1; }
[[ -s "${ROOT_DIR}/licenses/Apache-2.0.txt" ]] || { echo "error: missing ${ROOT_DIR}/licenses/Apache-2.0.txt" >&2; exit 1; }
cp -a "${ROOT_DIR}/THIRD_PARTY_NOTICES.md" "${DOC_DIR}/THIRD_PARTY_NOTICES.md"
cp -a "${ROOT_DIR}/licenses/Apache-2.0.txt" "${DOC_DIR}/licenses/Apache-2.0.txt"
chmod 644 "${DOC_DIR}/THIRD_PARTY_NOTICES.md" "${DOC_DIR}/licenses/Apache-2.0.txt"
if [[ -f "${ROOT_DIR}/LICENSE" ]]; then
  cp -a "${ROOT_DIR}/LICENSE" "${DOC_DIR}/LICENSE"
  chmod 644 "${DOC_DIR}/LICENSE"
fi

# Generate a clean 256x256 icon without proprietary game assets.
ICON_PNG="${APP_DIR}/new-pokemon-snap-recomp.png"
if ! SNAP_ICON_SRC=none python3 "${ROOT_DIR}/host/make_icon.py" >/dev/null 2>&1 || [[ ! -f "${ROOT_DIR}/host/snap_icon.png" ]]; then
  if command -v magick >/dev/null 2>&1; then
    magick -size 256x256 xc:'#1b263b' -fill '#e0a458' -draw 'circle 128,128 128,44' "${ICON_PNG}"
  elif command -v convert >/dev/null 2>&1; then
    convert -size 256x256 xc:'#1b263b' -fill '#e0a458' -draw 'circle 128,128 128,44' "${ICON_PNG}"
  elif command -v python3 >/dev/null 2>&1 && [[ -f "${ROOT_DIR}/host/make_icon.py" ]]; then
    python3 - "${ROOT_DIR}/host" "${ICON_PNG}" <<'PY'
import sys
sys.path.insert(0, sys.argv[1])
import make_icon
with open(sys.argv[2], 'wb') as f:
    f.write(make_icon.draw_fallback(256))
PY
  else
    echo "error: could not generate AppImage icon" >&2
    exit 1
  fi
else
  if command -v magick >/dev/null 2>&1; then
    magick "${ROOT_DIR}/host/snap_icon.png" -resize 256x256 "${ICON_PNG}"
  else
    cp -a "${ROOT_DIR}/host/snap_icon.png" "${ICON_PNG}"
  fi
fi
cp -a "${ICON_PNG}" "${APP_DIR}/usr/share/icons/hicolor/256x256/apps/new-pokemon-snap-recomp.png"
cp -a "${ICON_PNG}" "${APP_DIR}/.DirIcon"

cat > "${APP_DIR}/new-pokemon-snap-recomp.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=New Pokemon Snap Recomp
Comment=Unofficial Linux port of New Pokemon Snap Recomp
Exec=snap_boot_linux
Icon=new-pokemon-snap-recomp
Categories=Game;
Terminal=false
X-AppImage-Version=${VERSION}
EOF
cp -a "${APP_DIR}/new-pokemon-snap-recomp.desktop" "${APP_DIR}/usr/share/applications/new-pokemon-snap-recomp.desktop"

# AppRun is a file of its own (scripts/AppRun) so its RecompLauncher handling can be tested.
cp "${ROOT_DIR}/scripts/AppRun" "${APP_DIR}/AppRun"
# RecompLauncher reads recomplauncher.json from the AppDir root of the AppImage (docs/recomplauncher.md).
cp "${ROOT_DIR}/recomplauncher.json" "${APP_DIR}/recomplauncher.json"
chmod 755 "${APP_DIR}/AppRun"

# Fail-closed AppImage-wide ELF ABI and component validation (F5 + F6).
command -v python3 >/dev/null 2>&1 || { echo "error: python3 is required for AppDir ABI verification" >&2; exit 1; }
[[ -f "${ROOT_DIR}/scripts/verify-appimage-abi.py" ]] || { echo "error: missing ${ROOT_DIR}/scripts/verify-appimage-abi.py" >&2; exit 1; }
python3 "${ROOT_DIR}/scripts/verify-appimage-abi.py" \
  --appdir "${APP_DIR}" \
  --max-glibc "${EFFECTIVE_MAX_GLIBC}" \
  --max-glibcxx "${EFFECTIVE_MAX_GLIBCXX}" \
  --max-cxxabi "${EFFECTIVE_MAX_CXXABI}"

rm -f "${OUT_FILE}" "${OUT_FILE}.sha256"
mkdir -p "${WORK_DIR}/tmp"
TMPDIR="${WORK_DIR}/tmp" APPIMAGE_EXTRACT_AND_RUN=1 ARCH=x86_64 "${APPIMAGETOOL}" --no-appstream "${APP_DIR}" "${OUT_FILE}"
chmod 755 "${OUT_FILE}"

(cd "${OUT_DIR}" && sha256sum "${OUT_NAME}" > "${OUT_NAME}.sha256")

echo "Built AppImage: ${OUT_FILE}"
ls -lh "${OUT_FILE}" "${OUT_FILE}.sha256"
cat "${OUT_FILE}.sha256"
