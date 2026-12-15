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
        self.assertEqual(self.jobs['inspect']['permissions'], {'contents': 'read'})     # the job that opens the uploaded file: read only, never write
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
        self.assertNotIn('environment', self.jobs['inspect'])
        self.assertEqual(self.jobs['sign']['environment'], 'release-signing')
        pub = self.jobs['publish']['environment']
        self.assertIn('release-publish-stable', pub)
        self.assertIn('release-publish-rc', pub)
        self.assertIn("== 'stable'", pub)   # stable gets the stable environment, anything else the RC one

    def test_job_chain_and_dry_run(self):
        self.assertEqual(self.jobs['inspect']['needs'], 'collect')
        self.assertEqual(sorted(self.jobs['sign']['needs']), ['collect', 'inspect'])
        self.assertEqual(sorted(self.jobs['publish']['needs']), ['collect', 'inspect', 'sign'])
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
        self.assertLess(sign_runs.index('release_sign.py sign'), sign_runs.index('./snap_release_verify'))
        pub_runs = ' '.join(st.get('run', '') for st in self.steps('publish'))
        self.assertLess(pub_runs.index('./snap_release_verify'), pub_runs.index('--method PATCH'))
        self.assertIn('release_assets_check.py dir --tag "$TAG" --dir now --sums signed/SHA256SUMS', pub_runs)   # re-hashed against the signed sums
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
        collect = self.text[self.text.index('  collect:'):self.text.index('  inspect:')]
        inspect = self.text[self.text.index('  inspect:'):self.text.index('  sign:')]
        sign = self.text[self.text.index('  sign:'):self.text.index('  publish:')]
        self.assertIn('release_source_check.sh "$TAG" "$SOURCE"', collect)          # exists, permitted branch, tag still free
        self.assertIn('release_sign.py appimage-commit', inspect)                   # what the AppImage itself declares
        self.assertIn('[[ "$DECLARED" == "$SOURCE" ]]', sign)                       # sign compares it with the input itself, before the secret step
        self.assertLess(sign.index('[[ "$DECLARED" == "$SOURCE" ]]'), sign.index('Sign SHA256SUMS'))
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

    def test_the_job_that_opens_the_appimage_holds_nothing_worth_stealing(self):
        j = self.jobs['inspect']
        self.assertEqual(j['permissions'], {'contents': 'read'})
        self.assertNotIn('environment', j)
        self.assertNotIn('env', j)
        self.assertEqual(list(j['outputs']), ['declared'])
        blob = str(j)
        self.assertNotIn('secrets.', blob)
        self.assertNotIn('github.token', blob)
        self.assertNotIn('GH_TOKEN', blob)
        self.assertNotIn('upload-artifact', blob)                     # it publishes nothing that a later job could trust
        self.assertNotIn('gh api', blob)
        self.assertNotIn('GITHUB_ENV', blob)
        self.assertNotIn('GITHUB_PATH', blob)
        downloads = [s for s in j['steps'] if str(s.get('uses', '')).startswith('actions/download-artifact@')]
        self.assertEqual([s['with']['name'] for s in downloads], ['release-appimage'])   # only the AppImage, not the checksums
        reads = [s for s in j['steps'] if 'appimage-commit' in s.get('run', '')]
        self.assertEqual(len(reads), 1)
        self.assertEqual(sorted(reads[0]['env']), ['TAG'])
        self.assertNotIn('sudo', reads[0]['run'])                    # installing the package is an earlier step of its own
        installs = [s for s in j['steps'] if 'apt-get install' in s.get('run', '')]
        self.assertEqual(len(installs), 1)
        self.assertLess(j['steps'].index(installs[0]), j['steps'].index(reads[0]))
        # nothing else in the workflow opens a squashfs
        for job in ('collect', 'sign', 'publish'):
            self.assertNotIn('unsquashfs', str(self.jobs[job]))
            self.assertNotIn('appimage-commit', str(self.jobs[job]))
            self.assertNotIn('squashfs', str(self.jobs[job]))
        # inspect runs the AppImage-wide ELF ABI + notice validator on the extracted AppImage
        inspect_runs = ' '.join(s.get('run', '') for s in j['steps'])
        self.assertIn('scripts/verify-appimage-abi.py --appimage', inspect_runs)
        self.assertIn('binutils', installs[0]['run'])

    def test_sign_and_publish_do_not_trust_the_inspect_result_or_a_prebuilt_verifier(self):
        for job in ('sign', 'publish'):
            runs = ' '.join(s.get('run', '') for s in self.jobs[job]['steps'])
            envs = str([s.get('env', {}) for s in self.jobs[job]['steps']])
            self.assertIn("needs.inspect.outputs.declared", envs)
            self.assertIn('[[ "$DECLARED" =~ ^[0-9a-f]{40}$', runs)       # format checked here
            self.assertIn('"$DECLARED" == "$SOURCE"', runs)               # and equal to the requested commit
            self.assertIn('-o snap_release_verify', runs)                 # the verifier is built in this job from its own checkout ...
            self.assertNotIn('collected/snap_release_verify', runs)       # ... never taken from an artifact
            self.assertIn('./snap_release_verify', runs)
        # the artifact the other jobs download holds no binary
        collect = str(self.jobs['collect'])
        self.assertNotIn('snap_release_verify', collect)
        # sign checks the answer before the secret step and the secret step stays the only one that sees the key
        sign = [s.get('name') for s in self.jobs['sign']['steps']]
        self.assertLess(sign.index('Check what the inspect job reported against the requested commit'), sign.index('Sign SHA256SUMS'))
        # nothing signed or tagged is derived from the inspect answer: the signing, verifying and tagging commands use the INPUT and the tag only
        for job in ('sign', 'publish'):
            for s in self.jobs[job]['steps']:
                for line in s.get('run', '').splitlines():
                    if 'release_sign.py' in line or './snap_release_verify ' in line or 'git/refs' in line:
                        self.assertNotIn('DECLARED', line, line)
        # artifacts can be replaced by a compromised job (its runtime token), job outputs cannot: sign and publish check the checksum file against collect's output
        self.assertIn('sums_sha256', self.jobs['collect']['outputs'])
        for job in ('sign', 'publish'):
            envs = str([s.get('env', {}) for s in self.jobs[job]['steps']])
            self.assertIn('needs.collect.outputs.sums_sha256', envs)
            runs = ' '.join(s.get('run', '') for s in self.jobs[job]['steps'])
            self.assertIn('sha256sum collected/SHA256SUMS', runs)
        names = [s.get('name') for s in self.jobs['sign']['steps']]
        self.assertLess(names.index('Check the downloaded checksum file against what collect produced'), names.index('Sign SHA256SUMS'))
        self.assertLess(names.index('Check the downloaded checksum file against what collect produced'), names.index('Check that the checksums still match the files'))
        # publish refuses a draft whose tag was changed after the approval
        pub = ' '.join(s.get('run', '') for s in self.jobs['publish']['steps'])
        self.assertIn('.tag_name == $t', pub)


    def test_collect_sign_and_publish_use_the_same_strict_asset_validator(self):
        for job in ('collect', 'sign', 'publish'):
            runs = ' '.join(s.get('run', '') for s in self.jobs[job]['steps'])
            self.assertIn('scripts/release_assets_check.py', runs, job)
            self.assertNotRegex(runs, r'\bls\b', job)                    # `ls` hides dotfiles; the validator lists every entry
            self.assertNotIn('while read -r aid name', runs, job)       # names from the draft are never used as paths
        for job in ('collect', 'publish'):
            runs = ' '.join(s.get('run', '') for s in self.jobs[job]['steps'])
            self.assertIn('release_assets_check.py select --tag "$TAG"', runs, job)   # the draft's list is validated before any download
            self.assertIn('-x86_64.AppImage"', runs)                    # and the local name is built from the tag, not copied from the draft
        sign = ' '.join(s.get('run', '') for s in self.jobs['sign']['steps'])
        self.assertIn('--dir collected/assets --sums collected/SHA256SUMS', sign)
        pub = ' '.join(s.get('run', '') for s in self.jobs['publish']['steps'])
        self.assertIn('--dir now --sums signed/SHA256SUMS', pub)         # what is on the draft now, against the signed sums
        self.assertIn('--dir collected/assets --sums signed/SHA256SUMS', pub)
        self.assertIn('cmp "now/$want" "collected/assets/$want"', pub)  # and it is the file collect saw
        # the checksum file is still written from the named file only, never a glob that skips hidden files
        collect = ' '.join(s.get('run', '') for s in self.jobs['collect']['steps'])
        self.assertNotIn('assets/*', collect)


if __name__ == '__main__':
    unittest.main(verbosity=2)
