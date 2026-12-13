#!/usr/bin/env python3
"""Runs ctest for CI and judges the result against tests/ci/known_failures.txt.

Fails when any test outside the list fails, when a listed test no longer exists (a stale list), when too few tests ran (tests silently dropped), or when
anything was "Not Run". A listed test that now passes is reported (and the run still passes: remove it from the list). Known failures are printed in full
every time, not hidden. Usage: ci_ctest.py <build dir> [--known FILE] [--min-tests N] [-j N]
"""
import argparse
import subprocess
import sys
import xml.etree.ElementTree as ET
from pathlib import Path


ci_only = set()


def read_known(path):
    known = {}
    for line in Path(path).read_text().splitlines():
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        name, _, reason = line.partition('|')
        name = name.strip()
        if name.endswith('[ci-only]'):   # fails only on a runner without the game's generated code; passes on a real build, which is not a reason to remove it
            name = name[:-len('[ci-only]')].strip()
            ci_only.add(name)
        known[name] = reason.strip()
    return known


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('build')
    ap.add_argument('--known', default=str(Path(__file__).resolve().parents[1] / 'tests' / 'ci' / 'known_failures.txt'))
    ap.add_argument('--min-tests', type=int, default=60)
    ap.add_argument('-j', type=int, default=4)
    a = ap.parse_args()
    known = read_known(a.known)
    junit = (Path(a.build) / 'ctest-junit.xml').resolve()   # ctest writes a relative --output-junit path inside the build folder, so pass an absolute one
    r = subprocess.run(['ctest', '--test-dir', a.build, '-j', str(a.j), '--output-on-failure', '--output-junit', str(junit)])
    if not junit.exists():
        print('::error::ctest produced no JUnit report')
        return 2
    cases = ET.parse(junit).getroot().iter('testcase')
    status, total = {}, 0
    for c in cases:
        total += 1
        n = c.get('name')
        if c.find('failure') is not None or c.find('error') is not None:
            status[n] = 'fail'
        elif c.find('skipped') is not None or c.get('status') == 'notrun':
            status[n] = 'notrun'
        else:
            status[n] = 'pass'
    failed = sorted(n for n, s in status.items() if s == 'fail')
    notrun = sorted(n for n, s in status.items() if s == 'notrun')
    unexpected = [n for n in failed if n not in known]
    stale = sorted(n for n in known if n not in status)
    fixed = sorted(n for n in known if status.get(n) == 'pass' and n not in ci_only)
    print(f'\nci_ctest: {total} tests, {len(failed)} failed, {len(notrun)} not run')
    for n in failed:
        print(f'  known failure (see tests/ci/known_failures.txt): {n}: {known[n]}' if n in known else f'  UNEXPECTED FAILURE: {n}')
    for n in fixed:
        print(f'::notice::{n} is in known_failures.txt but passes now: remove it from the list')
    bad = False
    if unexpected:
        print(f'::error::unexpected test failures: {", ".join(unexpected)}')
        bad = True
    if notrun:
        print(f'::error::tests did not run: {", ".join(notrun)}')
        bad = True
    if stale:
        print(f'::error::known_failures.txt lists tests that do not exist: {", ".join(stale)}')
        bad = True
    if total < a.min_tests:
        print(f'::error::only {total} tests ran, expected at least {a.min_tests}')
        bad = True
    if r.returncode not in (0, 8) and not failed:   # 8 = some tests failed; anything else with no failed test is a ctest problem
        print(f'::error::ctest exited {r.returncode}')
        bad = True
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
