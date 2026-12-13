"""Structural checks of .github/workflows/release-tooling-ci.yml: it has to stay a read-only job that cannot see a secret or write to the repository, because it runs
on pull requests (including ones from forks) and builds code from them."""
import os
import re
import unittest
from pathlib import Path

try:
    import yaml
except ImportError:
    yaml = None

ROOT = Path(__file__).resolve().parents[2]
WF = ROOT / '.github' / 'workflows' / 'release-tooling-ci.yml'
if yaml is None and os.environ.get('REQUIRE_PYYAML') == '1':
    raise RuntimeError('REQUIRE_PYYAML=1 but PyYAML is not installed')


@unittest.skipIf(yaml is None, 'PyYAML not installed')
class ReleaseToolingCi(unittest.TestCase):
    def setUp(self):
        self.text = WF.read_text()
        self.d = yaml.safe_load(self.text)
        self.on = self.d.get('on', self.d.get(True))

    def test_read_only_and_no_secrets(self):
        self.assertEqual(self.d['permissions'], {'contents': 'read'})
        for j in self.d['jobs'].values():
            self.assertNotIn('permissions', j)                       # nothing widens the workflow-level read-only default
            self.assertNotIn('environment', j)
        self.assertNotIn('secrets.', self.text)
        self.assertNotIn('github.token', self.text)
        self.assertNotIn('GH_TOKEN', self.text)

    def test_triggers_are_the_safe_ones(self):
        self.assertEqual(sorted(self.on), ['pull_request', 'push'])  # never pull_request_target or workflow_run: those give a fork's code a token
        self.assertEqual(self.on['push'], {'branches': ['main']})

    def test_actions_are_pinned_and_do_not_persist_credentials(self):
        uses = re.findall(r'uses:\s*(\S+)', self.text)
        self.assertTrue(uses)
        for u in uses:
            self.assertRegex(u, r'^[\w.-]+/[\w.-]+@[0-9a-f]{40}$', u)   # a full commit SHA, not a movable tag
        for j in self.d['jobs'].values():
            for st in j['steps']:
                if str(st.get('uses', '')).startswith('actions/checkout@'):
                    self.assertEqual(st['with']['persist-credentials'], False)

    def test_no_expression_is_expanded_into_a_shell_script(self):
        for j in self.d['jobs'].values():
            for st in j['steps']:
                self.assertNotIn('${{', st.get('run', ''))

    def test_a_negated_command_cannot_hide_a_failure(self):
        # under `set -e` a line that starts with `!` never fails the step, so a check written that way would pass whatever it finds
        for j in self.d['jobs'].values():
            for st in j['steps']:
                for line in st.get('run', '').splitlines():
                    self.assertFalse(line.lstrip().startswith('! '), line)

    def test_it_runs_every_release_tooling_test(self):
        run = ' '.join(st.get('run', '') for j in self.d['jobs'].values() for st in j['steps'])
        tests = {p.name[:-len('_test.py')] for p in (ROOT / 'tests' / 'platform').glob('release_*_test.py')}
        self.assertTrue({'release_verify_cli', 'release_source_check', 'release_assets_check', 'release_workflow', 'release_tooling_ci'} <= tests)
        for t in tests:
            self.assertIn(t, run, f'{t}_test.py exists but the CI job does not run it')
        self.assertIn('-Werror', run)
        self.assertIn('sha256sum --check --strict', run)


if __name__ == '__main__':
    unittest.main(verbosity=2)
