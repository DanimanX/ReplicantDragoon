# Windows x64 Guide (D3D11 + Vulkan)

<p align="center">
  <img src="../assets/dragoon_hd1080p_combat.gif" alt="ReplicantDragoon — Panzer Dragoon Orta Episode 1 gameplay with 1080p HD Texture Pack" width="576" />
</p>

ReplicantDragoon targets **Windows 10 / 11 x64** as a first-class native platform with two selectable hardware rendering backends:

- **Direct3D 11 (`recomp_program_runner.exe`)** — default low-overhead desktop backend with native BC1/BC2/BC3 (DXT1/3/5), MSAA 2×/4×/8×, and 1×–8× internal resolution scaling.
- **SDL3 GPU Vulkan (`recomp_program_runner_vulkan.exe`)** — shares the exact same async render-thread pipeline, recycled `DrawSegment` pool, lock-free L1 pipeline/texture cache, and persistent SPIR-V shader cache as the Linux & Snapdragon ports.

## Prerequisites

- **Python 3.10+** (`py -3`)
- **Your legally obtained *Panzer Dragoon Orta* (USA) Xbox ISO** (`default.xbe` SHA-256: `c1af4eafccc02e11105d606b177263216cb7aa71bf1fbe8486ddfc3b1b848d2c`).
- On the first run, `build_game.bat` automatically downloads pinned **llvm-mingw (Clang)** and **CMake 4.4.5** into `private/` with SHA-256 verification. No Visual Studio installation is required.

## Quick Start

```powershell
# 1. Verify GPU / CPU capabilities (zero game files needed)
.\bin\dragoon_vk_probe.exe

# 2. Extract, lift (16,831 functions -> 17 C chunks), and compile your local runner
.\build_game.bat "C:\Path\To\Panzer Dragoon Orta (USA).xiso.iso"

# 3. Launch in 16:9 widescreen at 2x internal scale
.\run_game.bat --widescreen 16:9 --scale 2
```

## Switching Renderers

```powershell
# Direct3D 11 (default)
.\run_game.bat --renderer d3d11 --scale 3 --msaa 4

# Vulkan via SDL3 GPU
.\run_game.bat --renderer vulkan --scale 3 --msaa 2
```

## Release Package Verification

Every tagged GitHub Release publishes `ReplicantDragoon-Windows-x64.zip` alongside `ReplicantDragoon-Windows-x64.zip.sha256` (zero copyrighted game files included). Verify with:

```powershell
Get-FileHash .\ReplicantDragoon-Windows-x64.zip -Algorithm SHA256
```
