"""scripts/build-appimage.sh refuses a version string that is not a release version, so an RC cannot be packaged under a name the updater and the release workflow reject."""
import os
import subprocess
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[2] / 'scripts' / 'build-appimage.sh'


def run(version, dev=False):
    env = {'PATH': os.environ['PATH'], 'HOME': '/nonexistent', 'SNAP_LINUX_PORT_VERSION': version, 'SNAP_BUILD_DIR': '/nonexistent/build'}
    if dev:
        env['SNAP_DEV_BUILD'] = '1'
    return subprocess.run(['bash', str(SCRIPT)], capture_output=True, text=True, env=env)


class Version(unittest.TestCase):
    def test_bad_versions_are_refused_before_anything_else(self):
        for v in ('1.3.0-linux.1-rc1', '1.5.0', 'dev', '1.5.0-linux.1-pr3-d35502e', '1.5.0-linux.0', '1.5.0-linux.1-rc.0', 'v1.5.0-linux.1'):
            r = run(v)
            self.assertEqual(r.returncode, 2, (v, r.stderr))
            self.assertIn('not a release version', r.stderr)

    def test_release_versions_pass_the_version_check(self):
        for v in ('1.5.0-linux.1', '1.5.0-linux.1-rc.1', '1.5.1-linux.12-rc.3'):
            r = run(v)
            self.assertNotIn('not a release version', r.stderr, v)   # it stops later, on the missing build folder

    def test_the_default_version_is_a_release_version(self):
        # no SNAP_LINUX_PORT_VERSION at all (or an empty one): the script's own default must pass the release check
        text = SCRIPT.read_text()
        import re
        m = re.search(r'VERSION="\$\{SNAP_LINUX_PORT_VERSION:-\$\{SNAP_VERSION:-([^}]*)\}\}"', text)
        self.assertIsNotNone(m, 'default version not found in build-appimage.sh')
        self.assertEqual(m.group(1), '1.5.0-linux.1')
        for v in ('', ):
            env = {'PATH': os.environ['PATH'], 'HOME': '/nonexistent', 'SNAP_BUILD_DIR': '/nonexistent/build'}
            r = subprocess.run(['bash', str(SCRIPT)], capture_output=True, text=True, env=dict(env, SNAP_LINUX_PORT_VERSION=v))
            self.assertNotIn('not a release version', r.stderr)   # it stops later, on the missing build folder
            self.assertIn('missing executable', r.stderr)

    def test_dev_builds_are_allowed_when_declared(self):
        r = run('1.5.0-linux.1-pr3-d35502e', dev=True)
        self.assertNotIn('not a release version', r.stderr)


if __name__ == '__main__':
    unittest.main(verbosity=2)
