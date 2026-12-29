# Linux ARM64 Snapdragon + Freedreno (Turnip) Guide

<p align="center">
  <img src="../assets/dragoon_hd1080p_combat.gif" alt="ReplicantDragoon — Panzer Dragoon Orta Episode 1 gameplay with 1080p HD Texture Pack on Snapdragon/Vulkan" width="576" />
</p>

ReplicantDragoon applies the complete **ProjectTenshin** Snapdragon + Adreno TBDR Vulkan optimization suite to *Panzer Dragoon Orta*:

- **Parallel Pre-Game Shader & Pipeline Precompiler**: Compiles all missing shaders across multi-core worker threads before gameplay begins (automatically skipping cached `.ptspv` files) and warms driver ISA into persistent `VkPipelineCache` (`vk_pipeline_cache.bin`).
- **Async Vulkan Render Thread**: Decouples guest x86-lifted execution from Vulkan command buffer submission and `vkQueuePresentKHR`.
- **Recycled `DrawSegment` Pool**: Zero per-frame heap churn during heavy particle/laser barrages.
- **Lock-Free 32-Entry L1 Pipeline & Texture Caches**: Eliminates mutex contention and redundant state lookups on Adreno.
- **Async `UploadTexture`, `Gamma`, and `CopyBackbuffer` + 3-Frame Pipeline**: Keeps the Adreno GPU saturated without stalling the CPU.
- **TBDR Clear + Flush Merge**: Avoids redundant tile-memory loads/stores on Qualcomm Adreno 6xx/7xx.
- **Adreno-Native `D24_UNORM_S8_UINT` UBWC/LRZ Depth Selection**: Automatically chosen via `RECOMP_VK_DEPTH_FORMAT=auto`.
- **Persistent On-Disk SPIR-V Shader Cache (`shaderc -O`)**: Eliminates runtime shader stutter after first launch (`~/.cache/replicantdragoon/spirv-cache`).
- **32-Sample Fast Texture Hash & NEON `index_range`**: Accelerated AArch64 geometry and texture dirty-checking.
- **DXT1/3/5 Software Fallback**: Automatic fallback when running on mobile GPUs without hardware BCn support (e.g. Mali / MediaTek).
- **Snapdragon Tri-Cluster Thread Pinning**: Pins guest fiber execution to Prime/Gold cores while leaving Mesa Turnip & SDL3 Audio workers unpinned.

## Recommended Environment Profiles

| SoC / GPU | Settings |
|---|---|
| **Snapdragon 865 / 870 (Adreno 650)** | `RECOMP_D3D_SCALE=2 RECOMP_VK_DEPTH_FORMAT=d24s8 RECOMP_VK_SIMPLE_WATER=1` |
| **Snapdragon 8 Gen 2 / G3x Gen 2 (Adreno 740 / A32)** | `RECOMP_D3D_SCALE=3 RECOMP_D3D_MSAA=2 RECOMP_VK_DEPTH_FORMAT=d24s8` |
| **Snapdragon 845 / 855 (Adreno 630 / 640)** | `RECOMP_D3D_SCALE=1 RECOMP_VK_SIMPLE_WATER=1` |
