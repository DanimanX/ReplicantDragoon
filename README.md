<p align="center">
  <img src="assets/replicantdragoon-banner.jpg" alt="ReplicantDragoon — Panzer Dragoon Orta Native Static Recompilation for Windows, macOS, and Linux" width="100%">
</p>

# ReplicantDragoon — Panzer Dragoon Orta Native Static Recompilation (Windows, macOS, Linux, Android, Nintendo Switch)

[![Build Windows x64](https://github.com/DanimanX/ReplicantDragoon/actions/workflows/build-windows.yml/badge.svg)](https://github.com/DanimanX/ReplicantDragoon/actions/workflows/build-windows.yml)
[![Build macOS ARM64 Metal](https://github.com/DanimanX/ReplicantDragoon/actions/workflows/build-macos.yml/badge.svg)](https://github.com/DanimanX/ReplicantDragoon/actions/workflows/build-macos.yml)
[![Build Linux x86_64 Vulkan](https://github.com/DanimanX/ReplicantDragoon/actions/workflows/build-linux-x86_64.yml/badge.svg)](https://github.com/DanimanX/ReplicantDragoon/actions/workflows/build-linux-x86_64.yml)
[![Build Linux ARM64 Vulkan](https://github.com/DanimanX/ReplicantDragoon/actions/workflows/build-arm64.yml/badge.svg)](https://github.com/DanimanX/ReplicantDragoon/actions/workflows/build-arm64.yml)
[![Build Android ARM64 Vulkan](https://github.com/DanimanX/ReplicantDragoon/actions/workflows/build-android.yml/badge.svg)](https://github.com/DanimanX/ReplicantDragoon/actions/workflows/build-android.yml)
[![Build Nintendo Switch Vulkan](https://github.com/DanimanX/ReplicantDragoon/actions/workflows/build-switch.yml/badge.svg)](https://github.com/DanimanX/ReplicantDragoon/actions/workflows/build-switch.yml)
[![License: GPL-3.0-or-later](https://img.shields.io/badge/license-GPL--3.0--or--later-blue)](LICENSE)

A native, multi-platform **static recompilation and decompilation port** of **Panzer Dragoon Orta** (Original Xbox, USA, Title ID `0x53450007`, XDK `4928`) engineered with the complete **ProjectTenshin** performance and rendering optimization stack across **six platforms**:

- **Windows x64** — Native **Direct3D 11** and **SDL3 GPU Vulkan** runners, automatic pinned `llvm-mingw` + CMake provisioning, and GitHub Release ZIP packages. See [docs/windows.md](docs/windows.md).
- **macOS Apple Silicon (ARM64)** — Native **SDL3 GPU Metal** presentation with AArch64 cooperative fibers (`fiber_switch_arm64.S`), NEON geometry acceleration, and zero Rosetta overhead. See [docs/macos.md](docs/macos.md).
- **Linux x86_64** — Native **SDL3 GPU Vulkan** (Mesa RADV / Intel ANV / NVIDIA) with hybrid P-core/E-core thread pinning for desktops and x86 handhelds (Steam Deck, ROG Ally, Legion Go, MSI Claw). See [docs/linux-x86_64.md](docs/linux-x86_64.md).
- **Linux ARM64 (Snapdragon + Freedreno / Turnip)** — Qualcomm Adreno 6xx/7xx TBDR optimizations, UBWC/LRZ `D24_UNORM_S8_UINT` depth selection, persistent SPIR-V shader cache, and Prime/Gold cluster affinity. See [docs/snapdragon-freedreno.md](docs/snapdragon-freedreno.md).
- **Android (`arm64-v8a` APK)** — **SDL3 + Vulkan** with ADPF 60 FPS hints, Snapdragon Prime/Gold pinning, ARM Mali/MediaTek DXT1/3/5 software fallback, persistent SPIR-V cache, toggleable touch controls, and Android SAF disc folder importer. See [docs/android.md](docs/android.md).
- **Nintendo Switch (`.nro`)** — Powered by **devkitA64 + libnx + Turbo Switch Vulkan (Mesa 26.2.3 NVK)** with Tegra X1 GM20B Vulkan presentation and native AArch64 cooperative fibers. See [docs/nintendo-switch.md](docs/nintendo-switch.md).

Built on the `xboxrecomp` static x86→C lifter and the **ProjectTenshin** native Xbox runtime, **ReplicantDragoon** lifts **17,543 functions** (`2,250,848` lines of C across 18 authenticated chunks + **122 verified XDK 4928 manual hooks**) from your legally owned *Panzer Dragoon Orta* `default.xbe` directly to native machine code — running **full 3D in-game gameplay at locked 60 FPS** across Desktop Vulkan, Apple Silicon Metal, Windows D3D11/Vulkan, and Android Snapdragon/Adreno with full NV2A vertex/pixel shaders, 4-stage fixed-function combiners, parallel pre-game shader/pipeline precompilation with automatic cache skip, persistent `VkPipelineCache`, widescreen 16:9 HD scaling, and native audio.

> **Bring Your Own Data (BYOD):** Zero copyrighted Xbox binaries, game assets, or ROM-derived compiled code are included in this repository or its GitHub Releases. You must supply your own legally obtained *Panzer Dragoon Orta* (USA) Xbox disc image and build your local runner with `./build_game.sh` (macOS/Linux) or `build_game.bat` (Windows).
>
> *"Panzer Dragoon Orta"* is a trademark of SEGA Corporation / Smilebit. This project is independent and not affiliated with any rights holder.

---

<div align="center">
  <img src="assets/dragoon_gameplay_ep1.gif" alt="ReplicantDragoon — Real-time 16:9 HD Vulkan in-game capture of Panzer Dragoon Orta Episode 1 aerial combat at locked 60 FPS" width="640" />

  <sub><strong>In-game capture (Episode 1 — Aerial Night Combat)</strong> running natively via <strong>SDL3 GPU Vulkan</strong> at <code>scale=2</code> (1707×960, 16:9 widescreen) and <strong>locked 60 FPS</strong> — full NV2A vertex/pixel shaders, rain, fire, imperial gunships, lock-on laser, HUD, and zero mid-game shader stalls.</sub>

  <br/><br/>

  <img src="assets/dragoon_gameplay_canyon.gif" alt="ReplicantDragoon — Real-time 16:9 HD Vulkan in-game capture of Panzer Dragoon Orta Episode 1 canyon flight and 360-degree camera" width="640" />

  <sub><strong>In-game capture (Episode 1 — Canyon Flight &amp; 360° Camera)</strong> running natively at <strong>locked 60 FPS</strong> — full 3D environment textures, multi-stage fixed-function combiners, skinned dragon animations, and particle effects.</sub>

  <br/><br/>

  <img src="assets/dragoon_title.gif" alt="ReplicantDragoon — Real-time Apple Silicon Metal capture of Panzer Dragoon Orta animated Title Screen at 60 FPS" width="640" />

  <sub><strong>Real-time capture</strong> from <code>recomp_program_runner</code> running natively on <strong>macOS Apple Silicon (ARM64 Metal)</strong> at 60 FPS — animated Title Screen reveal with rotating cyan sigil, particle sparkles, Orta fade-in, and zero declined draws.</sub>

  <br/><br/>

  <img src="assets/dragoon_menu.gif" alt="ReplicantDragoon — Real-time Apple Silicon Metal capture of Panzer Dragoon Orta Title Screen to Main Menu and Difficulty Select" width="640" />

  <sub><strong>Real-time capture</strong> on Apple Silicon Metal — Title Screen → Press START → Main Menu (<code>NEW GAME / CONTINUE / PANDORA'S BOX / TUTORIAL / OPTIONS</code>) → Difficulty Select (<code>EASY / NORMAL / HARD</code>) with native CoreAudio SFX.</sub>
</div>

---

## Verified XBE Target & Static Lift Summary

| Property | Panzer Dragoon Orta (USA) |
|---|---|
| **Title ID** | `0x53450007` (`Panzer Dragoon ORTA`) |
| **XDK Revision** | `1.0.4928` (`XAPILIB`, `D3D8`, `D3DX8`, `DSOUND`, `XBOXKRNL`, `XGRAPHC`, `LIBCMT`, `LIBCPMT`, `CalcSig`) |
| **Debug Path** | `C:\ProjectPDX\PanzerX\PROJECTS\XBOX\Release\Default.exe` |
| **Image Size** | `0x00508E60` (`5.03 MB` across 16 sections: `.text`, `MMATRIX`, `D3D`, `D3DX`, `DSOUND`, `WMADEC`, `PSGSFD*`, `XGRPH`, `XPP`, `.rdata`, `APPDATA`, `DOLBY`) |
| **Entry Point (Retail)** | `0x00231E6C` · **Kernel Imports:** `115` |
| **`default.xbe` SHA-256** | `c1af4eafccc02e11105d606b177263216cb7aa71bf1fbe8486ddfc3b1b848d2c` |
| **Static Lift Result** | **17,543 functions translated** + **122 verified XDK 4928 manual hooks** · **2,250,848 lines C** · **18 chunks** · `0` EBP prologue overrides |
| **Manifest SHA-256** | `2a9fbcf90eef0d50452f140c73120764b5ac3259b30c128ecf64868551b19502` |
| **Live Bring-Up Status** | **Playable 3D Gameplay at locked 60 FPS** — Intro → Title Screen → Main Menu → Full Episode 1 & Tutorial 3D combat with complete NV2A shaders/textures, parallel pre-game shader/pipeline precompilation (automatic cache skip), persistent `VkPipelineCache`, and native audio |

---

## ProjectTenshin Optimizations & Multi-Platform Engineering

ReplicantDragoon inherits and extends the full **ProjectTenshin** optimization suite:

| Subsystem | Original Xbox Target | ReplicantDragoon Native Engineering |
|---|---|---|
| **CPU & Fibers** | Intel Pentium III Coppermine (x86-32 @ 733 MHz, SSE1 + MMX + x87) | Static AOT x86→C recompilation (`xboxrecomp`) with portable IEEE-754 math (`-ffp-contract=off -fno-strict-aliasing -fwrapv`), full MMX (`MMX_PSRLQ`/`MMX_PSLLQ`) + atomic (`RECOMP_ATOMIC_ADD32`) support, native AArch64/x86_64 cooperative fibers (`fiber_switch_arm64.S`), and **hybrid CPU cluster affinity** (`platform/linux/thread_affinity.h`) pinning guest execution to Prime/Gold/P-cores while keeping GPU/audio workers unpinned. |
| **GPU Rendering** | NVIDIA NV2A (Direct3D 8.1, vertex programs, DXT1/3/5, pixel combiners) | **Async Vulkan / Metal / D3D11 render thread** (`d3d_presenter_sdl_gpu.cpp` & `d3d_presenter_d3d11.cpp`), **parallel pre-game shader & pipeline precompiler** (reads user's `disc/shader_all.shp`, skips cached `.ptspv` automatically, warms Vulkan ISA into persistent `VkPipelineCache`), **decoupled `vs_cache`/`fs_cache`**, **recycled `DrawSegment` pool**, **lock-free L1 pipeline & texture caches with inline RT address filter**, **TBDR Clear+Flush merge**, **NEON `index_range`**, **Adreno `D24S8` UBWC/LRZ depth**, and **DXT1/3/5 software fallback** for mobile GPUs. |
| **Audio & FMV** | NVIDIA MCPX APU + DirectSound 4928 + WMA + CRI Sofdec (`PSGSFD`) | Native **SDL3 Audio** & **XAudio2** output with Xbox ADPCM decoding, 3D distance attenuation, Doppler, HRTF, stereo reverb, and CRI Sofdec video pipeline integration. |
| **Display** | 480i / 480p (4:3, anamorphic 16:9) | Native **1×–8× internal resolution scaling** (`RECOMP_D3D_SCALE`), hardware **MSAA 2×/4×/8×** (`RECOMP_D3D_MSAA`), true **16:9 / 16:10 / Ultrawide** 3D frustum widening (`RECOMP_D3D_WIDESCREEN`), and `RECOMP_FULLSCREEN=1`. |
| **Custom Assets & HD Textures** | 64×64–512×512 Xbox DXT1/3/5 & swizzled textures | Cross-platform **Custom HD Texture Pack Engine** (`custom_textures.cpp`) with deterministic 64-bit content hashing, **1080p (2×) / 2K (4×) / 4K (8×)** tiered packs, `.dds` (BC1/BC2/BC3/BC7/BGRA8/RGBA8 + pre-baked mips), `.ptex`, and `.png` (auto GPU mipgen), **8×–16× hardware anisotropic filtering**, live `--dump-textures` exporter, and multi-core offline upscaler (`tools/build_texture_pack.py`). See [docs/custom-textures.md](docs/custom-textures.md). |
| **Disc Extraction** | Xbox XDVDFS / XISO image | Built-in **pure-Python XDVDFS extractor** in `tools/extract_iso.py` (with automatic XboxDev `extract-xiso` support when installed) — zero external extraction tools needed on Windows, macOS, or Linux. |

---

## Architecture

```text
  [1. ROM-Free Release Packages — GitHub Actions CI/CD]
    ├── ReplicantDragoon-Windows-x64.zip            (D3D11 + Vulkan runtime, SDL3, shaderc, probe, BYOD scripts)
    ├── ReplicantDragoon-macOS-arm64.tar.gz         (Apple Silicon Metal runtime, probe, self-tests, BYOD scripts)
    ├── ReplicantDragoon-Linux-x86_64-Vulkan.tar.gz (Mesa RADV/ANV Vulkan runtime, hybrid CPU affinity, probe)
    ├── ReplicantDragoon-Linux-ARM64-Vulkan.tar.gz  (Snapdragon Freedreno/Turnip Vulkan runtime, TBDR tuning)
    ├── ReplicantDragoon-1.0.0-android-arm64.apk    (Android arm64-v8a SDL3 Vulkan APK + ADPF + touch controls)
    └── ReplicantDragoon-1.0.0-switch.zip           (Nintendo Switch .nro + Turbo Switch Vulkan Mesa NVK)

  [2. Local BYOD Game Binary — ./build_game.sh or build_game.bat]
    User's legal Panzer Dragoon Orta (USA) XISO
         │
         ├──► tools/extract_iso.py (Built-in pure-Python XDVDFS / extract-xiso)
         ├──► tools/xboxrecomp     (default.xbe -> 16,831 functions -> 17 authenticated C chunks)
         ├──► Native Compiler      (AppleClang / llvm-mingw Clang / GCC + Ninja)
         └──► recomp_program_runner
                ├── Performance Cluster: Guest AOT C + native fibers (AArch64 / x86_64)
                ├── Unpinned Workers:    SDL3 Audio (ADPCM / HRTF / Reverb) + Async Render Thread
                └── GPU Presenter:       Metal (macOS) · D3D11/Vulkan (Windows) · Vulkan (Linux/ARM64)
```

---

## Quick Start

### Windows x64

Download `ReplicantDragoon-Windows-x64.zip` from [GitHub Releases](https://github.com/DanimanX/ReplicantDragoon/releases) (or clone this repository):

```powershell
git submodule update --init tools/xboxrecomp
.\bin\dragoon_vk_probe.exe
.\build_game.bat "C:\Path\To\Panzer Dragoon Orta (USA).xiso.iso"
.\run_game.bat --widescreen 16:9 --scale 2
```

### macOS (Apple Silicon ARM64 / Metal)

Install dependencies via Homebrew (`brew install cmake ninja sdl3`), then:

```bash
git submodule update --init tools/xboxrecomp
./build_game.sh "/path/to/Panzer Dragoon Orta (USA).xiso.iso"
./run_game.sh --widescreen 16:9 --scale 3 --msaa 4
```

To build a local ROM-free macOS release archive:

```bash
./platform/macos/build_macos_release.sh
# Outputs dist/ReplicantDragoon-macOS-arm64.tar.gz (+ .sha256)
```

### Linux x86_64 & ARM64 (Vulkan)

```bash
git submodule update --init tools/xboxrecomp
./build_game.sh "/path/to/Panzer Dragoon Orta (USA).xiso.iso"
./run_game.sh --widescreen 16:9 --scale 2 --fullscreen
```

### Android (`arm64-v8a` APK) & Nintendo Switch (`.nro`)

**Android APK** (JDK 17 + Android SDK API 36 / NDK 27 / CMake 3.22.1):

```bash
# ROM-free Vulkan diagnostics, AArch64 runtime self-test, touch pad & SAF disc importer APK:
platform/android/build_apk.sh

# Personal BYOD AOT APK (embeds your legally obtained Panzer Dragoon Orta ISO):
git submodule update --init tools/xboxrecomp
TENSHIN_DISC="/path/to/Panzer Dragoon Orta (USA).xiso.iso" platform/android/build_apk.sh
```

**Nintendo Switch NRO** (Docker + `devkitpro/devkita64:latest` + Turbo Switch Vulkan / Mesa 26.2.3 NVK):

```bash
./platform/switch/build_switch_docker.sh dist
```

See [docs/android.md](docs/android.md) and [docs/nintendo-switch.md](docs/nintendo-switch.md) for installation details.

### Custom Assets & HD Texture Packs (1080p / 2K / 4K)

ReplicantDragoon supports full **1080p (2×)**, **2K (4×)**, and **4K (8×)** custom texture packs across **Windows (D3D11/Vulkan)**, **macOS (Metal)**, **Linux (Vulkan)**, and **Android (Vulkan)** with hardware anisotropic filtering and zero copyrighted assets in Git:

```bash
# 1. Dump unique game textures as lossless 32-bit RGBA PNGs while playing
./run_game.sh --dump-textures --dump-textures-dir private/texture-packs/dump

# 2. Generate 1080p, 2K, and 4K HD packs in parallel (DDS with pre-baked mipmaps)
python3 tools/build_texture_pack.py \
  --input private/texture-packs/dump \
  --output private/play-disc/custom_textures \
  --tiers 1080p,2k,4k --format dds --upscaler hq --jobs 16

# 3. Launch at 1080p, 2K, or 4K (or auto-select from <disc>/custom_textures/)
./run_game.sh --widescreen 16:9 --scale 4 --texture-tier 4k --anisotropy 16
```

See [docs/custom-textures.md](docs/custom-textures.md) for the full guide (canonical hashing, DDS/PTEX/PNG formats, direct `TXRB` extraction, Real-ESRGAN integration, and Android setup).

### Run the Verification Suite (Zero Game Files Needed)

```bash
python3 -m unittest discover -s tools -p "test_*.py" -v
cmake -S recomp-runtime -B build/recomp-runtime -G Ninja -DCMAKE_BUILD_TYPE=Release -DRECOMP_PDO_USA=ON
cmake --build build/recomp-runtime --parallel
ctest --test-dir build/recomp-runtime --output-on-failure
```

---

## Runtime Tuning Options

| Variable | Default | Description |
|---|---|---|
| `RECOMP_D3D_SCALE` | `2` | Internal resolution multiplier (`1`–`8`; `2` = 960p/1280×960, `3` = 1440p, `4` = 4K). |
| `RECOMP_D3D_MSAA` | `1` | Hardware MSAA sample count (`1`, `2`, `4`, `8`), validated against host Metal/Vulkan/D3D11 limits. |
| `RECOMP_D3D_WIDESCREEN` | `16:9` | Aspect ratio (`4:3`, `16:9`, `16:10`, or custom `W:H`) with true 3D frustum expansion. |
| `RECOMP_VK_DEPTH_FORMAT` | `auto` | `auto` selects `D24_UNORM_S8_UINT` on Adreno/Freedreno UBWC/LRZ and `D32_FLOAT_S8_UINT` on Metal/desktop. |
| `RECOMP_VK_SIMPLE_WATER` | `0` | Set `1` to simplify heavy water shader passes on mobile Adreno 6xx GPUs. |
| `REPLICANTDRAGOON_SHADER_CACHE` | `~/.cache/replicantdragoon/spirv-cache` | Persistent on-disk SPIR-V, `pipelines_v7.bin`, and `vk_pipeline_cache.bin` directory (`REPLICANTDRAGOON_DISABLE_SHADER_CACHE=1` to disable). |
| `RECOMP_SKIP_PRECOMPILE` | `0` | Set `1` to bypass the pre-game parallel shader/pipeline precompiler (by default, cached shaders are automatically skipped). |
| `PROJECTTENSHIN_PIN_PERF` | `1` | Pins guest execution to Prime/Gold/P-cores on hybrid CPUs while leaving GPU/audio workers unpinned. |
| `RECOMP_FULLSCREEN` | `0` | Set `1` to launch directly in fullscreen mode. |
| `RECOMP_CUSTOM_TEXTURES` | `<disc>/custom_textures` | Root directory for custom HD texture packs (`1080p/`, `2k/`, `4k/`). |
| `RECOMP_TEXTURE_TIER` | `auto` | Custom texture pack tier: `auto`, `1080p`, `2k`, `4k`, or `off`. |
| `RECOMP_ANISOTROPY` | `8` *(when active)* | Hardware anisotropic filtering level (`1`–`16`). |
| `RECOMP_DUMP_TEXTURES` | `0` | Set `1` to dump unique decoded mip-0 game textures to PNG (`RECOMP_DUMP_TEXTURES_DIR`). |
| `RECOMP_PERF_COUNTER` | `0` | Set `1` to log per-second FPS, average/worst frame time, and draw calls to `stderr`. |

---

## Default Controls

| Action | Gamepad (Xbox / DualSense / Switch Pro) | Keyboard |
|---|---|---|
| **Fly / Aim Reticle** | Left Stick / D-Pad | Arrow Keys / WASD |
| **Vulcan Shot / Hold Lock-On Laser** | A / X | Z / J |
| **Morph Dragon Form (Base / Heavy / Glide)** | Y / B | X / K |
| **Glide Boost (Accelerate)** | RT / RB | E / Right Shift |
| **Brake (Decelerate)** | LT / LB | Q / Left Shift |
| **Camera Turn Left / Right (90°)** | LB / RB (or L / R) | [ / ] |
| **Berserk Attack** | Back + A / R3 | Space |
| **Pause / Menu** | Start | Enter |

---

## Attribution & Licence

- Static x86→C lifter & shared Xbox runtime foundation: **[NoRain211/xboxrecomp](https://github.com/NoRain211/xboxrecomp)** and **[DanimanX/ProjectTenshin](https://github.com/DanimanX/ProjectTenshin)**.
- Author: **Daniel Rojas ([DanimanX](https://github.com/DanimanX))** — [Support on PayPal](https://paypal.me/DanimanX?locale.x=en_US&country.x=CL).
- Licence: **[GPL-3.0-or-later](LICENSE)** (see [NOTICE](NOTICE)). Third-party dependencies (SDL3, Dear ImGui, miniupnpc, SMAA) retain their respective licences.
- This project distributes **no copyrighted game files**; users supply their own legal *Panzer Dragoon Orta* disc.
