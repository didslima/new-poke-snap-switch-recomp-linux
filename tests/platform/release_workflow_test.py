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


    def test_source_commit_is_an_input_checked_everywhere(self):
        inp = self.on['workflow_dispatch']['inputs']['source_commit']
        self.assertTrue(inp['required'])
        self.assertEqual(inp['type'], 'string')
        collect = self.text[self.text.index('  collect:'):self.text.index('  sign:')]
        self.assertIn('release_source_check.sh "$TAG" "$SOURCE"', collect)          # exists, permitted branch, tag still free
        self.assertIn('release_sign.py appimage-commit', collect)                   # what the AppImage itself declares
        self.assertIn('[[ "$declared" == "$SOURCE" ]]', collect)               # the AppImage's declaration must equal the input
        self.assertIn('--source "$SOURCE"', collect)                                # and it goes into the signed header
        self.assertIn('refs/heads/$default', collect)                               # dispatched from the default branch only
        code = '\n'.join(l for l in self.text.splitlines() if not l.lstrip().startswith('#'))
        self.assertNotIn('target_commitish', code)    # nothing is tied to the tip of main any more
        self.assertNotIn('github.sha', code)
        for m in re.finditer(r'snap_release_verify (collected|signed)/SHA256SUMS[^\n]*', self.text):
            self.assertTrue(m.group(0).rstrip().endswith('"$SOURCE"'), m.group(0))

    def test_tag_is_made_at_the_source_commit_after_the_second_approval(self):
        pub = self.text[self.text.index('  publish:'):]
        self.assertIn('git/refs" -f ref="refs/tags/$TAG" -f sha="$SOURCE"', pub)
        self.assertLess(pub.index('git/refs'), pub.index('--method PATCH'))        # the tag exists before the draft is published
        self.assertIn('release_source_check.sh "$TAG" "$SOURCE"', pub)             # re-checked after the approval wait
        self.assertIn('[[ "$tagged" == "$SOURCE" ]]', pub)
        self.assertEqual(pub.count('SOURCE: ${{ inputs.source_commit }}'), 2)      # re-verify and publish both get it from the input, not from the draft
        self.assertEqual(self.jobs['publish']['environment'], "${{ needs.collect.outputs.channel == 'stable' && 'release-publish-stable' || 'release-publish-rc' }}")

    def test_source_branch_policy_file(self):
        pol = (ROOT / '.github' / 'release-source-branches').read_text().splitlines()
        names = [l.split('#')[0].strip() for l in pol if l.split('#')[0].strip()]
        self.assertEqual(names, ['release/v1.4.0'])      # exact names, no patterns
        for n in names:
            self.assertNotRegex(n, r'[*?\[\]]')

    def test_the_step_that_opens_the_appimage_has_no_token_and_no_secret(self):
        steps = [s for s in self.steps('collect') if 'appimage-commit' in s.get('run', '')]
        self.assertEqual(len(steps), 1)
        st = steps[0]
        self.assertEqual(sorted(st.get('env', {})), ['SOURCE', 'TAG'])             # nothing else, in particular no GH_TOKEN
        self.assertNotIn('github.token', str(st))
        self.assertNotIn('secrets.', str(st))
        self.assertNotIn('gh api', st['run'])                                       # and it makes no API call
        self.assertNotIn('GH_TOKEN', st['run'])
        # the step that does hold the token never opens the squashfs
        for other in self.steps('collect'):
            if 'GH_TOKEN' in other.get('env', {}):
                self.assertNotIn('unsquashfs', other.get('run', ''))
                self.assertNotIn('appimage-commit', other.get('run', ''))
        # and the validation is still there, in order: the header check before the squashfs read, the comparison with the input after it
        names = [s.get('name', '') for s in self.steps('collect')]
        self.assertLess(names.index("Download and check the draft's assets"), names.index(st['name']))
        self.assertLess(names.index(st['name']), names.index('Write SHA256SUMS'))
        self.assertIn('[[ "$declared" == "$SOURCE" ]]', st['run'])
        # no job-wide token in env that every step would inherit
        self.assertNotIn('env', self.jobs['collect'])

if __name__ == '__main__':
    unittest.main(verbosity=2)
