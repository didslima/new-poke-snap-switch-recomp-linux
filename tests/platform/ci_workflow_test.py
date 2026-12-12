"""Structural checks of .github/workflows/ci.yml: read-only, no secrets, pinned actions, and the dependencies CI promises to require."""
import os
import re
import unittest
from pathlib import Path

try:
    import yaml
except ImportError:
    yaml = None

ROOT = Path(__file__).resolve().parents[2]
WF = ROOT / '.github' / 'workflows' / 'ci.yml'
if yaml is None and os.environ.get('REQUIRE_PYYAML') == '1':
    raise RuntimeError('REQUIRE_PYYAML=1 but PyYAML is not installed')


@unittest.skipIf(yaml is None, 'PyYAML not installed')
class CiWorkflow(unittest.TestCase):
    def setUp(self):
        self.text = '\n'.join(l for l in WF.read_text().splitlines() if not l.lstrip().startswith('#'))   # comments may say "no secrets", "not Windows"
        self.d = yaml.safe_load(self.text)
        self.on = self.d.get('on', self.d.get(True))

    def test_read_only_and_no_secrets(self):
        self.assertEqual(self.d['permissions'], {'contents': 'read'})
        for name, j in self.d['jobs'].items():
            self.assertNotIn('environment', j, name)
            self.assertTrue(set(j.get('permissions', {'contents': 'read'})) <= {'contents'}, name)
            self.assertNotEqual(j.get('permissions', {}).get('contents', 'read'), 'write', name)
        self.assertNotIn('secrets.', self.text)
        self.assertNotIn('pull_request_target', self.on)
        self.assertNotIn('workflow_run', self.on)

    def test_actions_pinned(self):
        uses = re.findall(r'uses:\s*(\S+)', self.text)
        self.assertTrue(uses)
        for u in uses:
            self.assertRegex(u, r'^[\w.-]+/[\w.-]+@[0-9a-f]{40}$', u)
        for step in (s for j in self.d['jobs'].values() for s in j['steps']):
            if str(step.get('uses', '')).startswith('actions/checkout@'):
                self.assertIs(step['with']['persist-credentials'], False)

    def test_linux_only(self):
        for name, j in self.d['jobs'].items():
            self.assertRegex(j['runs-on'], r'^ubuntu-\d\d\.\d\d$', name)
        self.assertNotRegex(self.text.lower(), r'windows|msvc|mingw|win32')

    def test_required_dependencies_are_enforced(self):
        test_step = next(s for s in self.d['jobs']['linux']['steps'] if s.get('name', '').startswith('Test'))
        env = test_step['env']
        for k in ('REQUIRE_RECOMPLAUNCHER_SCHEMA', 'SNAP_REQUIRE_OPENSSL', 'REQUIRE_PYYAML'):
            self.assertEqual(env[k], '1', k)
        self.assertIn('RECOMPLAUNCHER_SCHEMA', test_step['run'])
        install = next(s for s in self.d['jobs']['linux']['steps'] if s.get('name') == 'Install packages')['run']
        for pkg in ('openssl', 'python3-yaml', 'python3-jsonschema', 'curl', 'clang', 'ninja-build'):
            self.assertIn(pkg, install)
        self.assertIn('ci_ctest.py', test_step['run'])
        self.assertIn('sha256sum --check --strict', self.text)   # the schema is hash-checked

    def test_inputs_not_interpolated(self):
        for j in self.d['jobs'].values():
            for st in j['steps']:
                self.assertNotRegex(st.get('run', ''), r'\$\{\{\s*(github\.(head_ref|event)|inputs)')

    def test_runs_on_pull_requests_and_pushes(self):
        self.assertIn('pull_request', self.on)
        self.assertIn('push', self.on)


if __name__ == '__main__':
    unittest.main(verbosity=2)
