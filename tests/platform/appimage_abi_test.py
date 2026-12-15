#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Automated tests for F5 (AppImage-wide ELF ABI gate + release-mode override restrictions)
and F6 (third-party notices and license bundling)."""

import json
import os
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
VALIDATOR = ROOT / "scripts" / "verify-appimage-abi.py"
BUILD_APPIMAGE = ROOT / "scripts" / "build-appimage.sh"
BUILD_NSTOOL = ROOT / "scripts" / "build-nstool.sh"
NOTICES_MD = ROOT / "THIRD_PARTY_NOTICES.md"
APACHE_TXT = ROOT / "licenses" / "Apache-2.0.txt"


def make_minimal_elf_header(ei_class: int = 2, ei_data: int = 1, e_machine: int = 62) -> bytes:
    """Create a structurally valid 120-byte ELF header + 1 program header for controlled arch tests."""
    hdr = bytearray(120)
    hdr[0:4] = b"\x7fELF"
    hdr[4] = ei_class
    hdr[5] = ei_data
    hdr[6] = 1  # EV_CURRENT
    fmt = "<" if ei_data == 1 else ">"
    struct.pack_into(fmt + "H", hdr, 16, 3)  # ET_DYN
    struct.pack_into(fmt + "H", hdr, 18, e_machine)
    if ei_class == 2:
        struct.pack_into(fmt + "I", hdr, 20, 1)   # e_version = EV_CURRENT
        struct.pack_into(fmt + "Q", hdr, 32, 64)  # e_phoff = 64
        struct.pack_into(fmt + "H", hdr, 52, 64)  # e_ehsize = 64
        struct.pack_into(fmt + "H", hdr, 54, 56)  # e_phentsize = 56
        struct.pack_into(fmt + "H", hdr, 56, 1)   # e_phnum = 1
    return bytes(hdr)


def make_mock_readelf(path: Path, body: str) -> Path:
    path.write_text("#!/usr/bin/env python3\n" + body, encoding="utf-8")
    path.chmod(0o755)
    return path


def mock_readelf_output(
    *,
    elf_class: str = "ELF64",
    data: str = "2's complement, little endian",
    machine: str = "Advanced Micro Devices X86-64",
    ver_needs: tuple = ("GLIBC_2.34", "GLIBCXX_3.4.30", "CXXABI_1.3.13"),
    dynsym_tags: tuple = (),
) -> str:
    lines = [
        "ELF Header:",
        f"  Class:                             {elf_class}",
        f"  Data:                              {data}",
        "  Type:                              DYN (Position-Independent Executable file)",
        f"  Machine:                           {machine}",
        "",
    ]
    if dynsym_tags:
        lines.append("Symbol table '.dynsym' contains 1 entry:")
        lines.append("   Num:    Value          Size Type    Bind   Vis      Ndx Name")
        for idx, tag in enumerate(dynsym_tags, start=1):
            lines.append(f"     {idx}: 0000000000000000     0 FUNC    GLOBAL DEFAULT  UND sym_{idx}@{tag} (2)")
        lines.append("")
    if ver_needs:
        lines.append(f"Version needs section '.gnu.version_r' contains {len(ver_needs)} entries:")
        lines.append("  000000: Version: 1  File: libc.so.6  Cnt: 1")
        for i, tag in enumerate(ver_needs):
            lines.append(f"  0x{(i + 1) * 16:04x}:   Name: {tag}  Flags: none  Version: {i + 2}")
    return "\n".join(lines) + "\n"


def populate_valid_appdir(appdir: Path, elf_bytes: bytes | None = None) -> None:
    if elf_bytes is None:
        elf_bytes = make_minimal_elf_header()
    required_elfs = (
        "usr/bin/snap_boot_linux",
        "usr/lib/libSDL3.so.0",
        "usr/bin/nstool",
        "usr/bin/shader_harness/ShaderHarness",
        "usr/bin/shader_harness/ShaderHarness.exe",
        "usr/bin/shader_harness/libcoreclr.so",
        "usr/bin/shader_harness/libhostfxr.so",
    )
    for rel in required_elfs:
        p = appdir / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(elf_bytes)
        p.chmod(0o755)

    for rel, content in (
        ("AppRun", "#!/bin/sh\nexit 0\n"),
        ("recomplauncher.json", '{"version": 1}\n'),
        ("usr/bin/shader_harness/ShaderHarness.dll", "MZdummy"),
    ):
        p = appdir / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content, encoding="utf-8")

    doc_dir = appdir / "usr/share/doc/snap-recomp"
    (doc_dir / "licenses").mkdir(parents=True, exist_ok=True)
    shutil.copyfile(NOTICES_MD, doc_dir / "THIRD_PARTY_NOTICES.md")
    shutil.copyfile(APACHE_TXT, doc_dir / "licenses/Apache-2.0.txt")


class VerifyAppImageAbiTests(unittest.TestCase):
    def setUp(self):
        self.td = Path(tempfile.mkdtemp(prefix="snap-abi-test-"))
        self.addCleanup(shutil.rmtree, self.td, True)
        self.appdir = self.td / "Test.AppDir"
        populate_valid_appdir(self.appdir)

    def run_validator(self, *args: str, env: dict | None = None) -> subprocess.CompletedProcess:
        return subprocess.run(
            [sys.executable, str(VALIDATOR), *args],
            capture_output=True,
            text=True,
            env=env,
        )

    def make_static_readelf(self, output: str, rc: int = 0, stderr: str = "") -> Path:
        body = (
            "import sys\n"
            f"sys.stdout.write({output!r})\n"
            f"sys.stderr.write({stderr!r})\n"
            f"sys.exit({rc})\n"
        )
        return make_mock_readelf(self.td / f"mock_readelf_{abs(hash((output, rc, stderr)))}.py", body)

    def test_compatible_appdir_passes_at_exact_ceilings(self):
        re_bin = self.make_static_readelf(
            mock_readelf_output(ver_needs=("GLIBC_2.35", "GLIBCXX_3.4.30", "CXXABI_1.3.13"))
        )
        r = self.run_validator("--appdir", str(self.appdir), "--readelf", str(re_bin), "--json")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        data = json.loads(r.stdout)
        self.assertTrue(data["ok"])
        self.assertEqual(data["elf_count"], 7)
        paths = {e["path"] for e in data["elfs"]}
        self.assertIn("usr/bin/snap_boot_linux", paths)
        self.assertIn("usr/lib/libSDL3.so.0", paths)
        self.assertIn("usr/bin/nstool", paths)
        self.assertIn("usr/bin/shader_harness/libhostfxr.so", paths)

    def test_glibc_violation_rejected(self):
        re_bin = self.make_static_readelf(
            mock_readelf_output(ver_needs=("GLIBC_2.36", "GLIBCXX_3.4.30", "CXXABI_1.3.13"))
        )
        r = self.run_validator("--appdir", str(self.appdir), "--readelf", str(re_bin))
        self.assertEqual(r.returncode, 1)
        self.assertIn("GLIBC_2.36", r.stdout)

    def test_glibc_private_rejected(self):
        re_bin = self.make_static_readelf(
            mock_readelf_output(ver_needs=("GLIBC_2.34", "GLIBC_PRIVATE"))
        )
        r = self.run_validator("--appdir", str(self.appdir), "--readelf", str(re_bin))
        self.assertEqual(r.returncode, 1)
        self.assertIn("GLIBC_PRIVATE", r.stdout)

    def test_glibcxx_violation_rejected(self):
        re_bin = self.make_static_readelf(
            mock_readelf_output(ver_needs=("GLIBC_2.34", "GLIBCXX_3.4.31", "CXXABI_1.3.13"))
        )
        r = self.run_validator("--appdir", str(self.appdir), "--readelf", str(re_bin))
        self.assertEqual(r.returncode, 1)
        self.assertIn("GLIBCXX_3.4.31", r.stdout)

    def test_cxxabi_violation_rejected(self):
        re_bin = self.make_static_readelf(
            mock_readelf_output(ver_needs=("GLIBC_2.34", "GLIBCXX_3.4.30", "CXXABI_1.3.14"))
        )
        r = self.run_validator("--appdir", str(self.appdir), "--readelf", str(re_bin))
        self.assertEqual(r.returncode, 1)
        self.assertIn("CXXABI_1.3.14", r.stdout)

    def test_dynamic_discovery_catches_unexpected_elf_violation(self):
        extra = self.appdir / "usr/lib/unexpected_extra_plugin.so"
        extra.write_bytes(make_minimal_elf_header())
        ok_out = mock_readelf_output(ver_needs=("GLIBC_2.34", "GLIBCXX_3.4.30", "CXXABI_1.3.13"))
        bad_out = mock_readelf_output(ver_needs=("GLIBC_2.38",), dynsym_tags=("GLIBC_2.38",))
        re_bin = make_mock_readelf(
            self.td / "selective_readelf.py",
            f"import sys\npath = sys.argv[-1]\n"
            f"sys.stdout.write({bad_out!r} if 'unexpected_extra_plugin.so' in path else {ok_out!r})\n",
        )
        r = self.run_validator("--appdir", str(self.appdir), "--readelf", str(re_bin))
        self.assertEqual(r.returncode, 1)
        self.assertIn("usr/lib/unexpected_extra_plugin.so", r.stdout)
        self.assertIn("GLIBC_2.38", r.stdout)

    def test_wrong_architecture_aarch64_and_x86_32_rejected(self):
        # 1. AArch64 (e_machine = 183)
        (self.appdir / "usr/bin/nstool").write_bytes(make_minimal_elf_header(ei_class=2, ei_data=1, e_machine=183))
        re_bin = self.make_static_readelf(
            mock_readelf_output(machine="AArch64", ver_needs=("GLIBC_2.34",))
        )
        r = self.run_validator("--appdir", str(self.appdir), "--readelf", str(re_bin))
        self.assertEqual(r.returncode, 1)
        self.assertIn("unsupported ELF architecture", r.stdout)

        # 2. 32-bit x86 (EI_CLASS = 1, e_machine = 3)
        (self.appdir / "usr/bin/nstool").write_bytes(make_minimal_elf_header(ei_class=1, ei_data=1, e_machine=3))
        r2 = self.run_validator("--appdir", str(self.appdir), "--readelf", str(re_bin))
        self.assertEqual(r2.returncode, 1)
        self.assertIn("unsupported ELF architecture", r2.stdout)

    def test_missing_inspection_tool_fails_closed(self):
        r = self.run_validator("--appdir", str(self.appdir), "--readelf", "/nonexistent/readelf-tool")
        self.assertEqual(r.returncode, 2)
        self.assertIn("not found", r.stderr)

        # Also test missing readelf on empty PATH
        r2 = self.run_validator("--appdir", str(self.appdir), env={"PATH": ""})
        self.assertEqual(r2.returncode, 2)
        self.assertIn("missing from PATH", r2.stderr)

    def test_invalid_readelf_output_and_nonzero_exit_fail_closed(self):
        # Garbage stdout with exit code 0 -> must fail closed!
        re_garbage = self.make_static_readelf("this is not valid readelf output\n", rc=0)
        r = self.run_validator("--appdir", str(self.appdir), "--readelf", str(re_garbage))
        self.assertEqual(r.returncode, 1)
        self.assertIn("invalid readelf output", r.stdout)

        # Empty stdout with exit code 0 -> must fail closed!
        re_empty = self.make_static_readelf("", rc=0)
        r2 = self.run_validator("--appdir", str(self.appdir), "--readelf", str(re_empty))
        self.assertEqual(r2.returncode, 1)
        self.assertIn("empty output", r2.stdout)

        # Non-zero exit code -> must fail closed!
        re_fail = self.make_static_readelf("", rc=1, stderr="readelf: Error: corrupt ELF\n")
        r3 = self.run_validator("--appdir", str(self.appdir), "--readelf", str(re_fail))
        self.assertEqual(r3.returncode, 1)
        self.assertIn("readelf rejected ELF", r3.stdout)

    def test_invalid_or_corrupt_elf_rejected(self):
        real_readelf = shutil.which("readelf")
        self.assertIsNotNone(real_readelf, "real readelf must exist in test environment")

        # 1. Truncated/corrupt ELF magic file -> fails raw header check
        corrupt = self.td / "corrupt.elf"
        corrupt.write_bytes(b"\x7fELF\x02\x01\x01")
        r = self.run_validator("--elf", str(corrupt))
        self.assertEqual(r.returncode, 1)
        self.assertIn("invalid ELF header", r.stdout)

        # 2. Fake 64-byte header with garbage section offsets -> real readelf rejects it!
        fake_hdr = self.td / "fake_hdr.elf"
        bad = bytearray(make_minimal_elf_header())
        struct.pack_into("<Q", bad, 40, 0xFFFF0000)  # bogus e_shoff
        struct.pack_into("<H", bad, 60, 5)           # e_shnum = 5
        fake_hdr.write_bytes(bytes(bad))
        r2 = self.run_validator("--elf", str(fake_hdr))
        self.assertEqual(r2.returncode, 1)

        # 3. Non-ELF script placed at a required ELF component path -> rejected!
        (self.appdir / "usr/bin/nstool").write_text("#!/bin/sh\necho fake\n", encoding="utf-8")
        re_bin = self.make_static_readelf(mock_readelf_output())
        r3 = self.run_validator("--appdir", str(self.appdir), "--readelf", str(re_bin))
        self.assertEqual(r3.returncode, 1)
        self.assertIn("invalid ELF header", r3.stdout)

    def test_missing_required_components_and_notices_rejected(self):
        re_bin = self.make_static_readelf(mock_readelf_output())
        for missing_rel in (
            "usr/bin/snap_boot_linux",
            "usr/lib/libSDL3.so.0",
            "usr/bin/nstool",
            "usr/bin/shader_harness/ShaderHarness",
            "usr/bin/shader_harness/ShaderHarness.exe",
            "usr/bin/shader_harness/ShaderHarness.dll",
            "usr/bin/shader_harness/libcoreclr.so",
            "usr/share/doc/snap-recomp/THIRD_PARTY_NOTICES.md",
            "usr/share/doc/snap-recomp/licenses/Apache-2.0.txt",
        ):
            with self.subTest(missing=missing_rel):
                sub_dir = self.td / ("missing_" + missing_rel.replace("/", "_"))
                populate_valid_appdir(sub_dir)
                (sub_dir / missing_rel).unlink()
                r = self.run_validator("--appdir", str(sub_dir), "--readelf", str(re_bin))
                self.assertEqual(r.returncode, 1)
                self.assertIn(missing_rel, r.stderr)

    def test_symlink_escape_rejected(self):
        outside = self.td / "outside.txt"
        outside.write_text("outside", encoding="utf-8")
        target = self.appdir / "usr/share/doc/snap-recomp/licenses/Apache-2.0.txt"
        target.unlink()
        target.symlink_to(outside)
        re_bin = self.make_static_readelf(mock_readelf_output())
        r = self.run_validator("--appdir", str(self.appdir), "--readelf", str(re_bin))
        self.assertEqual(r.returncode, 1)
        self.assertIn("escapes AppDir", r.stderr)

    def test_real_readelf_on_system_x86_64_elf(self):
        real_bin = Path("/usr/bin/true")
        if not real_bin.is_file():
            real_bin = Path("/bin/true")
        self.assertTrue(real_bin.is_file())
        r = self.run_validator("--elf", str(real_bin), "--max-glibc", "99.99", "--json")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        data = json.loads(r.stdout)
        self.assertTrue(data["ok"])
        self.assertEqual(data["elfs"][0]["arch"], "EM_X86_64")


class ReleaseOverrideRestrictionTests(unittest.TestCase):
    def _run_build_appimage(self, extra_env: dict) -> subprocess.CompletedProcess:
        env = {
            "PATH": os.environ["PATH"],
            "HOME": "/nonexistent",
            "SNAP_LINUX_PORT_VERSION": "1.5.0-linux.1",
            "SNAP_BUILD_DIR": "/nonexistent/build",
        }
        env.update(extra_env)
        return subprocess.run(["bash", str(BUILD_APPIMAGE)], capture_output=True, text=True, env=env)

    def _run_build_nstool(self, extra_env: dict) -> subprocess.CompletedProcess:
        env = {"PATH": os.environ["PATH"], "HOME": "/nonexistent"}
        env.update(extra_env)
        return subprocess.run(["bash", str(BUILD_NSTOOL)], capture_output=True, text=True, env=env)

    def test_release_mode_blocks_nstool_bin_override(self):
        r = self._run_build_appimage({"SNAP_NSTOOL_BIN": "/tmp/custom-nstool"})
        self.assertEqual(r.returncode, 2, r.stderr)
        self.assertIn("SNAP_NSTOOL_BIN", r.stderr)

    def test_release_mode_blocks_allow_new_glibc(self):
        for val in ("1", "true", "yes"):
            with self.subTest(val=val):
                r = self._run_build_appimage({"SNAP_ALLOW_NEW_GLIBC": val})
                self.assertEqual(r.returncode, 2, r.stderr)
                self.assertIn("SNAP_ALLOW_NEW_GLIBC", r.stderr)

                r2 = self._run_build_nstool({"SNAP_ALLOW_NEW_GLIBC": val})
                self.assertEqual(r2.returncode, 2, r2.stderr)
                self.assertIn("SNAP_ALLOW_NEW_GLIBC", r2.stderr)

    def test_release_mode_blocks_raising_max_glibc(self):
        for bad in ("2.36", "2.38", "2.42", "99.0", "invalid"):
            with self.subTest(max_glibc=bad):
                r = self._run_build_appimage({"SNAP_NSTOOL_MAX_GLIBC": bad})
                self.assertEqual(r.returncode, 2, r.stderr)
                self.assertIn("SNAP_NSTOOL_MAX_GLIBC", r.stderr)

                r2 = self._run_build_nstool({"SNAP_NSTOOL_MAX_GLIBC": bad})
                self.assertEqual(r2.returncode, 2, r2.stderr)
                self.assertIn("SNAP_NSTOOL_MAX_GLIBC", r2.stderr)

    def test_release_mode_permits_stricter_max_glibc(self):
        r = self._run_build_appimage({"SNAP_NSTOOL_MAX_GLIBC": "2.34"})
        self.assertNotEqual(r.returncode, 2, r.stderr)
        self.assertIn("missing executable", r.stderr)

    def test_dev_mode_allows_explicit_overrides(self):
        r = self._run_build_appimage(
            {
                "SNAP_DEV_BUILD": "1",
                "SNAP_NSTOOL_BIN": "/tmp/custom-nstool",
                "SNAP_ALLOW_NEW_GLIBC": "1",
                "SNAP_NSTOOL_MAX_GLIBC": "2.42",
            }
        )
        self.assertNotEqual(r.returncode, 2, r.stderr)
        self.assertIn("missing executable", r.stderr)


class ThirdPartyNoticesTests(unittest.TestCase):
    def test_notices_and_apache_license_complete(self):
        self.assertTrue(NOTICES_MD.is_file())
        self.assertTrue(APACHE_TXT.is_file())
        notices = NOTICES_MD.read_text(encoding="utf-8")
        apache = APACHE_TXT.read_text(encoding="utf-8")

        self.assertNotIn("Nothing here is distributed", notices)
        for needle in (
            "e89ea84bd70c11b67ebec9153fb4a446f18a9d3d",  # nstool
            "b03b081e026ceb1226b45de926babe629d6c0688",  # libfmt
            "561775a11e00cbd21a45031c64068cb5e1242608",  # liblz4
            "74346376dd035e9fbc161cdb80afc646b72fde86",  # libmbedtls
            "5d50d02f8f3b8918bdfbbb599b8c4c1628660d89",  # libpietendo
            "578d170f5b294e4a9feb3cc2d504896e846f204e",  # libtoolchain
            "Copyright (c) 2019 Jack",
            "Copyright (c) 2012 - present, Victor Zverovich",
            "Copyright (c) 2011-2016, Yann Collet",
            "Copyright The Mbed TLS Contributors",
            "Copyright (c) 2022 Jack",
            "Copyright (c) 2019-2022 Jack (jakcron)",
            "Apache-2.0 OR GPL-2.0-or-later",
            "Version 2.0, January 2004",
            "usr/share/doc/snap-recomp/THIRD_PARTY_NOTICES.md",
            "usr/share/doc/snap-recomp/licenses/Apache-2.0.txt",
        ):
            self.assertIn(needle, notices, f"missing {needle!r} in THIRD_PARTY_NOTICES.md")

        self.assertIn("Apache License", apache)
        self.assertIn("Version 2.0, January 2004", apache)
        self.assertIn("END OF TERMS AND CONDITIONS", apache)


if __name__ == "__main__":
    unittest.main(verbosity=2)
