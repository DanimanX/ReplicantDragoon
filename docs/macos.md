# macOS Guide (Apple Silicon ARM64 / Metal)

<p align="center">
  <img src="../assets/dragoon_hd1080p_canyon.gif" alt="ReplicantDragoon — Panzer Dragoon Orta Episode 1 gameplay with 1080p HD Texture Pack" width="576" />
</p>

ReplicantDragoon runs natively on **Apple Silicon (M1 / M2 / M3 / M4)** via **SDL3 GPU Metal** with native AArch64 cooperative fibers (`fiber_switch_arm64.S`), NEON-accelerated index range scanning, and zero Rosetta translation.

## Prerequisites

Install Homebrew build dependencies:

```bash
brew install cmake ninja sdl3
```

Verify your Metal GPU capabilities (zero game files required):

```bash
./bin/dragoon_vk_probe
```

Expected output on Apple Silicon:
- `SDL_GPU driver=metal`
- `BGRA8_UNORM`, `BC1_RGBA (DXT1)`, `BC2_RGBA (DXT3)`, `BC3_RGBA (DXT5)`, `A8_UNORM`, `D32_FLOAT_S8_UINT`, `D32_FLOAT`: **OK**
- `MSAA 2x` and `MSAA 4x`: **OK**

## Build & Run Your Legal Disc (BYOD)

```bash
# 1. Initialize the static lifter submodule
git submodule update --init tools/xboxrecomp

# 2. Extract, lift, and compile natively for Apple Silicon ARM64
./build_game.sh "/path/to/Panzer Dragoon Orta (USA).xiso.iso"

# 3. Launch in 16:9 widescreen at 3x internal resolution (1440p) with MSAA 4x
./run_game.sh --widescreen 16:9 --scale 3 --msaa 4
```

## Creating a Local macOS Release Archive

```bash
./platform/macos/build_macos_release.sh
# Outputs dist/ReplicantDragoon-macOS-arm64.tar.gz (+ .sha256)
```
