# SPDX-License-Identifier: GPL-3.0-or-later
"""Build the native Panzer Dragoon Orta runner from a user-owned Xbox ISO or extracted disc."""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time
import urllib.request
import uuid
import zipfile

from extract_iso import extract, run_logged, sha256

ROOT = Path(__file__).resolve().parents[1]
LIFTER = ROOT / "tools" / "xboxrecomp"
CAPSTONE = "5.0.7"

WINDOWS_TOOLS = [
    ("llvm-mingw-20261006", "clang.exe",
     "https://github.com/mstorsjo/llvm-mingw/releases/download/20261006/llvm-mingw-20261006-ucrt-x86_64.zip",
     "317492c456aa27ee607a5919f1d2d38dcdc1112516a24d0bf4b00d078f52d17a"),
    ("cmake-4.4.5", "cmake.exe",
     "https://github.com/Kitware/CMake/releases/download/v4.4.5/cmake-4.4.5-windows-x86_64.zip",
     "326c826486d46a23cf9d5a1c9ee3a567d427bdd02c4a34071937a2a675cff004"),
]

# Authenticated Panzer Dragoon Orta retail revisions by default.xbe SHA-256.
VERSIONS = {
    "c1af4eafccc02e11105d606b177263216cb7aa71bf1fbe8486ddfc3b1b848d2c": dict(
        name="USA (XDK 4928)",
        recipe="pdo-usa",
        forwards="program_forwards_pdo.c",
        suffix="",
        program="3be9e1c4790e99b724bb639ba5f392fe207d764e85afdbcccc1b052de6ce08d0",
        ebp=0,
    ),
}

MOVIE_STUB = 0x2000


def use_windows_newlines(generated):
    """Normalize line endings to CRLF so PROGRAM_SHA256 matches across Windows, macOS, and Linux."""
    if sys.platform == "win32":
        return
    for path in generated.iterdir():
        if path.is_file():
            data = path.read_bytes()
            path.write_bytes(data.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n"))


def rename_retrying(source, target):
    for attempt in range(31):
        try:
            return source.rename(target)
        except PermissionError:
            if attempt == 30:
                raise
            time.sleep(1)


def program_manifest(generated):
    chunks = sorted(generated.glob("recomp_[0-9][0-9][0-9][0-9].c"))
    members = chunks + [generated / "recomp_dispatch.c", generated / "recomp_funcs.h"]
    manifest = "".join(f"{p.name}\t{p.stat().st_size}\t{sha256(p)}\n" for p in members)
    ebp = sum(p.read_text(encoding="utf-8").count("\n    uint32_t ebp;\n")
              for p in members if p.suffix == ".c")
    return hashlib.sha256(manifest.encode("utf-8")).hexdigest(), ebp


def disc_version(disc):
    xbe = next((p for p in disc.iterdir() if p.name.casefold() == "default.xbe"), None)
    version = VERSIONS.get(sha256(xbe)) if xbe else None
    if version is None:
        raise ValueError(
            "This build currently supports Panzer Dragoon Orta (USA, XDK 4928) only: "
            "default.xbe SHA-256 did not match c1af4eaf...d2c"
        )
    return xbe, version


def extractions():
    return [ROOT / "private" / ("imported-disc" + v["suffix"]) for v in VERSIONS.values()]


def runner_dir(version):
    return ROOT / "build" / ("recomp-program" + version["suffix"])


def record_install(version_name, play, xbe_name, build_dir):
    path = ROOT / "private" / "build.json"
    entry = {
        "version": version_name,
        "play_disc": play,
        "xbe": xbe_name,
        "build_dir": Path(build_dir).relative_to(ROOT).as_posix(),
    }
    path.write_text(json.dumps({**entry, "installed": [entry]}, indent=2) + "\n", encoding="utf-8")


def extracted_disc(imported):
    disc = imported / "disc"
    return disc if disc.is_dir() else imported.with_name(imported.name.replace("imported-disc", "play-disc", 1))


def rebuild_disc():
    path_file = ROOT / "private" / "disc-path.txt"
    if path_file.is_file():
        last = Path(path_file.read_text(encoding="utf-8").splitlines()[0].strip())
        if last.is_dir():
            return last
    return next((extracted_disc(i) for i in extractions()
                 if (i / "receipt.json").is_file() and extracted_disc(i).is_dir()), None)


def find_disc(source, extractor=None):
    if source is not None and not source.is_file():
        return source.resolve(strict=True)
    if source is None:
        disc = rebuild_disc()
        if disc is None:
            raise ValueError("Provide your Panzer Dragoon Orta ISO or extracted disc directory")
        print(f"Using extracted disc in {disc}", flush=True)
        return disc
    print("Checking ISO hash...", flush=True)
    iso_sha256 = sha256(source)
    for imported in extractions():
        receipt, disc = imported / "receipt.json", extracted_disc(imported)
        if (receipt.is_file()
                and json.loads(receipt.read_text(encoding="utf-8")).get("iso_sha256") == iso_sha256
                and disc.is_dir()):
            print(f"Using disc already extracted to {disc}", flush=True)
            return disc
    staging = ROOT / "private" / "imported-disc.new"
    if staging.exists():
        shutil.rmtree(staging)
    try:
        extract(source, staging, extractor, iso_sha256)
        imported = ROOT / "private" / ("imported-disc" + disc_version(staging / "disc")[1]["suffix"])
        if imported.exists():
            if (imported / "disc" / ".recomp-storage").exists():
                raise ValueError(f"{imported} holds game saves; move them before replacing the ISO")
            shutil.rmtree(imported)
        rename_retrying(staging, imported)
    finally:
        shutil.rmtree(staging, ignore_errors=True)
    return imported / "disc"


def prepare_play_disc(disc, movies=True, name="play-disc"):
    play = ROOT / "private" / name
    folder = play if play.is_dir() else play.with_name(name + ".tmp")
    for file in sorted(disc.rglob("*")):
        relative = file.relative_to(disc)
        if not file.is_file() or relative.parts[0].casefold() == ".recomp-storage":
            continue
        size = file.stat().st_size
        cut = not movies and file.suffix.casefold() in {".sfd", ".xmv"} and size > MOVIE_STUB
        target = folder / relative
        if target.is_file() and target.stat().st_size == (MOVIE_STUB if cut else size):
            continue
        target.parent.mkdir(parents=True, exist_ok=True)
        partial = target.with_name(target.name + ".tmp")
        partial.unlink(missing_ok=True)
        if cut:
            with file.open("rb") as movie:
                partial.write_bytes(movie.read(MOVIE_STUB))
        else:
            try:
                os.link(file, partial)
            except OSError:
                shutil.copyfile(file, partial)
        os.replace(partial, target)
    if folder != play:
        rename_retrying(folder, play)


def physical_memory():
    try:
        if sys.platform == "win32":
            import ctypes
            class MemoryStatus(ctypes.Structure):
                _fields_ = [("length", ctypes.c_uint32), ("load", ctypes.c_uint32)] + [
                    (name, ctypes.c_uint64) for name in (
                        "total", "available", "page_file", "page_file_available",
                        "virtual", "virtual_available", "extended")]
            status = MemoryStatus(length=ctypes.sizeof(MemoryStatus))
            return status.total if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status)) else 0
        return os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES")
    except (AttributeError, OSError, ValueError):
        return 0


def build_jobs():
    return min(os.cpu_count() or 1, max(4, physical_memory() >> 32))


def windows_tools():
    bins = []
    for name, probe, url, expected in WINDOWS_TOOLS:
        home = ROOT / "private" / name
        bins.append(home / "bin")
        if (home / "bin" / probe).exists():
            continue
        print(f"Downloading {name} (first build only)...", flush=True)
        staging = home.with_name(home.name + ".tmp")
        shutil.rmtree(staging, ignore_errors=True)
        staging.mkdir(parents=True)
        archive = staging / "download.zip"
        urllib.request.urlretrieve(url, archive)
        if sha256(archive) != expected:
            shutil.rmtree(staging)
            raise ValueError(f"Downloaded {name} SHA-256 mismatch")
        with zipfile.ZipFile(archive) as contents:
            contents.extractall(staging / "unpacked")
        (top,) = (staging / "unpacked").iterdir()
        shutil.rmtree(home, ignore_errors=True)
        rename_retrying(top, home)
        shutil.rmtree(staging)
    return bins


def ensure_xadd_lifter_patch():
    """Ensure xboxrecomp lifts `lock xadd` with atomic `_fa`/`_fas` flag tracking (required for COM Release)."""
    lifter_py = LIFTER / "tools" / "recomp" / "lifter.py"
    if not lifter_py.is_file():
        return
    src = lifter_py.read_text(encoding="utf-8")
    if '"lock xadd"' in src and '_xadd_src' in src:
        return
    old_eflags = '    "cmpxchg",           # Compare-and-exchange sets ZF\n    "xadd",              # Exchange-and-add sets flags\n})'
    new_eflags = '    "cmpxchg", "lock cmpxchg",  # Compare-and-exchange sets ZF\n    "xadd", "lock xadd",        # Exchange-and-add sets flags\n})'
    src = src.replace(old_eflags, new_eflags, 1)
    src = src.replace('    "lock xadd",           # Lock prefix - complex flag behavior\n', '', 1)
    old_jcc = (
        '    if flag_setter == "xadd":\n'
        '        if jcc in ("je", "jz"):\n'
        '            return f"({lhs} == 0)", desc\n'
        '        if jcc in ("jne", "jnz"):\n'
        '            return f"({lhs} != 0)", desc\n'
        '        return None'
    )
    new_jcc = (
        '    if flag_setter in ("xadd", "lock xadd"):\n'
        '        if jcc in ("je", "jz"):\n'
        '            return "(_fa == 0)", desc\n'
        '        if jcc in ("jne", "jnz"):\n'
        '            return "(_fa != 0)", desc\n'
        '        if jcc == "js":\n'
        '            return "(_fas < 0)", desc\n'
        '        if jcc == "jns":\n'
        '            return "(_fas >= 0)", desc\n'
        '        return None'
    )
    src = src.replace(old_jcc, new_jcc, 1)
    src = src.replace('    if flag_setter == "cmpxchg":', '    if flag_setter in ("cmpxchg", "lock cmpxchg"):', 1)
    old_emit = (
        '                if atomic_m == "xadd":\n'
        '                    # dst = dst + src, and src receives dst\'s old value.\n'
        '                    return [\n'
        '                        "{ uint32_t _old = RECOMP_ATOMIC_ADD32("\n'
        '                        f"XBOX_PTR({addr}), {src});",\n'
        '                        "  " + _fmt_operand_write(ops[1], "_old") + " }"\n'
        '                        f"  /* {m} */",\n'
        '                    ]'
    )
    new_emit = (
        '                if atomic_m == "xadd":\n'
        '                    cf_line = (\n'
        '                        ["  _cf = (int)((((uint64_t)_old + (uint64_t)_xadd_src) >> 32) & 1);"]\n'
        '                        if self.needs_cf else []\n'
        '                    )\n'
        '                    return [\n'
        '                        "{ uint32_t _xadd_src = " + src + ";",\n'
        '                        "  uint32_t _old = RECOMP_ATOMIC_ADD32("\n'
        '                        f"XBOX_PTR({addr}), _xadd_src);",\n'
        '                        "  _fa = _old + _xadd_src; _fb = _xadd_src;",\n'
        '                        "  _fas = (int32_t)_fa; _fbs = (int32_t)_fb;",\n'
        '                        *cf_line,\n'
        '                        "  " + _fmt_operand_write(ops[1], "_old") + " }"\n'
        '                        f"  /* {m} */",\n'
        '                    ]'
    )
    src = src.replace(old_emit, new_emit, 1)
    lifter_py.write_text(src, encoding="utf-8")


def build(source, movies=True, extractor=None):
    windows = sys.platform == "win32"
    disc = find_disc(source, extractor)
    xbe, version = disc_version(disc)
    play = "play-disc" + version["suffix"]
    print(f"Panzer Dragoon Orta — {version['name']}", flush=True)
    print(f"Linking disc into private/{play}" + ("" if movies else " (movies stubbed)"), flush=True)
    prepare_play_disc(disc, movies, play)
    if windows:
        os.environ["PATH"] = os.pathsep.join(map(str, windows_tools() + [os.environ["PATH"]]))
    elif shutil.which("cmake") is None:
        raise ValueError("Install CMake 3.20 or newer and add it to PATH")
    elif shutil.which("ninja") is None:
        raise ValueError("Install Ninja and add it to PATH")
    try:
        import capstone
        ready = capstone.__version__ == CAPSTONE
    except ImportError:
        ready = False
    if not ready:
        subprocess.check_call([sys.executable, "-m", "pip", "install", f"capstone=={CAPSTONE}"])

    work = ROOT / "private" / ("program-" + uuid.uuid4().hex[:8])
    work.mkdir(parents=True)
    generated = work / "generated"
    recipe = ROOT / "tools" / version["recipe"]
    functions = work / "functions.json"
    functions.write_bytes(gzip.decompress((recipe / "functions.json.gz").read_bytes()))
    ensure_xadd_lifter_patch()
    print(f"Lifting {xbe.name} -> C chunks...", flush=True)
    run_logged([sys.executable, "-u", "-m", "tools.recomp", xbe, "--all", "--split", "1000",
                "--game-name", "Panzer Dragoon Orta",
                "--functions", functions, "--disasm-dir", work / "none",
                "--func-id-dir", work / "none", "--abi-dir", work / "none",
                "--icall-sites", work / "none.json",
                "--manual-functions", recipe / "manual_functions.json",
                "--exclude-manual", ROOT / "recomp-runtime" / version["forwards"],
                "--gen-dir", generated, "--output-dir", work / "metadata"],
               work / "lift.log", LIFTER)
    use_windows_newlines(generated)
    manifest, ebp = program_manifest(generated)
    if (manifest, ebp) != (version["program"], version["ebp"]):
        raise ValueError(f"Generated program {manifest} (ebp={ebp}) differs from validated {version['program']}")

    build_dir = runner_dir(version)
    generator = ["-G", "MinGW Makefiles" if windows else "Ninja", "-DCMAKE_BUILD_TYPE=Release"]
    cache = build_dir / "CMakeCache.txt"
    if cache.exists() and f"CMAKE_GENERATOR:INTERNAL={generator[1]}\n" not in cache.read_text(errors="replace"):
        shutil.rmtree(build_dir)
    if windows:
        generator += ["-DCMAKE_C_COMPILER=clang", "-DCMAKE_CXX_COMPILER=clang++"]
    if sys.platform.startswith("linux"):
        generator.append("-DRECOMP_FETCH_SDL3=ON")
    run_logged(["cmake", "-S", ROOT / "recomp-runtime", "-B", build_dir, *generator,
                f"-DRECOMP_PROGRAM_DIR={generated.as_posix()}",
                f"-DRECOMP_PROGRAM_MANIFEST_SHA256={manifest}",
                f"-DRECOMP_PROGRAM_EBP_EXPECTED={ebp}",
                "-DRECOMP_PDO_USA=ON"], work / "configure.log")
    targets = ["recomp_program_runner"]
    if windows:
        targets.append("recomp_program_runner_vulkan")
    run_logged(["cmake", "--build", build_dir, "--parallel", str(build_jobs()),
                "--target", *targets], work / "build.log")
    (ROOT / "private" / "disc-path.txt").write_text(str(ROOT / "private" / play) + "\n", encoding="utf-8")
    record_install(version["name"], play, xbe.name, build_dir)
    for old in (ROOT / "private").glob("program-????????"):
        if old != work:
            shutil.rmtree(old, ignore_errors=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, nargs="?",
                        help="Panzer Dragoon Orta ISO or extracted disc directory")
    parser.add_argument("--movies", action=argparse.BooleanOptionalAction, default=True,
                        help="Keep full FMV movies (default: true; --no-movies stubs them)")
    parser.add_argument("--extractor", help="Optional path to extract-xiso")
    args = parser.parse_args()
    try:
        build(args.source, args.movies, args.extractor)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"Build failed: {error}", file=sys.stderr)
        return 1
    print("Build complete: Panzer Dragoon Orta (USA). Run ./run_game.sh (or run_game.bat on Windows) to launch.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
