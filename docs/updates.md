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

`X.AppImage` is replaced by one atomic `rename`, so it is always a complete, working file. Around that rename, a small transaction keeps the version being replaced reachable under a plain name at every moment. All steps use file descriptors of the (locked) AppImage folder, `O_NOFOLLOW` and `renameat`, never a path that is looked up again.

Files beside the AppImage:

| File | Meaning |
| --- | --- |
| `X.AppImage.previous` | the version before the last update; kept until the next update commits |
| `X.AppImage.pending` | the new version has not run yet (content: its tag). While it names a version other than the running one, another update is refused so the previous version cannot be buried |
| `X.AppImage.txn` | journal of an update or rollback in progress (`SNAPTXN 2`, `op=update` or `op=rollback`, with tag/flags and inode numbers; existing `SNAPTXN 1` update journals are still accepted). Removed last |
| `X.AppImage.saved` | the version being replaced, until it becomes `.previous` |
| `.X.AppImage.stage.XXXXXX` | private (0700) staging folder for the download; removed on every normal exit |

The update, in order (a failure before step 5 undoes everything and keeps the old `.previous`):

1. Hard-link (or copy and `fsync`) the installed file into the staging folder; stage the `.pending` text.
2. Write the journal into staging, `fsync` it, `rename` it to `X.AppImage.txn`, `fsync` the folder. (**S1, prepared**)
3. `rename` the saved copy to `X.AppImage.saved`, `fsync` the folder.
4. `rename` the verified new file over `X.AppImage`, `fsync` the folder. (**S2, swapped**)
5. `rename` `.pending` into place, then `X.AppImage.saved` → `X.AppImage.previous` (this is the only place the older `.previous` is replaced), `fsync` after each.
6. Remove `X.AppImage.txn`. (**S3, committed**)

Several renames are **not** one atomic operation, so the state is recognised afterwards from the journal and from which file `X.AppImage` is (by inode):

| Found at the next update, rollback or start of recovery | Meaning | Recovery |
| --- | --- | --- |
| no journal, no `.saved` | nothing in progress | nothing |
| journal (`op=update`), `X.AppImage` is the old file | S1: crash before the swap, or during abort | roll **back**: delete the half-made `.saved`, remove `.pending` only if it matches the aborted journal's tag (preserving any pre-existing legitimate marker), and delete the journal |
| journal (`op=update`), `X.AppImage` is the new file, `.saved` has the recorded `saved` inode | S2: crash after the swap | roll **forward**: write `.pending` if needed, `.saved` → `.previous`, delete the journal. `update-rollback` then returns the version you actually ran |
| journal (`op=update`), `X.AppImage` is the new file, `.saved` already gone, `.previous` has the recorded `saved` inode | crash after promoting | ensure `.pending` if needed, delete the journal |
| journal (`op=rollback`), `X.AppImage` is the current file | R1/R2: rollback interrupted before target replacement | roll **back**: verify `.previous` matches the journal, delete `.saved` and the journal |
| journal (`op=rollback`), `X.AppImage` is the previous file | R3–R7: rollback interrupted after target replacement | roll **forward**: remove `.pending` (if recorded), delete `.saved` and the journal |
| journal damaged, unknown version/op, a symlink, owned by someone else, `X.AppImage` is neither version it names, `.saved`/`.previous` inode does not match the journal (or both are missing), malformed/unsafe `.pending`, or `.saved` without a journal | unknown | **nothing is changed**; the update or rollback stops and says so (see "Manual recovery") |

Recovery runs automatically at the start of `update-apply` and `update-rollback`, while the folder lock is held, before anything else. Running it again changes nothing. Every step is conditional, so a recovery that is itself killed resumes from the state it left (each of its steps is the same state a crashed update can leave).

`flock` locks the AppImage folder, so `update-apply`, `update-rollback` and recovery never run at the same time. The work folder (`$XDG_CACHE_HOME/SnapRecomp/update`) has its own lock; when both are the same folder one lock covers both. The locks are released by the kernel if the process is killed.

### Stale temporary folders

A killed run can leave `.run.XXXXXX` in the work folder or `.X.AppImage.stage.XXXXXX` beside the AppImage. Stale `.run.XXXXXX` folders are removed at the next `update-check` or `update-apply` while the work folder's lock is held. Stale `.X.AppImage.stage.XXXXXX` folders are removed at the next `update-apply` or `update-rollback` (not `update-check`), while the AppImage folder's lock is held and only after recovery succeeds. A folder is removed only if its name is exactly the generated pattern, it is a real directory (never a symlink), it belongs to you with mode 0700, and it contains only the file names the updater creates. A staged `previous` is deleted only when it is a hard link or byte-identical copy of the installed file; any other one is kept, together with its folder.

### Where it will update

The updater changes files only in a folder it can trust:

- The folder must belong to you (or root) and must not be writable by group or others. Exception: a *sticky* folder (like `/tmp`), where others cannot rename or delete your files. A group-writable folder is accepted only when the group is your own private group (gid = uid, no other members), the default on Fedora and Ubuntu.
- `X.AppImage`, `.previous` and `.pending` must be regular files you own and not writable by others, never symlinks.
- Normal locations such as `~/Applications`, `~/AppImages` and `~/.local/bin` pass. If a location fails, the message says why; usually `chmod go-w <folder>` or moving the AppImage to a folder you own is the fix. Nothing is changed in that case.

### Limits of crash safety

- Tests kill the real process with `SIGKILL` at every point of the transaction and run recovery in another process. That proves recovery logic and ordering. It does **not** prove power-loss safety: no write is lost or reordered in those tests.
- Power loss: the updater calls `fsync` on the files and on the folder after each rename, so on a local journaling filesystem (ext4, xfs, btrfs) the steps become durable in order and the state after power loss is one of the states above. If any required `fsync` fails, the updater stops with an error without advancing the transaction or reporting success, preserving the journal and recoverable files so the next recovery inspects the actual filesystem state. That relies on the filesystem honouring `fsync`/directory `fsync`; disks or filesystems that acknowledge writes they have not stored can break it. A power failure between steps can still leave the update half-done (`.txn`/`.saved` present) until the next run recovers it; the installed AppImage is never partial.
- A copy of the previous version is a hard link when the filesystem allows it, otherwise a synced copy (more disk space, slower).
- `flock` on a folder works on local filesystems. On filesystems without it (some FUSE or network mounts) the updater stops with an error instead of running unlocked; behaviour on NFS depends on the server. Network and FUSE mounts were not tested.
- `X.AppImage.txn`, `.saved` and the staging folders are visible files; do not edit them.

### Manual recovery

If an update or rollback stops with "an earlier update was interrupted and could not be sorted out automatically", nothing was changed and nothing was deleted. Look at the folder (`ls -la`):

- `X.AppImage` is always a complete AppImage; it can be started as it is.
- `X.AppImage.saved` (when present) is the version that was installed before the interrupted update.
- To go back to it: `mv X.AppImage.saved X.AppImage`, then `rm X.AppImage.txn X.AppImage.pending`.
- To keep the current file: `mv X.AppImage.saved X.AppImage.previous` (only if you do not need the old `.previous`), then `rm X.AppImage.txn`.
- Leftover `.X.AppImage.stage.*` folders that hold a `previous` file are kept on purpose; you can move that file out and delete the folder.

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
