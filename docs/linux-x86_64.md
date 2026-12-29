# Linux x86_64 Vulkan Guide

<p align="center">
  <img src="../assets/dragoon_hd1080p_combat.gif" alt="ReplicantDragoon — Panzer Dragoon Orta Episode 1 gameplay with 1080p HD Texture Pack on Linux Vulkan" width="576" />
</p>

ReplicantDragoon supports **Linux x86_64** desktops, laptops, and handhelds (Steam Deck, ROG Ally, Legion Go, MSI Claw) through **SDL3 GPU Vulkan** (Mesa RADV, Mesa Intel ANV, or NVIDIA proprietary Vulkan 1.3).

## Prerequisites (Ubuntu / Debian)

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake ninja-build pkg-config python3 \
  mesa-vulkan-drivers libvulkan1 libshaderc-dev libsdl3-dev
```

*(If your distribution does not package SDL3 yet, CMake automatically fetches and builds the pinned SDL3 release when `-DRECOMP_FETCH_SDL3=ON` is set.)*

## Hybrid CPU Affinity & Vulkan Tuning

ReplicantDragoon inherits ProjectTenshin's hybrid-CPU scheduler (`platform/linux/thread_affinity.h`), which reads `/sys/devices/system/cpu/online` and classifies P-cores vs. E-cores (or dual-CCD Zen 4c cores) via `cpuinfo_max_freq`:
- Guest x86-lifted execution + cooperative fibers are pinned to the highest-frequency performance cluster (`REPLICANTDRAGOON_PIN_PERF=1`).
- SDL3 Audio and Vulkan driver worker threads remain unpinned across all online cores.

## Build & Run (BYOD)

```bash
git submodule update --init tools/xboxrecomp
./build_game.sh "/path/to/Panzer Dragoon Orta (USA).xiso.iso"
./run_game.sh --widescreen 16:9 --scale 2 --fullscreen
```
