"""scripts/release_verify.cpp (snap_release_verify, run by the release workflow) built with a DISPOSABLE public key in a throw-away copy of the updater sources:
it accepts a correctly signed checksum file for the right tag, prerelease flag and source commit, and refuses every mismatch."""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SIGN = ROOT / 'scripts' / 'release_sign.py'
NEEDS = unittest.skipUnless(shutil.which('openssl') and shutil.which('g++') and shutil.which('gcc'), 'openssl, g++ and gcc needed')
SRC = '0123456789abcdef0123456789abcdef01234567'


def run(*a, env=None):
    return subprocess.run([str(x) for x in a], capture_output=True, text=True, env=env)


@NEEDS
class VerifierCli(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.td = Path(tempfile.mkdtemp())
        cls.pem = cls.td / 'k.pem'
        assert run('openssl', 'genpkey', '-algorithm', 'ed25519', '-out', cls.pem).returncode == 0
        der = subprocess.run(['openssl', 'pkey', '-in', str(cls.pem), '-pubout', '-outform', 'DER'], capture_output=True, check=True).stdout
        cls.pub = der[-32:].hex()
        # a copy of the updater sources whose release_keys.h holds the disposable key (the repository's header is never touched)
        up = cls.td / 'runtime' / 'updater'
        up.mkdir(parents=True)
        for n in ('verify.cpp', 'verify.h', 'sums.cpp', 'sums.h', 'version.cpp', 'version.h'):
            shutil.copy(ROOT / 'runtime' / 'updater' / n, up / n)
        (up / 'release_keys.h').write_text('#pragma once\nnamespace snap_update {\ninline constexpr const char *kReleaseKeyCurrent = "%s";\ninline constexpr const char *kReleaseKeyNext = "";\n}\n' % cls.pub)
        shutil.copytree(ROOT / 'third_party' / 'monocypher', cls.td / 'third_party' / 'monocypher')
        (cls.td / 'scripts').mkdir()
        shutil.copy(ROOT / 'scripts' / 'release_verify.cpp', cls.td / 'scripts' / 'release_verify.cpp')
        m = cls.td / 'third_party' / 'monocypher'
        for c in ('monocypher.c', 'monocypher-ed25519.c'):
            assert run('gcc', '-O1', '-c', m / c, '-o', cls.td / (c + '.o')).returncode == 0
        r = run('g++', '-std=c++20', '-O1', cls.td / 'scripts' / 'release_verify.cpp', up / 'verify.cpp', up / 'sums.cpp', up / 'version.cpp',
                cls.td / 'monocypher.c.o', cls.td / 'monocypher-ed25519.c.o', '-o', cls.td / 'verify')
        assert r.returncode == 0, r.stderr

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.td, True)

    def signed(self, tag='v1.5.0-linux.1', source=SRC):
        img = self.td / 'a.bin'
        img.write_bytes(b'x' * 10)
        sums, sig = self.td / 'SHA256SUMS', self.td / 'SHA256SUMS.sig'
        self.assertEqual(run('python3', '-I', SIGN, 'sums', '--tag', tag, '--source', source, '--out', sums, img).returncode, 0)
        env = dict(os.environ, SNAP_RELEASE_SIGNING_KEY=self.pem.read_text())
        self.assertEqual(run('python3', '-I', SIGN, 'sign', '--in', sums, '--out', sig, '--expect-pub', self.pub, env=env).returncode, 0)
        return sums, sig

    def verify(self, sums, sig, tag, pre, source):
        return run(self.td / 'verify', sums, sig, tag, pre, source)

    def test_matching_tag_flag_and_source_verify(self):
        for tag, pre in (('v1.5.0-linux.1', '0'), ('v1.5.0-linux.1-rc.1', '1')):
            s, g = self.signed(tag)
            r = self.verify(s, g, tag, pre, SRC)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn(SRC, r.stdout)

    def test_a_different_source_commit_is_refused(self):
        s, g = self.signed()
        for other in ('f' * 40, SRC[:-1] + '8'):
            r = self.verify(s, g, 'v1.5.0-linux.1', '0', other)
            self.assertEqual(r.returncode, 1)
            self.assertIn('declares source', r.stderr)

    def test_wrong_tag_or_flag_or_a_missing_source_argument_is_refused(self):
        s, g = self.signed()
        self.assertEqual(self.verify(s, g, 'v1.5.0-linux.2', '0', SRC).returncode, 1)
        self.assertEqual(self.verify(s, g, 'v1.5.0-linux.1', '1', SRC).returncode, 1)
        self.assertEqual(run(self.td / 'verify', s, g, 'v1.5.0-linux.1', '0').returncode, 2)
        self.assertEqual(self.verify(s, g, 'v1.5.0-linux.1', '0', SRC[:39]).returncode, 2)

    def test_a_swapped_source_in_the_signed_file_fails_the_signature(self):
        s, g = self.signed()
        s.write_text(s.read_text().replace(SRC, 'f' * 40))
        r = self.verify(s, g, 'v1.5.0-linux.1', '0', 'f' * 40)
        self.assertEqual(r.returncode, 1)
        self.assertIn('signature', r.stderr)

    def test_a_flipped_signature_is_refused(self):
        s, g = self.signed()
        b = bytearray(g.read_bytes())
        b[5] ^= 1
        g.write_bytes(bytes(b))
        self.assertEqual(self.verify(s, g, 'v1.5.0-linux.1', '0', SRC).returncode, 1)


if __name__ == '__main__':
    unittest.main(verbosity=2)
