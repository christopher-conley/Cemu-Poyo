#!/usr/bin/env python3
"""Scrub embedded Windows local build/repo/vcpkg paths from PE .rdata sections.

Rewrites NUL-bounded ASCII and UTF-16LE path literals in read-only data
sections (.rdata / .rodata) that originate from prebuilt static libraries
(such as vcpkg static .lib archives) or local source trees into clean relative
paths in-place, preserving start addresses, NUL termination, and file size.

Fails closed if any local user-profile, workspace-root, or vcpkg buildtree
path remains anywhere in the binary after scrubbing. Never prints the
developer username.
"""

from __future__ import annotations

import argparse
import re
import struct
import sys
from pathlib import Path

# Printable ASCII path characters (0x20-0x7E excluding "'*<>?|) so binary tables
# in .rdata that happen to contain "<letter>:/<non-ascii>" never match as paths.
ASCII_PATH_RE = re.compile(
    rb"[A-Za-z]:(?:\\\\|\\|/)[\x20\x21\x23-\x26\x28\x29\x2b-\x3b\x3d\x40-\x7b\x7d\x7e]{1,512}"
)
UTF16LE_PATH_RE = re.compile(
    rb"[A-Za-z]\x00:\x00(?:\\\x00\\\x00|\\\x00|/\x00)"
    rb"(?:[\x20-\x7e]\x00){1,512}"
)

VERIFY_ASCII_RES = (
    re.compile(rb"[a-z]:(?:\\\\|\\|/)(?:users|projects)(?:\\\\|\\|/)"),
    re.compile(rb"vcpkg(?:\\\\|\\|/)buildtrees(?:\\\\|\\|/)"),
    re.compile(
        rb"[a-z]:(?:\\\\|\\|/)[^\x00\"\'\r\n\t<>|*?]{0,200}"
        rb"(?:vcpkg_installed|dependencies(?:\\\\|\\|/)vcpkg|cemu-poyo(?:\\\\|\\|/))"
    ),
)
VERIFY_UTF16LE_RES = (
    re.compile(
        rb"[a-z]\x00:\x00(?:\\\x00\\\x00|\\\x00|/\x00)"
        rb"(?:u\x00s\x00e\x00r\x00s\x00|p\x00r\x00o\x00j\x00e\x00c\x00t\x00s\x00)"
        rb"(?:\\\x00\\\x00|\\\x00|/\x00)"
    ),
    re.compile(
        rb"v\x00c\x00p\x00k\x00g\x00(?:\\\x00\\\x00|\\\x00|/\x00)"
        rb"b\x00u\x00i\x00l\x00d\x00t\x00r\x00e\x00e\x00s\x00(?:\\\x00\\\x00|\\\x00|/\x00)"
    ),
    re.compile(
        rb"[a-z]\x00:\x00(?:\\\x00\\\x00|\\\x00|/\x00)(?:[\x20-\x7e]\x00){0,200}"
        rb"(?:v\x00c\x00p\x00k\x00g\x00_\x00i\x00n\x00s\x00t\x00a\x00l\x00l\x00e\x00d\x00"
        rb"|d\x00e\x00p\x00e\x00n\x00d\x00e\x00n\x00c\x00i\x00e\x00s\x00"
        rb"(?:\\\x00\\\x00|\\\x00|/\x00)v\x00c\x00p\x00k\x00g\x00"
        rb"|c\x00e\x00m\x00u\x00-\x00p\x00o\x00y\x00o\x00(?:\\\x00\\\x00|\\\x00|/\x00))"
    ),
)

LOCAL_ROOT_PREFIX_RE = re.compile(
    r"^[A-Za-z]:[\\/]{1,2}(?:[Uu][Ss][Ee][Rr][Ss]|[Pp][Rr][Oo][Jj][Ee][Cc][Tt][Ss])[\\/]{1,2}[^\\/]+[\\/]{1,2}"
)
LOCAL_ROOT_MATCH_RE = re.compile(
    r"^[A-Za-z]:[\\/]{1,2}(?:[Uu][Ss][Ee][Rr][Ss]|[Pp][Rr][Oo][Jj][Ee][Cc][Tt][Ss])[\\/]{1,2}"
)

# Normalized (lowercase, forward-slash) path anchors identifying local repo/vcpkg build trees
# regardless of drive letter or top-level checkout directory (e.g. D:\work\..., D:\a\...).
BUILD_ANCHOR_REWRITES: tuple[tuple[str, str], ...] = (
    ("vcpkg/buildtrees/", "vcpkg/"),
    ("vcpkg_installed/", "vcpkg_installed/"),
    ("dependencies/vcpkg/", "vcpkg/"),
    ("cemu-poyo/", "cemu-poyo/"),
    ("/4glory/", "4glory/"),
    ("/sm4shnet/", "sm4shnet/"),
)


def is_build_path_to_scrub(raw: str) -> bool:
    """Return True if a NUL-bounded drive path is a local/user/repo/vcpkg build path."""
    if LOCAL_ROOT_MATCH_RE.match(raw):
        return True
    norm_lower = raw.replace("\\\\", "/").replace("\\", "/").lower()
    return any(anchor in norm_lower for anchor, _ in BUILD_ANCHOR_REWRITES)


def normalize_build_path(raw: str) -> str:
    """Strip drive + local root/vcpkg buildtree prefix down to a deterministic relative path."""
    norm = raw.replace("\\\\", "/").replace("\\", "/")
    lower = norm.lower()
    for anchor, repl_prefix in BUILD_ANCHOR_REWRITES:
        idx = lower.find(anchor)
        if idx != -1:
            return repl_prefix + norm[idx + len(anchor) :]
    stripped = LOCAL_ROOT_PREFIX_RE.sub("", norm)
    if stripped and stripped != norm:
        return "build/" + stripped.lstrip("/")
    return "build/unknown"


def _is_utf16le_literal_start(buf: bytearray, raw_off: int, start: int) -> bool:
    """Return True if `start` begins a UTF-16LE literal (after UTF-16LE or ASCII NUL)."""
    if start <= raw_off:
        return True
    if start >= raw_off + 2 and buf[start - 2 : start] == b"\x00\x00":
        return True
    # A 2-byte-aligned UTF-16LE literal may immediately follow a NUL-terminated ASCII
    # literal (ending in <non-nul><non-nul>\x00), leaving a single NUL byte before it.
    if start >= raw_off + 3 and buf[start - 1] == 0 and buf[start - 3] != 0:
        return True
    return False


def compute_pe_checksum(buf: bytes, checksum_offset: int) -> int:
    """Compute standard PE Optional Header checksum (MapFileAndCheckSum)."""
    total = 0
    length = len(buf)
    limit = length - (length & 1)
    for off in range(0, limit, 2):
        if off == checksum_offset or off == checksum_offset + 2:
            continue
        word = buf[off] | (buf[off + 1] << 8)
        total += word
        total = (total & 0xFFFF) + (total >> 16)
    if length & 1:
        total += buf[-1]
        total = (total & 0xFFFF) + (total >> 16)
    total = (total & 0xFFFF) + (total >> 16)
    return (total + length) & 0xFFFFFFFF


def parse_pe_sections(buf: bytes) -> tuple[int, int, list[tuple[str, int, int]]]:
    """Return (checksum_offset, orig_checksum, [(name, raw_off, raw_size), ...])."""
    if len(buf) < 0x40 or buf[:2] != b"MZ":
        raise ValueError("Not a valid MZ/PE executable")
    e_lfanew = struct.unpack_from("<I", buf, 0x3C)[0]
    if e_lfanew + 24 > len(buf) or buf[e_lfanew : e_lfanew + 4] != b"PE\x00\x00":
        raise ValueError("Invalid PE header signature")

    num_sections = struct.unpack_from("<H", buf, e_lfanew + 6)[0]
    opt_hdr_size = struct.unpack_from("<H", buf, e_lfanew + 20)[0]
    opt_off = e_lfanew + 24
    if opt_off + opt_hdr_size > len(buf):
        raise ValueError("Truncated PE optional header")

    magic = struct.unpack_from("<H", buf, opt_off)[0]
    if magic not in (0x10B, 0x20B):
        raise ValueError(f"Unsupported PE optional header magic: 0x{magic:x}")

    checksum_offset = opt_off + 64
    orig_checksum = struct.unpack_from("<I", buf, checksum_offset)[0]

    # Check Authenticode Security Directory (index 4) - refuse to break signatures.
    dd_off = opt_off + (96 if magic == 0x10B else 112)
    num_rva = struct.unpack_from("<I", buf, dd_off - 4)[0]
    if num_rva > 4 and dd_off + 40 <= opt_off + opt_hdr_size:
        sec_rva, sec_sz = struct.unpack_from("<II", buf, dd_off + 4 * 8)
        if sec_rva != 0 or sec_sz != 0:
            raise ValueError("Refusing to modify Authenticode-signed PE binary")

    sec_table = opt_off + opt_hdr_size
    sections: list[tuple[str, int, int]] = []
    for i in range(num_sections):
        so = sec_table + i * 40
        if so + 40 > len(buf):
            raise ValueError("Truncated PE section table")
        name = buf[so : so + 8].rstrip(b"\x00").decode("ascii", errors="ignore")
        raw_size, raw_off = struct.unpack_from("<II", buf, so + 16)
        sections.append((name, raw_off, raw_size))
    return checksum_offset, orig_checksum, sections


def scrub_pe_file(pe_path: Path) -> tuple[int, int]:
    """Scrub .rdata local/repo/vcpkg build paths in-place. Returns (ascii_count, utf16_count)."""
    raw = pe_path.read_bytes()
    checksum_offset, orig_checksum, sections = parse_pe_sections(raw)
    buf = bytearray(raw)

    ascii_scrubbed = 0
    utf16_scrubbed = 0

    for name, raw_off, raw_size in sections:
        if name not in (".rdata", ".rodata"):
            continue
        sec_end = min(len(buf), raw_off + raw_size)
        sec_view = bytes(buf[raw_off:sec_end])

        # Scrub NUL-bounded ASCII path literals in-place.
        for m in ASCII_PATH_RE.finditer(sec_view):
            start = raw_off + m.start()
            end = raw_off + m.end()
            if start > raw_off and buf[start - 1] != 0:
                continue
            if end < sec_end and buf[end] != 0:
                continue
            orig_str = m.group(0).decode("ascii", errors="strict")
            if not is_build_path_to_scrub(orig_str):
                continue
            repl_bytes = normalize_build_path(orig_str).encode("ascii")
            span = end - start
            if len(repl_bytes) > span:
                repl_bytes = repl_bytes[:span]
            buf[start:end] = repl_bytes + b"\x00" * (span - len(repl_bytes))
            ascii_scrubbed += 1

        # Refresh view and scrub NUL-bounded UTF-16LE path literals in-place.
        sec_view = bytes(buf[raw_off:sec_end])
        for m in UTF16LE_PATH_RE.finditer(sec_view):
            start = raw_off + m.start()
            end = raw_off + m.end()
            if not _is_utf16le_literal_start(buf, raw_off, start):
                continue
            if end + 2 <= sec_end and buf[end : end + 2] != b"\x00\x00":
                continue
            orig_str = m.group(0).decode("utf-16le", errors="strict")
            if not is_build_path_to_scrub(orig_str):
                continue
            repl_bytes = normalize_build_path(orig_str).encode("utf-16le")
            span = end - start
            if len(repl_bytes) > span:
                repl_bytes = repl_bytes[: span - (span % 2)]
            buf[start:end] = repl_bytes + b"\x00" * (span - len(repl_bytes))
            utf16_scrubbed += 1

    # Fail-closed full-file verification (covers Debug Directory, .data, .rdata, etc.).
    lowered = bytes(buf).lower()
    rem_ascii = sum(len(pat.findall(lowered)) for pat in VERIFY_ASCII_RES)
    rem_utf16 = sum(len(pat.findall(lowered)) for pat in VERIFY_UTF16LE_RES)
    if rem_ascii or rem_utf16:
        raise RuntimeError(
            f"Verification failed: {rem_ascii} ASCII + {rem_utf16} UTF-16LE "
            f"local build path leaks remain in {pe_path.name}"
        )

    if ascii_scrubbed or utf16_scrubbed:
        if orig_checksum != 0:
            new_checksum = compute_pe_checksum(bytes(buf), checksum_offset)
            struct.pack_into("<I", buf, checksum_offset, new_checksum)
        pe_path.write_bytes(buf)

    return ascii_scrubbed, utf16_scrubbed


def _build_synthetic_pe(rdata: bytes) -> bytes:
    """Build a minimal valid PE64 image with a single .rdata section for self-testing."""
    e_lfanew = 0x80
    opt_size = 0xF0  # PE32+ with 16 data directories
    sec_table_off = e_lfanew + 24 + opt_size
    rdata_off = 0x200
    header = bytearray(rdata_off)
    header[0:2] = b"MZ"
    struct.pack_into("<I", header, 0x3C, e_lfanew)
    header[e_lfanew : e_lfanew + 4] = b"PE\x00\x00"
    struct.pack_into("<H", header, e_lfanew + 6, 1)  # NumberOfSections
    struct.pack_into("<H", header, e_lfanew + 20, opt_size)  # SizeOfOptionalHeader
    opt_off = e_lfanew + 24
    struct.pack_into("<H", header, opt_off, 0x20B)  # PE32+
    struct.pack_into("<I", header, opt_off + 108, 16)  # NumberOfRvaAndSizes
    # Section header for .rdata
    header[sec_table_off : sec_table_off + 6] = b".rdata"
    struct.pack_into("<II", header, sec_table_off + 16, len(rdata), rdata_off)
    return bytes(header) + rdata


def run_self_test() -> int:
    import tempfile

    # Construct synthetic test paths dynamically so static source scans never
    # mistake fixture strings for real developer machine paths.
    drv = "D:"
    users_seg = "Users"
    projects_seg = "Projects"
    ascii_leaks = [
        f"{drv}\\{users_seg}\\sample\\dev\\cemu-poyo\\src\\main.cpp".encode("ascii"),
        f"{drv}\\{projects_seg}\\4glory\\cemu-poyo\\dependencies\\vcpkg\\buildtrees\\sdl3\\src\\SDL_sysgpu.c".encode("ascii"),
        b"D:\\a\\Cemu-Poyo\\Cemu-Poyo\\dependencies\\vcpkg\\buildtrees\\zlib\\deflate.c",
    ]
    keep_ascii = [
        b"C:\\Windows\\System32\\kernel32.dll",
        b"https://api.github.com/repos/cemu-project/cemu_graphic_packs/releases/latest",
    ]
    # Include a UTF-16LE literal immediately following an ASCII NUL-terminated string.
    utf16_after_ascii_prefix = b"include\\wx/msw/private/event.h\x00"
    if len(utf16_after_ascii_prefix) % 2 == 1:
        utf16_after_ascii_prefix = b"a" + utf16_after_ascii_prefix
    utf16_leaks = [
        f"{drv}\\{projects_seg}\\4glory\\cemu-poyo\\dependencies\\vcpkg\\buildtrees\\wxwidgets\\src\\event.h",
        f"{drv}\\{users_seg}\\sample\\cemu-poyo\\src\\ui.cpp",
        "D:\\work\\cemu-poyo\\dependencies\\vcpkg\\buildtrees\\curl\\easy.c",
    ]
    keep_utf16 = "C:\\Windows\\Fonts\\segoeui.ttf"

    rdata = bytearray(b"\x00\x00")
    # Binary .rdata blob containing "<letter>:/<non-ASCII>" must be safely ignored.
    rdata += b"X:/\xda\xfe\x00"
    for s in ascii_leaks + keep_ascii:
        rdata += s + b"\x00"
    if len(rdata) % 2 == 1:
        rdata += b"\x00"
    rdata += utf16_after_ascii_prefix
    rdata += utf16_leaks[0].encode("utf-16le") + b"\x00\x00"
    for s in utf16_leaks[1:]:
        rdata += s.encode("utf-16le") + b"\x00\x00"
    rdata += keep_utf16.encode("utf-16le") + b"\x00\x00"

    with tempfile.TemporaryDirectory(prefix="scrub_pe_st_") as td:
        pe = Path(td) / "sample.exe"
        pe.write_bytes(_build_synthetic_pe(bytes(rdata)))
        orig_len = pe.stat().st_size
        ascii_n, utf16_n = scrub_pe_file(pe)
        if ascii_n != len(ascii_leaks) or utf16_n != len(utf16_leaks):
            print(
                f"SELF-TEST FAIL: expected ({len(ascii_leaks)}, {len(utf16_leaks)}), "
                f"got ({ascii_n}, {utf16_n})",
                file=sys.stderr,
            )
            return 1
        out = pe.read_bytes()
        if len(out) != orig_len:
            print("SELF-TEST FAIL: file size changed", file=sys.stderr)
            return 1
        for k in keep_ascii:
            if k not in out:
                print(f"SELF-TEST FAIL: legitimate ASCII string altered: {k!r}", file=sys.stderr)
                return 1
        if keep_utf16.encode("utf-16le") not in out:
            print("SELF-TEST FAIL: legitimate UTF-16LE string altered", file=sys.stderr)
            return 1
        if b"vcpkg/sdl3/src/SDL_sysgpu.c\x00" not in out:
            print("SELF-TEST FAIL: normalized relative path missing", file=sys.stderr)
            return 1
        if "vcpkg/wxwidgets/src/event.h".encode("utf-16le") not in out:
            print("SELF-TEST FAIL: UTF-16LE path after ASCII NUL was not scrubbed", file=sys.stderr)
            return 1

    print(
        f"SELF-TEST PASS: scrubbed {ascii_n} ASCII + {utf16_n} UTF-16LE paths, "
        f"preserved legitimate runtime strings"
    )
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="Scrub embedded Windows local build paths from PE .rdata."
    )
    parser.add_argument("pe_file", nargs="?", type=Path, help="Path to PE executable to scrub")
    parser.add_argument(
        "--config",
        default="Release",
        help="Build configuration name (only Release/RelWithDebInfo are scrubbed)",
    )
    parser.add_argument(
        "--self-test",
        action="store_true",
        help="Run synthetic PE scrub self-test",
    )
    args = parser.parse_args(argv)

    if args.self_test:
        return run_self_test()
    if args.pe_file is None:
        parser.error("pe_file is required unless --self-test is passed")

    if args.config.lower() not in ("release", "relwithdebinfo", "minsizerel"):
        return 0

    try:
        ascii_n, utf16_n = scrub_pe_file(args.pe_file)
    except Exception as exc:
        print(f"scrub_pe_build_paths: ERROR: {exc}", file=sys.stderr)
        return 1

    print(
        f"scrub_pe_build_paths: {args.pe_file.name}: "
        f"scrubbed {ascii_n} ASCII + {utf16_n} UTF-16LE .rdata paths (0 remaining)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
