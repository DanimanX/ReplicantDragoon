# ReplicantDragoon — Android (arm64-v8a, SDL3 + Vulkan)

<p align="center">
  <img src="../assets/dragoon_hd1080p_combat.gif" alt="ReplicantDragoon — Panzer Dragoon Orta Episode 1 gameplay with 1080p HD Texture Pack at locked 60 FPS" width="576" />
</p>

This guide covers the **Android arm64-v8a** port of **ReplicantDragoon**,
modeled on [ProjectGauntlet](https://github.com/DanimanX/ProjectGauntlet)'s
Gradle / SDL3 Android packaging and tailored for *Panzer Dragoon Orta*'s
AArch64 static recompilation runtime.

## What is included

- **Gradle + Android NDK 27 (`arm64-v8a`) project** under
  `platform/android/` (`org.danimanx.replicantdragoon`, `minSdk = 26`,
  `compileSdk = 36`, `targetSdk = 36`).
- **SDL3 3.4.12 (`libSDL3.so`) + Dear ImGui 1.91.9 + SDL3 GPU Vulkan**
  with a persistent **`VkPipelineCache`** (`vk_pipeline_cache.bin`) and
  **pre-game parallel shader/pipeline precompilation** (with live progress UI
  and automatic skip of already-cached SPIR-V shaders).
- **`ProjectTenshinActivity`** (`SDLActivity` subclass): immersive sticky
  fullscreen, display-cutout support, keep-screen-on, and a native Android
  **Storage Access Framework (`ACTION_OPEN_DOCUMENT_TREE`)** disc folder
  importer with progress dialog.
- **Toggleable Xbox touch controller overlay**
  (`platform/android/touch_pad.cpp`): texture-cached 8-way rolling D-pad /
  stick, diamond `X`, `Y`, `B`, `A` buttons, `LB`/`RB`/`LT`/`RT`,
  `BACK`/`START`/`MENU` pills, and 2-finger menu toggle.
- **Snapdragon / Adreno optimizations**: Bionic `sched_setaffinity`
  Prime/Gold cluster pinning (`platform/linux/thread_affinity.h`),
  Android ADPF 60 FPS performance hints, `D24_UNORM_S8_UINT` UBWC/LRZ depth,
  and persistent SPIR-V + `VkPipelineCache` storage (`platform/linux/vulkan_freedreno.h`).

## ROM-free release APK vs. local BYOD AOT APK

Zero copyrighted Xbox binaries, game assets, or ROM-derived compiled code
ever enter CI or GitHub Releases.

1. **ROM-free release APK (`ReplicantDragoon-*-android-arm64.apk`)**:
   install directly on any Android 8.0+ (`arm64-v8a`) phone, tablet, or
   Snapdragon handheld (Odin 2, Retroid Pocket 5, AYANEO Pocket S, etc.)
   to run the live Vulkan hardware probe, execute the full embedded AArch64
   runtime self-test suite (`fiber_switch_arm64.S`, portable math, D3D8,
   DirectSound, ADPCM, kernel), preview the Xbox touch pad, configure
   settings, and import your *Panzer Dragoon Orta* disc folder via Android SAF.
2. **Personal BYOD AOT APK**: build locally with your own legally obtained
   *Panzer Dragoon Orta* (USA) Xbox ISO:

```bash
git submodule update --init tools/xboxrecomp
TENSHIN_DISC=/path/to/doa3.iso platform/android/build_apk.sh
adb install -r dist/ProjectTenshin-1.2.0-android-arm64.apk
```

## Prerequisites for local builds

- JDK 17 (Temurin or OpenJDK)
- Android SDK with `platforms;android-36`, `build-tools;36.0.0`,
  `ndk;27.0.12077973`, `cmake;3.22.1`
- `curl`, `tar`, `python3` (plus `capstone==5.0.7` when using `TENSHIN_DISC`)
