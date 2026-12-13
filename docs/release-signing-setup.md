# Release signing: setup (you do these steps; nothing here is automated)

**The private key is created and kept by you. It is never committed, pasted into an issue or a chat, put in a repository folder, or given to an assistant or any tool that is not your own shell.** Everything below runs on your machine or in GitHub's settings. How the pieces fit: [updates.md](updates.md). The workflow: `.github/workflows/release.yml`. The release itself: [release-process.md](release-process.md).

Linux x86_64 only. The commands were run with a **disposable** key to capture the outputs shown (OpenSSL 4.0.3, Python 3, bash). The GitHub steps (the `gh api` calls and the Settings pages) have **not** been run by the person who wrote them; the first thing to do with them is the rehearsal in Part 3.

## The order, and why

1. **Part 1** make the production key pairs, offline. They stay on your machine; nothing is uploaded.
2. **Part 2** configure the three GitHub environments. No secret yet.
3. **Part 3** rehearse the whole workflow with a **disposable** key pair and a **throw-away tag**, in a throw-away repository. No production key is involved.
4. **Part 4** only after the rehearsal went as described: put the production public keys in the app and the production private key in GitHub.
5. **Part 5** checks, **Part 6** backup, **Part 7** rotation and compromise.

Why a throw-away repository for the rehearsal: GitHub starts a `workflow_dispatch` workflow only if the file is on the repository's **default branch**. `release.yml` is not on `main` of this repository (PR #3 is not merged, and a read-only check showed no `.github/workflows` on `main`), so it cannot be dispatched here yet. A second, public repository whose default branch is the branch under test has none of that problem, and nothing it publishes is real. Environment protection rules (required reviewers, branch rules) are free for public repositories; for a private repository they need a paid plan.

## Part 1. Make the production key pairs (offline, trusted machine)

`current` signs releases now; `next` is the spare for rotation and for recovery after a compromise.

```sh
cd ~                                   # NOT inside any repository or synced folder
umask 077
mkdir snap-release-keys && cd snap-release-keys
openssl version                        # needs OpenSSL 3.0 or newer
openssl genpkey -algorithm ed25519 -out snap-release-current.pem
openssl genpkey -algorithm ed25519 -out snap-release-next.pem
for k in current next; do
  echo -n "$k public key: "; openssl pkey -in snap-release-$k.pem -pubout -outform DER | tail -c 32 | od -An -tx1 | tr -d ' \n'; echo
done
stat -c '%a %n' snap-release-*.pem
```

Expected (the hex digits will differ; the shape is what matters):

```
OpenSSL 3.x.y ...
current public key: f490f78540c7e72637589bf731d02d42a0be3a140512df13d918a23303900672
next public key: 80ed439c1f90da4daef34dba4febb5cd12b6fd26051da6fa5f05befeccae991a
600 snap-release-current.pem
600 snap-release-next.pem
```

The two 64-hex-digit lines are the **public** keys; those are the only values that ever go into the repository. A `.pem` file is three lines: `-----BEGIN PRIVATE KEY-----`, one base64 line, `-----END PRIVATE KEY-----`.

Do not paste a `.pem`, or the output of `cat` on one, anywhere. If you did by mistake: treat that key as compromised and make a new one.

## Part 2. GitHub environments (no secret yet)

Three environments, all in the repository that will publish releases (do the same in the rehearsal repository first, Part 3). Replace `OWNER/REPO`; look up your numeric user id once with `gh api users/<your-login> --jq .id`.

```sh
REPO=OWNER/REPO; UID_=<your numeric id>

# signing: a required approval, and only runs of the default branch (main): the workflow can only be dispatched from main (see below)
gh api -X PUT repos/$REPO/environments/release-signing --input - <<JSON
{"reviewers":[{"type":"User","id":$UID_}],"prevent_self_review":false,
 "deployment_branch_policy":{"protected_branches":false,"custom_branch_policies":true}}
JSON
gh api -X POST repos/$REPO/environments/release-signing/deployment-branch-policies -f name='main' -f type=branch

# publishing a STABLE release: a second, separate approval
gh api -X PUT repos/$REPO/environments/release-publish-stable --input - <<JSON
{"reviewers":[{"type":"User","id":$UID_}],"prevent_self_review":false,
 "deployment_branch_policy":{"protected_branches":false,"custom_branch_policies":true}}
JSON
gh api -X POST repos/$REPO/environments/release-publish-stable/deployment-branch-policies -f name='main' -f type=branch

# publishing a RELEASE CANDIDATE: no extra approval (the signing approval still applies to every run)
gh api -X PUT repos/$REPO/environments/release-publish-rc --input - <<JSON
{"deployment_branch_policy":{"protected_branches":false,"custom_branch_policies":true}}
JSON
gh api -X POST repos/$REPO/environments/release-publish-rc/deployment-branch-policies -f name='main' -f type=branch
```

What each setting means:

- **Required reviewers.** The job waits until a listed person approves it in the Actions UI. With one maintainer that is you (GitHub allows it while `prevent_self_review` is false). If a second trusted person exists, add them and set `prevent_self_review` to `true`; then you cannot approve your own run.
- **Deployment branches.** A job that names the environment is only allowed to run for a ref that matches: here only `main`. A run dispatched from any other branch (a pull-request branch, a branch with an edited copy of the workflow) or from a tag is refused by GitHub before the secret is available. `release.yml` also refuses to start anywhere but the default branch, but that check is inside the file, so a modified copy on another branch could delete it: the **environment rule and branch protection on `main` (reviewed merges only) are the real guard**, because they decide what code can ever reach the signing key. The AppImage's source commit is a different thing and may come from `release/*` (see "Source commit policy").
- **Stable needs two approvals.** `release-signing` approves the signature; `release-publish-stable` separately approves making it public. A release candidate needs only the signing approval, and an RC can never become the Latest release.
- Names are fixed in the workflow: `release-signing`, `release-publish-stable`, `release-publish-rc`. Do not rename them.

Check what you set (nothing here shows a secret):

```sh
for e in release-signing release-publish-stable release-publish-rc; do
  echo "== $e"
  gh api repos/$REPO/environments/$e --jq '{reviewers: [.protection_rules[]? | select(.type=="required_reviewers") | .reviewers[].reviewer.login], custom_branch_policies: .deployment_branch_policy.custom_branch_policies}'
  gh api repos/$REPO/environments/$e/deployment-branch-policies --jq '.branch_policies[] | "\(.type) \(.name)"'
done
```

Expected: `release-signing` and `release-publish-stable` list your login as reviewer; `release-publish-rc` lists none; all three print `custom_branch_policies: true` and exactly one policy line, `branch main` (no `release/*`, no `tag v*`). (These response shapes come from GitHub's API description; if a field differs, compare with Settings → Environments.)

Repository settings to check once (Settings → Actions → General):

- Workflow permissions: **Read repository contents** (a read-only check showed this is already the default).
- *Fork pull request workflows*: require approval for all outside collaborators; leave "Send write tokens to workflows from fork pull requests" and "Send secrets to workflows from fork pull requests" **off**.
- Turn on **"Require actions to be pinned to a full-length commit SHA"** (the same page; the API currently reports `sha_pinning_required: false`). Every action in both workflows already is.
- Branch protection for `main` and `release/*`: require a pull request and a review, and add a `CODEOWNERS` entry for `.github/`, `scripts/release_sign.py`, `scripts/release_verify.cpp` and `runtime/updater/`, with you as the owner.

## Part 3. Rehearsal with a disposable key and a throw-away tag

Goal: see the `collect`, `inspect`, `sign` and `publish` jobs run on GitHub once, with nothing real at stake. The first run on GitHub is expected to find a problem: neither workflow has ever run there.

1. **Create the throw-away repository** (public, an unrelated name). Its `main` carries the reviewed tooling (it is the branch the workflow is dispatched from, and the only one the environments admit, as in production), and `release/v1.4.0`, the branch the source policy lists, carries the same commit:

   ```sh
   RHS=OWNER/snap-release-rehearsal
   gh repo create $RHS --public --description "throw-away: release workflow rehearsal"
   cd <your checkout of the reviewed tooling, e.g. the PR branch>
   git push https://github.com/$RHS.git HEAD:refs/heads/main HEAD:refs/heads/release/v1.4.0
   gh repo edit $RHS --default-branch main
   ```

2. **Make the disposable key pair** in a throw-away folder (never the production one):

   ```sh
   mkdir -p ~/rehearsal-keys && cd ~/rehearsal-keys && umask 077
   openssl genpkey -algorithm ed25519 -out disposable.pem
   openssl pkey -in disposable.pem -pubout -outform DER | tail -c 32 | od -An -tx1 | tr -d ' \n'; echo
   ```

3. **Embed only the disposable public key** in a commit on the rehearsal repository's `main` (in a separate clone, so your real checkout is untouched):

   ```sh
   git clone --branch main https://github.com/$RHS.git ~/rehearsal-clone && cd ~/rehearsal-clone
   sed -i "s|kReleaseKeyCurrent = \"\"|kReleaseKeyCurrent = \"<disposable public hex>\"|" runtime/updater/release_keys.h
   python3 scripts/release_sign.py keys        # must print exactly that hex
   git commit -am "rehearsal: disposable key" && git push origin main
   ```

4. **Configure the three environments in the rehearsal repository** (Part 2 with `REPO=$RHS`), then add the disposable key as the environment secret:

   ```sh
   gh secret set SNAP_RELEASE_SIGNING_KEY --env release-signing --repo $RHS < ~/rehearsal-keys/disposable.pem
   ```

5. **Make a draft release** with a throw-away tag. The file must be named exactly as below and have an AppImage-shaped header; it is a dummy, not a game build:

   ```sh
   TAG=v0.0.1-linux.1-rc.1
   SRC=$(git rev-parse origin/release/v1.4.0)   # the tip of a branch listed in .github/release-source-branches (not the key commit, which is only on main)
   python3 scripts/make_dummy_appimage.py --out "New-Pokemon-Snap-Linux-$TAG-x86_64.AppImage" --commit "$SRC"   # a dummy, not runnable: its squashfs holds snap-source-commit
   gh release create $TAG --repo $RHS --draft --prerelease --title "rehearsal" --notes "throw-away" "New-Pokemon-Snap-Linux-$TAG-x86_64.AppImage"
   ```

6. **Dry run** (`dry_run=true` is the default and publishes nothing):

   ```sh
   gh workflow run release.yml --repo $RHS --ref main -f tag=$TAG -f source_commit=$SRC -f dry_run=true -f make_latest=false
   gh run list --repo $RHS --workflow release.yml --limit 1
   ```

   Read the `collect` log: it prints `SHA256SUMS`; compare the hash with `sha256sum` of your local dummy file. Approve `release-signing` in the Actions UI. The `sign` log must end with `verified: v0.0.1-linux.1-rc.1 at <the 40-hex source commit> (current key), 1 assets`. The `publish` job is skipped.

7. **Publish path, release candidate:** run again with `-f dry_run=false`; approve `release-signing`; the RC publishes without a second approval. Check the release is a prerelease, is **not** Latest, and has the AppImage, `SHA256SUMS` and `SHA256SUMS.sig`.
8. **Publish path, stable:** make a second draft the same way as step 5 with `TAG=v0.0.2-linux.1` (a file with that tag in its name, and no `--prerelease`), run with `dry_run=false`, and confirm that it stops for `release-publish-stable` after the signing approval. With `make_latest=false` it must not become Latest.
9. **Things that must be refused** (each should fail early with a clear message): a tag that is not in the draft; a draft whose `prerelease` flag does not match the tag; a `source_commit` that does not exist, is on no permitted branch, or differs from the commit the AppImage declares; a tag that already exists; an extra asset in the draft; a dispatch from any branch other than the default branch. After a publish, the tag must point at `source_commit` and not at the tip of `main`.
10. **Clean up:** `gh secret delete SNAP_RELEASE_SIGNING_KEY --env release-signing --repo $RHS`, then delete the rehearsal repository (`gh repo delete $RHS`, or Settings → Danger zone), then `shred -u ~/rehearsal-keys/disposable.pem` (or delete it) and `rm -rf ~/rehearsal-clone`. The disposable public key must not remain anywhere in the real repository.

Only continue when every step behaved as described. If something differs, stop and fix the workflow first (it is code, and it is reviewable).

## Part 4. Production: public keys into the app, private key into GitHub

Only after Part 3, and only on the real repository.

1. `release.yml` (and the scripts, updater sources and `third_party/monocypher` it builds the verifier from) must be on the **default branch `main`** before a real release can be dispatched: GitHub only starts a `workflow_dispatch` workflow from the default branch. Merging a PR into `release/*` (for example PR #3) does not do this. Bring them to `main` with their own reviewed PR. The draft release needs no target: the publish job creates the tag at `source_commit` (Source commit policy).
2. Put the two **public** hex strings in `runtime/updater/release_keys.h` and commit through a normal reviewed change:

   ```cpp
   inline constexpr const char *kReleaseKeyCurrent = "<current public hex>";
   inline constexpr const char *kReleaseKeyNext = "<next public hex>";
   ```

   Until this is done the updater refuses to install anything (no key) and the signing job refuses to run (`no public key is embedded`).
3. **Self-test the production key on your machine** before GitHub ever sees it. This signs a dummy file with the real key and checks it the way the app does; the key is read from your file into a variable of one command and goes nowhere else:

   ```sh
   cd <your checkout, with the keys committed>
   mkdir -p /tmp/selftest && echo hello > /tmp/selftest/x.AppImage
   python3 scripts/release_sign.py sums --tag v0.0.1-linux.1-rc.1 --source 0123456789abcdef0123456789abcdef01234567 --out /tmp/selftest/SHA256SUMS /tmp/selftest/x.AppImage
   mapfile -t K < <(python3 scripts/release_sign.py keys)
   SNAP_RELEASE_SIGNING_KEY="$(cat ~/snap-release-keys/snap-release-current.pem)" \
     python3 scripts/release_sign.py sign --in /tmp/selftest/SHA256SUMS --out /tmp/selftest/SHA256SUMS.sig --expect-pub "${K[0]}" --expect-pub "${K[1]}"
   python3 scripts/release_sign.py pubpem --hex "${K[0]}" > /tmp/selftest/pub.pem
   openssl pkeyutl -verify -pubin -inkey /tmp/selftest/pub.pem -rawin -in /tmp/selftest/SHA256SUMS -sigfile /tmp/selftest/SHA256SUMS.sig
   rm -rf /tmp/selftest
   ```

   Expected: no output from the `sign` command, then `Signature Verified Successfully`. A wrong key prints `the signing key (public half ...) is not one of the keys the app embeds; refusing to sign` and writes nothing.
4. **Store the private key as an environment secret of `release-signing` only** (never a repository secret), read from the file, not from the command line:

   ```sh
   REPO=OWNER/REPO
   gh secret set SNAP_RELEASE_SIGNING_KEY --env release-signing --repo $REPO < ~/snap-release-keys/snap-release-current.pem
   gh secret list --repo $REPO                      # must NOT list SNAP_RELEASE_SIGNING_KEY
   gh secret list --env release-signing --repo $REPO   # must list it once
   ```

   `next` never goes into GitHub until you rotate.

## Part 5. How the secret is protected (what to check)

- It is an environment secret: GitHub gives it to a job **only when that job names the environment and its protection rules passed** (your approval and the branch/tag rule). Other jobs, other workflows and fork pull requests cannot read it.
- The workflow has no `pull_request`, `pull_request_target`, `push` or `schedule` trigger: it only starts when someone with write access dispatches it by hand (`tests/platform/release_workflow_test.py` pins this).
- Only the `sign` job names `release-signing`, and only its step `Sign SHA256SUMS` has the secret in its environment. The script writes it to a mode-0600 file in a private temporary folder for one `openssl` call, overwrites and removes it, and refuses to sign unless the key's public half is one embedded in the app. It prints nothing about the key.
- `collect` and `publish` have no secret. A stable release also needs your second approval on `release-publish-stable`.
- **Residual risk you accept:** the signing step runs the script from the commit that was dispatched. The branch/tag rule, branch protection and your reading of the diff before approving are what make that commit trustworthy. Approve a signing run only for a commit you have reviewed.
- GitHub masks secret values in logs, but treat the logs as sensitive: never add `set -x`, `env` or `printenv` to the signing job.

## Part 6. Backup

- Keep **two encrypted copies** of `snap-release-current.pem` and **two** of `snap-release-next.pem`, in different places: a password manager that stores files or notes, plus an encrypted USB drive or a hardware token kept elsewhere. Losing `current` is recoverable (sign the next release with `next`, Part 7); losing both is not recoverable in-band: users would have to install by hand.
- The GitHub secret is **not** a backup: GitHub never shows it again.
- Do not keep a `.pem` in a repository folder, a synced folder (cloud drive, Syncthing), an unencrypted backup, or shell history. After a mistake, `history -c`, and treat the key as exposed.
- Test the restore once: decrypt a copy, run Part 4 step 3 with it.

## Part 7. Rotation and compromise

Full procedure: [updates.md, "Key rotation"](updates.md#key-rotation). In short:

- **Planned rotation.** Ship a release signed with K1 that embeds `next = K2` and wait until users took it. Then replace the secret with K2 (`gh secret set ... < snap-release-next.pem`), publish the next release signed with K2, built with `current = K2`, `next = K3`. Destroy K1.
- **Suspected compromise of the GitHub secret.** Delete the secret (`gh secret delete SNAP_RELEASE_SIGNING_KEY --env release-signing --repo $REPO`) and disable the workflow immediately; sign a release with `next` from a trusted machine (Part 4 step 3's command shape, with `next`), embedding a fresh `next`; publish a notice.
- **Both keys compromised:** no in-band recovery; users install a new AppImage by hand from a source they trust.

## Source commit policy

Every release names the commit it was built from, `source_commit`, and the workflow enforces:

1. The commit exists in this repository and is a full 40-character lowercase SHA.
2. It is the tip of, or an ancestor of the tip of, a branch **listed in `.github/release-source-branches`** (exact names, one per line, no patterns). Today that is `release/v1.4.0`, because that is where this project's release tags already live: `v1.3.0-linux.1-rc1`, `v1.3.0-linux.31` and `v1.4.0-linux.1` are all on it (and none on `main`, which has diverged from it). The 1.5.0 work reaches that branch through PR #3. The list lives on `main`, so adding a branch is a reviewed pull request, not a workflow input.
3. The tag does not exist yet. Checked in `collect`, and again in `publish` after the last approval (a window of seconds before the tag is created).
4. The AppImage itself declares the same commit: `scripts/build-appimage.sh` writes it to `snap-source-commit` in the AppDir, and a separate `inspect` job reads it back out of the squashfs with `unsquashfs` (the file is never run). That job is the only one that opens the uploaded file and it holds nothing worth stealing: a read-only repository token, no secret, no environment, no artifact upload; its one result is a job output. `sign` and `publish` do not trust it blindly: each checks the output is a full 40-hex SHA equal to the requested `source_commit` (a guard against typos and mixed-up files; it is **not** a trust boundary, because a compromised `inspect` can simply repeat the requested value, so the signed header and the tag always use the requested value, never the output), and builds the verifier from its own checkout rather than taking a binary from an artifact. Artifacts are not trusted either: a compromised job can probably replace one through the runner's artifact token, so `collect` publishes the SHA-256 of `SHA256SUMS` as a job output (which later jobs cannot change); `sign` and `publish` refuse a `SHA256SUMS` that does not match it, and `publish` additionally re-downloads the draft's assets and re-hashes them. A compromised `unsquashfs` could therefore only make `inspect` misreport the declared commit; it cannot reach the signing key, the verifier or the signed checksums. The build script refuses to package when tracked files are modified, or when the project folder is nested inside another git repository (git's top level must be the project itself, so an outer repository's commit can never be recorded), so the recorded commit is the checkout's `HEAD` when the AppImage was packaged. It does not prove the prebuilt binary, generated code or libraries it packages were compiled from that commit (they are not rebuilt by the script).
5. The commit is in the signed header of `SHA256SUMS` (`source=`), and the verifier the workflow builds from `main` checks it against the input after signing and again before publishing.
6. The publish job (after the `release-publish-stable` or `release-publish-rc` approval) creates `refs/tags/<tag>` at exactly `source_commit`, publishes the draft, and checks the tag points there.

The workflow runs only from `main`: GitHub starts a dispatch workflow from the default branch's file, `collect` refuses any other ref, and the three environments admit only `main` (Part 2). Its own code is therefore the reviewed code of `main`, whatever branch the AppImage was built from. (Anyone with write access can dispatch a modified copy from another branch; only the environment rule and branch protection stop that from reaching the key.)

### What the source commit does and does not prove

The signature authenticates **the maintainer's declaration** of the source commit, and the checks above make that declaration consistent (the file, the signed record, the tag and the input all name the same commit, which is on a permitted branch). It does **not** independently prove a reproducible compilation: the AppImage contains code generated from the maintainer's own game dump, which must never be on a CI runner, so nobody else, including this workflow, can rebuild it and compare. Someone with the signing key and the approvals can still declare a commit that is not what they compiled. Treat the tag as "the source the maintainer says this was built from", reviewable in the repository, not as a build attestation.

### If a publish run fails half way

`publish` uploads `SHA256SUMS` and `SHA256SUMS.sig` to the draft, then creates the tag at `source_commit`, then publishes the draft. After a failure, check the state before re-running: delete `SHA256SUMS` and `SHA256SUMS.sig` from the draft (collect refuses a draft that holds anything but the AppImage), and delete the tag if it was created but the release is still a draft (`gh api -X DELETE repos/OWNER/REPO/git/refs/tags/TAG`; the source check refuses an existing tag). If the release is already public, do not re-run: the tag-target check at the end only reports.

Releases made with this workflow carry `SHA256SUMS` format 2. An updater that only knows format 1 reports "missing or unsupported header" for them; the Linux updater has not shipped in a release yet (v1.4.0-linux.1 has none), so no installed build is affected.

## What this does not cover

- The first install is not protected by signatures: you trust where you downloaded it.
- There is no freshness guarantee beyond "newer than the running version"; whoever controls the repository can withhold updates.
- A signature proves your signing job approved the files; it says nothing about bugs.
