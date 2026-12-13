// SPDX-License-Identifier: MIT
#include "release.h"

#include "../hle/json_lite.h"
#include "sums.h"

namespace snap_update {

const Asset *Release::find(const std::string &name) const {
    for (const Asset &a : assets) if (a.name == name) return &a;
    return nullptr;
}

std::string appimage_asset_name(const std::string &tag) { return "New-Pokemon-Snap-Linux-" + tag + "-x86_64.AppImage"; }

bool parse_releases(const std::string &json, std::vector<Release> *out, int *skipped, std::string *err) {
    hle::Json root;
    std::string e;
    if (!hle::json_parse(json, root, e)) { if (err) *err = "unreadable release list: " + e; return false; }
    if (root.type != hle::Json::Arr) { if (err) *err = "the release list is not a JSON array"; return false; }
    std::vector<Release> rels;
    int skip = 0;
    for (const hle::Json &j : root.a) {
        if (j.type != hle::Json::Obj) { skip++; continue; }
        const hle::Json *tag = j.get("tag_name"), *pre = j.get("prerelease"), *draft = j.get("draft"), *assets = j.get("assets");
        if (!tag || tag->type != hle::Json::Str || !pre || pre->type != hle::Json::Bool) { skip++; continue; }
        if (draft && draft->type == hle::Json::Bool && draft->b) { skip++; continue; }
        Release r;
        r.tag = tag->s;
        if (r.tag.empty() || r.tag[0] != 'v' || !parse_version(r.tag, &r.version)) { skip++; continue; }
        r.prerelease = pre->b;
        if (r.prerelease != r.version.rc) { skip++; continue; }
        if (assets && assets->type == hle::Json::Arr) {
            for (const hle::Json &a : assets->a) {
                const hle::Json *n = a.get("name"), *s = a.get("size");
                if (!n || n->type != hle::Json::Str || !valid_asset_name(n->s)) continue;
                Asset as;
                as.name = n->s;
                if (s && s->type == hle::Json::Num && s->n >= 0 && s->n < 9e15) as.size = (uint64_t)s->n;
                r.assets.push_back(as);
            }
        }
        rels.push_back(std::move(r));
    }
    if (skipped) *skipped = skip;
    *out = std::move(rels);
    return true;
}

const Release *select_update(const std::vector<Release> &releases, const Version &current, Channel channel) {
    const Release *best = nullptr;
    for (const Release &r : releases) {
        if (r.prerelease && channel == Channel::Stable) continue;
        if (compare_versions(r.version, current) <= 0) continue;
        if (!r.find(appimage_asset_name(r.tag)) || !r.find(kSumsAsset) || !r.find(kSigAsset)) continue;
        if (!best || compare_versions(r.version, best->version) > 0) best = &r;
    }
    return best;
}

}  // namespace snap_update
