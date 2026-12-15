"""RecompLauncher integration: recomplauncher.json, scripts/AppRun and the way they fit together (docs/recomplauncher.md).

The launcher itself is not run here. What is checked is everything this repository controls: the manifest against the pinned schema (when it is
supplied), the placeholders and flags the manifest uses, the staged file names it expects from `prepare-inputs`, and AppRun's behavior under the
environment the launcher documents (RECOMPLAUNCHER=1, RECOMPLAUNCHER_DATA, APPDIR set, APPIMAGE unset) and without it."""
import json
import os
import re
import shutil
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MANIFEST = ROOT / 'recomplauncher.json'
APPRUN = ROOT / 'scripts' / 'AppRun'
HEADER = ROOT / 'host' / 'linux' / 'prepare_inputs_linux.h'
INPUT_IDS = {'romfs', 'main_elf', 'sdk_elf', 'main_lib', 'sdk_lib'}


def staged_names():
    """kStage* constants of prepare_inputs_linux.h: what `prepare-inputs` leaves in the stage folder."""
    return dict(re.findall(r'inline constexpr const char \*(kStage\w+) = "([^"]+)";', HEADER.read_text()))


class ManifestTest(unittest.TestCase):
    def setUp(self):
        self.m = json.loads(MANIFEST.read_text(encoding='utf-8'))

    def test_identity(self):
        self.assertEqual(self.m['format'], 1)
        self.assertEqual(self.m['repo'], 'didslima/new-poke-snap-switch-recomp-linux')
        self.assertEqual({i['id'] for i in self.m['inputs']}, INPUT_IDS)

    def test_inputs(self):
        by = {i['id']: i for i in self.m['inputs']}
        self.assertEqual(by['romfs']['formats'], [{'type': 'folder'}])
        for k, ext in (('main_elf', 'elf'), ('sdk_elf', 'elf'), ('main_lib', 'a'), ('sdk_lib', 'a')):
            self.assertEqual(by[k]['formats'], [{'type': 'file', 'extensions': [ext]}], k)
        for i in self.m['inputs']:
            self.assertFalse(i.get('optional', False), i['id'] + ' is required')
            self.assertTrue(i['label'].strip())
            self.assertNotIn('shared', i)   # no keys: the Linux port takes prebuilt files, not NSP/XCI

    def test_placeholders_are_declared_and_all_inputs_are_used(self):
        used = set()
        for step in ('prepare', 'start'):
            for a in self.m[step]['args']:
                for ph in re.findall(r'\{([a-z]+)(?::([A-Za-z0-9_-]+))?\}', a):
                    kind, name = ph
                    self.assertIn(kind, ('input', 'data'), a)
                    if kind == 'input':
                        self.assertIn(name, INPUT_IDS, a)
                        used.add(name)
        self.assertEqual(used, INPUT_IDS)
        # Every input reaches the prepare step; the start step reads the staged copies, not the picked files.
        self.assertFalse(any('{input:' in a for a in self.m['start']['args']))

    def test_no_machine_specific_paths(self):
        text = MANIFEST.read_text(encoding='utf-8')
        for bad in ('/home/', '/Users/', 'C:\\', '/var/home', '/tmp/', 'dlima'):
            self.assertNotIn(bad, text)
        for step in ('prepare', 'start'):
            for a in self.m[step]['args']:
                if a.startswith('--') or a == 'prepare-inputs' or a.startswith('{input:'):
                    continue
                self.assertTrue(a.startswith('{data}/'), a)   # everything written or read by path is under {data}
        for path in self.m['saves'] + [p['path'] for v in self.m['folders'].values() for p in v]:
            self.assertTrue(path.startswith('{data}'), path)

    def test_manifest_matches_what_prepare_inputs_stages(self):
        n = staged_names()
        stage = '{data}/game-inputs'
        self.assertEqual(self.m['prepare']['done'], [f'{stage}/{n["kStageManifest"]}'])
        args = self.m['start']['args']
        flag_to_file = {'--main': n['kStageMainElf'], '--sdk': n['kStageSdkElf'], '--main-lib': n['kStageMainLib'],
                        '--sdk-lib': n['kStageSdkLib'], '--romfs': n['kStageRomfs']}
        for flag, name in flag_to_file.items():
            self.assertEqual(args[args.index(flag) + 1], f'{stage}/{name}', flag)
        pargs = self.m['prepare']['args']
        self.assertEqual(pargs[pargs.index('--stage-dir') + 1], stage)
        self.assertEqual(pargs[0], 'prepare-inputs')
        self.assertEqual(self.m['prepare']['program'], ['AppRun'])
        self.assertEqual(self.m['start']['program'], ['AppRun'])
        # The step must not try to build the game: it validates and stages.
        self.assertNotIn('keeps_copy', self.m['prepare'])

    def test_flags_exist_in_the_runner(self):
        runner = os.environ.get('SNAP_BOOT_LINUX_BIN')
        if not runner:
            self.skipTest('SNAP_BOOT_LINUX_BIN not set')
        usage = subprocess.run([runner, '--help'], capture_output=True, text=True)
        text = usage.stdout + usage.stderr
        for step in ('prepare', 'start'):
            for a in self.m[step]['args']:
                if a.startswith('--') or a == 'prepare-inputs':
                    self.assertIn(a, text, a)

    def test_pinned_schema(self):
        schema_env = os.environ.get('RECOMPLAUNCHER_SCHEMA')
        require = os.environ.get('REQUIRE_RECOMPLAUNCHER_SCHEMA') == '1'
        if not schema_env or not Path(schema_env).is_file():
            if require:
                self.fail(f'REQUIRE_RECOMPLAUNCHER_SCHEMA=1 but RECOMPLAUNCHER_SCHEMA is missing: {schema_env!r}')
            self.skipTest('RECOMPLAUNCHER_SCHEMA not set (CI downloads the pinned schema)')
        try:
            import jsonschema
        except ImportError:
            if require:
                raise
            self.skipTest('jsonschema is not installed')
        jsonschema.validate(self.m, json.loads(Path(schema_env).read_text(encoding='utf-8')))

    def test_manifest_is_embedded_by_the_packaging_script(self):
        script = (ROOT / 'scripts' / 'build-appimage.sh').read_text()
        self.assertIn('${ROOT_DIR}/recomplauncher.json" "${APP_DIR}/recomplauncher.json"', script)
        self.assertIn('${ROOT_DIR}/scripts/AppRun" "${APP_DIR}/AppRun"', script)
        self.assertTrue(os.access(APPRUN, os.X_OK))


class AppRunTest(unittest.TestCase):
    """AppRun against a fake usr/bin/snap_boot_linux that prints what it was given."""

    def make_appdir(self, td):
        appdir = td / 'unpacked app dir'   # spaces on purpose
        (appdir / 'usr' / 'bin').mkdir(parents=True)
        (appdir / 'usr' / 'lib').mkdir()
        shutil.copy(APPRUN, appdir / 'AppRun')
        fake = appdir / 'usr' / 'bin' / 'snap_boot_linux'
        fake.write_text('#!/usr/bin/env bash\n'
                        'for v in XDG_DATA_HOME XDG_CONFIG_HOME XDG_CACHE_HOME NVN_CACHE_DIR SNAP_CUTSCENE_ULTRAWIDE APPIMAGE SNAP_ORIG_LD_LIBRARY_PATH_SET SNAP_ORIG_LD_LIBRARY_PATH; do echo "$v=${!v-<unset>}"; done\n'
                        'echo "LD=$LD_LIBRARY_PATH"\n'
                        'i=0; for a in "$@"; do echo "arg$i=$a"; i=$((i+1)); done\n')
        fake.chmod(fake.stat().st_mode | stat.S_IXUSR)
        return appdir

    def run_apprun(self, appdir, home, extra_env=None, args=()):
        env = {'PATH': os.environ['PATH'], 'HOME': str(home)}
        env.update(extra_env or {})
        r = subprocess.run([str(appdir / 'AppRun'), *args], env=env, capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        return dict(l.split('=', 1) for l in r.stdout.splitlines() if '=' in l)

    def test_standalone_keeps_the_usual_places(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            home = td / 'home'
            home.mkdir()
            app = self.make_appdir(td)
            out = self.run_apprun(app, home)
            self.assertEqual(out['XDG_DATA_HOME'], '<unset>')
            self.assertEqual(out['XDG_CONFIG_HOME'], '<unset>')
            self.assertEqual(out['XDG_CACHE_HOME'], '<unset>')
            self.assertEqual(out['NVN_CACHE_DIR'], f'{home}/.cache/SnapRecomp/nvn_cache')
            self.assertEqual(out['SNAP_CUTSCENE_ULTRAWIDE'], '1')
            self.assertTrue(out['LD'].startswith(f'{app}/usr/lib'))
            self.assertEqual(out['SNAP_ORIG_LD_LIBRARY_PATH_SET'], '1')
            self.assertEqual(out['SNAP_ORIG_LD_LIBRARY_PATH'], '')
            self.assertEqual(list(home.iterdir()), [])   # AppRun itself creates nothing

    def test_apprun_preserves_existing_ld_library_path_for_host_tools(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            app = self.make_appdir(td)
            out = self.run_apprun(app, td, {'LD_LIBRARY_PATH': '/custom/lib:/other/lib'})
            self.assertEqual(out['SNAP_ORIG_LD_LIBRARY_PATH_SET'], '1')
            self.assertEqual(out['SNAP_ORIG_LD_LIBRARY_PATH'], '/custom/lib:/other/lib')
            self.assertEqual(out['LD'], f'{app}/usr/lib:/custom/lib:/other/lib')

    def test_standalone_respects_the_users_xdg_settings(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            app = self.make_appdir(td)
            out = self.run_apprun(app, td, {'XDG_DATA_HOME': '/x/data', 'XDG_CACHE_HOME': '/x/cache', 'NVN_CACHE_DIR': '/mine'})
            self.assertEqual(out['XDG_DATA_HOME'], '/x/data')
            self.assertEqual(out['XDG_CACHE_HOME'], '/x/cache')
            self.assertEqual(out['NVN_CACHE_DIR'], '/mine')

    def test_under_the_launcher_everything_goes_to_the_data_folder(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            home = td / 'home'
            home.mkdir()
            data = td / 'game dir' / 'recompdata'
            app = self.make_appdir(td)
            env = {'RECOMPLAUNCHER': '1', 'RECOMPLAUNCHER_VERSION': '0.90.0-beta.68', 'RECOMPLAUNCHER_DATA': str(data),
                   'APPDIR': str(app), 'ARGV0': 'AppRun',
                   # what a user may already have set must not leak the game's files out of the data folder
                   'XDG_DATA_HOME': '/elsewhere/data', 'XDG_CONFIG_HOME': '/elsewhere/config', 'XDG_CACHE_HOME': '/elsewhere/cache'}
            out = self.run_apprun(app, home, env, args=('--play', '--romfs', str(td / 'a path with spaces')))
            self.assertEqual(out['XDG_DATA_HOME'], f'{data}/xdg-data')
            self.assertEqual(out['XDG_CONFIG_HOME'], f'{data}/xdg-config')
            self.assertEqual(out['XDG_CACHE_HOME'], f'{data}/cache')
            self.assertEqual(out['NVN_CACHE_DIR'], f'{data}/cache/SnapRecomp/nvn_cache')
            self.assertEqual(out['APPIMAGE'], '<unset>')   # the launcher never runs the AppImage file
            for sub in ('xdg-data', 'xdg-config', 'cache'):
                self.assertTrue((data / sub).is_dir(), sub)
            self.assertEqual(list(home.iterdir()), [])
            # Arguments come through untouched, spaces included.
            self.assertEqual((out['arg0'], out['arg1'], out['arg2']), ('--play', '--romfs', str(td / 'a path with spaces')))

    def test_launcher_and_standalone_do_not_share_state(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            home = td / 'home'
            home.mkdir()
            data = td / 'recompdata'
            app = self.make_appdir(td)
            managed = self.run_apprun(app, home, {'RECOMPLAUNCHER_DATA': str(data)})
            standalone = self.run_apprun(app, home)
            self.assertTrue(managed['XDG_DATA_HOME'].startswith(str(data)))
            self.assertEqual(standalone['XDG_DATA_HOME'], '<unset>')
            self.assertFalse(standalone['NVN_CACHE_DIR'].startswith(str(data)))
            self.assertFalse(managed['NVN_CACHE_DIR'].startswith(str(home)))

    def test_opt_out(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            app = self.make_appdir(td)
            out = self.run_apprun(app, td, {'RECOMPLAUNCHER_DATA': str(td / 'd'), 'SNAP_IGNORE_LAUNCHER_DATA': '1'})
            self.assertEqual(out['XDG_DATA_HOME'], '<unset>')
            self.assertFalse((td / 'd').exists())

    def test_empty_data_variable_is_ignored(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            app = self.make_appdir(td)
            out = self.run_apprun(app, td, {'RECOMPLAUNCHER_DATA': ''})
            self.assertEqual(out['XDG_DATA_HOME'], '<unset>')

    def test_unwritable_data_folder_fails_instead_of_writing_elsewhere(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            app = self.make_appdir(td)
            ro = td / 'ro'
            ro.mkdir()
            ro.chmod(0o500)
            try:
                if os.access(ro, os.W_OK):
                    self.skipTest('running as a user that ignores permissions')
                r = subprocess.run([str(app / 'AppRun')], env={'PATH': os.environ['PATH'], 'HOME': str(td), 'RECOMPLAUNCHER_DATA': str(ro / 'data')},
                                   capture_output=True, text=True)
                self.assertNotEqual(r.returncode, 0)
                self.assertNotIn('XDG_DATA_HOME', r.stdout)   # the game was not started
            finally:
                ro.chmod(0o700)


if __name__ == '__main__':
    unittest.main(verbosity=2)
