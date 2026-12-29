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
    parser.add_argument("--texture-pack", default=None, help="Custom HD texture pack directory")
    parser.add_argument("--texture-tier", choices=("auto", "off", "1080p", "2k", "4k"), default=None,
                        help="Custom HD texture resolution tier (default: auto)")
    parser.add_argument("--dump-textures", action="store_true",
                        help="Dump unique decoded game textures to PNG for upscaling")
    parser.add_argument("--dump-textures-dir", default=None,
                        help="Output directory for --dump-textures")
    parser.add_argument("--anisotropy", type=int, choices=(1, 2, 4, 8, 16), default=None,
                        help="Hardware anisotropic filtering level (1-16)")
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
    if args.texture_pack is not None:
        env["RECOMP_CUSTOM_TEXTURES"] = args.texture_pack
    if args.texture_tier is not None:
        env["RECOMP_TEXTURE_TIER"] = args.texture_tier
    if args.dump_textures or args.dump_textures_dir is not None:
        env["RECOMP_DUMP_TEXTURES"] = "1"
    if args.dump_textures_dir is not None:
        env["RECOMP_DUMP_TEXTURES_DIR"] = args.dump_textures_dir
    if args.anisotropy is not None:
        env["RECOMP_ANISOTROPY"] = str(args.anisotropy)

    cmd = [str(runner), "--xbe", str(xbe), *extra]
    return subprocess.call(cmd, env=env)


if __name__ == "__main__":
    raise SystemExit(main())
