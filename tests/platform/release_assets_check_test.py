"""scripts/release_assets_check.py: the one validator for release assets, used by collect, sign and publish."""
import hashlib
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / 'scripts' / 'release_assets_check.py'
TAG = 'v1.5.0-linux.1'
WANT = f'New-Pokemon-Snap-Linux-{TAG}-x86_64.AppImage'


def run(*args, stdin=''):
    return subprocess.run([sys.executable, '-I', str(TOOL), *args], input=stdin, capture_output=True, text=True)


class Select(unittest.TestCase):
    def test_the_one_expected_asset_is_selected(self):
        r = run('select', '--tag', TAG, stdin=f'4242 {WANT}\n')
        self.assertEqual((r.returncode, r.stdout), (0, '4242\n'), r.stderr)

    def test_everything_else_is_refused(self):
        bad = {
            'no assets': '',
            'wrong name': '1 other.AppImage\n',
            'extra asset': f'1 {WANT}\n2 extra.txt\n',
            'hidden extra asset': f'1 {WANT}\n2 .hidden\n',
            'duplicate': f'1 {WANT}\n2 {WANT}\n',
            'path traversal': f'1 ../{WANT}\n',
            'traversal inside the name': '1 a/../../etc/passwd\n',
            'dots': '1 ..\n',
            'leading dot': f'1 .{WANT}\n',
            'a slash': f'1 sub/{WANT}\n',
            'backslash': f'1 sub\\{WANT}\n',
            'a space': f'1 {WANT} \n',
            'newline smuggled in a name': f'1 {WANT}\n2\n',
            'non numeric id': f'x {WANT}\n',
            'checksum file in the draft': f'1 {WANT}\n2 SHA256SUMS\n',
            'signature in the draft': f'1 {WANT}\n2 SHA256SUMS.sig\n',
            'a different tag': '1 New-Pokemon-Snap-Linux-v1.5.0-linux.2-x86_64.AppImage\n',
            'a very long name': '1 ' + 'a' * 300 + '\n',
        }
        for label, text in bad.items():
            with self.subTest(label):
                r = run('select', '--tag', TAG, stdin=text)
                self.assertEqual(r.returncode, 1, r.stdout)
                self.assertEqual(r.stdout, '')

    def test_a_bad_tag_is_refused(self):
        for tag in ('v1.5.0', '../x', 'v1.5.0-linux.1/../..', ''):
            with self.subTest(tag):
                self.assertEqual(run('select', '--tag', tag, stdin=f'1 {WANT}\n').returncode, 1)


class Dir(unittest.TestCase):
    def setUp(self):
        self.td = Path(tempfile.mkdtemp())
        self.addCleanup(lambda: subprocess.run(['rm', '-rf', str(self.td)]))
        self.d = self.td / 'assets'
        self.d.mkdir()
        self.f = self.d / WANT
        self.f.write_bytes(b'appimage bytes')
        self.sums = self.td / 'SHA256SUMS'
        self.write_sums(hashlib.sha256(b'appimage bytes').hexdigest(), WANT)

    def write_sums(self, h, name):
        self.sums.write_text(f'# snap-linux-release 2 tag={TAG} prerelease=0 source={"a" * 40}\n{h}  {name}\n')

    def check(self, *extra):
        return run('dir', '--tag', TAG, '--dir', str(self.d), *extra)

    def test_exactly_the_expected_file_passes_with_and_without_sums(self):
        self.assertEqual(self.check().returncode, 0)
        r = self.check('--sums', str(self.sums))
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_a_hidden_extra_file_is_seen(self):                    # `ls` and a shell glob both skip it
        (self.d / '.payload').write_text('x')
        self.assertEqual(self.check().returncode, 1)
        self.assertEqual(self.check('--sums', str(self.sums)).returncode, 1)

    def test_other_extras_are_refused(self):
        for name in ('extra.txt', 'SHA256SUMS', '..data', '.git'):
            with self.subTest(name):
                (self.d / name).write_text('x')
                self.assertEqual(self.check().returncode, 1)
                (self.d / name).unlink()

    def test_an_extra_directory_is_refused(self):
        (self.d / 'sub').mkdir()
        self.assertEqual(self.check().returncode, 1)

    def test_the_file_missing_or_not_a_regular_file(self):
        self.f.unlink()
        self.assertEqual(self.check().returncode, 1)                  # missing
        os.symlink('/etc/hostname', self.f)
        self.assertEqual(self.check().returncode, 1)                  # a link
        self.f.unlink()
        self.f.mkdir()
        self.assertEqual(self.check().returncode, 1)                  # a folder

    def test_a_changed_file_after_collect_is_caught(self):
        self.f.write_bytes(b'appimage bytes, changed')
        r = self.check('--sums', str(self.sums))
        self.assertEqual(r.returncode, 1)
        self.assertIn('does not match', r.stderr)

    def test_the_sums_must_list_exactly_that_name(self):
        h = hashlib.sha256(b'appimage bytes').hexdigest()
        for label, body in {
            'other name': f'{h}  other.AppImage\n',
            'traversal name': f'{h}  ../{WANT}\n',
            'two entries': f'{h}  {WANT}\n{h}  other\n',
            'no entry': '',
            'short hash': f'abc  {WANT}\n',
            'upper hash': f'{h.upper()}  {WANT}\n',
        }.items():
            with self.subTest(label):
                self.sums.write_text('# header\n' + body)
                self.assertEqual(self.check('--sums', str(self.sums)).returncode, 1)

    def test_a_missing_folder_is_an_error_not_a_pass(self):
        r = run('dir', '--tag', TAG, '--dir', str(self.td / 'nope'))
        self.assertEqual(r.returncode, 1)


if __name__ == '__main__':
    unittest.main(verbosity=2)
