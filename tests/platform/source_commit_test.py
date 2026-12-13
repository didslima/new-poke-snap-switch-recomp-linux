"""The AppImage records the full source commit it is built from (snap-source-commit), release_sign.py reads it back out of the squashfs without running the
file, and a release build refuses a checkout whose tracked files are modified (scripts/build-appimage.sh, scripts/release_sign.py appimage-commit)."""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / 'scripts' / 'build-appimage.sh'
SIGN = ROOT / 'scripts' / 'release_sign.py'
NEEDS_SQUASH = unittest.skipUnless(shutil.which('mksquashfs') and shutil.which('unsquashfs'), 'squashfs-tools not installed')
if os.environ.get('SNAP_REQUIRE_SQUASHFS') == '1' and not (shutil.which('mksquashfs') and shutil.which('unsquashfs')):
    raise RuntimeError('SNAP_REQUIRE_SQUASHFS=1 but squashfs-tools is not installed')
SHA = '0123456789abcdef0123456789abcdef01234567'


def sh(*a, cwd=None, env=None):
    return subprocess.run([str(x) for x in a], capture_output=True, text=True, cwd=cwd, env=env)


def fake_appimage(path, files):
    import importlib.util
    spec = importlib.util.spec_from_file_location('make_dummy_appimage', ROOT / 'scripts' / 'make_dummy_appimage.py')
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    m.make(path, files)


class BuildScript(unittest.TestCase):
    def setUp(self):
        self.td = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.td, True)
        (self.td / 'scripts').mkdir()
        shutil.copy(SCRIPT, self.td / 'scripts' / 'build-appimage.sh')
        (self.td / 'build').mkdir()
        exe = self.td / 'build' / 'snap_boot_linux'
        exe.write_text('#!/bin/sh\n')
        exe.chmod(0o755)
        (self.td / 'tracked.txt').write_text('a\n')
        g = ['git', '-c', 'user.name=t', '-c', 'user.email=t@invalid']
        sh('git', 'init', '-q', '-b', 'main', cwd=self.td)
        sh(*g, 'add', 'tracked.txt', 'scripts', cwd=self.td)
        sh(*g, 'commit', '-q', '-m', 'x', cwd=self.td)
        self.head = sh('git', 'rev-parse', 'HEAD', cwd=self.td).stdout.strip()
        self.env = {'PATH': os.environ['PATH'], 'HOME': str(self.td), 'SNAP_LINUX_PORT_VERSION': '1.5.0-linux.1', 'SNAP_BUILD_DIR': str(self.td / 'build'),
                    'SNAP_SDL3_PATH': '/nonexistent/libSDL3.so.0', 'APPIMAGETOOL': '/bin/true', 'SNAP_DIST_DIR': str(self.td / 'dist')}

    def build(self, **extra):
        return sh('bash', self.td / 'scripts' / 'build-appimage.sh', cwd=self.td, env=dict(self.env, **extra))

    def recorded(self):
        return (self.td / 'build' / 'appimage' / 'New-Pokemon-Snap-Recomp.AppDir' / 'snap-source-commit')

    def test_clean_tree_records_the_full_commit(self):
        r = self.build()
        self.assertIn('could not locate libSDL3', r.stderr)      # it got past the commit check and stopped at the bundled library, which this test does not have
        self.assertEqual(len(self.head), 40)
        self.assertEqual(self.recorded().read_text(), self.head + '\n')

    def test_modified_tracked_file_is_refused(self):
        (self.td / 'tracked.txt').write_text('changed\n')
        r = self.build()
        self.assertEqual(r.returncode, 2, r.stderr)
        self.assertIn('no modified tracked files', r.stderr)
        self.assertFalse(self.recorded().exists())

    def test_staged_change_is_refused(self):
        (self.td / 'tracked.txt').write_text('staged\n')
        sh('git', 'add', 'tracked.txt', cwd=self.td)
        self.assertEqual(self.build().returncode, 2)

    def test_untracked_files_are_ignored(self):
        (self.td / 'test-environment').mkdir()
        (self.td / 'test-environment' / 'save.bin').write_text('keep me')
        r = self.build()
        self.assertIn('could not locate libSDL3', r.stderr)
        self.assertEqual(self.recorded().read_text(), self.head + '\n')
        self.assertEqual((self.td / 'test-environment' / 'save.bin').read_text(), 'keep me')

    def test_dirty_dev_build_is_allowed_but_records_nothing(self):
        (self.td / 'tracked.txt').write_text('changed\n')
        r = self.build(SNAP_DEV_BUILD='1')
        self.assertIn('could not locate libSDL3', r.stderr)
        self.assertFalse(self.recorded().exists())

    def nest(self):
        """The project moved into a subfolder of another git repository (the outer one is the git top level; the project has no .git of its own)."""
        outer = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, outer, True)
        g = ['git', '-c', 'user.name=t', '-c', 'user.email=t@invalid']
        sh('git', 'init', '-q', '-b', 'main', cwd=outer)
        (outer / 'outer.txt').write_text('o\n')
        sh(*g, 'add', 'outer.txt', cwd=outer)
        sh(*g, 'commit', '-q', '-m', 'outer', cwd=outer)
        inner = outer / 'project'
        shutil.copytree(self.td, inner, ignore=shutil.ignore_patterns('.git'))
        return outer, inner

    def test_a_project_nested_in_another_repository_is_refused(self):
        outer, inner = self.nest()
        outer_head = sh('git', 'rev-parse', 'HEAD', cwd=outer).stdout.strip()
        r = sh('bash', inner / 'scripts' / 'build-appimage.sh', cwd=inner, env=dict(self.env, SNAP_BUILD_DIR=str(inner / 'build'), SNAP_DIST_DIR=str(inner / 'dist')))
        self.assertEqual(r.returncode, 2, r.stderr)
        self.assertIn('inside another git repository', r.stderr)
        self.assertFalse((inner / 'build' / 'appimage' / 'New-Pokemon-Snap-Recomp.AppDir' / 'snap-source-commit').exists())
        # the outer repository's commit is nowhere in what the script said or made, and the outer repository itself is untouched
        self.assertNotIn(outer_head, r.stdout + r.stderr)
        for f in (inner / 'build').rglob('*'):
            if f.is_file():
                self.assertNotIn(outer_head.encode(), f.read_bytes(), str(f))
        self.assertEqual(sh('git', 'rev-parse', 'HEAD', cwd=outer).stdout.strip(), outer_head)
        self.assertEqual(sh('git', 'status', '--porcelain', '--untracked-files=no', cwd=outer).stdout, '')

    def test_a_nested_dev_build_is_allowed_but_never_records_the_outer_commit(self):
        outer, inner = self.nest()
        r = sh('bash', inner / 'scripts' / 'build-appimage.sh', cwd=inner,
               env=dict(self.env, SNAP_DEV_BUILD='1', SNAP_BUILD_DIR=str(inner / 'build'), SNAP_DIST_DIR=str(inner / 'dist')))
        self.assertIn('could not locate libSDL3', r.stderr)
        self.assertFalse((inner / 'build' / 'appimage' / 'New-Pokemon-Snap-Recomp.AppDir' / 'snap-source-commit').exists())

    def _other_repo(self):
        """A second, clean repository with a different HEAD, as an attacker or a stray shell variable might point git at."""
        other = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, other, True)
        g = ['git', '-c', 'user.name=t', '-c', 'user.email=t@invalid']
        sh('git', 'init', '-q', '-b', 'main', cwd=other)
        (other / 'o.txt').write_text('other\n')
        sh(*g, 'add', 'o.txt', cwd=other)
        sh(*g, 'commit', '-q', '-m', 'other', cwd=other)
        head = sh('git', 'rev-parse', 'HEAD', cwd=other).stdout.strip()
        self.assertNotEqual(head, self.head)
        return other, head

    def test_inherited_git_location_variables_cannot_redirect_the_check(self):
        other, other_head = self._other_repo()
        redirects = {
            'GIT_DIR+GIT_WORK_TREE': {'GIT_DIR': str(other / '.git'), 'GIT_WORK_TREE': str(other)},
            'GIT_DIR': {'GIT_DIR': str(other / '.git')},
            'GIT_COMMON_DIR': {'GIT_COMMON_DIR': str(other / '.git')},
            'GIT_INDEX_FILE': {'GIT_INDEX_FILE': str(other / '.git' / 'index')},
            'GIT_OBJECT_DIRECTORY': {'GIT_OBJECT_DIRECTORY': str(other / '.git' / 'objects')},
            'GIT_ALTERNATE_OBJECT_DIRECTORIES': {'GIT_ALTERNATE_OBJECT_DIRECTORIES': str(other / '.git' / 'objects')},
        }
        for name, extra in redirects.items():
            with self.subTest(name):
                # clean project: the PROJECT's commit is recorded, never the other repository's
                shutil.rmtree(self.td / 'build' / 'appimage', True)
                r = self.build(**extra)
                self.assertIn('could not locate libSDL3', r.stderr, r.stderr)
                self.assertEqual(self.recorded().read_text(), self.head + '\n', name)
                self.assertNotIn(other_head, r.stdout + r.stderr)
                # dirty project: still refused, although the other repository (which git would have been looking at) is clean
                (self.td / 'tracked.txt').write_text('dirty ' + name + '\n')
                shutil.rmtree(self.td / 'build' / 'appimage', True)
                r = self.build(**extra)
                self.assertEqual(r.returncode, 2, r.stderr)
                self.assertIn('modified tracked files', r.stderr)
                self.assertFalse(self.recorded().exists())
                sh('git', 'checkout', '--', 'tracked.txt', cwd=self.td)
        self.assertEqual(sh('git', 'rev-parse', 'HEAD', cwd=other).stdout.strip(), other_head)   # and the other repository was not touched

    def test_the_default_appimagetool_is_pinned_and_checked_before_it_runs(self):
        """No APPIMAGETOOL given: a cached tool with the wrong hash is refused (never executed); an explicit APPIMAGETOOL is used as given."""
        env = {k: v for k, v in self.env.items() if k != 'APPIMAGETOOL'}
        cache = self.td / '.cache' / 'snap-appimage'
        cache.mkdir(parents=True)
        marker = self.td / 'ran'
        bad = cache / 'appimagetool-1.9.1-x86_64.AppImage'
        bad.write_text(f'#!/bin/sh\ntouch {marker}\n')
        bad.chmod(0o755)
        r = sh('bash', self.td / 'scripts' / 'build-appimage.sh', cwd=self.td, env=env)
        self.assertEqual(r.returncode, 2, r.stderr)
        self.assertIn('not the pinned', r.stderr)
        self.assertFalse(marker.exists())
        self.assertIn('1.9.1', (ROOT / 'scripts' / 'build-appimage.sh').read_text())
        self.assertNotIn('/continuous/', (ROOT / 'scripts' / 'build-appimage.sh').read_text())
        r = self.build(APPIMAGETOOL='/nonexistent/tool')                 # explicit but not usable
        self.assertEqual(r.returncode, 2)
        self.assertIn('not an executable file', r.stderr)

    def test_a_linked_git_worktree_is_the_project(self):
        """The maintainer builds from `git worktree` checkouts (.git is a file there): the worktree's own HEAD is what gets recorded."""
        g = ['git', '-c', 'user.name=t', '-c', 'user.email=t@invalid']
        wt = Path(tempfile.mkdtemp()) / 'wt'
        self.addCleanup(shutil.rmtree, wt.parent, True)
        self.assertEqual(sh(*g, 'worktree', 'add', '-q', '-b', 'side', wt, cwd=self.td).returncode, 0)
        (wt / 'tracked.txt').write_text('on the worktree branch\n')
        sh(*g, 'add', 'tracked.txt', cwd=wt)
        sh(*g, 'commit', '-q', '-m', 'wt', cwd=wt)
        wt_head = sh('git', 'rev-parse', 'HEAD', cwd=wt).stdout.strip()
        self.assertNotEqual(wt_head, self.head)
        self.assertTrue((wt / '.git').is_file())
        (wt / 'build').mkdir()
        shutil.copy(self.td / 'build' / 'snap_boot_linux', wt / 'build' / 'snap_boot_linux')
        r = sh('bash', wt / 'scripts' / 'build-appimage.sh', cwd=wt, env=dict(self.env, SNAP_BUILD_DIR=str(wt / 'build'), SNAP_DIST_DIR=str(wt / 'dist')))
        self.assertIn('could not locate libSDL3', r.stderr)
        self.assertEqual((wt / 'build' / 'appimage' / 'New-Pokemon-Snap-Recomp.AppDir' / 'snap-source-commit').read_text(), wt_head + '\n')
        (wt / 'tracked.txt').write_text('dirty\n')                   # and a worktree gets the same dirty-file protection
        self.assertEqual(sh('bash', wt / 'scripts' / 'build-appimage.sh', cwd=wt, env=dict(self.env, SNAP_BUILD_DIR=str(wt / 'build'), SNAP_DIST_DIR=str(wt / 'dist'))).returncode, 2)

    def test_a_symlinked_project_path_is_still_the_project(self):
        link = Path(tempfile.mkdtemp()) / 'link'
        self.addCleanup(shutil.rmtree, link.parent, True)
        link.symlink_to(self.td)
        r = sh('bash', link / 'scripts' / 'build-appimage.sh', cwd=link, env=dict(self.env, SNAP_BUILD_DIR=str(self.td / 'build')))
        self.assertIn('could not locate libSDL3', r.stderr)
        self.assertEqual(self.recorded().read_text(), self.head + '\n')

    def test_a_dirty_tracked_file_is_still_refused_with_a_matching_root(self):
        (self.td / 'scripts' / 'build-appimage.sh').write_text((self.td / 'scripts' / 'build-appimage.sh').read_text() + '\n# x\n')
        r = sh('bash', self.td / 'scripts' / 'build-appimage.sh', cwd=self.td, env=self.env)
        self.assertEqual(r.returncode, 2)
        self.assertIn('no modified tracked files', r.stderr)

    def test_no_git_checkout_is_refused(self):
        shutil.rmtree(self.td / '.git')
        r = self.build()
        self.assertEqual(r.returncode, 2, r.stderr)


@NEEDS_SQUASH
class ReadBack(unittest.TestCase):
    def setUp(self):
        self.td = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.td, True)
        self.f = self.td / 'x.AppImage'

    def read(self):
        return sh('python3', '-I', SIGN, 'appimage-commit', '--file', self.f)

    def test_reads_the_recorded_commit(self):
        fake_appimage(self.f, {'snap-source-commit': (SHA + '\n').encode(), 'other': b'x'})
        r = self.read()
        self.assertEqual((r.returncode, r.stdout.strip()), (0, SHA), r.stderr)

    def test_refuses_what_is_not_one_full_lowercase_commit(self):
        for bad in (b'', SHA.encode(), (SHA[:39] + '\n').encode(), (SHA.upper() + '\n').encode(), (SHA + 'a\n').encode(), (SHA + '\nx\n').encode(),
                    b'dev\n', (SHA + '\r\n').encode(), b'\x00' * 41):
            fake_appimage(self.f, {'snap-source-commit': bad})
            self.assertNotEqual(self.read().returncode, 0, bad)

    def test_refuses_an_appimage_without_the_file(self):
        fake_appimage(self.f, {'other': (SHA + '\n').encode()})
        self.assertNotEqual(self.read().returncode, 0)

    def test_a_huge_entry_is_refused_without_buffering_it(self):
        fake_appimage(self.f, {'snap-source-commit': (SHA + '\n').encode() + b'0' * (50 << 20)})
        self.assertNotEqual(self.read().returncode, 0)

    def _patch_header(self, **fields):
        import struct
        fake_appimage(self.f, {'snap-source-commit': (SHA + '\n').encode()})
        b = bytearray(self.f.read_bytes())
        if 'shoff' in fields:
            struct.pack_into('<Q', b, 0x28, fields['shoff'])
        if 'shentsize' in fields:
            struct.pack_into('<H', b, 0x3A, fields['shentsize'])
        if 'shnum' in fields:
            struct.pack_into('<H', b, 0x3C, fields['shnum'])
        self.f.write_bytes(bytes(b))

    def test_implausible_elf_offsets_are_refused_with_a_message_not_a_crash(self):
        cases = {
            'section table far beyond the file': dict(shoff=1 << 62),
            'offset overflows a signed 64 bit seek': dict(shoff=(1 << 64) - 1),
            'offset inside the ELF header': dict(shoff=0, shnum=1),
            'entry size not 64': dict(shentsize=0),
            'entry size 65535 x count 65535': dict(shentsize=65535, shnum=65535),
            'no section headers': dict(shnum=0),
            'ends exactly at the file end (no room for a superblock)': None,
        }
        for label, fields in cases.items():
            with self.subTest(label):
                if fields is None:
                    self._patch_header()
                    self.f.write_bytes(self.f.read_bytes()[:128 + 4])      # the magic fits, a 96 byte superblock does not
                else:
                    self._patch_header(**fields)
                r = self.read()
                self.assertEqual(r.returncode, 1, r.stderr)
                self.assertNotIn('Traceback', r.stderr)
                self.assertEqual(r.stdout, '')

    def test_a_hung_unsquashfs_is_killed_after_the_timeout(self):
        import time
        fake_appimage(self.f, {'snap-source-commit': (SHA + '\n').encode()})
        bindir = self.td / 'bin'
        bindir.mkdir()
        marker = self.td / 'started'
        (bindir / 'unsquashfs').write_text(f'#!/bin/sh\ntouch {marker}\nexec sleep 300\n')
        (bindir / 'unsquashfs').chmod(0o755)
        t0 = time.monotonic()
        r = sh('python3', '-I', SIGN, 'appimage-commit', '--file', self.f, '--timeout', '1.5', env={'PATH': f'{bindir}:{os.environ["PATH"]}'})
        took = time.monotonic() - t0
        self.assertTrue(marker.exists())
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertIn('longer than', r.stderr)
        self.assertLess(took, 20)

    def test_refuses_a_file_that_is_not_an_appimage(self):
        for blob in (b'', b'\x7fELF' + b'\0' * 200, b'hello' * 100):
            self.f.write_bytes(blob)
            self.assertNotEqual(self.read().returncode, 0)


if __name__ == '__main__':
    unittest.main(verbosity=2)
