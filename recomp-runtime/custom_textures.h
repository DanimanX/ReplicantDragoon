// SPDX-License-Identifier: GPL-3.0-or-later
// ReplicantDragoon — Cross-platform Custom HD Texture Pack & Dump Engine.
//
// Supports 1080p (2x), 2K (4x), and 4K (4x-8x) custom replacement textures in
// PNG, DDS (BC1/BC2/BC3/BC7/BGRA8/RGBA8 with optional pre-baked mipmaps), and
// PTEX binary container formats across Vulkan, Metal, Direct3D 11, and Android.
#ifndef REPLICANTDRAGOON_CUSTOM_TEXTURES_H
#define REPLICANTDRAGOON_CUSTOM_TEXTURES_H

#include "d3d_presenter.h"

#include <cstdint>
#include <string>
#include <vector>

enum class RecompCustomTextureFormat : uint32_t {
    BGRA8 = 0u,
    RGBA8 = 1u,
    BC1   = 2u,
    BC2   = 3u,
    BC3   = 4u,
    BC7   = 5u,
};

struct RecompCustomTextureImage {
    RecompCustomTextureFormat format = RecompCustomTextureFormat::BGRA8;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t mip_levels = 1u;
    std::vector<uint8_t> pixels; // Contiguous mip chain (mip 0 .. mip_levels-1)
};

// Canonical 64-bit FNV-1a content hash of mip-0 guest texture data (plus
// palette for P8). Identical across Windows, macOS, Linux, Android, Switch,
// and offline Python pack tools.
uint64_t recomp_custom_texture_hash(
    const RecompD3dTextureDesc &desc,
    const void *texture_bytes,
    uint32_t texture_byte_count,
    const void *palette_bytes,
    uint32_t palette_byte_count);

// Format canonical filename stem: "<fmt2>_<w>x<h>_<hash16>" (e.g. "0c_256x256_a1b2c3d4e5f60718").
std::string recomp_custom_texture_filename_stem(
    const RecompD3dTextureDesc &desc, uint64_t content_hash);

// Initialize pack index & dump settings from environment variables:
//   RECOMP_CUSTOM_TEXTURES    - root folder (defaults to <RECOMP_DISC_DIR>/custom_textures)
//   RECOMP_TEXTURE_TIER       - auto | off | 1080p | 2k | 4k (default: auto)
//   RECOMP_DUMP_TEXTURES      - 1 to enable dumping unique decoded mip-0 PNGs
//   RECOMP_DUMP_TEXTURES_DIR  - override dump output folder
//   RECOMP_ANISOTROPY         - 1..16 (default: 8 when custom textures active, 1 otherwise)
void recomp_custom_textures_init(float render_scale);
void recomp_custom_textures_shutdown();

bool recomp_custom_textures_active();
bool recomp_custom_textures_dump_enabled();
uint32_t recomp_custom_textures_indexed_count();
const char *recomp_custom_textures_active_tier();
float recomp_custom_textures_anisotropy();

// Fast O(1) index lookup; loads and decodes the replacement image on hit.
// Supports .dds (BC1/BC2/BC3/BC7/BGRA8/RGBA8), .ptex, and .png.
bool recomp_custom_textures_load(uint64_t content_hash, RecompCustomTextureImage &out);

// Parse a DDS or PTEX image directly from raw bytes (also used by unit tests).
bool recomp_custom_textures_parse_dds(const uint8_t *data, size_t size, RecompCustomTextureImage &out);
bool recomp_custom_textures_parse_ptex(const uint8_t *data, size_t size, RecompCustomTextureImage &out);

// Dump decoded mip-0 BGRA8 pixels to a 32-bit RGBA PNG (preserving full alpha)
// at most once per content_hash. Thread-safe.
bool recomp_custom_textures_dump_bgra8(
    const RecompD3dTextureDesc &desc,
    uint64_t content_hash,
    const uint8_t *bgra,
    uint32_t width,
    uint32_t height);

// Pure C++ zero-dependency 32-bit RGBA PNG writer (takes BGRA8 input).
bool recomp_custom_textures_write_png_bgra8(
    const char *path, const uint8_t *bgra, uint32_t width, uint32_t height);

#endif
