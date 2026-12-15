"""Updater end to end with real programs: OpenSSL-made signatures (what the release workflow uses) against the app's verifier, the real curl against a local
HTTP server, and the `snap_boot_linux update-*` commands. All keys are generated here, in a temporary folder, and thrown away."""
import http.server
import os
import shutil
import signal
import socketserver
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SIGN = ROOT / 'scripts' / 'release_sign.py'
UT = os.environ.get('SNAP_UPDATER_TEST_BIN')
BOOT = os.environ.get('SNAP_BOOT_LINUX_BIN')
NEEDS = unittest.skipUnless(UT and Path(UT).is_file(), 'SNAP_UPDATER_TEST_BIN not set')
# CI sets SNAP_REQUIRE_OPENSSL=1 so a missing openssl fails the job instead of silently skipping the interop tests.
if os.environ.get('SNAP_REQUIRE_OPENSSL') == '1' and not shutil.which('openssl'):
    raise RuntimeError('SNAP_REQUIRE_OPENSSL=1 but openssl is not installed')
NEEDS_OPENSSL = unittest.skipUnless(shutil.which('openssl'), 'openssl not installed')
SRC = 'a' * 40
OK, NOCURL, NETWORK, TIMEOUT, HTTPERR, INTERRUPTED, TOOLARGE, IO = range(8)


def run(*a, env=None, **kw):
    return subprocess.run([str(x) for x in a], capture_output=True, text=True, env=env, **kw)


def gen_key(d, name):
    """A disposable Ed25519 key: returns (pem path, raw public key hex)."""
    pem = Path(d) / f'{name}.pem'
    assert run('openssl', 'genpkey', '-algorithm', 'ed25519', '-out', pem).returncode == 0
    der = subprocess.run(['openssl', 'pkey', '-in', str(pem), '-pubout', '-outform', 'DER'], capture_output=True, check=True).stdout
    return pem, der[-32:].hex()


def sign_env(pem):
    e = dict(os.environ)
    e['SNAP_RELEASE_SIGNING_KEY'] = Path(pem).read_text()
    return e


@NEEDS
@NEEDS_OPENSSL
class SigningInterop(unittest.TestCase):
    def setUp(self):
        self.td = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.td, True)
        self.pem, self.pub = gen_key(self.td, 'k1')
        self.img = Path(self.td) / 'New-Pokemon-Snap-Linux-v1.5.0-linux.1-x86_64.AppImage'
        self.img.write_bytes(b'\x7fELF' + b'x' * 100)
        self.notes = Path(self.td) / 'notes.txt'
        self.notes.write_text('hello')

    def make(self, tag='v1.5.0-linux.1', files=None, key=None):
        sums = Path(self.td) / 'SHA256SUMS'
        sig = Path(self.td) / 'SHA256SUMS.sig'
        r = run(SIGN, 'sums', '--tag', tag, '--source', SRC, '--out', sums, *(files or [self.img, self.notes]))
        self.assertEqual(r.returncode, 0, r.stderr)
        r = run(SIGN, 'sign', '--in', sums, '--out', sig, '--expect-pub', self.pub, env=sign_env(key or self.pem))
        return sums, sig, r

    def verify(self, sums, sig, tag, pre, pub=None):
        return run(UT, 'verify-files', sums, sig, pub or self.pub, tag, pre)

    def test_openssl_signature_verifies_in_the_app(self):
        for tag, pre in (('v1.5.0-linux.1', '0'), ('v1.5.0-linux.1-rc.1', '1')):
            sums, sig, r = self.make(tag)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(sig.stat().st_size, 64)
            self.assertEqual(self.verify(sums, sig, tag, pre).returncode, 0, tag)

    def test_sums_file_format(self):
        sums, sig, _ = self.make('v1.5.0-linux.1-rc.2')
        lines = sums.read_text().split('\n')
        self.assertEqual(lines[0], '# snap-linux-release 2 tag=v1.5.0-linux.1-rc.2 prerelease=1 source=' + SRC)
        self.assertEqual(lines[-1], '')
        self.assertEqual(len(lines), 4)
        self.assertRegex(lines[1], r'^[0-9a-f]{64}  New-Pokemon-Snap-Linux-v1\.5\.0-linux\.1-x86_64\.AppImage$')

    def test_a_source_commit_is_required_and_must_be_40_lowercase_hex(self):
        out = Path(self.td) / 'S'
        self.assertNotEqual(run(SIGN, 'sums', '--tag', 'v1.5.0-linux.1', '--out', out, self.img).returncode, 0)   # no --source at all
        for bad in ('', 'a' * 39, 'a' * 41, 'A' * 40, 'g' * 40, 'main', 'HEAD', 'abc1234'):
            self.assertNotEqual(run(SIGN, 'sums', '--tag', 'v1.5.0-linux.1', '--source', bad, '--out', out, self.img).returncode, 0, bad)

    def test_the_signed_source_commit_cannot_be_swapped(self):
        sums, sig, _ = self.make()
        other = Path(self.td) / 'sums.other'
        other.write_text(sums.read_text().replace('source=' + SRC, 'source=' + 'b' * 40))
        self.assertEqual(self.verify(sums, sig, 'v1.5.0-linux.1', '0').returncode, 0)
        self.assertEqual(self.verify(other, sig, 'v1.5.0-linux.1', '0').returncode, 1)

    def test_tampering_and_mismatches_fail(self):
        sums, sig, _ = self.make()
        self.assertEqual(self.verify(sums, sig, 'v1.5.0-linux.2', '0').returncode, 1)     # tag mismatch
        self.assertEqual(self.verify(sums, sig, 'v1.5.0-linux.1', '1').returncode, 1)     # prerelease mismatch
        other_pem, other_pub = gen_key(self.td, 'k2')
        self.assertEqual(self.verify(sums, sig, 'v1.5.0-linux.1', '0', other_pub).returncode, 1)   # wrong key
        bad = Path(self.td) / 'sums.bad'
        bad.write_text(sums.read_text().replace('a', 'b', 1) if 'a' in sums.read_text()[100:] else sums.read_text() + 'x')
        self.assertEqual(self.verify(bad, sig, 'v1.5.0-linux.1', '0').returncode, 1)     # modified SHA256SUMS
        s2 = bytearray(sig.read_bytes())
        s2[3] ^= 1
        badsig = Path(self.td) / 'sig.bad'
        badsig.write_bytes(bytes(s2))
        self.assertEqual(self.verify(sums, badsig, 'v1.5.0-linux.1', '0').returncode, 1)  # invalid signature

    def test_signing_refuses_without_key_or_with_the_wrong_one(self):
        sums, _, _ = self.make()
        out = Path(self.td) / 'x.sig'
        env = dict(os.environ)
        env.pop('SNAP_RELEASE_SIGNING_KEY', None)
        r = run(SIGN, 'sign', '--in', sums, '--out', out, '--expect-pub', self.pub, env=env)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('not set', r.stderr)
        self.assertFalse(out.exists())
        other_pem, _ = gen_key(self.td, 'k3')
        r = run(SIGN, 'sign', '--in', sums, '--out', out, '--expect-pub', self.pub, env=sign_env(other_pem))
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('not one of the keys', r.stderr)
        self.assertFalse(out.exists())
        r = run(SIGN, 'sign', '--in', sums, '--out', out, env=sign_env(self.pem))
        self.assertNotEqual(r.returncode, 0)   # no --expect-pub
        bad = dict(os.environ, SNAP_RELEASE_SIGNING_KEY='-----BEGIN PRIVATE KEY-----\nnot a key\n-----END PRIVATE KEY-----')
        self.assertNotEqual(run(SIGN, 'sign', '--in', sums, '--out', out, '--expect-pub', self.pub, env=bad).returncode, 0)

    def test_signing_never_leaks_the_key(self):
        sums, sig, r = self.make()
        secret = self.pem.read_text()
        body = [l for l in secret.splitlines() if 'PRIVATE' not in l][0]
        self.assertNotIn(body, r.stdout + r.stderr)
        # the key file is removed and nothing else is left in the temporary folder
        tmp = Path(self.td) / 'rt'
        tmp.mkdir()
        env = sign_env(self.pem)
        env['RUNNER_TEMP'] = str(tmp)
        r = run(SIGN, 'sign', '--in', sums, '--out', Path(self.td) / 'again.sig', '--expect-pub', self.pub, env=env)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(list(tmp.iterdir()), [])
        # even a failing run leaves nothing behind and prints no key material
        env2 = dict(env)
        r = run(SIGN, 'sign', '--in', Path(self.td) / 'missing', '--out', Path(self.td) / 'z.sig', '--expect-pub', self.pub, env=env2)
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual(list(tmp.iterdir()), [])
        self.assertNotIn(body, r.stdout + r.stderr)

    def test_sums_tool_rejects_bad_input(self):
        out = Path(self.td) / 'S'
        self.assertNotEqual(run(SIGN, 'sums', '--tag', 'v1.5.0', '--source', SRC, '--out', out, self.img).returncode, 0)
        self.assertNotEqual(run(SIGN, 'sums', '--tag', 'v1.5.0-linux.1-rc1', '--source', SRC, '--out', out, self.img).returncode, 0)
        self.assertNotEqual(run(SIGN, 'sums', '--tag', 'v1.5.0-linux.1', '--source', SRC, '--out', out, self.img, self.img).returncode, 0)   # duplicate name
        bad = Path(self.td) / 'bad name.txt'
        bad.write_text('x')
        self.assertNotEqual(run(SIGN, 'sums', '--tag', 'v1.5.0-linux.1', '--source', SRC, '--out', out, bad).returncode, 0)
        reserved = Path(self.td) / 'SHA256SUMS'
        reserved.write_text('x')
        self.assertNotEqual(run(SIGN, 'sums', '--tag', 'v1.5.0-linux.1', '--source', SRC, '--out', out, reserved).returncode, 0)

    def test_key_header_parsing(self):
        h = Path(self.td) / 'keys.h'
        h.write_text(f'inline constexpr const char *kReleaseKeyCurrent = "{self.pub}";\ninline constexpr const char *kReleaseKeyNext = "";\n')
        r = run(SIGN, 'keys', '--header', h)
        self.assertEqual(r.stdout.split(), [self.pub])
        r = run(ROOT / 'scripts' / 'release_sign.py', 'keys')   # the real header: both slots empty until the production key exists
        self.assertEqual(r.returncode, 0, r.stderr)


class QuietHandler(http.server.BaseHTTPRequestHandler):
    saw_curlrc_header = False

    def log_message(self, *a):
        pass

    def do_GET(self):
        if self.headers.get('X-Curlrc-Leaked'):
            QuietHandler.saw_curlrc_header = True
        if self.path == '/ok':
            body = b'hello world' * 100
            self.send_response(200); self.send_header('Content-Length', str(len(body))); self.end_headers(); self.wfile.write(body)
        elif self.path == '/short':   # promises more than it sends, then closes: an interrupted download
            self.send_response(200); self.send_header('Content-Length', '100000'); self.end_headers(); self.wfile.write(b'partial'); self.wfile.flush()
            self.close_connection = True
        elif self.path == '/slow':
            import time
            self.send_response(200); self.send_header('Content-Length', '10'); self.end_headers(); self.wfile.flush(); time.sleep(5)
        elif self.path == '/redirect':
            body = b'redirect-body-must-not-appear'
            self.send_response(302); self.send_header('Location', '/ok'); self.send_header('Content-Length', str(len(body))); self.end_headers(); self.wfile.write(body)
        else:
            self.send_response(404); self.end_headers()


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True


@NEEDS
@unittest.skipUnless(shutil.which('curl'), 'curl not installed')
class RealCurl(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.srv = Server(('127.0.0.1', 0), QuietHandler)
        cls.port = cls.srv.server_address[1]
        threading.Thread(target=cls.srv.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.srv.shutdown()

    def get(self, path, maxb=1 << 20, curl=None, allow_http='1', env=None):
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        dest = Path(d) / 'out.bin'
        r = run(UT, 'curl-get', curl if curl is not None else shutil.which('curl'), allow_http, f'http://127.0.0.1:{self.port}{path}', dest, maxb, env=env)
        status = int(r.stdout.split()[0]) if r.stdout.split() else -1
        return status, dest, sorted(p.name for p in Path(d).iterdir())

    def test_ok_is_renamed_into_place(self):
        st, dest, files = self.get('/ok')
        self.assertEqual(st, OK)
        self.assertEqual(dest.read_bytes(), b'hello world' * 100)
        self.assertEqual(files, ['out.bin'])

    def test_redirect_followed_without_leaking_redirect_body(self):
        st, dest, files = self.get('/redirect')
        self.assertEqual(st, OK)
        self.assertEqual(dest.read_bytes(), b'hello world' * 100)
        self.assertEqual(files, ['out.bin'])

    def test_http_error(self):
        st, dest, files = self.get('/nope')
        self.assertEqual(st, HTTPERR)
        self.assertEqual(files, [])

    def test_interrupted_download_leaves_nothing(self):
        st, dest, files = self.get('/short')
        self.assertEqual(st, INTERRUPTED)
        self.assertEqual(files, [])   # no .part and no final file

    def test_too_large(self):
        st, dest, files = self.get('/ok', maxb=100)
        self.assertEqual(st, TOOLARGE)
        self.assertEqual(files, [])

    def test_connection_refused(self):
        s = socketserver.TCPServer(('127.0.0.1', 0), http.server.BaseHTTPRequestHandler)
        port = s.server_address[1]
        s.server_close()
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        r = run(UT, 'curl-get', shutil.which('curl'), '1', f'http://127.0.0.1:{port}/x', Path(d) / 'o', 1000)
        self.assertEqual(int(r.stdout.split()[0]), NETWORK)
        self.assertEqual(list(Path(d).iterdir()), [])

    def test_plain_http_refused_by_default(self):
        st, dest, files = self.get('/ok', allow_http='0')
        self.assertNotEqual(st, OK)
        self.assertEqual(files, [])

    def test_missing_curl(self):
        st, dest, files = self.get('/ok', curl='/nonexistent/dir/curl')
        self.assertEqual(st, NOCURL)
        self.assertEqual(files, [])
        # a curl path that is not executable
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        f = Path(d) / 'curl'
        f.write_text('x')
        st, _, _ = self.get('/ok', curl=str(f))
        self.assertEqual(st, NOCURL)

    def test_curlrc_cannot_weaken_tls_or_redirect_output(self):
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        hijack = Path(d) / 'hijacked.bin'
        curlrc = Path(d) / '.curlrc'
        curlrc.write_text(f'output = "{hijack}"\ninsecure\nproto = +http\nheader = "X-Curlrc-Leaked: 1"\n')
        env = dict(os.environ, HOME=d, CURL_HOME=d, XDG_CONFIG_HOME=d)
        QuietHandler.saw_curlrc_header = False
        # Even with hostile .curlrc, download writes to dest (not hijack) and never sends .curlrc headers.
        st, dest, files = self.get('/ok', allow_http='1', env=env)
        self.assertEqual(st, OK)
        self.assertEqual(dest.read_bytes(), b'hello world' * 100)
        self.assertEqual(files, ['out.bin'])
        self.assertFalse(hijack.exists())
        self.assertFalse(QuietHandler.saw_curlrc_header)
        # Hostile .curlrc `proto = +http` still cannot bypass HTTPS-only mode (allow_http=0).
        st2, _, files2 = self.get('/ok', allow_http='0', env=env)
        self.assertNotEqual(st2, OK)
        self.assertEqual(files2, [])
        self.assertFalse(hijack.exists())

    def test_ld_library_path_isolated_and_q_is_first_arg(self):
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        probe = Path(d) / 'probe.txt'
        wrapper = Path(d) / 'curl_wrap.sh'
        real_curl = shutil.which('curl')
        wrapper.write_text(
            f'#!/usr/bin/env bash\n'
            f'printf "arg1=%s\\nld=%s\\n" "$1" "${{LD_LIBRARY_PATH-<unset>}}" > "{probe}"\n'
            f'exec "{real_curl}" "$@"\n'
        )
        wrapper.chmod(0o755)
        # Case 1: APPDIR set, no saved orig -> APPDIR/usr/lib stripped, unrelated path preserved.
        env1 = dict(os.environ, APPDIR='/fake/appdir', LD_LIBRARY_PATH='/fake/appdir/usr/lib:/opt/keep')
        env1.pop('SNAP_ORIG_LD_LIBRARY_PATH_SET', None)
        env1.pop('SNAP_ORIG_LD_LIBRARY_PATH', None)
        st, dest, _ = self.get('/ok', curl=str(wrapper), env=env1)
        self.assertEqual(st, OK)
        self.assertEqual(dest.read_bytes(), b'hello world' * 100)
        lines = dict(l.split('=', 1) for l in probe.read_text().splitlines())
        self.assertEqual(lines['arg1'], '-q')
        self.assertEqual(lines['ld'], '/opt/keep')
        # Case 2: AppRun saved empty original LD_LIBRARY_PATH -> LD_LIBRARY_PATH unset in child curl.
        env2 = dict(os.environ, APPDIR='/fake/appdir', LD_LIBRARY_PATH='/fake/appdir/usr/lib',
                    SNAP_ORIG_LD_LIBRARY_PATH_SET='1', SNAP_ORIG_LD_LIBRARY_PATH='')
        st, dest, _ = self.get('/ok', curl=str(wrapper), env=env2)
        self.assertEqual(st, OK)
        lines2 = dict(l.split('=', 1) for l in probe.read_text().splitlines())
        self.assertEqual(lines2['arg1'], '-q')
        self.assertEqual(lines2['ld'], '<unset>')

    def test_symlinks_never_followed_by_curl_fetcher(self):
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        victim = Path(d) / 'victim.txt'
        victim.write_text('UNTOUCHED')
        dest = Path(d) / 'out.bin'
        # Symlink at legacy dest.part is ignored because mkstemp uses an unpredictable exclusive file.
        part_sym = Path(d) / 'out.bin.part'
        part_sym.symlink_to(victim)
        r = run(UT, 'curl-get', shutil.which('curl'), '1', f'http://127.0.0.1:{self.port}/ok', dest, 1 << 20)
        self.assertEqual(int(r.stdout.split()[0]), OK)
        self.assertEqual(dest.read_bytes(), b'hello world' * 100)
        self.assertEqual(victim.read_text(), 'UNTOUCHED')
        # Symlink at dest itself is refused; victim untouched and no leftover temp files.
        dest_sym = Path(d) / 'sym_dest.bin'
        dest_sym.symlink_to(victim)
        r2 = run(UT, 'curl-get', shutil.which('curl'), '1', f'http://127.0.0.1:{self.port}/ok', dest_sym, 1 << 20)
        self.assertEqual(int(r2.stdout.split()[0]), IO)
        self.assertEqual(victim.read_text(), 'UNTOUCHED')
        self.assertFalse([p for p in Path(d).iterdir() if '.part.' in p.name])


@unittest.skipUnless(BOOT and Path(BOOT).is_file(), 'SNAP_BOOT_LINUX_BIN not set')
class Cli(unittest.TestCase):
    def setUp(self):
        self.td = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.td, True)
        self.home = Path(self.td) / 'home'
        self.home.mkdir()

    def env(self, **extra):
        e = {'PATH': os.environ['PATH'], 'HOME': str(self.home), 'XDG_CACHE_HOME': str(self.home / 'cache')}
        e.update(extra)
        return e

    def fake(self, name='Game.AppImage', body=b'\x7fELF\x02\x01\x01\x00AI\x02\x00\x00\x00\x00\x00new'):
        p = Path(self.td) / name
        p.write_bytes(body)
        p.chmod(0o755)
        return p

    def test_launcher_managed_install_never_updates(self):
        for var in ('RECOMPLAUNCHER', 'RECOMPLAUNCHER_DATA'):
            for cmd in ('update-check', 'update-apply', 'update-rollback'):
                r = run(BOOT, cmd, env=self.env(**{var: '1', 'APPIMAGE': str(self.fake())}))
                self.assertEqual(r.returncode, 3, (var, cmd, r.stdout, r.stderr))
                self.assertIn('RecompLauncher', r.stderr)
        self.assertFalse((self.home / 'cache').exists())   # no network, no cache folder: it stopped at the first check

    def test_status_is_read_only_and_explains(self):
        r = run(BOOT, 'update-status', env=self.env())
        self.assertEqual(r.returncode, 0, r.stderr)
        for word in ('version:', 'channel:', 'curl:', 'signing keys:', 'managed:'):
            self.assertIn(word, r.stdout)
        self.assertIn('stable', r.stdout)
        r = run(BOOT, 'update-status', '--update-channel', 'testing', env=self.env(RECOMPLAUNCHER_DATA='/x'))
        self.assertIn('testing', r.stdout)
        self.assertIn('RecompLauncher', r.stdout)

    def test_not_an_appimage_cannot_apply(self):
        r = run(BOOT, 'update-apply', env=self.env())
        self.assertEqual(r.returncode, 3, r.stderr)

    def test_without_a_signing_key_or_release_version_nothing_is_checked(self):
        r = run(BOOT, 'update-check', env=self.env(APPIMAGE=str(self.fake())))
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)   # production build: no key yet (or a development version): off, no network

    def test_rollback_restores_the_previous_file_only(self):
        app = self.fake(body=b'\x7fELF\x02\x01\x01\x00AI\x02\x00\x00\x00\x00\x00NEW')
        prev = Path(str(app) + '.previous')
        prev.write_bytes(b'\x7fELF\x02\x01\x01\x00AI\x02\x00\x00\x00\x00\x00OLD')
        Path(str(app) + '.pending').write_text('v1.5.0-linux.2\n')
        save = self.home / '.local' / 'share' / 'SnapRecomp' / 'profiles' / 'save.dat'
        save.parent.mkdir(parents=True)
        save.write_text('SAVE')
        r = run(BOOT, 'update-rollback', env=self.env(APPIMAGE=str(app)))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertTrue(app.read_bytes().endswith(b'OLD'))
        self.assertEqual(sorted(p.name for p in Path(self.td).iterdir()), ['Game.AppImage', 'home'])
        self.assertEqual(save.read_text(), 'SAVE')
        r = run(BOOT, 'update-rollback', env=self.env(APPIMAGE=str(app)))
        self.assertEqual(r.returncode, 1)   # nothing to go back to

    def test_concurrent_rollback_busy_and_recovers_after_crash(self):
        app = self.fake(body=b'\x7fELF\x02\x01\x01\x00AI\x02\x00\x00\x00\x00\x00NEW')
        prev = Path(str(app) + '.previous')
        prev.write_bytes(b'\x7fELF\x02\x01\x01\x00AI\x02\x00\x00\x00\x00\x00OLD')
        # Hold an exclusive flock on self.td in a separate process, then kill -9 it.
        holder = subprocess.Popen(
            [sys.executable, '-I', '-c',
             'import fcntl, os, sys, time; fd = os.open(sys.argv[1], os.O_RDONLY | os.O_DIRECTORY); '
             'fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB); print("LOCKED", flush=True); time.sleep(60)',
             str(self.td)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            self.assertEqual(holder.stdout.readline().strip(), 'LOCKED')
            r = run(BOOT, 'update-rollback', env=self.env(APPIMAGE=str(app)))
            self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
            self.assertIn('already running', r.stderr)
            self.assertTrue(app.read_bytes().endswith(b'NEW'))
        finally:
            holder.send_signal(signal.SIGKILL)
            holder.wait()
            if holder.stdout:
                holder.stdout.close()
            if holder.stderr:
                holder.stderr.close()
        # After holder crashes (SIGKILL), flock is released and rollback succeeds.
        r2 = run(BOOT, 'update-rollback', env=self.env(APPIMAGE=str(app)))
        self.assertEqual(r2.returncode, 0, r2.stderr)
        self.assertTrue(app.read_bytes().endswith(b'OLD'))

    def test_symlink_pending_refused_by_cli(self):
        app = self.fake(body=b'\x7fELF\x02\x01\x01\x00AI\x02\x00\x00\x00\x00\x00NEW')
        prev = Path(str(app) + '.previous')
        prev.write_bytes(b'\x7fELF\x02\x01\x01\x00AI\x02\x00\x00\x00\x00\x00OLD')
        victim = self.home / 'secret.txt'
        victim.write_text('SECRET_DATA')
        Path(str(app) + '.pending').symlink_to(victim)
        r_st = run(BOOT, 'update-status', env=self.env(APPIMAGE=str(app)))
        self.assertEqual(r_st.returncode, 0, r_st.stderr)
        self.assertNotIn('SECRET_DATA', r_st.stdout)
        self.assertIn('unsafe', r_st.stdout)
        r_rb = run(BOOT, 'update-rollback', env=self.env(APPIMAGE=str(app)))
        self.assertEqual(r_rb.returncode, 1)
        self.assertEqual(victim.read_text(), 'SECRET_DATA')
        self.assertTrue(app.read_bytes().endswith(b'NEW'))

    def test_rollback_from_previous_appimage(self):
        app = self.fake(body=b'broken-binary')
        prev = Path(str(app) + '.previous')
        prev.write_bytes(b'\x7fELF\x02\x01\x01\x00AI\x02\x00\x00\x00\x00\x00OLD')
        prev.chmod(0o755)
        Path(str(app) + '.pending').write_text('v1.5.0-linux.2\n')
        r = run(BOOT, 'update-rollback', env=self.env(APPIMAGE=str(prev)))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertTrue(app.read_bytes().endswith(b'OLD'))
        self.assertFalse(prev.exists())
        self.assertFalse(Path(str(app) + '.pending').exists())


if __name__ == '__main__':
    unittest.main(verbosity=2)
