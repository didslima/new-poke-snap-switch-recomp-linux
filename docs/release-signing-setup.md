# Release signing: one-time setup (you do these steps; nothing here is automated)

This is the checklist for the maintainer. **The private key is created and kept by you. It is never committed, pasted into an issue, or given to an assistant.** Everything below runs on your machine or in GitHub's settings. How it all fits: [updates.md](updates.md). The workflow: `.github/workflows/release.yml`.

## 1. Make two key pairs (offline, trusted machine)

`current` signs releases now; `next` is the spare for rotation and for recovery after a compromise ([updates.md](updates.md#key-rotation)).

```sh
umask 077
openssl genpkey -algorithm ed25519 -out snap-release-current.pem
openssl genpkey -algorithm ed25519 -out snap-release-next.pem
for k in current next; do
  echo -n "$k public key: "; openssl pkey -in snap-release-$k.pem -pubout -outform DER | tail -c 32 | od -An -tx1 | tr -d ' \n'; echo
done
```

Needs OpenSSL 3. The 64-hex-digit lines are the **public** keys.

- Store both `.pem` files in an encrypted place (password manager, hardware token, encrypted USB). Keep a second copy of `next` somewhere separate.
- `next` never goes into GitHub until you rotate.
- Do not keep the `.pem` files in a repository folder, a synced folder, or a shell history (`history -c` after pasting anything by mistake).

## 2. Put the public keys in the app

Edit `runtime/updater/release_keys.h`:

```cpp
inline constexpr const char *kReleaseKeyCurrent = "<current public hex>";
inline constexpr const char *kReleaseKeyNext = "<next public hex>";
```

Commit that through a normal reviewed change. Until it is done the updater refuses to install anything (no key), and the signing job refuses to run (`no public key is embedded`).

## 3. GitHub environments and the secret

Replace `OWNER/REPO` and look up your numeric user id once: `gh api users/<your-login> --jq .id`.

```sh
REPO=OWNER/REPO; UID_=<your numeric id>

# signing: a required approval, only branches release/* and tags v*
gh api -X PUT repos/$REPO/environments/release-signing --input - <<JSON
{"reviewers":[{"type":"User","id":$UID_}],"prevent_self_review":false,
 "deployment_branch_policy":{"protected_branches":false,"custom_branch_policies":true}}
JSON
gh api -X POST repos/$REPO/environments/release-signing/deployment-branch-policies -f name='release/*' -f type=branch
gh api -X POST repos/$REPO/environments/release-signing/deployment-branch-policies -f name='v*' -f type=tag

# publishing a stable release: a second, separate approval
gh api -X PUT repos/$REPO/environments/release-publish-stable --input - <<JSON
{"reviewers":[{"type":"User","id":$UID_}],"prevent_self_review":false,
 "deployment_branch_policy":{"protected_branches":false,"custom_branch_policies":true}}
JSON
gh api -X POST repos/$REPO/environments/release-publish-stable/deployment-branch-policies -f name='release/*' -f type=branch
gh api -X POST repos/$REPO/environments/release-publish-stable/deployment-branch-policies -f name='v*' -f type=tag

# publishing a release candidate: no extra approval (the signing approval still applies)
gh api -X PUT repos/$REPO/environments/release-publish-rc --input - <<JSON
{"deployment_branch_policy":{"protected_branches":false,"custom_branch_policies":true}}
JSON
gh api -X POST repos/$REPO/environments/release-publish-rc/deployment-branch-policies -f name='release/*' -f type=branch
gh api -X POST repos/$REPO/environments/release-publish-rc/deployment-branch-policies -f name='v*' -f type=tag

# the secret: an ENVIRONMENT secret of release-signing only (never a repository secret), read from the file, not from the command line
gh secret set SNAP_RELEASE_SIGNING_KEY --env release-signing --repo $REPO < snap-release-current.pem
```

Or do the same in Settings → Environments. Check afterwards: **no repository-level secret named `SNAP_RELEASE_SIGNING_KEY`** exists (`gh secret list --repo $REPO` must not show it), and `gh secret list --env release-signing --repo $REPO` shows it once.

## 4. Repository settings that matter

- Settings → Actions → General: *Fork pull request workflows*: require approval for all outside collaborators; leave "Send write tokens to workflows from fork pull requests" and "Send secrets to workflows from fork pull requests" **off**. Default `GITHUB_TOKEN` permissions: read.
- Protect `release/*` (and `main`): require a pull request and a review, and for `.github/`, `scripts/release_sign.py`, `scripts/release_verify.cpp`, `runtime/updater/` add a CODEOWNERS entry. The code the signing job runs comes from the commit you dispatch it on; the branch rule is what stops someone from signing arbitrary code with the key.
- With a single maintainer, "required reviewers" is your own approval click (GitHub allows it when `prevent_self_review` is false). A second trusted person as reviewer is stronger; set `prevent_self_review` to true then.

## 5. How the secret is protected (what to check)

- It is an environment secret: GitHub gives it to a job **only when that job names the environment and its protection rules passed** (your approval, and the branch/tag rule). Jobs without the environment, other workflows, and pull requests from forks cannot read it.
- The workflow has no `pull_request`, `pull_request_target`, `push` or `schedule` trigger: it only starts when someone with write access dispatches it by hand (`tests/platform/release_workflow_test.py` pins this).
- Only the `sign` job names `release-signing`, and only its step `Sign SHA256SUMS` has the secret in its environment. The script writes it to a mode-0600 file in a private temporary folder for one `openssl` call, overwrites and removes it, and refuses to sign unless the key's public half is one embedded in the app. It prints nothing about the key.
- The `collect` and `publish` jobs have no secret. Stable publication needs your second approval on `release-publish-stable`.
- GitHub masks secret values in logs, but treat the log as sensitive anyway: do not add `set -x`, `env`, or `printenv` to the signing job.

## 6. Before the first real release

1. Dry run: create a throw-away draft release with a throw-away tag such as `v0.0.1-linux.1-rc.1` targeting the commit, attach any AppImage-shaped file, dispatch the workflow with `dry_run` on, approve the signing step, and read the log. It must end with `verified: v0.0.1-linux.1-rc.1 (current key)`. Delete the draft.
2. Compare the `SHA256SUMS` printed by the `collect` job with `sha256sum` of your local AppImage **before you approve signing**.
3. A failed or cancelled run publishes nothing: publishing is a separate job that only runs with `dry_run` off.

Nothing in this repository has been run on GitHub yet; steps 1 to 3 are the first test.
