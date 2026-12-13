// SPDX-License-Identifier: MIT
// Release metadata (GitHub's releases list) and channel selection. The metadata is NOT trusted for what to install: it only says which release to ask
// about. The signed SHA256SUMS decides what the files must be (verify.h); the tag and prerelease flag the metadata gives are checked against it.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "version.h"

namespace snap_update {

enum class Channel { Stable, Testing };   // Testing = release candidates too ("--update-channel testing")

struct Asset {
    std::string name;
    uint64_t size = 0;
};

struct Release {
    std::string tag;
    Version version;
    bool prerelease = false;
    std::vector<Asset> assets;
    const Asset *find(const std::string &name) const;
};

// The AppImage a release of this tag carries: New-Pokemon-Snap-Linux-<tag>-x86_64.AppImage (scripts/build-appimage.sh).
std::string appimage_asset_name(const std::string &tag);
constexpr const char *kSumsAsset = "SHA256SUMS";
constexpr const char *kSigAsset = "SHA256SUMS.sig";

// Parses the JSON array of `GET /repos/<repo>/releases`. Entries that are drafts, have a tag this port does not use, or whose prerelease flag disagrees with
// the tag (an `-rc.M` tag must be a prerelease and only those) are dropped and counted in *skipped. False when the text is not a JSON array.
bool parse_releases(const std::string &json, std::vector<Release> *out, int *skipped, std::string *err);

// The newest release on the channel that is newer than `current` and carries the AppImage, SHA256SUMS and SHA256SUMS.sig. nullptr when there is none.
const Release *select_update(const std::vector<Release> &releases, const Version &current, Channel channel);

}  // namespace snap_update
