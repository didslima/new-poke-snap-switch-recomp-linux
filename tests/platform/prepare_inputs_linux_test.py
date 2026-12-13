"""`snap_boot_linux prepare-inputs` (RecompLauncher's setup step): validates the five prebuilt inputs and stages them.

Runs the real binary against synthetic ELFs and AOT archives built the way tests/platform/preflight_linux_test.py builds them (no game files)."""
import hashlib
import importlib.util
import json
import os
import resource
import signal
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
_spec = importlib.util.spec_from_file_location('preflight_linux_test', HERE / 'preflight_linux_test.py')
pf = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(pf)


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def tree(root):
    """Everything under root as {relative path: (kind, size or link target)} - to prove nothing else was touched."""
    out = {}
    for dp, dns, fns in os.walk(root, followlinks=False):
        for n in dns + fns:
            p = Path(dp) / n
            rel = str(p.relative_to(root))
            if p.is_symlink():
                out[rel] = ('link', os.readlink(p))
            elif p.is_dir():
                out[rel] = ('dir', 0)
            else:
                out[rel] = ('file', p.stat().st_size, sha(p))
    return out


class PrepareInputsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.runner = os.environ.get('SNAP_BOOT_LINUX_BIN')
        if not cls.runner or not Path(cls.runner).is_file():
            raise RuntimeError('SNAP_BOOT_LINUX_BIN env var must point to snap_boot_linux')

    def make_inputs(self, td, spaced=True, tag='a'):
        d = td / ('picked files' if spaced else 'picked')
        d.mkdir(exist_ok=True)
        files = {}
        files['main_elf'] = d / f'main {tag}.elf'
        files['sdk_elf'] = d / f'sdk {tag}.elf'
        files['main_elf'].write_bytes(pf.make_synthetic_elf())
        files['sdk_elf'].write_bytes(pf.make_synthetic_elf(memsz=0x3000))
        files['main_lib'] = d / f'libsnap_main {tag}.a'
        files['sdk_lib'] = d / f'libsnap_sdk {tag}.a'
        import shutil
        shutil.copyfile(pf.build_aot_lib(td / f'aot{tag}', 'main', abi_ver=3), files['main_lib'])
        shutil.copyfile(pf.build_aot_lib(td / f'aot{tag}', 'sdk', abi_ver=3), files['sdk_lib'])
        romfs = td / f'My Game romfs {tag}'
        for sub in ('common', 'nx', 'resource'):
            (romfs / sub).mkdir(parents=True, exist_ok=True)
        (romfs / 'common' / 'a.bin').write_bytes(b'rom')
        files['romfs'] = romfs
        return files

    def run_prepare(self, f, stage, extra=None, **kw):
        args = [self.runner, 'prepare-inputs', '--main', str(f['main_elf']), '--sdk', str(f['sdk_elf']),
                '--main-lib', str(f['main_lib']), '--sdk-lib', str(f['sdk_lib']), '--romfs', str(f['romfs']),
                '--stage-dir', str(stage)] + (extra or [])
        return subprocess.run(args, capture_output=True, text=True, **kw)

    def test_stages_the_five_inputs(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            f = self.make_inputs(td)
            stage = td / 'data dir' / 'game-inputs'
            r = self.run_prepare(f, stage)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            # RecompLauncher reads `progress <0..1> <text>` lines.
            prog = [l for l in r.stdout.splitlines() if l.startswith('progress ')]
            self.assertGreaterEqual(len(prog), 4)
            vals = [float(l.split()[1]) for l in prog]
            self.assertEqual(vals, sorted(vals))
            self.assertEqual(vals[-1], 1.0)
            for name, key in (('main.elf', 'main_elf'), ('sdk.elf', 'sdk_elf'), ('libsnap_main.a', 'main_lib'), ('libsnap_sdk.a', 'sdk_lib')):
                self.assertEqual((stage / name).read_bytes(), f[key].read_bytes(), name)
                self.assertFalse((stage / name).is_symlink(), name)
            self.assertTrue((stage / 'romfs').is_symlink())
            self.assertEqual((stage / 'romfs').resolve(), f['romfs'].resolve())
            m = json.loads((stage / 'stage.json').read_text())
            self.assertEqual(m['format'], 1)
            self.assertEqual(m['romfs'], str(f['romfs'].resolve()))
            for name in ('main.elf', 'sdk.elf', 'libsnap_main.a', 'libsnap_sdk.a'):
                self.assertEqual(m['files'][name]['sha256'], sha(stage / name))
                self.assertEqual(m['files'][name]['size'], (stage / name).stat().st_size)
            # No leftovers beside the stage.
            self.assertEqual(sorted(p.name for p in stage.parent.iterdir()), ['game-inputs'])
            # The staged files are what `validate` accepts: the game starts from them.
            v = subprocess.run([self.runner, 'validate', '--main', str(stage / 'main.elf'), '--sdk', str(stage / 'sdk.elf'),
                                '--main-lib', str(stage / 'libsnap_main.a'), '--sdk-lib', str(stage / 'libsnap_sdk.a')], capture_output=True, text=True)
            self.assertEqual(v.returncode, 0, v.stdout + v.stderr)

    def test_second_run_replaces_the_stage_as_a_whole(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            stage = td / 'game-inputs'
            a = self.make_inputs(td, tag='a')
            self.assertEqual(self.run_prepare(a, stage).returncode, 0)
            first = (stage / 'stage.json').read_text()
            b = self.make_inputs(td, tag='b')
            b['sdk_elf'].write_bytes(pf.make_synthetic_elf(memsz=0x4000))
            # Leftovers of an interrupted earlier run are cleaned up.
            (td / 'game-inputs.new').mkdir()
            (td / 'game-inputs.new' / 'junk').write_text('x')
            (td / 'game-inputs.old').mkdir()
            r = self.run_prepare(b, stage)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertNotEqual((stage / 'stage.json').read_text(), first)
            self.assertEqual((stage / 'sdk.elf').read_bytes(), b['sdk_elf'].read_bytes())
            self.assertEqual((stage / 'romfs').resolve(), b['romfs'].resolve())
            self.assertEqual(sorted(p.name for p in td.iterdir() if p.name.startswith('game-inputs')), ['game-inputs'])

    def test_picking_the_staged_files_again_works(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            stage = td / 'game-inputs'
            f = self.make_inputs(td)
            self.assertEqual(self.run_prepare(f, stage).returncode, 0)
            again = {'main_elf': stage / 'main.elf', 'sdk_elf': stage / 'sdk.elf', 'main_lib': stage / 'libsnap_main.a',
                     'sdk_lib': stage / 'libsnap_sdk.a', 'romfs': stage / 'romfs'}
            r = self.run_prepare(again, stage)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertEqual((stage / 'main.elf').read_bytes(), f['main_elf'].read_bytes())
            self.assertEqual((stage / 'romfs').resolve(), f['romfs'].resolve())

    def test_a_bad_input_stages_nothing_and_keeps_the_old_stage(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            stage = td / 'game-inputs'
            f = self.make_inputs(td)
            self.assertEqual(self.run_prepare(f, stage).returncode, 0)
            before = tree(td / 'game-inputs')
            f2 = self.make_inputs(td, tag='b')
            f2['main_elf'].write_bytes(pf.make_synthetic_elf(machine=0x3E))   # x86-64, not AArch64
            r = self.run_prepare(f2, stage)
            self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
            self.assertIn('nothing was staged', r.stderr)
            self.assertEqual(tree(td / 'game-inputs'), before)
            self.assertEqual(sorted(p.name for p in td.iterdir() if p.name.startswith('game-inputs')), ['game-inputs'])
            # A bad library, a truncated ELF and a missing file are refused the same way.
            f3 = self.make_inputs(td, tag='c')
            f3['main_lib'].write_bytes(b'not an archive')
            self.assertEqual(self.run_prepare(f3, stage).returncode, 2)
            f4 = self.make_inputs(td, tag='d')
            f4['sdk_elf'].write_bytes(f4['sdk_elf'].read_bytes()[:40])
            self.assertEqual(self.run_prepare(f4, stage).returncode, 2)
            f5 = self.make_inputs(td, tag='e')
            f5['sdk_lib'].unlink()
            self.assertEqual(self.run_prepare(f5, stage).returncode, 2)
            self.assertEqual(tree(td / 'game-inputs'), before)

    def test_first_run_with_a_bad_input_creates_nothing(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            f = self.make_inputs(td)
            f['main_lib'].write_bytes(b'junk')
            stage = td / 'data' / 'game-inputs'
            r = self.run_prepare(f, stage)
            self.assertEqual(r.returncode, 2)
            self.assertFalse((td / 'data').exists())

    def test_romfs_problems(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            f = self.make_inputs(td)
            stage = td / 'game-inputs'
            f['romfs'] = td / 'missing'
            self.assertEqual(self.run_prepare(f, stage).returncode, 2)
            plain = td / 'a file'
            plain.write_text('x')
            f['romfs'] = plain
            self.assertEqual(self.run_prepare(f, stage).returncode, 2)
            empty = td / 'empty'
            empty.mkdir()
            f['romfs'] = empty
            r = self.run_prepare(f, stage)
            self.assertEqual(r.returncode, 2)
            self.assertIn('empty', r.stderr)
            odd = td / 'odd'
            (odd / 'something').mkdir(parents=True)
            f['romfs'] = odd
            r = self.run_prepare(f, stage)
            self.assertEqual(r.returncode, 0)   # only a warning: the folder is not provably wrong
            self.assertIn('warning', r.stderr)

    def test_stage_dir_that_would_delete_the_romfs_is_refused(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            f = self.make_inputs(td)
            stage = td / 'stage'
            (stage / 'inner').mkdir(parents=True)
            (stage / 'inner' / 'common').mkdir()
            (stage / 'inner' / 'common' / 'keep.bin').write_bytes(b'precious')
            f['romfs'] = stage / 'inner'
            r = self.run_prepare(f, stage)
            self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
            self.assertIn('inside --stage-dir', r.stderr)
            self.assertEqual((stage / 'inner' / 'common' / 'keep.bin').read_bytes(), b'precious')

    def test_missing_flags(self):
        for drop in ('--main', '--sdk', '--main-lib', '--sdk-lib', '--romfs', '--stage-dir'):
            with tempfile.TemporaryDirectory() as td:
                td = Path(td)
                f = self.make_inputs(td)
                args = [self.runner, 'prepare-inputs', '--main', str(f['main_elf']), '--sdk', str(f['sdk_elf']), '--main-lib', str(f['main_lib']),
                        '--sdk-lib', str(f['sdk_lib']), '--romfs', str(f['romfs']), '--stage-dir', str(td / 's')]
                i = args.index(drop)
                del args[i:i + 2]
                r = subprocess.run(args, capture_output=True, text=True)
                self.assertEqual(r.returncode, 2, drop + r.stdout + r.stderr)
                self.assertIn(drop, r.stderr)
                self.assertFalse((td / 's').exists())

    def test_write_failure_keeps_the_previous_stage(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            stage = td / 'game-inputs'
            f = self.make_inputs(td)
            self.assertEqual(self.run_prepare(f, stage).returncode, 0)
            before = tree(stage)
            f2 = self.make_inputs(td, tag='b')
            # A file size limit makes write() fail with EFBIG half way through, the way a full disk does.
            big = f2['main_lib']
            big.write_bytes(big.read_bytes())

            def limit():
                signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
                resource.setrlimit(resource.RLIMIT_FSIZE, (3000, 3000))

            r = self.run_prepare(f2, stage, preexec_fn=limit)
            self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
            self.assertIn('cannot write', r.stderr)
            self.assertEqual(tree(stage), before)
            self.assertEqual(sorted(p.name for p in td.iterdir() if p.name.startswith('game-inputs')), ['game-inputs'])

    def test_touches_nothing_but_the_stage(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            f = self.make_inputs(td)
            before = tree(td)
            r = self.run_prepare(f, td / 'out' / 'game-inputs')
            self.assertEqual(r.returncode, 0, r.stderr)
            after = tree(td)
            changed = {k for k in set(before) | set(after) if before.get(k) != after.get(k)}
            self.assertTrue(all(k == 'out' or k.startswith('out/') for k in changed), sorted(changed))


if __name__ == '__main__':
    unittest.main(verbosity=2)
