// SPDX-License-Identifier: MIT
// Version and tag parsing for the Linux port's releases: `[v]X.Y.Z-linux.N` (stable) and `[v]X.Y.Z-linux.N-rc.M` (release candidate).
// Ordering is by the numbers, never by text: 1.5.0-linux.2 > 1.5.0-linux.1 > 1.5.0-linux.1-rc.2 > 1.5.0-linux.1-rc.1, and 1.5.0-linux.10 > 1.5.0-linux.9.
// Anything else (old tags such as v1.2.0, the "-rc1" spelling of the 1.3.0 builds, a development version) does not parse and is never an update.
#pragma once

#include <string>

namespace snap_update {

struct Version {
    int major = 0, minor = 0, patch = 0;
    int linux_rev = 0;   // N in -linux.N
    bool rc = false;     // release candidate
    int rc_num = 0;      // M in -rc.M (0 for a stable version)
};

// Strict: optional leading 'v', numbers of 1 to 6 digits without leading zeros (linux.N and rc.M start at 1), nothing else. False for anything that is not one.
bool parse_version(const std::string &s, Version *out);

// <0, 0, >0. An RC is older than the stable version with the same numbers.
int compare_versions(const Version &a, const Version &b);

// "v1.5.0-linux.1" / "v1.5.0-linux.1-rc.2": the tag the release carries.
std::string version_tag(const Version &v);

}  // namespace snap_update
