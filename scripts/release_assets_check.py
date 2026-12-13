#!/usr/bin/env python3
"""The one place that decides which release assets are acceptable, used by collect, sign and publish (.github/workflows/release.yml).

  release_assets_check.py select --tag TAG
      reads `<id> <name>` lines (the draft's asset list) from stdin and prints the id of the one acceptable asset, or fails. The draft may hold exactly one
      asset, named New-Pokemon-Snap-Linux-<TAG>-x86_64.AppImage; any other name (extra asset, hidden file, path separators, `..`, odd characters, a
      duplicate) fails before anything is downloaded, so no downloaded name ever becomes a path.
  release_assets_check.py dir --tag TAG --dir DIR [--sums SHA256SUMS]
      DIR must contain exactly that one entry, counting hidden files, as a regular file (not a link or folder). With --sums, the checksum file must list
      exactly that one name and its SHA-256 must match the file as it is now.

Standard library only.
"""
import argparse
import hashlib
import os
import re
import stat
import sys

TAG_RE = re.compile(r'^v(0|[1-9][0-9]{0,5})\.(0|[1-9][0-9]{0,5})\.(0|[1-9][0-9]{0,5})-linux\.[1-9][0-9]{0,5}(-rc\.[1-9][0-9]{0,5})?$')
NAME_RE = re.compile(r'^[A-Za-z0-9][A-Za-z0-9._+-]{0,127}$')


def die(msg):
    print(f'error: {msg}', file=sys.stderr)
    sys.exit(1)


def wanted(tag):
    if not TAG_RE.match(tag):
        die(f'"{tag}" is not a release tag')
    name = f'New-Pokemon-Snap-Linux-{tag}-x86_64.AppImage'
    assert NAME_RE.match(name) and '..' not in name
    return name


def cmd_select(a):
    want = wanted(a.tag)
    ids = []
    for line in sys.stdin.read().splitlines():
        parts = line.split(' ', 1)
        if len(parts) != 2 or not re.fullmatch(r'[0-9]{1,20}', parts[0]):
            die('malformed asset list line')
        aid, name = parts
        if not NAME_RE.match(name) or '..' in name:
            die(f'unexpected asset name {name!r}')
        if name != want:
            die(f'unexpected asset {name!r}: the draft may hold only {want} (SHA256SUMS and its signature are made by the workflow)')
        ids.append(aid)
    if len(ids) != 1:
        die(f'the draft must hold exactly one asset ({want}); it holds {len(ids)} acceptable-looking ones')
    print(ids[0])


def cmd_dir(a):
    want = wanted(a.tag)
    try:
        entries = sorted(e.name for e in os.scandir(a.dir))          # scandir lists hidden entries too (a glob or a plain ls does not)
    except OSError as e:
        die(f'cannot read {a.dir}: {e}')
    if entries != [want]:
        die(f'{a.dir} must hold exactly {want}; it holds {entries}')
    path = os.path.join(a.dir, want)
    if not stat.S_ISREG(os.lstat(path).st_mode):
        die(f'{want} is not a regular file')
    if a.sums:
        with open(a.sums, 'r', encoding='utf-8') as fh:
            lines = fh.read().splitlines()
        body = [ln for ln in lines[1:]]
        m = [re.fullmatch(r'([0-9a-f]{64})  (.+)', ln) for ln in body]
        if len(body) != 1 or not m[0] or m[0].group(2) != want:
            die(f'{a.sums} must list exactly {want}')
        h = hashlib.sha256()
        with open(path, 'rb') as fh:
            for chunk in iter(lambda: fh.read(1 << 20), b''):
                h.update(chunk)
        if h.hexdigest() != m[0].group(1):
            die(f'{want} does not match its checksum in {a.sums}')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    s = p.add_subparsers(dest='cmd', required=True)
    x = s.add_parser('select'); x.add_argument('--tag', required=True); x.set_defaults(fn=cmd_select)
    x = s.add_parser('dir'); x.add_argument('--tag', required=True); x.add_argument('--dir', required=True); x.add_argument('--sums'); x.set_defaults(fn=cmd_dir)
    a = p.parse_args()
    a.fn(a)


if __name__ == '__main__':
    main()
