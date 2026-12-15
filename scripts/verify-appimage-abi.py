#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""AppImage-wide Linux x86_64 ELF ABI and bundled-component validator (fail-closed).

Recursively discovers every ELF binary inside an unpacked AppDir (or an .AppImage
extracted via unsquashfs) and verifies:
  1. Architecture is ELF64 little-endian x86_64 (EM_X86_64).
  2. Required dynamic symbol versions stay within Linux portability ceilings:
       - GLIBC   <= 2.35   (Ubuntu 22.04 LTS baseline)
       - GLIBCXX <= 3.4.30 (GCC 11 / Ubuntu 22.04 LTS libstdc++)
       - CXXABI  <= 1.3.13 (GCC 11 / Ubuntu 22.04 LTS libstdc++)
  3. All required AppDir binaries and third-party notices/licenses are present.
  4. Fails closed if readelf/unsquashfs is missing, exits non-zero, or returns
     corrupt/unparseable output.
"""

from __future__ import annotations

import argparse
import importlib.util
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple

DEFAULT_MAX_GLIBC = "2.35"
DEFAULT_MAX_GLIBCXX = "3.4.30"
DEFAULT_MAX_CXXABI = "1.3.13"

# Required ELF binaries inside a release/dev AppDir (relative POSIX paths).
REQUIRED_ELF_COMPONENTS: Tuple[str, ...] = (
    "usr/bin/snap_boot_linux",
    "usr/lib/libSDL3.so.0",
    "usr/bin/nstool",
    "usr/bin/shader_harness/ShaderHarness",
    "usr/bin/shader_harness/ShaderHarness.exe",
    "usr/bin/shader_harness/libcoreclr.so",
)

# Required non-ELF runtime files inside an AppDir.
REQUIRED_FILE_COMPONENTS: Tuple[str, ...] = (
    "AppRun",
    "recomplauncher.json",
    "usr/bin/shader_harness/ShaderHarness.dll",
)

# Required third-party notice and license files bundled in the AppImage (F6).
REQUIRED_NOTICE_COMPONENTS: Tuple[str, ...] = (
    "usr/share/doc/snap-recomp/THIRD_PARTY_NOTICES.md",
    "usr/share/doc/snap-recomp/licenses/Apache-2.0.txt",
)

ELF_MAGIC = b"\x7fELF"
ELFCLASS64 = 2
ELFDATA2LSB = 1
EM_X86_64 = 62

VERSION_RE = re.compile(r"^[0-9]+(?:\.[0-9]+)+$")
VER_NEED_NAME_RE = re.compile(r"\bName:\s*(\S+)")
SYM_VER_RE = re.compile(r"@{1,2}([A-Za-z0-9_.-]+)")
ABI_TAG_RE = re.compile(r"^(GLIBC|GLIBCXX|CXXABI)_([0-9]+(?:\.[0-9]+)+)$")


def parse_version(text: str) -> Tuple[int, ...]:
    if not VERSION_RE.match(text):
        raise ValueError(f"invalid version string: {text!r}")
    return tuple(int(part) for part in text.split("."))


def format_version(ver: Optional[Tuple[int, ...]]) -> str:
    if ver is None:
        return "none"
    return ".".join(str(p) for p in ver)


def max_version(versions: Sequence[Tuple[int, ...]]) -> Optional[Tuple[int, ...]]:
    return max(versions) if versions else None


@dataclass
class ElfReport:
    rel_path: str
    arch: str = "unknown"
    max_glibc: Optional[Tuple[int, ...]] = None
    max_glibcxx: Optional[Tuple[int, ...]] = None
    max_cxxabi: Optional[Tuple[int, ...]] = None
    errors: List[str] = field(default_factory=list)

    @property
    def ok(self) -> bool:
        return not self.errors

    def to_dict(self) -> Dict[str, object]:
        return {
            "path": self.rel_path,
            "arch": self.arch,
            "max_glibc": format_version(self.max_glibc),
            "max_glibcxx": format_version(self.max_glibcxx),
            "max_cxxabi": format_version(self.max_cxxabi),
            "ok": self.ok,
            "errors": list(self.errors),
        }


def resolve_tool(explicit: Optional[str], default_name: str) -> str:
    if explicit is not None:
        if not explicit:
            raise RuntimeError(f"required tool '{default_name}' path is empty")
        p = Path(explicit)
        if not (p.is_file() and os.access(p, os.X_OK)):
            raise RuntimeError(f"required tool '{default_name}' not found or not executable: {explicit}")
        return str(p)
    found = shutil.which(default_name)
    if not found:
        raise RuntimeError(f"required inspection tool '{default_name}' is missing from PATH")
    return found


def is_elf_file(path: Path) -> bool:
    try:
        with path.open("rb") as f:
            return f.read(4) == ELF_MAGIC
    except OSError:
        return False


def parse_raw_elf_header(path: Path) -> Tuple[int, int, int]:
    """Read and structurally validate ELF64 header fields (fail-closed on corrupt/truncated ELFs)."""
    try:
        file_size = path.stat().st_size
        with path.open("rb") as f:
            hdr = f.read(64)
    except OSError as exc:
        raise ValueError(f"cannot read ELF header: {exc}") from exc
    if len(hdr) < 20 or hdr[:4] != ELF_MAGIC:
        raise ValueError("file is truncated or missing ELF magic")
    ei_class = hdr[4]
    ei_data = hdr[5]
    if ei_data == ELFDATA2LSB:
        e_machine = struct.unpack("<H", hdr[18:20])[0]
    elif ei_data == 2:  # ELFDATA2MSB
        e_machine = struct.unpack(">H", hdr[18:20])[0]
    else:
        raise ValueError(f"invalid ELF endianness byte: {ei_data}")

    if ei_class == ELFCLASS64 and ei_data == ELFDATA2LSB:
        if len(hdr) < 64:
            raise ValueError(f"truncated ELF64 header ({len(hdr)} bytes)")
        e_type, _, _, _, e_phoff, e_shoff, _, e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, _ = (
            struct.unpack("<HHIQQQIHHHHHH", hdr[16:64])
        )
        if e_type not in (2, 3):  # ET_EXEC or ET_DYN
            raise ValueError(f"unexpected ELF64 e_type={e_type} (expected ET_EXEC=2 or ET_DYN=3)")
        if e_ehsize < 64:
            raise ValueError(f"invalid ELF64 e_ehsize={e_ehsize}")
        if e_phnum == 0 or e_phentsize < 56 or e_phoff + e_phnum * e_phentsize > file_size:
            raise ValueError(
                f"invalid or out-of-bounds ELF64 program header table (phoff={e_phoff}, phnum={e_phnum}, phentsize={e_phentsize}, size={file_size})"
            )
        if e_shnum > 0:
            if e_shentsize < 64 or e_shoff + e_shnum * e_shentsize > file_size:
                raise ValueError(
                    f"invalid or out-of-bounds ELF64 section header table (shoff={e_shoff}, shnum={e_shnum}, shentsize={e_shentsize}, size={file_size})"
                )
    return ei_class, ei_data, e_machine


def inspect_elf(
    path: Path,
    rel_path: str,
    readelf_bin: str,
    limits: Dict[str, Tuple[int, ...]],
) -> ElfReport:
    report = ElfReport(rel_path=rel_path)

    # 1. Validate raw ELF header first (fast, independent check against corrupt/wrong-arch ELFs).
    try:
        ei_class, ei_data, e_machine = parse_raw_elf_header(path)
    except ValueError as exc:
        report.errors.append(f"invalid ELF header: {exc}")
        return report

    if ei_class != ELFCLASS64 or ei_data != ELFDATA2LSB or e_machine != EM_X86_64:
        report.arch = f"class={ei_class},data={ei_data},e_machine={e_machine}"
        report.errors.append(
            f"unsupported ELF architecture ({report.arch}); expected ELF64 little-endian EM_X86_64 (62)"
        )
    else:
        report.arch = "EM_X86_64"

    # 2. Run readelf -h -V --dyn-syms -W (fail closed on missing tool, non-zero exit, or unparseable output).
    try:
        proc = subprocess.run(
            [readelf_bin, "-h", "-V", "--dyn-syms", "-W", str(path)],
            capture_output=True,
            text=True,
            timeout=60,
            env={**os.environ, "LC_ALL": "C"},
        )
    except (OSError, subprocess.SubprocessError) as exc:
        report.errors.append(f"readelf invocation failed: {exc}")
        return report

    if proc.returncode != 0:
        err_line = (proc.stderr or proc.stdout).strip().splitlines()[:1]
        detail = err_line[0] if err_line else f"exit code {proc.returncode}"
        report.errors.append(f"readelf rejected ELF ({detail})")
        return report

    if "readelf: Error:" in proc.stderr:
        first_err = next((ln.strip() for ln in proc.stderr.splitlines() if "Error:" in ln), proc.stderr.strip())
        report.errors.append(f"readelf reported ELF error: {first_err}")
        return report

    stdout = proc.stdout
    if not stdout.strip():
        report.errors.append("readelf produced empty output")
        return report

    # Parse readelf -h fields to ensure readelf output is valid and agrees on ELF64 x86-64.
    hdr_class: Optional[str] = None
    hdr_data: Optional[str] = None
    hdr_machine: Optional[str] = None
    for line in stdout.splitlines():
        s = line.strip()
        if s.startswith("Class:") and hdr_class is None:
            hdr_class = s.split(":", 1)[1].strip()
        elif s.startswith("Data:") and hdr_data is None:
            hdr_data = s.split(":", 1)[1].strip()
        elif s.startswith("Machine:") and hdr_machine is None:
            hdr_machine = s.split(":", 1)[1].strip()

    if hdr_class is None or hdr_data is None or hdr_machine is None:
        report.errors.append("invalid readelf output: missing ELF header Class/Data/Machine fields")
        return report

    if hdr_class != "ELF64" or "little endian" not in hdr_data.lower() or "x86-64" not in hdr_machine.lower():
        msg = f"readelf architecture mismatch: Class={hdr_class}, Data={hdr_data}, Machine={hdr_machine}"
        if not any("architecture" in e for e in report.errors):
            report.errors.append(msg)
        report.arch = hdr_machine

    # 3. Extract required symbol versions from:
    #    (a) Version needs section '.gnu.version_r' (load-time dynamic linker requirements)
    #    (b) Undefined dynamic symbols in Symbol table '.dynsym' (defense-in-depth)
    found: Dict[str, List[Tuple[int, ...]]] = {"GLIBC": [], "GLIBCXX": [], "CXXABI": []}
    private_tags: List[str] = []

    def record_tag(tag: str) -> None:
        if tag == "GLIBC_PRIVATE" or tag.startswith("GLIBC_PRIVATE"):
            private_tags.append(tag)
            return
        m = ABI_TAG_RE.match(tag)
        if m:
            found[m.group(1)].append(parse_version(m.group(2)))

    in_verneed = False
    in_dynsym = False
    for line in stdout.splitlines():
        stripped = line.strip()
        if stripped.startswith("Version needs section"):
            in_verneed = True
            in_dynsym = False
            continue
        if stripped.startswith("Version definition section") or stripped.startswith("Version symbols section"):
            in_verneed = False
            in_dynsym = False
            continue
        if stripped.startswith("Symbol table '.dynsym'"):
            in_dynsym = True
            in_verneed = False
            continue
        if stripped.startswith("Symbol table ") and "'.dynsym'" not in stripped:
            in_dynsym = False
            in_verneed = False
            continue

        if in_verneed:
            m = VER_NEED_NAME_RE.search(line)
            if m:
                record_tag(m.group(1))
        elif in_dynsym:
            # Typical readelf --dyn-syms -W row:
            #   12: 0000000000000000  0 FUNC  GLOBAL DEFAULT  UND foo@GLIBC_2.34 (5)
            cols = stripped.split()
            if len(cols) >= 8 and cols[0].endswith(":") and cols[6] == "UND":
                sym_token = cols[7]
                for m in SYM_VER_RE.finditer(sym_token):
                    record_tag(m.group(1))

    report.max_glibc = max_version(found["GLIBC"])
    report.max_glibcxx = max_version(found["GLIBCXX"])
    report.max_cxxabi = max_version(found["CXXABI"])

    if private_tags:
        uniq = ", ".join(sorted(set(private_tags)))
        report.errors.append(f"disallowed private glibc symbol version requirement: {uniq}")

    for family, got in (
        ("GLIBC", report.max_glibc),
        ("GLIBCXX", report.max_glibcxx),
        ("CXXABI", report.max_cxxabi),
    ):
        lim = limits[family]
        if got is not None and got > lim:
            report.errors.append(
                f"requires {family}_{format_version(got)}, exceeding ceiling {family}_{format_version(lim)}"
            )

    return report


def resolve_inside_appdir(appdir: Path, rel_posix: str) -> Tuple[Optional[Path], Optional[str]]:
    """Resolve a required relative path safely inside appdir, rejecting symlink escapes."""
    root_real = appdir.resolve()
    candidate = appdir / Path(*rel_posix.split("/"))
    if not candidate.exists() and not candidate.is_symlink():
        return None, f"missing required component: {rel_posix}"
    try:
        resolved = candidate.resolve(strict=True)
    except OSError as exc:
        return None, f"broken required component {rel_posix}: {exc}"
    try:
        resolved.relative_to(root_real)
    except ValueError:
        return None, f"required component escapes AppDir via symlink: {rel_posix}"
    if not resolved.is_file():
        return None, f"required component is not a regular file: {rel_posix}"
    return resolved, None


def verify_appdir(
    appdir: Path,
    readelf_bin: str,
    limits: Dict[str, Tuple[int, ...]],
    require_notices: bool = True,
) -> Tuple[List[ElfReport], List[str]]:
    global_errors: List[str] = []
    if not appdir.is_dir():
        return [], [f"AppDir does not exist or is not a directory: {appdir}"]

    # 1. Verify required non-ELF runtime files exist and are non-empty.
    for rel in REQUIRED_FILE_COMPONENTS:
        resolved, err = resolve_inside_appdir(appdir, rel)
        if err:
            global_errors.append(err)
        elif resolved is not None and resolved.stat().st_size == 0:
            global_errors.append(f"required file is empty: {rel}")

    # 2. Verify required third-party notices and license files (F6).
    if require_notices:
        for rel in REQUIRED_NOTICE_COMPONENTS:
            resolved, err = resolve_inside_appdir(appdir, rel)
            if err:
                global_errors.append(err)
            elif resolved is not None:
                if resolved.stat().st_size == 0:
                    global_errors.append(f"required notice/license file is empty: {rel}")
                elif rel.endswith("THIRD_PARTY_NOTICES.md"):
                    txt = resolved.read_text(encoding="utf-8", errors="replace")
                    for needle in ("nstool", "libmbedtls", "liblz4", "Apache-2.0"):
                        if needle not in txt:
                            global_errors.append(f"{rel} is missing expected attribution text '{needle}'")
                elif rel.endswith("Apache-2.0.txt"):
                    txt = resolved.read_text(encoding="utf-8", errors="replace")
                    if "Apache License" not in txt or "Version 2.0" not in txt:
                        global_errors.append(f"{rel} does not appear to contain the Apache-2.0 license text")

    # 3. Verify required ELF components exist and collect their resolved paths.
    required_elf_paths: Dict[str, Path] = {}
    for rel in REQUIRED_ELF_COMPONENTS:
        resolved, err = resolve_inside_appdir(appdir, rel)
        if err:
            global_errors.append(err)
        elif resolved is not None:
            required_elf_paths[rel] = resolved

    # 4. Dynamically discover ALL ELF regular files recursively in AppDir (never assume a fixed list).
    discovered: Dict[str, Path] = {}
    for dirpath, dirnames, filenames in os.walk(appdir, followlinks=False):
        dirnames.sort()
        filenames.sort()
        cur = Path(dirpath)
        for name in filenames:
            fp = cur / name
            if fp.is_symlink() or not fp.is_file():
                continue
            rel = fp.relative_to(appdir).as_posix()
            if is_elf_file(fp):
                discovered[rel] = fp

    # Ensure required ELF components are also inspected even if corrupted / lacking ELF magic.
    for rel, fp in required_elf_paths.items():
        if rel not in discovered:
            discovered[rel] = fp

    if not discovered:
        global_errors.append(f"no ELF binaries discovered inside AppDir: {appdir}")
        return [], global_errors

    reports: List[ElfReport] = []
    for rel in sorted(discovered):
        reports.append(inspect_elf(discovered[rel], rel, readelf_bin, limits))

    return reports, global_errors


def find_appimage_offset(appimage_path: Path) -> int:
    """Reuse scripts/release_sign.py's ELF-aware appimage_offset() when available."""
    sign_script = Path(__file__).resolve().parent / "release_sign.py"
    if sign_script.is_file():
        spec = importlib.util.spec_from_file_location("release_sign", str(sign_script))
        if spec is not None and spec.loader is not None:
            mod = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(mod)
            return int(mod.appimage_offset(str(appimage_path)))
    raise RuntimeError(f"cannot locate {sign_script} to compute AppImage squashfs offset")


def verify_appimage(
    appimage_path: Path,
    readelf_bin: str,
    unsquashfs_bin: str,
    limits: Dict[str, Tuple[int, ...]],
    require_notices: bool = True,
) -> Tuple[List[ElfReport], List[str]]:
    if not appimage_path.is_file():
        return [], [f"AppImage file does not exist: {appimage_path}"]

    try:
        offset = find_appimage_offset(appimage_path)
    except Exception as exc:
        return [], [f"failed to locate squashfs offset in AppImage: {exc}"]

    with tempfile.TemporaryDirectory(prefix="snap-abi-inspect-") as tmp:
        out_dir = Path(tmp) / "appdir"
        try:
            proc = subprocess.run(
                [unsquashfs_bin, "-o", str(offset), "-no-xattrs", "-d", str(out_dir), str(appimage_path)],
                capture_output=True,
                text=True,
                timeout=180,
            )
        except (OSError, subprocess.SubprocessError) as exc:
            return [], [f"unsquashfs failed: {exc}"]
        if proc.returncode != 0:
            detail = (proc.stderr or proc.stdout).strip().splitlines()[:3]
            return [], [f"unsquashfs exited {proc.returncode}: {' | '.join(detail)}"]

        return verify_appdir(out_dir, readelf_bin, limits, require_notices=require_notices)


def print_table(reports: Sequence[ElfReport], limits: Dict[str, Tuple[int, ...]]) -> None:
    print(
        f"ABI ceilings: arch=EM_X86_64, GLIBC<={format_version(limits['GLIBC'])}, "
        f"GLIBCXX<={format_version(limits['GLIBCXX'])}, CXXABI<={format_version(limits['CXXABI'])}"
    )
    print(f"Inspected {len(reports)} ELF file(s):")
    for r in reports:
        status = "PASS" if r.ok else "FAIL"
        print(
            f"  [{status}] {r.rel_path} | arch={r.arch} | "
            f"GLIBC={format_version(r.max_glibc)} | "
            f"GLIBCXX={format_version(r.max_glibcxx)} | "
            f"CXXABI={format_version(r.max_cxxabi)}"
        )
        for err in r.errors:
            print(f"         ERROR: {err}")


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Verify Linux x86_64 ELF ABI ceilings across an AppDir or AppImage.")
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--appdir", type=Path, help="Path to an unpacked AppDir directory.")
    group.add_argument("--appimage", type=Path, help="Path to a Type-2 AppImage file (extracted via unsquashfs).")
    group.add_argument("--elf", type=Path, help="Path to a single ELF file.")
    parser.add_argument("--max-glibc", default=DEFAULT_MAX_GLIBC, help=f"Maximum GLIBC version (default: {DEFAULT_MAX_GLIBC}).")
    parser.add_argument("--max-glibcxx", default=DEFAULT_MAX_GLIBCXX, help=f"Maximum GLIBCXX version (default: {DEFAULT_MAX_GLIBCXX}).")
    parser.add_argument("--max-cxxabi", default=DEFAULT_MAX_CXXABI, help=f"Maximum CXXABI version (default: {DEFAULT_MAX_CXXABI}).")
    parser.add_argument("--readelf", default=None, help="Explicit path to readelf (fail-closed if unusable).")
    parser.add_argument("--unsquashfs", default=None, help="Explicit path to unsquashfs (for --appimage).")
    parser.add_argument("--no-require-notices", action="store_true", help="Skip checking bundled third-party notice files.")
    parser.add_argument("--json", action="store_true", dest="as_json", help="Emit JSON report to stdout.")
    args = parser.parse_args(argv)

    try:
        limits = {
            "GLIBC": parse_version(args.max_glibc),
            "GLIBCXX": parse_version(args.max_glibcxx),
            "CXXABI": parse_version(args.max_cxxabi),
        }
        readelf_bin = resolve_tool(args.readelf, "readelf")
        unsquashfs_bin = resolve_tool(args.unsquashfs, "unsquashfs") if args.appimage is not None else ""
    except (ValueError, RuntimeError) as exc:
        if args.as_json:
            print(json.dumps({"ok": False, "errors": [str(exc)], "elfs": []}, indent=2))
        else:
            print(f"verify-appimage-abi: ERROR: {exc}", file=sys.stderr)
        return 2

    if args.elf is not None:
        if not args.elf.is_file():
            reports, global_errors = [], [f"ELF file does not exist: {args.elf}"]
        else:
            reports, global_errors = [inspect_elf(args.elf, args.elf.name, readelf_bin, limits)], []
    elif args.appdir is not None:
        reports, global_errors = verify_appdir(
            args.appdir, readelf_bin, limits, require_notices=not args.no_require_notices
        )
    else:
        reports, global_errors = verify_appimage(
            args.appimage, readelf_bin, unsquashfs_bin, limits, require_notices=not args.no_require_notices
        )

    ok = (not global_errors) and all(r.ok for r in reports) and len(reports) > 0

    if args.as_json:
        payload = {
            "ok": ok,
            "limits": {k: format_version(v) for k, v in limits.items()},
            "elf_count": len(reports),
            "errors": global_errors,
            "elfs": [r.to_dict() for r in reports],
        }
        print(json.dumps(payload, indent=2))
    else:
        print_table(reports, limits)
        for err in global_errors:
            print(f"ERROR: {err}", file=sys.stderr)
        if ok:
            print("verify-appimage-abi: PASS")
        else:
            print("verify-appimage-abi: FAIL", file=sys.stderr)

    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
