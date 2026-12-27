# SPDX-License-Identifier: GPL-3.0-or-later
"""Extract a user-owned Panzer Dragoon Orta Xbox XISO locally.

Uses XboxDev extract-xiso when available, with a built-in pure-Python XDVDFS
extractor fallback so Windows, macOS, and Linux users can extract their own
legal disc image with zero external dependencies.
"""
import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys


XDVDFS_SECTOR_SIZE = 2048
XDVDFS_MAGIC = b"MICROSOFT*XBOX*MEDIA"
XDVDFS_HEADER_OFFSETS = (
    32 * XDVDFS_SECTOR_SIZE,            # Standard XISO (0x10000)
    0x18300000 + 32 * XDVDFS_SECTOR_SIZE,  # Redump full DVD-9 Xbox partition offset
    0x0FD90000 + 32 * XDVDFS_SECTOR_SIZE,  # Alternate XGD1 partition offset
)


def package_root():
    return (Path(sys.executable).resolve().parent if getattr(sys, "frozen", False)
            else Path(__file__).resolve().parents[1])


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def run_logged(args, log_path, cwd=None):
    print(f"{log_path.stem}... (log: {log_path})", flush=True)
    with log_path.open("xb") as log:
        with subprocess.Popen([str(arg) for arg in args], cwd=cwd,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as process:
            for line in process.stdout:
                log.write(line)
                log.flush()
                print(line.decode("utf-8", errors="replace"), end="", flush=True)
            code = process.wait()
        if code:
            raise subprocess.CalledProcessError(code, args)


def validate_relpath(name):
    parts = name.split("/")
    for part in parts:
        reserved = part.split(".")[0].upper()
        if (not part or part in (".", "..") or part[-1:] in (".", " ")
                or any(ord(c) < 32 or c in '<>:"|?*' for c in part)
                or reserved in {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"}
                or re.fullmatch(r"(?:COM|LPT)[0-9]", reserved)):
            raise ValueError(f"Image contains an unsafe path component: {name!r}")


def _find_xdvdfs_base(fp):
    fp.seek(0, os.SEEK_END)
    file_size = fp.tell()
    for header_off in XDVDFS_HEADER_OFFSETS:
        if header_off + 2048 > file_size:
            continue
        fp.seek(header_off)
        hdr = fp.read(2048)
        if hdr[:20] == XDVDFS_MAGIC and hdr[2028:2048] == XDVDFS_MAGIC:
            root_sector, root_size = struct.unpack_from("<II", hdr, 20)
            base_offset = header_off - (32 * XDVDFS_SECTOR_SIZE)
            return base_offset, root_sector, root_size
    raise ValueError("Input file is not a recognized Xbox XDVDFS/XISO image")


def _walk_xdvdfs_dir(fp, base_offset, sector, size, prefix, entries):
    if size == 0:
        return
    fp.seek(base_offset + sector * XDVDFS_SECTOR_SIZE)
    data = fp.read(size)
    stack = [0]
    visited = set()
    while stack:
        off = stack.pop()
        if off in visited or off + 14 > len(data):
            continue
        visited.add(off)
        left, right, f_sector, f_size, attrs, name_len = struct.unpack_from("<HHIIBB", data, off)
        if left != 0 and left != 0xFFFF:
            stack.append(left * 4)
        if right != 0 and right != 0xFFFF:
            stack.append(right * 4)
        name_bytes = data[off + 14:off + 14 + name_len]
        name = name_bytes.decode("ascii", errors="replace")
        rel = f"{prefix}/{name}" if prefix else name
        validate_relpath(rel)
        is_dir = bool(attrs & 0x10)
        if is_dir:
            _walk_xdvdfs_dir(fp, base_offset, f_sector, f_size, rel, entries)
        else:
            entries[rel] = (f_sector, f_size)


def extract_xdvdfs_python(iso_path, disc_dir, log_path):
    """Pure-Python XDVDFS extractor (no external extract-xiso required)."""
    entries = {}
    with iso_path.open("rb") as fp:
        base_offset, root_sector, root_size = _find_xdvdfs_base(fp)
        _walk_xdvdfs_dir(fp, base_offset, root_sector, root_size, "", entries)
        total_bytes = sum(sz for _, sz in entries.values())
        if shutil.disk_usage(disc_dir.parent).free < total_bytes:
            raise ValueError("Not enough disk space for the listed files")
        disc_dir.mkdir(parents=True, exist_ok=True)
        with log_path.open("w", encoding="utf-8") as log:
            log.write(f"python-xdvdfs: extracting {len(entries)} files ({total_bytes} bytes)\n")
            for rel, (sector, size) in sorted(entries.items()):
                dest = disc_dir / rel
                dest.parent.mkdir(parents=True, exist_ok=True)
                fp.seek(base_offset + sector * XDVDFS_SECTOR_SIZE)
                remaining = size
                with dest.open("wb") as out:
                    while remaining > 0:
                        chunk = fp.read(min(remaining, 1024 * 1024))
                        if not chunk:
                            raise ValueError(f"Unexpected EOF extracting {rel}")
                        out.write(chunk)
                        remaining -= len(chunk)
                log.write(f"/{rel} ({size} bytes)\n")
    return {rel: size for rel, (_, size) in entries.items()}


def extract(iso, output, tool=None, iso_sha256=None):
    private = package_root() / "private"
    private.mkdir(exist_ok=True)
    output = output.absolute()
    for path in (private, output, *output.parents):
        if path.is_symlink() or getattr(path, "is_junction", lambda: False)():
            raise ValueError("Output must not traverse a symlink or junction")
    output = output.resolve()
    if output == private.resolve() or not output.is_relative_to(private.resolve()):
        raise ValueError("Choose a new output directory beneath this repository's private/")
    iso = iso.resolve(strict=True)
    if not iso.is_file():
        raise ValueError("Input must be an ISO file")
    output.mkdir(parents=True, exist_ok=False)
    if iso_sha256 is None:
        print("Checking ISO hash...", flush=True)
    original_hash = iso_sha256 or sha256(iso)
    disc = output / "disc"

    executable = shutil.which(str(tool)) if tool else shutil.which("extract-xiso")
    if executable:
        executable = str(Path(executable).resolve())
        run_logged([executable, "-x", "-d", disc, iso], output / "extract.log")
        files = {}
        for path in disc.rglob("*"):
            if path.is_symlink() or getattr(path, "is_junction", lambda: False)():
                raise ValueError("Extractor produced a link")
            if path.is_file():
                files[path.relative_to(disc).as_posix()] = path.stat().st_size
        extractor_hash = sha256(Path(executable))
    else:
        print("Using built-in pure-Python XDVDFS extractor...", flush=True)
        files = extract_xdvdfs_python(iso, disc, output / "extract.log")
        extractor_hash = "python-xdvdfs-builtin"

    if not files:
        raise ValueError("Extraction produced no files")
    with (output / "receipt.tmp").open("x", encoding="utf-8") as receipt:
        json.dump(dict(status="extracted", iso_sha256=original_hash,
                       extractor_sha256=extractor_hash, files=files), receipt, indent=2)
    (output / "receipt.tmp").rename(output / "receipt.json")
    return disc


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iso", type=Path)
    parser.add_argument("--output", type=Path,
                        help="New directory under this repository's private/")
    parser.add_argument("--extractor", default=None,
                        help="Optional path to XboxDev extract-xiso (default: auto or built-in Python XDVDFS)")
    args = parser.parse_args()
    if args.output is None:
        args.output = package_root() / "private" / "imported-disc"
    print(f"Extracting to {args.output}. Large images can take a minute.", flush=True)
    try:
        disc = extract(args.iso, args.output, args.extractor)
    except (OSError, ValueError, UnicodeError, subprocess.CalledProcessError) as error:
        print(f"Extraction failed: {error}.", file=sys.stderr)
        return 1
    print(f"Extracted to {disc}. Run tools/build_game.py to build your local runner.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
