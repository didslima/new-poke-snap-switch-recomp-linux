#!/usr/bin/env python3
"""A DUMMY type 2 AppImage for rehearsing the release workflow and for tests: a 64-bit ELF header whose section table ends at byte 128 (where the AppImage runtime
would end), then a squashfs holding `snap-source-commit`. It is not runnable and holds no game code.

  make_dummy_appimage.py --out FILE --commit SHA40 [--extra NAME=TEXT ...]   (needs mksquashfs)
"""
import argparse
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path


def make(path, files):
    d = Path(tempfile.mkdtemp())
    try:
        (d / 'root').mkdir()
        for n, b in files.items():
            (d / 'root' / n).write_bytes(b)
        r = subprocess.run(['mksquashfs', str(d / 'root'), str(d / 'img'), '-noappend', '-quiet', '-no-progress'], capture_output=True, text=True)
        if r.returncode != 0:
            raise SystemExit('mksquashfs failed: ' + r.stderr)
        h = bytearray(128)
        h[0:4] = b'\x7fELF'
        h[4], h[5] = 2, 1
        h[8:11] = b'AI\x02'
        struct.pack_into('<Q', h, 0x28, 64)        # e_shoff
        struct.pack_into('<HH', h, 0x3A, 64, 1)    # e_shentsize, e_shnum: the table ends at 64 + 64 = 128
        Path(path).write_bytes(bytes(h) + (d / 'img').read_bytes())
    finally:
        shutil.rmtree(d, ignore_errors=True)


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--out', required=True)
    p.add_argument('--commit', required=True)
    p.add_argument('--extra', action='append', default=[])
    a = p.parse_args()
    if not re.fullmatch(r'[0-9a-f]{40}', a.commit):
        sys.exit('--commit must be 40 lowercase hex digits')
    files = {'snap-source-commit': (a.commit + '\n').encode()}
    for e in a.extra:
        k, _, v = e.partition('=')
        files[k] = v.encode()
    make(a.out, files)


if __name__ == '__main__':
    main()
