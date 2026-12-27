# ReplicantDragoon — Agent & Contributor Rules

## Goal

Maintain a clean, ROM-free static recompilation and native multi-platform port
of **Panzer Dragoon Orta** (Original Xbox, USA, Title ID `0x53450007`, XDK 4928)
across **Windows x64**, **macOS ARM64 (Metal)**, **Linux x86_64**, and
**Linux ARM64 (Snapdragon Freedreno/Turnip)**.

## Custody & BYOD Boundary

- **Zero copyrighted game data** (`*.iso`, `*.xiso`, `*.xbe`, `*.mdb`, `*.txb`,
  `*.pwv`, `*.sfd`, `*.wma`, `*.wav`, or lifted `recomp_XXXX.c` chunks) may ever
  enter Git or any GitHub Release archive.
- All user-owned disc extractions, saves (`.recomp-storage`), and lifted C
  sources live strictly under `private/` (ignored by `.gitignore`).

## Architecture

- Static x86→C lifting is performed by the `tools/xboxrecomp` submodule using
  the authenticated recipe in `tools/pdo-usa/` (`functions.json.gz`,
  `manual_functions.json`, `seed_functions.json`).
- Native execution runs on `recomp-runtime/` with `RECOMP_PDO_USA=ON`
  (`program_forwards_pdo.c`) and inherits ProjectTenshin's full optimization
  stack (async render thread, recycled `DrawSegment` pool, lock-free L1 caches,
  persistent SPIR-V cache, NEON `index_range`, TBDR Clear+Flush merge, hybrid
  CPU affinity).

## Verification Checks

Run before committing or tagging a release:

```bash
python3 -m unittest discover -s tools -p "test_*.py" -v
cmake -S recomp-runtime -B build/recomp-runtime -G Ninja -DCMAKE_BUILD_TYPE=Release -DRECOMP_PDO_USA=ON
cmake --build build/recomp-runtime --parallel
./build/recomp-runtime/recomp_runtime_test
./build/recomp-runtime/recomp_freedreno_vulkan_test
./build/recomp-runtime/dragoon_vk_probe --headless
```
