"""Structural checks of .github/workflows/release.yml: the properties that keep the signing key out of reach (docs/release-signing-setup.md).

actionlint is not available offline, so this does not replace it; it pins the security-relevant structure so an edit cannot loosen it unnoticed."""
import os
import re
import unittest
from pathlib import Path

try:
    import yaml
except ImportError:
    yaml = None

ROOT = Path(__file__).resolve().parents[2]
WF = ROOT / '.github' / 'workflows' / 'release.yml'
if yaml is None and os.environ.get('REQUIRE_PYYAML') == '1':
    raise RuntimeError('REQUIRE_PYYAML=1 but PyYAML is not installed')


@unittest.skipIf(yaml is None, 'PyYAML not installed')
class ReleaseWorkflow(unittest.TestCase):
    def setUp(self):
        self.text = WF.read_text()
        self.d = yaml.safe_load(self.text)
        self.jobs = self.d['jobs']
        self.on = self.d.get('on', self.d.get(True))

    def steps(self, job):
        return self.jobs[job]['steps']

    def test_only_manual_trigger(self):
        self.assertEqual(list(self.on), ['workflow_dispatch'])
        for bad in ('pull_request', 'pull_request_target', 'push', 'schedule', 'workflow_run', 'issue_comment'):
            self.assertNotIn(bad, self.on)
        self.assertNotIn('pull_request_target', self.text.replace('pull_request_target, ', ''))   # only mentioned in comments, never as a trigger

    def test_permissions_are_explicit_and_minimal(self):
        self.assertEqual(self.d['permissions'], {})
        for name, j in self.jobs.items():
            self.assertIn('permissions', j, name)
        self.assertEqual(self.jobs['sign']['permissions'], {'contents': 'read'})
        self.assertEqual(self.jobs['collect']['permissions'], {'contents': 'write'})   # to read the draft; it has no secret and no environment
        self.assertEqual(self.jobs['publish']['permissions'], {'contents': 'write'})

    def test_every_action_is_pinned_to_a_commit(self):
        uses = re.findall(r'uses:\s*(\S+)', self.text)
        self.assertTrue(uses)
        for u in uses:
            self.assertRegex(u, r'^[\w.-]+/[\w.-]+@[0-9a-f]{40}$', u)

    def test_secret_reaches_exactly_one_step_of_the_sign_job(self):
        refs = [(m.start(), m.group(0)) for m in re.finditer(r'secrets\.[A-Za-z0-9_]+', self.text)]
        self.assertEqual([r[1] for r in refs], ['secrets.SNAP_RELEASE_SIGNING_KEY'])
        self.assertNotIn('secrets: inherit', self.text)
        holders = []
        for job, j in self.jobs.items():
            for st in j['steps']:
                if 'secrets.' in str(st):
                    holders.append((job, st.get('name')))
                    self.assertEqual(list(st['env']), ['SNAP_RELEASE_SIGNING_KEY'])
                    self.assertNotIn('secrets.', st.get('run', ''))
        self.assertEqual(holders, [('sign', 'Sign SHA256SUMS')])
        self.assertNotIn('env', self.jobs['sign'])        # not exposed to the job's other steps
        self.assertNotIn('env', self.d)                   # nor workflow-wide

    def test_environments(self):
        self.assertNotIn('environment', self.jobs['collect'])
        self.assertEqual(self.jobs['sign']['environment'], 'release-signing')
        pub = self.jobs['publish']['environment']
        self.assertIn('release-publish-stable', pub)
        self.assertIn('release-publish-rc', pub)
        self.assertIn("== 'stable'", pub)   # stable gets the stable environment, anything else the RC one

    def test_job_chain_and_dry_run(self):
        self.assertEqual(self.jobs['sign']['needs'], 'collect')
        self.assertEqual(sorted(self.jobs['publish']['needs']), ['collect', 'sign'])
        self.assertIn('inputs.dry_run', self.jobs['publish']['if'])
        self.assertTrue(self.on['workflow_dispatch']['inputs']['dry_run']['default'])
        self.assertFalse(self.on['workflow_dispatch']['inputs']['make_latest']['default'])

    def test_inputs_never_interpolated_into_scripts(self):
        for job, j in self.jobs.items():
            for st in j['steps']:
                run = st.get('run', '')
                self.assertNotRegex(run, r'\$\{\{\s*(inputs|github\.event|github\.head_ref)', f'{job}: {st.get("name")}')

    def test_checkout_does_not_persist_credentials(self):
        for job, j in self.jobs.items():
            for st in j['steps']:
                if str(st.get('uses', '')).startswith('actions/checkout@'):
                    self.assertIs(st['with']['persist-credentials'], False, job)

    def test_signature_is_verified_before_publishing(self):
        sign_runs = ' '.join(st.get('run', '') for st in self.steps('sign'))
        self.assertLess(sign_runs.index('release_sign.py sign'), sign_runs.index('snap_release_verify'))
        pub_runs = ' '.join(st.get('run', '') for st in self.steps('publish'))
        self.assertLess(pub_runs.index('snap_release_verify'), pub_runs.index('--method PATCH'))
        self.assertIn('sha256sum --check --strict', pub_runs)
        self.assertIn('make_latest', pub_runs)

    def test_rc_cannot_be_latest(self):
        collect = ' '.join(st.get('run', '') for st in self.steps('collect'))
        self.assertIn('a release candidate cannot be Latest', collect)
        pub = ' '.join(st.get('run', '') for st in self.steps('publish'))
        self.assertIn('[[ "$PRE" == false && "$MAKE_LATEST" == true ]] && latest=true', pub)


if __name__ == '__main__':
    unittest.main(verbosity=2)
