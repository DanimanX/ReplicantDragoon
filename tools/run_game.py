# SPDX-License-Identifier: GPL-3.0-or-later
"""Launch the locally built Panzer Dragoon Orta native runner."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", choices=("auto", "metal", "vulkan", "d3d11"), default="auto")
    parser.add_argument("--scale", type=int, default=None, help="Internal resolution scale (1-8)")
    parser.add_argument("--msaa", type=int, choices=(1, 2, 4, 8), default=None)
    parser.add_argument("--widescreen", default=None, help="Aspect ratio (e.g. 16:9, 16:10, 4:3)")
    parser.add_argument("--fullscreen", action="store_true")
    parser.add_argument("--perf", action="store_true", help="Print per-second FPS/frame-time stats")
    args, extra = parser.parse_known_args()

    build_json = ROOT / "private" / "build.json"
    if not build_json.is_file():
        print("No local Panzer Dragoon Orta build found. Run ./build_game.sh <path/to/pdo.iso> first.", file=sys.stderr)
        return 1

    meta = json.loads(build_json.read_text(encoding="utf-8"))
    build_dir = ROOT / meta["build_dir"]
    play_disc = ROOT / "private" / meta["play_disc"]
    xbe = play_disc / meta["xbe"]

    exe_name = "recomp_program_runner"
    if sys.platform == "win32":
        exe_name = "recomp_program_runner_vulkan.exe" if args.renderer == "vulkan" else "recomp_program_runner.exe"
    runner = build_dir / exe_name
    if not runner.is_file():
        print(f"Runner binary not found: {runner}", file=sys.stderr)
        return 1

    env = os.environ.copy()
    if args.scale is not None:
        env["RECOMP_D3D_SCALE"] = str(args.scale)
    if args.msaa is not None:
        env["RECOMP_D3D_MSAA"] = str(args.msaa)
    if args.widescreen is not None:
        env["RECOMP_D3D_WIDESCREEN"] = args.widescreen
    if args.fullscreen:
        env["RECOMP_FULLSCREEN"] = "1"
    if args.perf:
        env["RECOMP_PERF_COUNTER"] = "1"

    cmd = [str(runner), str(xbe), "--disc-root", str(play_disc), *extra]
    return subprocess.call(cmd, env=env)


if __name__ == "__main__":
    raise SystemExit(main())
