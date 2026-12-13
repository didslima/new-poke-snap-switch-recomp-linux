# Updating the AppImage

The Linux AppImage can check for a newer release of this port and replace itself. It only does so when you ask, it verifies a signature and a checksum before it touches anything, and it keeps the previous version so you can go back.

**What it does not do:** it never checks in the background, never shows a prompt during play, and never touches your saves, profiles, photos, settings or shader caches (it only writes files beside the AppImage and a small cache under `$XDG_CACHE_HOME/SnapRecomp/update`). A graphical button in the launcher is not part of this version; the commands below are the interface.

## Commands

```
snap_boot_linux update-status                  # what it would do and why not; changes nothing, uses no network
snap_boot_linux update-check                   # asks GitHub and verifies the newest release; changes nothing
snap_boot_linux update-apply                   # check, download, verify, replace the AppImage
snap_boot_linux update-rollback                # put the previous version back
snap_boot_linux update-check --update-channel testing    # include release candidates
```

From an AppImage, run it as `./New-Pokemon-Snap-Linux-….AppImage update-check` (arguments go to the game binary).

| Exit code | Meaning |
| --- | --- |
| 0 | Done, or already up to date |
| 10 | `update-check` only: an update is available |
| 1 | Failed; nothing was changed (the message says why: no network, bad signature, checksum mismatch, …) |
| 3 | Not available here: RecompLauncher-managed install, `SNAP_UPDATE_DISABLE=1`, not running from an AppImage, a development build, or a build without a release signing key |

## Requirements

- The `curl` program (`sudo dnf install curl` / `sudo apt install curl`). It is used for every download, with HTTPS only. If it is missing the updater says so and does nothing. `SNAP_CURL_BIN=/path/to/curl` picks a specific one.
- The AppImage must be a regular file you can write to, in a folder you can write to (`$APPIMAGE` is set by the AppImage runtime).
- A release build. A development build, or one with a version that is not `X.Y.Z-linux.N[-rc.M]`, cannot be updated.

## Channels and version order

`stable` (default) offers only stable releases. `testing` also offers release candidates. Versions are compared by their numbers, never by text:

```
1.5.0-linux.1-rc.1  <  1.5.0-linux.1-rc.2  <  1.5.0-linux.1  <  1.5.0-linux.2-rc.1  <  1.5.0-linux.2  <  1.5.0-linux.10
```

A release candidate comes before its stable release, so a stable install is never offered the RC of the version it already has. Old tag styles (`v1.2.0`, `v1.3.0-linux.1-rc1`) are ignored. GitHub's *prerelease* flag must agree with the tag (`-rc.M` tags are prereleases and only those); a release where it does not is ignored.

## What is verified, in this order

1. The release list from `api.github.com` (repository fixed in the program) is only a hint of which release to ask about.
2. `SHA256SUMS` and `SHA256SUMS.sig` are downloaded from `https://github.com/<repo>/releases/download/<tag>/…`, a URL the program builds itself. URLs inside the release metadata are never used.
3. The signature, an Ed25519 signature (RFC 8032) over the exact bytes of `SHA256SUMS`, must verify under a public key compiled into the program. Nothing downloaded can add, replace or override that key.
4. Only then is `SHA256SUMS` read. Its first line is part of what was signed: `# snap-linux-release 2 tag=<tag> prerelease=<0|1> source=<40 lowercase hex>`. The tag and flag must be the ones of the release being installed, so a signed file cannot be replayed under another tag or flag. `source` is the full commit the maintainer declares the AppImage was built from (the release workflow checked that the AppImage itself declares it, and the tag points at it). The updater does not act on it; it is part of the signed record. Format 1 (no `source`) is not accepted.
5. The parser refuses anything ambiguous: duplicate names, paths or `..`, uppercase or short hashes, `*name` binary markers, CR, non-ASCII, blank or comment lines, a missing or second header, a prerelease flag that does not match its tag.
6. The AppImage is downloaded (size capped at what the release lists) and must have exactly the signed SHA-256. It must also look like an AppImage (ELF with the type 2 marker).
7. Only then is the file installed.

### Replacing the file

`X.AppImage` is replaced by one atomic `rename`, after the installed file was hard-linked (or copied) to `X.AppImage.previous`. `X.AppImage` is therefore always a complete, working file: a failure at any step leaves it as it was and removes the partial files. `X.AppImage.pending` records that the new version has not run yet; while it exists and the running version is not the new one, another update is refused so the previous version cannot be buried. Running the new version and updating again, or `update-rollback`, clears it. `update-rollback` is one `rename` back.

## Under RecompLauncher

An install made by RecompLauncher is updated by the launcher. Both `RECOMPLAUNCHER` and `RECOMPLAUNCHER_DATA` make every update command refuse (exit 3), so the two never compete. A standalone AppImage and a launcher-managed install do not share files.

## Release file format (what the release workflow publishes)

```
SHA256SUMS       # "# snap-linux-release 2 tag=v1.5.0-linux.1 prerelease=0 source=<40 hex>", then "<64 lowercase hex>  <name>" per asset
SHA256SUMS.sig   # 64 raw bytes: Ed25519 over SHA256SUMS
New-Pokemon-Snap-Linux-v1.5.0-linux.1-x86_64.AppImage
```

Made by `scripts/release_sign.py` (`sums`, `sign`), checked by the same code the app runs (`scripts/release_verify.cpp`). The signing key is OpenSSL's Ed25519; the verifier is vendored Monocypher (`third_party/monocypher`, RFC 8032 mode), tested against the RFC 8032 vectors and against OpenSSL-made signatures.

## Key rotation

The program embeds **two** public keys (`runtime/updater/release_keys.h`): `current` signs releases today, `next` is the key to move to. A release is valid if **either** verifies it. Only keys compiled into a program count; a program trusts nothing else.

Normal rotation, from `current = K1`, `next = K2` (K2's private half is kept offline and is not in GitHub):

1. Ship at least one release (signed with K1) whose build embeds `next = K2`, and wait until users have taken it. Builds that predate this do not know K2.
2. Generate K3. Put K2's private key in the `release-signing` environment secret, replacing K1's.
3. Publish the next release signed with **K2**, built with `current = K2`, `next = K3`. Programs on K1/K2 accept it (K2 is their `next`); once installed, K1 is no longer trusted at all.
4. Destroy K1. Keep K3 offline.

If the `current` key (the one in GitHub) is compromised or suspected:

1. Remove the secret and disable the workflow immediately.
2. Sign a release with `next` (K2) from a trusted machine, built with `current = K2` and a fresh `next = K3`. Builds that trust K2 as `next` accept it and drop the compromised key.
3. Publish a notice. Builds that never update still trust the compromised key: it can only be abused by someone who can also publish assets in this repository, but treat them as at risk.
4. If **both** keys are compromised there is no in-band recovery: users have to install a new AppImage by hand from a source they trust.

Limits worth knowing: the first install is not protected by this (you trust where you downloaded it); there is no freshness guarantee beyond "newer than the running version"; GitHub (or whoever controls the repository) can withhold updates; and a signature proves the maintainer's signing job approved the files, not that the code is bug free.

## Environment variables

| Variable | Effect |
| --- | --- |
| `SNAP_UPDATE_DISABLE=1` | All update commands refuse (exit 3). |
| `SNAP_UPDATE_CHANNEL=stable\|testing` | Same as `--update-channel`. |
| `SNAP_CURL_BIN` | Path of the `curl` to use. If set and not executable, updates report curl as missing instead of looking elsewhere. |
| `APPIMAGE` | Set by the AppImage runtime; the file that is replaced. |

There is deliberately no variable or flag for the public key, the repository or the download URL.
