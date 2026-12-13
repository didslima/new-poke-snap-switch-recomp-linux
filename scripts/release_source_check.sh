#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# release_source_check.sh TAG SOURCE_COMMIT   (env: REPO=owner/name, GH_TOKEN; run from a checkout of the default branch)
# The rules for the commit a release is built from (docs/release-signing-setup.md, "Source commit policy"). Fails, with a message, unless:
#   - SOURCE_COMMIT is a full 40-character lowercase hex SHA that exists in $REPO;
#   - it is the tip of, or an ancestor of the tip of, one of the branches listed in .github/release-source-branches (exact names, no patterns);
#   - the tag does not exist yet (the publish job creates it, at SOURCE_COMMIT).
# Prints "source_branch=<the first listed branch that contains it>" on success. Needs gh and jq; reads only.
set -euo pipefail
TAG=${1:?tag}
SRC=${2:?source commit}
: "${REPO:?REPO}"
POLICY="$(dirname "$0")/../.github/release-source-branches"

[[ "$SRC" =~ ^[0-9a-f]{40}$ ]] || { echo "::error::source_commit must be a full 40-character lowercase hex commit SHA"; exit 1; }
[[ "$TAG" =~ ^v[0-9]+\.[0-9]+\.[0-9]+-linux\.[0-9]+(-rc\.[0-9]+)?$ ]] || { echo "::error::'$TAG' is not a release tag"; exit 1; }
[[ -f "$POLICY" ]] || { echo "::error::the policy file .github/release-source-branches is missing"; exit 1; }

got=$(gh api "repos/$REPO/commits/$SRC" --jq .sha 2>/dev/null || true)
[[ "$got" == "$SRC" ]] || { echo "::error::commit $SRC does not exist in $REPO"; exit 1; }

# the tag must be new: GitHub's matching-refs also returns longer names with the same prefix, so compare exactly
n=$(gh api "repos/$REPO/git/matching-refs/tags/$TAG" --jq "[.[] | select(.ref == \"refs/tags/$TAG\")] | length")
[[ "$n" == 0 ]] || { echo "::error::the tag $TAG already exists"; exit 1; }

found=""
branches=0
while IFS= read -r b || [[ -n "$b" ]]; do
  b=${b%%#*}; b=$(echo "$b" | tr -d '[:space:]')
  [[ -n "$b" ]] || continue
  [[ "$b" =~ ^[A-Za-z0-9][A-Za-z0-9._/-]{0,100}$ && "$b" != *..* && "$b" != */ ]] || { echo "::error::bad branch name in the policy file"; exit 1; }
  branches=$((branches + 1))
  # a branch whose name is also a tag name could be read by GitHub as the tag: refuse such a policy entry instead of guessing
  nt=$(gh api "repos/$REPO/git/matching-refs/tags/$b" --jq "[.[] | select(.ref == \"refs/tags/$b\")] | length")
  [[ "$nt" == 0 ]] || { echo "::error::the policy branch '$b' has the same name as a tag; rename one of them"; exit 1; }
  # the name is percent-encoded segment by segment (the allowed characters are already restricted above; '/' stays a separator)
  qb=$(python3 -c 'import sys, urllib.parse; print(urllib.parse.quote(sys.argv[1], safe="/"))' "$b")
  st=$(gh api "repos/$REPO/compare/$qb...$SRC" --jq .status 2>/dev/null || true)
  # compare base...head: head is behind base when it is an ancestor of the branch tip; identical when it is the tip
  if [[ "$st" == behind || "$st" == identical ]]; then found=$b; break; fi
done < "$POLICY"
[[ "$branches" -gt 0 ]] || { echo "::error::the policy file lists no branch"; exit 1; }
[[ -n "$found" ]] || { echo "::error::commit $SRC is not on any branch permitted by .github/release-source-branches"; exit 1; }
echo "source_branch=$found"
