// SPDX-License-Identifier: GPL-3.0-or-later
#include "custom_textures.h"
#include "d3d_texture_model.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

int failures = 0;

void expect(const char *label, bool cond)
{
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", label);
        ++failures;
    }
}

void writeLe32(std::vector<uint8_t> &buf, size_t off, uint32_t v)
{
    buf[off + 0] = static_cast<uint8_t>(v & 0xffu);
    buf[off + 1] = static_cast<uint8_t>((v >> 8u) & 0xffu);
    buf[off + 2] = static_cast<uint8_t>((v >> 16u) & 0xffu);
    buf[off + 3] = static_cast<uint8_t>((v >> 24u) & 0xffu);
}

std::vector<uint8_t> makeSyntheticPtex(uint32_t w, uint32_t h, uint32_t mips, uint8_t b, uint8_t g, uint8_t r, uint8_t a)
{
    size_t payload = 0u;
    uint32_t cw = w, ch = h;
    for (uint32_t i = 0u; i < mips; ++i) {
        payload += static_cast<size_t>(cw) * ch * 4u;
        cw = cw > 1u ? cw / 2u : 1u;
        ch = ch > 1u ? ch / 2u : 1u;
    }
    std::vector<uint8_t> buf(24u + payload, 0u);
    std::memcpy(buf.data(), "PTEX", 4u);
    writeLe32(buf, 4u, 1u);
    writeLe32(buf, 8u, 0u); // BGRA8
    writeLe32(buf, 12u, w);
    writeLe32(buf, 16u, h);
    writeLe32(buf, 20u, mips);
    for (size_t i = 24u; i < buf.size(); i += 4u) {
        buf[i + 0] = b;
        buf[i + 1] = g;
        buf[i + 2] = r;
        buf[i + 3] = a;
    }
    return buf;
}

std::vector<uint8_t> makeSyntheticDdsDxt5(uint32_t w, uint32_t h, uint32_t mips)
{
    size_t payload = 0u;
    uint32_t cw = w, ch = h;
    for (uint32_t i = 0u; i < mips; ++i) {
        payload += static_cast<size_t>((cw + 3u) / 4u) * ((ch + 3u) / 4u) * 16u;
        cw = cw > 1u ? cw / 2u : 1u;
        ch = ch > 1u ? ch / 2u : 1u;
    }
    std::vector<uint8_t> buf(128u + payload, 0u);
    std::memcpy(buf.data(), "DDS ", 4u);
    writeLe32(buf, 4u, 124u);
    writeLe32(buf, 12u, h);
    writeLe32(buf, 16u, w);
    writeLe32(buf, 28u, mips);
    writeLe32(buf, 76u, 32u);
    writeLe32(buf, 80u, 0x04u); // DDPF_FOURCC
    std::memcpy(buf.data() + 84u, "DXT5", 4u);
    for (size_t i = 128u; i < buf.size(); ++i) buf[i] = static_cast<uint8_t>((i * 37u) & 0xffu);
    return buf;
}

void setEnvVar(const char *name, const char *value)
{
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

} // namespace

int main()
{
    // 1. Canonical cross-platform hash determinism
    RecompD3dTextureDesc desc{};
    desc.format_byte = RECOMP_D3D_TEXTURE_FORMAT_DXT1;
    desc.width = 4u;
    desc.height = 4u;
    desc.mip_levels = 1u;
    desc.bits_per_pixel = 4u;
    const uint8_t dxt1_block[8] = {0x00, 0xf8, 0x1f, 0x00, 0xaa, 0x55, 0x00, 0xff};
    const uint64_t h1 = recomp_custom_texture_hash(desc, dxt1_block, sizeof(dxt1_block), nullptr, 0u);
    const uint64_t h2 = recomp_custom_texture_hash(desc, dxt1_block, sizeof(dxt1_block), nullptr, 0u);
    expect("hash deterministic", h1 != 0u && h1 == h2);

    // Changing extra mip-1 trailing bytes must NOT change canonical mip-0 hash.
    uint8_t dxt1_with_mip1[16];
    std::memcpy(dxt1_with_mip1, dxt1_block, 8u);
    std::memset(dxt1_with_mip1 + 8u, 0x77, 8u);
    const uint64_t h3 = recomp_custom_texture_hash(desc, dxt1_with_mip1, sizeof(dxt1_with_mip1), nullptr, 0u);
    expect("hash ignores trailing mip1", h3 == h1);

    const std::string stem = recomp_custom_texture_filename_stem(desc, h1);
    expect("filename stem format", stem.size() == 23u && stem.rfind("0c_4x4_", 0u) == 0u);

    // 2. DDS & PTEX parser verification
    {
        auto dds = makeSyntheticDdsDxt5(8u, 8u, 2u);
        RecompCustomTextureImage img{};
        expect("parse DXT5 DDS", recomp_custom_textures_parse_dds(dds.data(), dds.size(), img));
        expect("DDS format BC3", img.format == RecompCustomTextureFormat::BC3);
        expect("DDS dims 8x8 mips=2", img.width == 8u && img.height == 8u && img.mip_levels == 2u);
        expect("DDS payload 80 bytes", img.pixels.size() == 80u);
    }
    {
        auto ptex = makeSyntheticPtex(16u, 16u, 2u, 0x10u, 0x20u, 0xfeu, 0xffu);
        RecompCustomTextureImage img{};
        expect("parse PTEX", recomp_custom_textures_parse_ptex(ptex.data(), ptex.size(), img));
        expect("PTEX format BGRA8", img.format == RecompCustomTextureFormat::BGRA8);
        expect("PTEX dims 16x16 mips=2", img.width == 16u && img.height == 16u && img.mip_levels == 2u);
        expect("PTEX pixel match", img.pixels[0] == 0x10u && img.pixels[2] == 0xfeu);
    }

    // 3. Tiered directory scanning (1080p / 2k / 4k) + fallback + PNG dumping
    const auto tmp = std::filesystem::temp_directory_path() / "recomp_custom_tex_unit_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
    std::filesystem::create_directories(tmp / "1080p", ec);
    std::filesystem::create_directories(tmp / "2k", ec);
    std::filesystem::create_directories(tmp / "4k", ec);

    // Put 8x8 in 1080p, 16x16 in 2k, 32x32 in 4k for hash h1!
    {
        auto p1 = makeSyntheticPtex(8u, 8u, 1u, 1, 2, 3, 255);
        auto p2 = makeSyntheticPtex(16u, 16u, 1u, 4, 5, 6, 255);
        auto p4 = makeSyntheticPtex(32u, 32u, 1u, 7, 8, 9, 255);
        std::ofstream(tmp / "1080p" / (stem + ".ptex"), std::ios::binary).write(reinterpret_cast<const char *>(p1.data()), p1.size());
        std::ofstream(tmp / "2k" / (stem + ".ptex"), std::ios::binary).write(reinterpret_cast<const char *>(p2.data()), p2.size());
        std::ofstream(tmp / "4k" / (stem + ".ptex"), std::ios::binary).write(reinterpret_cast<const char *>(p4.data()), p4.size());
    }

    setEnvVar("RECOMP_CUSTOM_TEXTURES", tmp.string().c_str());
    setEnvVar("RECOMP_DUMP_TEXTURES", "1");
    setEnvVar("RECOMP_DUMP_TEXTURES_DIR", (tmp / "dump").string().c_str());

    // Tier 1080p
    setEnvVar("RECOMP_TEXTURE_TIER", "1080p");
    recomp_custom_textures_init(2.0f);
    expect("1080p active", recomp_custom_textures_active() && recomp_custom_textures_indexed_count() == 1u);
    {
        RecompCustomTextureImage img{};
        expect("1080p load", recomp_custom_textures_load(h1, img) && img.width == 8u && img.pixels[0] == 1u);
    }
    recomp_custom_textures_shutdown();

    // Tier 2k
    setEnvVar("RECOMP_TEXTURE_TIER", "2k");
    recomp_custom_textures_init(3.0f);
    {
        RecompCustomTextureImage img{};
        expect("2k load", recomp_custom_textures_load(h1, img) && img.width == 16u && img.pixels[0] == 4u);
    }
    recomp_custom_textures_shutdown();

    // Tier 4k + PNG dump
    setEnvVar("RECOMP_TEXTURE_TIER", "4k");
    recomp_custom_textures_init(4.0f);
    {
        RecompCustomTextureImage img{};
        expect("4k load", recomp_custom_textures_load(h1, img) && img.width == 32u && img.pixels[0] == 7u);
        uint8_t bgra[4 * 4 * 4];
        std::memset(bgra, 0xab, sizeof(bgra));
        expect("dump PNG", recomp_custom_textures_dump_bgra8(desc, h1, bgra, 4u, 4u));
        expect("dump PNG file exists", std::filesystem::exists(tmp / "dump" / (stem + ".png"), ec));
        expect("dump PNG dedup skips second write", !recomp_custom_textures_dump_bgra8(desc, h1, bgra, 4u, 4u));
    }
    recomp_custom_textures_shutdown();

    // Tier off disables pack cleanly
    setEnvVar("RECOMP_TEXTURE_TIER", "off");
    setEnvVar("RECOMP_DUMP_TEXTURES", "0");
    recomp_custom_textures_init(2.0f);
    expect("tier off disables pack", !recomp_custom_textures_active());
    recomp_custom_textures_shutdown();

    std::filesystem::remove_all(tmp, ec);

    if (failures == 0) {
        std::printf("All custom texture tests passed! (canonical hash=0x%016llx)\n",
                    static_cast<unsigned long long>(h1));
        return 0;
    }
    return 1;
}
