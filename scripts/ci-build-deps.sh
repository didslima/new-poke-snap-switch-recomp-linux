#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Builds the two dependencies the Linux tests need that Ubuntu 22.04 does not ship in a usable version, from sources pinned by commit:
#   SDL3 release-3.4.20 and the Vulkan headers v1.4.341 (the build needs newer headers than Ubuntu 22.04's).
#   scripts/ci-build-deps.sh <prefix>      -> <prefix>/sdl3 and <prefix>/vulkan-headers
# Each source is fetched by full commit SHA and the checked-out HEAD must equal that SHA, so a moved tag cannot change what is built.
# Run by .github/workflows/ci.yml (cached by this file's hash) and usable by hand.
set -euo pipefail
PREFIX="${1:?usage: ci-build-deps.sh <prefix>}"
PREFIX="$(mkdir -p "${PREFIX}" && cd "${PREFIX}" && pwd)"

SDL_URL="https://github.com/libsdl-org/SDL.git"
SDL_COMMIT="f00dc919ca35b9756316e86c4777392de442f9b2"          # release-3.4.20
VKH_URL="https://github.com/KhronosGroup/Vulkan-Headers.git"
VKH_COMMIT="b5c8f996196ba4aa6d8f97e52b5d3b6e70f7e4e2"          # v1.4.341

fetch_pinned() {   # url commit dir
  local url="$1" commit="$2" dir="$3"
  rm -rf "${dir}"
  mkdir -p "${dir}"
  git -C "${dir}" init -q
  git -C "${dir}" remote add origin "${url}"
  git -C "${dir}" fetch -q --depth 1 origin "${commit}"
  git -C "${dir}" checkout -q --detach FETCH_HEAD
  local have
  have="$(git -C "${dir}" rev-parse HEAD)"
  [[ "${have}" == "${commit}" ]] || { echo "error: ${url} gave ${have}, expected ${commit}" >&2; exit 1; }
}

SRC="$(mktemp -d)"
trap 'rm -rf "${SRC}"' EXIT

echo "== Vulkan headers ${VKH_COMMIT}"
fetch_pinned "${VKH_URL}" "${VKH_COMMIT}" "${SRC}/vkh"
cmake -S "${SRC}/vkh" -B "${SRC}/build/vkh" -G Ninja -DCMAKE_INSTALL_PREFIX="${PREFIX}/vulkan-headers" > /dev/null
cmake --install "${SRC}/build/vkh" > /dev/null
grep -q "VK_HEADER_VERSION 341" "${PREFIX}/vulkan-headers/include/vulkan/vulkan_core.h"

echo "== SDL3 ${SDL_COMMIT}"
fetch_pinned "${SDL_URL}" "${SDL_COMMIT}" "${SRC}/sdl"
cmake -S "${SRC}/sdl" -B "${SRC}/build/sdl" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="${PREFIX}/sdl3" \
  -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF -DSDL_INSTALL_TESTS=OFF -DSDL_UNIX_CONSOLE_BUILD=ON -DSDL_X11=OFF -DSDL_WAYLAND=OFF -DSDL_KMSDRM=OFF > /dev/null
cmake --build "${SRC}/build/sdl" > /dev/null
cmake --install "${SRC}/build/sdl" > /dev/null
ls "${PREFIX}/sdl3"/lib*/libSDL3.so* > /dev/null
echo "dependencies installed in ${PREFIX}"
