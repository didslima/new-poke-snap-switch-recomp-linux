"""scripts/release_source_check.sh against a fake `gh`: the commit must exist, be on (or behind the tip of) a branch the policy file names, and the tag must be new."""
import json
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / 'scripts' / 'release_source_check.sh'
SRC = 'a' * 40
OTHER = 'b' * 40
FAKE_GH = '''#!/usr/bin/env python3
# a fake `gh api`: returns the JSON GitHub would, and applies --jq with the real jq, so the script's own filters run
import json, os, subprocess, sys
st = json.load(open(os.environ['FAKE_GH_STATE']))
args = sys.argv[1:]
a = args[1]
jq = args[args.index('--jq') + 1] if '--jq' in args else None
if '/commits/' in a:
    c = a.rsplit('/', 1)[1]
    if c not in st['commits']: sys.exit(1)
    out = {'sha': c}
elif '/git/matching-refs/tags/' in a:
    prefix = a.rsplit('/tags/', 1)[1]
    out = [{'ref': 'refs/tags/' + t} for t in st['tags'] if t.startswith(prefix)]   # GitHub matches by prefix
elif '/compare/' in a:
    base, head = a.split('/compare/', 1)[1].split('...')
    if base not in st['branches']: sys.exit(1)
    out = {'status': st['compare'].get(base + '...' + head, 'diverged')}
else:
    sys.exit(3)
if jq:
    r = subprocess.run(['jq', '-r', jq], input=json.dumps(out), capture_output=True, text=True)
    sys.stdout.write(r.stdout); sys.exit(r.returncode)
print(json.dumps(out))
'''


import shutil as _sh


@unittest.skipUnless(_sh.which('jq'), 'jq not installed')
class SourceCheck(unittest.TestCase):
    def setUp(self):
        self.td = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.td, True)
        (self.td / 'bin').mkdir()
        gh = self.td / 'bin' / 'gh'
        gh.write_text(FAKE_GH)
        gh.chmod(0o755)
        # the script reads the policy relative to itself (.github/release-source-branches), so build a minimal tree around a copy
        (self.td / 'scripts').mkdir()
        (self.td / '.github').mkdir()
        shutil.copy(SCRIPT, self.td / 'scripts' / 'release_source_check.sh')
        self.policy = self.td / '.github' / 'release-source-branches'
        self.policy.write_text('# comment\nrelease/v1.4.0\n')
        self.state = {'commits': [SRC, OTHER], 'tags': [], 'branches': ['release/v1.4.0', 'main'],
                      'compare': {'release/v1.4.0...' + SRC: 'behind', 'main...' + SRC: 'behind'}}

    def run_check(self, tag='v1.5.0-linux.1', src=SRC):
        (self.td / 'state.json').write_text(json.dumps(self.state))
        env = {'PATH': str(self.td / 'bin') + ':' + os.environ['PATH'], 'REPO': 'o/r', 'FAKE_GH_STATE': str(self.td / 'state.json')}
        return subprocess.run(['bash', str(self.td / 'scripts' / 'release_source_check.sh'), tag, src], capture_output=True, text=True, env=env)

    def test_ancestor_of_a_permitted_branch_passes(self):
        r = self.run_check()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('source_branch=release/v1.4.0', r.stdout)

    def test_the_tip_itself_passes(self):
        self.state['compare']['release/v1.4.0...' + SRC] = 'identical'
        self.assertEqual(self.run_check().returncode, 0)

    def test_a_commit_ahead_of_or_diverged_from_the_branch_is_refused(self):
        for st in ('ahead', 'diverged'):
            self.state['compare']['release/v1.4.0...' + SRC] = st
            r = self.run_check()
            self.assertNotEqual(r.returncode, 0, st)
            self.assertIn('not on any branch permitted', r.stdout + r.stderr)

    def test_a_branch_that_is_not_in_the_policy_does_not_count(self):
        self.state['compare']['release/v1.4.0...' + SRC] = 'diverged'      # but it is behind main, which is not listed
        self.assertNotEqual(self.run_check().returncode, 0)

    def test_missing_branch_is_refused(self):
        self.state['branches'] = ['main']
        self.assertNotEqual(self.run_check().returncode, 0)

    def test_unknown_commit_is_refused(self):
        r = self.run_check(src='c' * 40)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('does not exist', r.stdout + r.stderr)

    def test_malformed_commits_are_refused(self):
        for bad in ('', 'a' * 39, 'a' * 41, 'A' * 40, 'main', 'HEAD', 'a' * 7, 'g' * 40):
            self.assertNotEqual(self.run_check(src=bad).returncode, 0, bad)

    def test_an_existing_tag_is_refused(self):
        self.state['tags'] = ['v1.5.0-linux.1']
        r = self.run_check()
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('already exists', r.stdout + r.stderr)

    def test_a_tag_that_merely_starts_with_the_same_text_is_not_a_clash(self):
        self.state['tags'] = ['v1.5.0-linux.10', 'v1.5.0-linux.1-rc.1']      # GitHub's matching-refs is a prefix match
        self.assertEqual(self.run_check().returncode, 0)

    def test_a_policy_branch_named_like_a_tag_is_refused(self):
        self.state['tags'] = ['release/v1.4.0']
        r = self.run_check()
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('same name as a tag', r.stdout + r.stderr)

    def test_a_tag_that_only_shares_a_prefix_with_the_branch_is_fine(self):
        self.state['tags'] = ['release/v1.4.0-old', 'release/v1.4.01']
        self.assertEqual(self.run_check().returncode, 0)

    def test_branch_names_are_percent_encoded_in_the_compare_url(self):
        # the fake records the URL path it was asked for; a branch with a character that needs encoding is refused earlier by the name check
        self.policy.write_text('release/v1.4.0\n')
        log = self.td / 'urls.log'
        gh = self.td / 'bin' / 'gh'
        gh.write_text(gh.read_text().replace("a = args[1]\n", "a = args[1]\nopen(os.environ['FAKE_GH_LOG'], 'a').write(a + '\\n')\n", 1))
        (self.td / 'state.json').write_text(json.dumps(self.state))
        env = {'PATH': str(self.td / 'bin') + ':' + os.environ['PATH'], 'REPO': 'o/r', 'FAKE_GH_STATE': str(self.td / 'state.json'), 'FAKE_GH_LOG': str(log)}
        r = subprocess.run(['bash', str(self.td / 'scripts' / 'release_source_check.sh'), 'v1.5.0-linux.1', SRC], capture_output=True, text=True, env=env)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('repos/o/r/compare/release/v1.4.0...' + SRC, log.read_text())

    def test_names_that_would_need_encoding_never_reach_the_api(self):
        for bad in ('a b', 'a?b', 'a#b', 'a%2Fb', 'a;b', 'a$(x)'):
            self.policy.write_text(bad + '\n')
            self.assertNotEqual(self.run_check().returncode, 0, bad)

    def test_bad_tags_are_refused(self):
        for bad in ('v1.5.0', 'v1.5.0-linux.1-rc1', '1.5.0-linux.1', 'main'):
            self.assertNotEqual(self.run_check(tag=bad).returncode, 0, bad)

    def test_policy_file_problems_are_refused(self):
        for text in ('', '# only a comment\n', '../x\n', 'a..b\n', 'x y\n;rm -rf\n', 'a/\n'):
            self.policy.write_text(text)
            self.assertNotEqual(self.run_check().returncode, 0, repr(text))
        self.policy.unlink()
        self.assertNotEqual(self.run_check().returncode, 0)


if __name__ == '__main__':
    unittest.main(verbosity=2)
