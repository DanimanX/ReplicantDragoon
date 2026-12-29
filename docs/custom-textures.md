# Custom Assets & HD Texture Packs (1080p / 2K / 4K)

<p align="center">
  <img src="../assets/dragoon_hd1080p_combat.gif" alt="ReplicantDragoon — Panzer Dragoon Orta Episode 1 aerial combat running with the 1080p HD Texture Pack at locked 60 FPS" width="600" />
</p>

ReplicantDragoon includes a cross-platform **Custom Assets & HD Texture Pack Engine** that works identically across **Windows (Direct3D 11 & Vulkan)**, **macOS (Metal)**, **Linux x86\_64 / ARM64 (Vulkan)**, and **Android (Vulkan)**.

> **BYOD / Custody Notice:** ReplicantDragoon does **not** ship copyrighted game textures or derived HD texture packs in Git or releases. You dump and upscale textures locally from your own legal copy of *Panzer Dragoon Orta* (USA, Title ID `0x53450007`), or install community-made replacement packs using the canonical hash layout below.

---

## Resolution Tiers

Packs are organized into resolution tiers inside a single pack directory (default: `<disc>/custom_textures/`):

```text
custom_textures/
├── 1080p/   # 2× upscale (capped at 1024 px) — ideal for handhelds, Android & 1080p
├── 2k/      # 4× upscale (capped at 2048 px) — ideal for 1440p / QHD displays
└── 4k/      # 8× upscale (capped at 4096 px) — ultra-sharp 4K desktop visuals
```

### Automatic & Explicit Tier Selection

Control the active tier with `--texture-tier <tier>` or `RECOMP_TEXTURE_TIER=<tier>`:

| Tier | Search Order (Layered Fallback) | Default Auto Selection |
| :--- | :--- | :--- |
| `auto` | Picks `4k` (`scale >= 4`), `2k` (`scale >= 3`), or `1080p` (`scale <= 2`) | Default |
| `1080p` | `1080p/` → pack root | `RECOMP_D3D_SCALE=1..2` |
| `2k` | `2k/` → `1080p/` → pack root | `RECOMP_D3D_SCALE=3` |
| `4k` | `4k/` → `2k/` → `1080p/` → pack root | `RECOMP_D3D_SCALE>=4` |
| `off` | Disables custom texture replacement | — |

If a texture is missing from `4k/`, the engine automatically falls back to `2k/`, `1080p/`, the pack root, and finally the original Xbox texture.

---

## Supported Replacement Formats

When multiple formats exist for the same texture hash, the engine prefers the fastest GPU-native format first:

1. **`.dds`** *(Recommended for 2K/4K)* — DirectX Draw Surface supporting `BC1` (DXT1), `BC2` (DXT3), `BC3` (DXT5), `BC7`, `BGRA8`, and `RGBA8` with optional pre-baked mipmap chains. Reduces 4K VRAM usage by **4×** (`16 MB` vs `64 MB` for a `4096×4096` texture) and loads in sub-millisecond time. On mobile GPUs without hardware BCn support (e.g., Mali), BC1/BC2/BC3 are decoded automatically in software.
2. **`.ptex`** — Zero-overhead native binary container (`BGRA8`/`RGBA8`/`BC1`/`BC2`/`BC3`/`BC7` + pre-baked Lanczos mipmaps).
3. **`.png`** *(Easiest to author/edit)* — Standard 32-bit RGBA PNG. Hardware mipmaps are generated automatically on the GPU (`SDL_GenerateMipmapsForGPUTexture` / `ID3D11DeviceContext::GenerateMips`) on upload.

### Hardware Anisotropic Filtering

When a custom texture pack is active, hardware anisotropic filtering automatically defaults to **`8×`** (overridable via `--anisotropy 1|2|4|8|16` or `RECOMP_ANISOTROPY=1..16`) so angled canyon walls, ground planes, and dragon wings stay razor-sharp at 1080p, 2K, and 4K.

---

## Canonical Filename & Content Hash

Every texture is identified by a deterministic **64-bit FNV-1a content hash** computed over the canonical mip-0 guest texture payload (plus the 1024-byte palette for `P8` palettized textures):

```text
<fmt2>_<width>x<height>_<hash16>.<ext>
```

Example: `0c_256x256_a1b2c3d4e5f60718.dds` (a `256×256` DXT1 texture).

The hash is **100% identical** across Windows, macOS, Linux, Android, Switch, and the offline Python generator (`tools/build_texture_pack.py`), so packs built once work everywhere.

---

## Workflow 1: Dump Live Game Textures & Build 1080p / 2K / 4K Packs

### Step 1 — Dump textures while playing

```bash
python3 tools/run_game.py --dump-textures --dump-textures-dir private/texture-packs/dump
```

Or pass directly to the runner binary:

```bash
./build/recomp-program/recomp_program_runner \
  --xbe private/play-disc/default.xbe \
  --dump-textures-dir private/texture-packs/dump
```

Each unique texture seen on screen is saved once as a lossless 32-bit RGBA PNG (preserving full alpha) alongside `dump_manifest.jsonl`.

### Step 2 — Generate 1080p, 2K, and 4K HD packs

Use the built-in multi-core generator [`tools/build_texture_pack.py`](../tools/build_texture_pack.py):

```bash
# Generate all three tiers (1080p, 2k, 4k) in DDS (BC3 + pre-baked mipmaps)
python3 tools/build_texture_pack.py \
  --input private/texture-packs/dump \
  --output private/play-disc/custom_textures \
  --tiers 1080p,2k,4k \
  --format dds \
  --upscaler hq \
  --jobs 16
```

Options:
- `--tiers 1080p,2k,4k` (or `all`) — choose which resolution tiers to build.
- `--format dds|ptex|png` — choose output container (`dds` requires ImageMagick `magick` for BC3/DXT5 encoding and falls back cleanly to uncompressed mipmapped BGRA8 DDS if absent).
- `--upscaler auto|hq|realesrgan|lanczos`:
  - `hq` (default built-in): alpha-bleed inpainting (eliminates dark/white cutout fringes), boundary-aware DXT 4×4 deblocking, progressive 2× multi-stage Lanczos3 super-resolution, and gradient-weighted edge sharpening.
  - `realesrgan`: automatically invokes `realesrgan-ncnn-vulkan` if installed on `PATH` for neural 4× upscaling.
- `--disc private/play-disc` — alternatively extract and upscale raw `TXRB` (`.txb`) texture archives directly from your extracted legal disc without needing to visit every stage first.
- `--skip-existing` (default) / `--overwrite` — incremental builds skip already-generated textures.

### Step 3 — Launch with your HD Texture Pack

If you placed the pack at `<disc>/custom_textures/`, it loads **automatically** on every platform! Or specify an explicit folder and tier:

```bash
# 1080p HD Pack
python3 tools/run_game.py --scale 2 --texture-pack private/texture-packs/pdo-hd --texture-tier 1080p

# 2K HD Pack
python3 tools/run_game.py --scale 3 --texture-pack private/texture-packs/pdo-hd --texture-tier 2k

# 4K HD Pack with 16x Anisotropic Filtering
python3 tools/run_game.py --scale 4 --texture-pack private/texture-packs/pdo-hd --texture-tier 4k --anisotropy 16
```

---

## Android Setup

1. Generate the `1080p` (recommended for 60 FPS on mobile GPUs) or `2k` pack in `.dds` or `.ptex` format on your PC.
2. Copy the `custom_textures/` folder into your imported Panzer Dragoon Orta disc directory on the device:
   ```bash
   adb push private/texture-packs/pdo-hd/1080p \
     /sdcard/Android/data/com.projecttenshin.android/files/disc/custom_textures/1080p
   ```
3. In the Android launcher **SETTINGS** tab, set **HD TEXTURE PACK TIER** to `auto`, `1080p`, `2k`, `4k`, or `off`.

---

## Verified Local Benchmarks (Episode 1 — 88 Unique Textures)

Measured locally on Intel Raptor Lake-P (20 threads) + Intel Iris Xe Vulkan (`RECOMP_D3D_WIDESCREEN=16:9`, DDS BC3 + pre-baked mipmaps):

| Tier | Resolution Scale | Output Resolution | Pack Size (88 DDS) | Anisotropic Filtering | Result |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `1080p` | `2×` | `1707×960` | `41 MB` | `8×` | **60.00 FPS locked** · `91/91` loads (`0` failed) |
| `2k` | `3×` | `2560×1440` | `164 MB` | `16×` | **60.00 FPS locked** · `91/91` loads (`0` failed) |
| `4k` | `4×` | `3414×1920` | `652 MB` | `16×` | **60.00 FPS locked** · `88/88` loads (`0` failed) |

---

## Environment Variables & CLI Reference

| CLI Flag | Environment Variable | Values / Default |
| :--- | :--- | :--- |
| `--texture-pack <dir>` | `RECOMP_CUSTOM_TEXTURES` | Pack root (default: `<RECOMP_DISC_DIR>/custom_textures`) |
| `--texture-tier <tier>` | `RECOMP_TEXTURE_TIER` | `auto` (default), `1080p`, `2k`, `4k`, `off` |
| `--dump-textures` | `RECOMP_DUMP_TEXTURES` | `0` (default) or `1` |
| `--dump-textures-dir <dir>` | `RECOMP_DUMP_TEXTURES_DIR` | Dump output folder (default: `<RECOMP_DISC_DIR>/dump_textures`) |
| `--anisotropy <n>` | `RECOMP_ANISOTROPY` | `1`..`16` (default: `8` when custom pack active, `1` otherwise) |
