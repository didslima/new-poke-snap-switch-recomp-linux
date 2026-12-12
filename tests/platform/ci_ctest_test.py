"""scripts/ci_ctest.py: the judge that lets only the documented known failures fail CI. Runs it on tiny throw-away CMake projects."""
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
JUDGE = ROOT / 'scripts' / 'ci_ctest.py'


@unittest.skipUnless(shutil.which('cmake') and shutil.which('ctest'), 'cmake/ctest not found')
class Judge(unittest.TestCase):
    def project(self, tests):
        d = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, d, True)
        (d / 'CMakeLists.txt').write_text('cmake_minimum_required(VERSION 3.16)\nproject(t NONE)\nenable_testing()\n' + ''.join(
            f'add_test(NAME {n} COMMAND {sys.executable} -c "import sys; sys.exit({rc})")\n' for n, rc in tests.items()))
        b = d / 'b'
        gen = ['-G', 'Ninja'] if shutil.which('ninja') else []
        subprocess.run(['cmake', '-S', str(d), '-B', str(b)] + gen, check=True, capture_output=True)
        return d, b

    def judge(self, tests, known, min_tests=1):
        d, b = self.project(tests)
        k = d / 'known.txt'
        k.write_text('# comment\n' + ''.join(f'{n} | because\n' for n in known))
        r = subprocess.run([sys.executable, str(JUDGE), str(b), '--known', str(k), '--min-tests', str(min_tests)], capture_output=True, text=True)
        return r.returncode, r.stdout + r.stderr

    def test_all_pass(self):
        self.assertEqual(self.judge({'a': 0, 'b': 0}, [])[0], 0)

    def test_known_failure_is_tolerated_and_shown(self):
        rc, out = self.judge({'a': 0, 'bad': 1}, ['bad'])
        self.assertEqual(rc, 0, out)
        self.assertIn('known failure', out)
        self.assertIn('bad', out)

    def test_unexpected_failure_fails(self):
        rc, out = self.judge({'a': 0, 'bad': 1, 'worse': 1}, ['bad'])
        self.assertEqual(rc, 1, out)
        self.assertIn('UNEXPECTED FAILURE: worse', out)

    def test_stale_list_entry_fails(self):
        rc, out = self.judge({'a': 0}, ['gone'])
        self.assertEqual(rc, 1, out)
        self.assertIn('do not exist', out)

    def test_fixed_known_failure_is_noticed_but_not_fatal(self):
        rc, out = self.judge({'a': 0, 'was_bad': 0}, ['was_bad'])
        self.assertEqual(rc, 0, out)
        self.assertIn('passes now', out)

    def test_ci_only_entry_passing_is_not_reported(self):
        d, b = self.project({'a': 0, 'needs_real_build': 0})
        k = d / 'known.txt'
        k.write_text('needs_real_build [ci-only] | passes on a real build\n')
        r = subprocess.run([sys.executable, str(JUDGE), str(b), '--known', str(k), '--min-tests', '1'], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertNotIn('passes now', r.stdout + r.stderr)

    def test_ci_only_entry_failing_is_tolerated(self):
        d, b = self.project({'a': 0, 'needs_real_build': 1})
        k = d / 'known.txt'
        k.write_text('needs_real_build [ci-only] | fails on the runner\n')
        r = subprocess.run([sys.executable, str(JUDGE), str(b), '--known', str(k), '--min-tests', '1'], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_too_few_tests_fails(self):
        rc, out = self.judge({'a': 0}, [], min_tests=5)
        self.assertEqual(rc, 1, out)
        self.assertIn('only 1 tests ran', out)


if __name__ == '__main__':
    unittest.main(verbosity=2)
