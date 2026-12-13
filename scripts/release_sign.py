#!/usr/bin/env python3
"""Release checksum and signature tooling (docs/updates.md, docs/release-signing-setup.md).

  release_sign.py sums  --tag TAG --source SHA40 --out SHA256SUMS FILE...
      writes the signed-format checksum file: a header line naming the tag, the prerelease flag and the declared source commit, then `<sha256>  <name>` per file.
      The prerelease flag is derived from the tag (an `-rc.M` tag is a prerelease), never passed in.
  release_sign.py keys  [--header runtime/updater/release_keys.h]
      prints the public keys (64 hex digits) embedded in the app, one per line.
  release_sign.py sign  --in SHA256SUMS --out SHA256SUMS.sig --expect-pub HEX [--expect-pub HEX]
      signs with the key in the environment variable SNAP_RELEASE_SIGNING_KEY (a PEM Ed25519 private key; set only in the signing job). The key goes to a
      0600 file in a private temporary folder for the one openssl call, then is overwritten and removed. It is never printed or passed on a command line.
      Refuses to sign unless the key's public half is one of the --expect-pub keys (the keys the app embeds), so a wrong secret cannot produce a signature
      that looks fine and fails on every user's machine.
  release_sign.py appimage-commit --file APPIMAGE [--timeout SECONDS]
      prints the source commit recorded inside an AppImage (its squashfs file snap-source-commit), read with unsquashfs; the AppImage is never run.
  release_sign.py pubpem --hex HEX
      prints the PEM of a raw Ed25519 public key (for `openssl pkeyutl -verify`).

Uses only the Python standard library and the `openssl` program (3.x, Ed25519 raw signing).
"""
import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile

SPKI_PREFIX = bytes.fromhex('302a300506032b6570032100')
SOURCE_RE = re.compile(r'^[0-9a-f]{40}$')
NAME_RE = re.compile(r'^[A-Za-z0-9][A-Za-z0-9._+-]{0,127}$')
TAG_RE = re.compile(r'^v(0|[1-9][0-9]{0,5})\.(0|[1-9][0-9]{0,5})\.(0|[1-9][0-9]{0,5})-linux\.([1-9][0-9]{0,5})(-rc\.([1-9][0-9]{0,5}))?$')


def die(msg, code=1):
    print(f'release_sign: {msg}', file=sys.stderr)
    sys.exit(code)


def cmd_sums(a):
    if not SOURCE_RE.match(a.source):
        die('--source must be a full 40-character lowercase hex commit SHA')
    m = TAG_RE.match(a.tag)
    if not m:
        die(f'"{a.tag}" is not a release tag (vX.Y.Z-linux.N or vX.Y.Z-linux.N-rc.M)')
    pre = '1' if m.group(5) else '0'
    seen = set()
    lines = [f'# snap-linux-release 2 tag={a.tag} prerelease={pre} source={a.source}']
    for f in a.files:
        name = os.path.basename(f)
        if not NAME_RE.match(name) or '..' in name:
            die(f'"{name}" is not an allowed asset name')
        if name in seen:
            die(f'"{name}" listed twice')
        if name in ('SHA256SUMS', 'SHA256SUMS.sig'):
            die('the checksum file and its signature are not listed in the checksum file')
        seen.add(name)
        h = hashlib.sha256()
        with open(f, 'rb') as fh:
            for chunk in iter(lambda: fh.read(1 << 20), b''):
                h.update(chunk)
        lines.append(f'{h.hexdigest()}  {name}')
    if len(lines) < 2:
        die('no files to list')
    with open(a.out, 'w', newline='\n') as o:
        o.write('\n'.join(lines) + '\n')


def embedded_keys(header):
    text = open(header, encoding='utf-8').read()
    keys = []
    for name in ('kReleaseKeyCurrent', 'kReleaseKeyNext'):
        m = re.search(name + r'\s*=\s*"([0-9a-fA-F]*)"', text)
        if not m:
            die(f'{name} not found in {header}')
        if m.group(1):
            if len(m.group(1)) != 64:
                die(f'{name} is not 64 hex digits')
            keys.append(m.group(1).lower())
    return keys


def cmd_keys(a):
    for k in embedded_keys(a.header):
        print(k)


def cmd_pubpem(a):
    import base64
    raw = bytes.fromhex(a.hex)
    if len(raw) != 32:
        die('a public key is 32 bytes')
    b = base64.b64encode(SPKI_PREFIX + raw).decode()
    print('-----BEGIN PUBLIC KEY-----\n' + b + '\n-----END PUBLIC KEY-----')


def openssl(*args, **kw):
    return subprocess.run(['openssl', *args], capture_output=True, **kw)


def cmd_sign(a):
    key = os.environ.get('SNAP_RELEASE_SIGNING_KEY', '')
    if not key.strip():
        die('SNAP_RELEASE_SIGNING_KEY is not set: nothing to sign with')
    if not a.expect_pub:
        die('--expect-pub is required (the keys the app embeds)')
    if 'BEGIN' not in key or 'PRIVATE KEY' not in key:
        die('SNAP_RELEASE_SIGNING_KEY does not look like a PEM private key')
    base = os.environ.get('RUNNER_TEMP') or ('/dev/shm' if os.path.isdir('/dev/shm') and os.access('/dev/shm', os.W_OK) else None)
    d = tempfile.mkdtemp(prefix='snapsign.', dir=base)
    os.chmod(d, 0o700)
    kf = os.path.join(d, 'k.pem')
    try:
        fd = os.open(kf, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd, 'w') as f:
            f.write(key if key.endswith('\n') else key + '\n')
        pub = openssl('pkey', '-in', kf, '-pubout', '-outform', 'DER')
        if pub.returncode != 0 or not pub.stdout.startswith(SPKI_PREFIX) or len(pub.stdout) != len(SPKI_PREFIX) + 32:
            die('the signing key is not an Ed25519 private key')
        pub_hex = pub.stdout[-32:].hex()
        if pub_hex not in [k.lower() for k in a.expect_pub]:
            die(f'the signing key (public half {pub_hex[:8]}...) is not one of the keys the app embeds; refusing to sign')
        r = openssl('pkeyutl', '-sign', '-inkey', kf, '-rawin', '-in', a.infile, '-out', a.out)
        if r.returncode != 0:
            die(f'openssl could not sign (exit {r.returncode})')
        if os.path.getsize(a.out) != 64:
            os.unlink(a.out)
            die('the signature is not 64 bytes')
    finally:
        try:
            if os.path.exists(kf):
                with open(kf, 'r+b') as f:
                    n = os.path.getsize(kf)
                    f.seek(0)
                    f.write(b'\0' * n)
                    f.flush()
                    os.fsync(f.fileno())
                os.unlink(kf)
        finally:
            shutil.rmtree(d, ignore_errors=True)


def appimage_offset(path):
    """Where the squashfs of a type-2 AppImage starts: the end of the ELF runtime (section header table end). Nothing is executed."""
    import struct
    with open(path, 'rb') as f:
        h = f.read(64)
        if len(h) < 64 or h[:4] != b'\x7fELF' or h[4] != 2 or h[5] != 1 or h[8:11] != b'AI\x02':
            die('not a type 2 AppImage (64-bit little-endian ELF with the AI\\x02 marker)')
        shoff = struct.unpack_from('<Q', h, 0x28)[0]
        shentsize, shnum = struct.unpack_from('<HH', h, 0x3A)
        size = os.fstat(f.fileno()).st_size
        # the ELF fields are the uploader's data: check them before using them as a file offset (a section table of 64-byte entries; the squashfs
        # superblock is 96 bytes and must lie inside the file, after the 64-byte ELF header)
        if shentsize != 64 or shnum == 0 or shoff < 64 or shoff > size:
            die('the AppImage has an implausible ELF section header table')
        off = shoff + shentsize * shnum
        if off < 64 or off + 96 > size:
            die('the squashfs offset computed from the ELF headers lies outside the file')
        f.seek(off)
        if f.read(4) != b'hsqs':
            die('no squashfs image where the AppImage runtime ends')
    return off


def cmd_appimage_commit(a):
    """Prints the source commit recorded inside the AppImage (file snap-source-commit at the root of its squashfs), read without running it."""
    off = appimage_offset(a.file)
    # read at most 65 bytes of the file, then stop unsquashfs: a huge or sparse entry is never buffered. A watchdog kills it after --timeout seconds,
    # so a malformed image that makes unsquashfs hang or crawl cannot stall the job (the read below then sees end of file).
    import threading
    proc = subprocess.Popen(['unsquashfs', '-o', str(off), '-cat', a.file, 'snap-source-commit'], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    timed_out = threading.Event()

    def watchdog():
        timed_out.set()
        proc.kill()
    timer = threading.Timer(a.timeout, watchdog)
    timer.start()
    try:
        data = proc.stdout.read(65)
    finally:
        timer.cancel()
        proc.kill()
        proc.wait()
    if timed_out.is_set():
        die(f'reading the AppImage with unsquashfs took longer than {a.timeout} seconds')
    if not data or len(data) > 64:
        die('the AppImage has no readable snap-source-commit file, or it is too large')
    text = data.decode('ascii', 'replace')
    if not re.fullmatch(r'[0-9a-f]{40}\n', text):
        die('snap-source-commit is not one full lowercase 40-hex commit SHA and a newline')
    print(text.strip())


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = p.add_subparsers(dest='cmd', required=True)
    s = sp.add_parser('sums'); s.add_argument('--tag', required=True); s.add_argument('--source', required=True); s.add_argument('--out', required=True); s.add_argument('files', nargs='+'); s.set_defaults(fn=cmd_sums)
    k = sp.add_parser('keys'); k.add_argument('--header', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'runtime', 'updater', 'release_keys.h')); k.set_defaults(fn=cmd_keys)
    g = sp.add_parser('sign'); g.add_argument('--in', dest='infile', required=True); g.add_argument('--out', required=True); g.add_argument('--expect-pub', action='append'); g.set_defaults(fn=cmd_sign)
    ac = sp.add_parser('appimage-commit'); ac.add_argument('--file', required=True); ac.add_argument('--timeout', type=float, default=30.0, help='seconds before unsquashfs is killed (default 30)'); ac.set_defaults(fn=cmd_appimage_commit)
    pp = sp.add_parser('pubpem'); pp.add_argument('--hex', required=True); pp.set_defaults(fn=cmd_pubpem)
    a = p.parse_args()
    a.fn(a)


if __name__ == '__main__':
    main()
