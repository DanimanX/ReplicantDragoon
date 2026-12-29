// SPDX-License-Identifier: GPL-3.0-or-later
#include "custom_textures.h"
#include "d3d_texture_model.h"

#ifdef RECOMP_CUSTOM_TEXTURES_SDL3
#include <SDL3/SDL.h>
#endif

#if defined(_WIN32) && !defined(RECOMP_CUSTOM_TEXTURES_SDL3)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#endif

#ifdef __ANDROID__
#include <android/log.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace {

constexpr uint32_t kMaxCustomTextureDim = 4096u;
constexpr uint32_t kMaxCustomTextureBytes = 96u * 1024u * 1024u; // 4K RGBA8 + mips

enum class FileKind : uint8_t {
    PNG  = 1u,
    PTEX = 2u,
    DDS  = 3u, // Highest priority (GPU-compressed, pre-baked mips)
};

struct IndexedEntry {
    std::string path;
    FileKind kind = FileKind::PNG;
    uint8_t tier_rank = 0u; // Higher wins
};

struct CustomTextureState {
    std::mutex mutex;
    bool initialized = false;
    bool dump_enabled = false;
    std::string active_tier = "off";
    std::string root_dir;
    std::string dump_dir;
    float anisotropy = 1.0f;
    std::unordered_map<uint64_t, IndexedEntry> index;
    std::unordered_set<uint64_t> dumped_hashes;
    std::atomic<uint64_t> stat_hits{0u};
    std::atomic<uint64_t> stat_loads_ok{0u};
    std::atomic<uint64_t> stat_loads_failed{0u};
    std::atomic<uint64_t> stat_dumped{0u};
};

CustomTextureState &state()
{
    static CustomTextureState s;
    return s;
}

inline uint64_t fnv1aMixBytes(uint64_t h, const uint8_t *data, size_t len)
{
    for (size_t i = 0u; i < len; ++i) {
        h ^= data[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

inline uint64_t fnv1aMixU32(uint64_t h, uint32_t v)
{
    const uint8_t b[4] = {
        static_cast<uint8_t>(v & 0xffu),
        static_cast<uint8_t>((v >> 8u) & 0xffu),
        static_cast<uint8_t>((v >> 16u) & 0xffu),
        static_cast<uint8_t>((v >> 24u) & 0xffu),
    };
    return fnv1aMixBytes(h, b, 4u);
}

inline uint32_t rd32le(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) |
           (static_cast<uint32_t>(p[3]) << 24u);
}

inline bool isHexChar(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool parseHex64(const std::string &s, size_t pos, uint64_t &out)
{
    if (pos + 16u > s.size()) return false;
    uint64_t v = 0u;
    for (size_t i = 0u; i < 16u; ++i) {
        const char c = s[pos + i];
        if (!isHexChar(c)) return false;
        uint64_t nibble = 0u;
        if (c >= '0' && c <= '9') nibble = static_cast<uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') nibble = static_cast<uint64_t>(c - 'a' + 10);
        else nibble = static_cast<uint64_t>(c - 'A' + 10);
        v = (v << 4u) | nibble;
    }
    out = v;
    return true;
}

// Parse "<fmt>_<w>x<h>_<16hex>" OR "<16hex>" from filename stem.
bool extractHashFromStem(const std::string &stem, uint64_t &out_hash)
{
    if (stem.size() == 16u && parseHex64(stem, 0u, out_hash)) {
        return true;
    }
    const size_t sep = stem.rfind('_');
    if (sep != std::string::npos && stem.size() - (sep + 1u) == 16u) {
        return parseHex64(stem, sep + 1u, out_hash);
    }
    return false;
}

std::string toLowerAscii(std::string s)
{
    for (char &c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

void scanDirectoryIntoIndex(const std::filesystem::path &dir, uint8_t tier_rank,
                            std::unordered_map<uint64_t, IndexedEntry> &index)
{
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
        return;
    }
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const auto &p = entry.path();
        const std::string ext = toLowerAscii(p.extension().string());
        FileKind kind{};
        if (ext == ".dds") kind = FileKind::DDS;
        else if (ext == ".ptex") kind = FileKind::PTEX;
        else if (ext == ".png") kind = FileKind::PNG;
        else continue;

        uint64_t hash = 0u;
        if (!extractHashFromStem(p.stem().string(), hash)) continue;

        auto it = index.find(hash);
        if (it == index.end() ||
            tier_rank > it->second.tier_rank ||
            (tier_rank == it->second.tier_rank && static_cast<uint8_t>(kind) > static_cast<uint8_t>(it->second.kind))) {
            index[hash] = IndexedEntry{p.string(), kind, tier_rank};
        }
    }
}

size_t computeMipChainBytes(RecompCustomTextureFormat fmt, uint32_t w, uint32_t h, uint32_t mips)
{
    const bool block = (fmt == RecompCustomTextureFormat::BC1 ||
                        fmt == RecompCustomTextureFormat::BC2 ||
                        fmt == RecompCustomTextureFormat::BC3 ||
                        fmt == RecompCustomTextureFormat::BC7);
    const uint32_t bsz = (fmt == RecompCustomTextureFormat::BC1) ? 8u : 16u;
    size_t total = 0u;
    uint32_t cw = w, ch = h;
    for (uint32_t lvl = 0u; lvl < mips; ++lvl) {
        if (block) {
            total += static_cast<size_t>((cw + 3u) / 4u) * ((ch + 3u) / 4u) * bsz;
        } else {
            total += static_cast<size_t>(cw) * ch * 4u;
        }
        cw = cw > 1u ? cw / 2u : 1u;
        ch = ch > 1u ? ch / 2u : 1u;
    }
    return total;
}

bool readFileBytes(const std::string &path, std::vector<uint8_t> &out)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const std::streamsize sz = in.tellg();
    if (sz <= 0 || static_cast<uint64_t>(sz) > kMaxCustomTextureBytes) return false;
    out.resize(static_cast<size_t>(sz));
    in.seekg(0, std::ios::beg);
    return static_cast<bool>(in.read(reinterpret_cast<char *>(out.data()), sz));
}

bool loadPngFile(const std::string &path, RecompCustomTextureImage &out)
{
#if defined(RECOMP_CUSTOM_TEXTURES_SDL3) && SDL_VERSION_ATLEAST(3, 4, 0)
    SDL_Surface *surf = SDL_LoadPNG(path.c_str());
    if (!surf) return false;
    SDL_Surface *bgra = surf;
    if (surf->format != SDL_PIXELFORMAT_BGRA32) {
        bgra = SDL_ConvertSurface(surf, SDL_PIXELFORMAT_BGRA32);
        SDL_DestroySurface(surf);
        if (!bgra) return false;
    }
    const uint32_t w = static_cast<uint32_t>(bgra->w);
    const uint32_t h = static_cast<uint32_t>(bgra->h);
    if (w == 0u || h == 0u || w > kMaxCustomTextureDim || h > kMaxCustomTextureDim) {
        SDL_DestroySurface(bgra);
        return false;
    }
    out.format = RecompCustomTextureFormat::BGRA8;
    out.width = w;
    out.height = h;
    out.mip_levels = 1u;
    out.pixels.resize(static_cast<size_t>(w) * h * 4u);
    const auto *src = static_cast<const uint8_t *>(bgra->pixels);
    const size_t row_bytes = static_cast<size_t>(w) * 4u;
    for (uint32_t y = 0u; y < h; ++y) {
        std::memcpy(out.pixels.data() + static_cast<size_t>(y) * row_bytes,
                    src + static_cast<size_t>(y) * static_cast<size_t>(bgra->pitch),
                    row_bytes);
    }
    SDL_DestroySurface(bgra);
    return true;
#elif defined(_WIN32)
    // Native Windows WIC PNG decoder for the D3D11 runner (zero external deps).
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool need_uninit = SUCCEEDED(com_hr);
    IWICImagingFactory *factory = nullptr;
    IWICBitmapDecoder *decoder = nullptr;
    IWICBitmapFrameDecode *frame = nullptr;
    IWICFormatConverter *conv = nullptr;
    bool ok = false;

    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring wpath(wlen > 0 ? static_cast<size_t>(wlen) : 1u, L'\0');
    if (wlen > 0) MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);

    if (wlen > 0 &&
        SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->CreateDecoderFromFilename(wpath.c_str(), nullptr, GENERIC_READ,
                                                     WICDecodeMetadataCacheOnDemand, &decoder)) &&
        SUCCEEDED(decoder->GetFrame(0, &frame)) &&
        SUCCEEDED(factory->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                   nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        UINT w = 0u, h = 0u;
        if (SUCCEEDED(conv->GetSize(&w, &h)) && w > 0u && h > 0u &&
            w <= kMaxCustomTextureDim && h <= kMaxCustomTextureDim) {
            out.format = RecompCustomTextureFormat::BGRA8;
            out.width = w;
            out.height = h;
            out.mip_levels = 1u;
            out.pixels.resize(static_cast<size_t>(w) * h * 4u);
            ok = SUCCEEDED(conv->CopyPixels(nullptr, w * 4u,
                                            static_cast<UINT>(out.pixels.size()), out.pixels.data()));
        }
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();
    if (factory) factory->Release();
    if (need_uninit) CoUninitialize();
    return ok;
#else
    (void)path;
    (void)out;
    return false;
#endif
}

// Pure C++ PNG CRC32 & Adler32 for zero-dependency 32-bit RGBA PNG dumping.
uint32_t pngCrc32(const uint8_t *data, size_t len)
{
    static uint32_t table[256]{};
    static bool ready = false;
    if (!ready) {
        for (uint32_t n = 0u; n < 256u; ++n) {
            uint32_t c = n;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xedb88320u ^ (c >> 1u)) : (c >> 1u);
            table[n] = c;
        }
        ready = true;
    }
    uint32_t c = 0xffffffffu;
    for (size_t i = 0u; i < len; ++i) c = table[(c ^ data[i]) & 0xffu] ^ (c >> 8u);
    return c ^ 0xffffffffu;
}

void writeBe32(std::vector<uint8_t> &buf, uint32_t v)
{
    buf.push_back(static_cast<uint8_t>((v >> 24u) & 0xffu));
    buf.push_back(static_cast<uint8_t>((v >> 16u) & 0xffu));
    buf.push_back(static_cast<uint8_t>((v >> 8u) & 0xffu));
    buf.push_back(static_cast<uint8_t>(v & 0xffu));
}

void appendPngChunk(std::vector<uint8_t> &out, const char type[4], const uint8_t *data, size_t len)
{
    writeBe32(out, static_cast<uint32_t>(len));
    const size_t type_pos = out.size();
    out.insert(out.end(), reinterpret_cast<const uint8_t *>(type), reinterpret_cast<const uint8_t *>(type) + 4u);
    if (len > 0u) out.insert(out.end(), data, data + len);
    const uint32_t crc = pngCrc32(out.data() + type_pos, 4u + len);
    writeBe32(out, crc);
}

} // namespace

uint64_t recomp_custom_texture_hash(
    const RecompD3dTextureDesc &desc,
    const void *texture_bytes,
    uint32_t texture_byte_count,
    const void *palette_bytes,
    uint32_t palette_byte_count)
{
    if (!texture_bytes || texture_byte_count == 0u || desc.width == 0u || desc.height == 0u) {
        return 0u;
    }
    uint64_t h = 0xcbf29ce484222325ull;
    h = fnv1aMixU32(h, 0x52445458u); // "RDTX"
    h = fnv1aMixU32(h, desc.format_byte);
    h = fnv1aMixU32(h, desc.width);
    h = fnv1aMixU32(h, desc.height);
    h = fnv1aMixU32(h, desc.linear ? 1u : 0u);

    const auto *src = static_cast<const uint8_t *>(texture_bytes);
    const bool compressed = desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT1 ||
                            desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT3 ||
                            desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT5;
    if (compressed) {
        const uint32_t block_bytes = (desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT1) ? 8u : 16u;
        const size_t mip0 = static_cast<size_t>((desc.width + 3u) / 4u) * ((desc.height + 3u) / 4u) * block_bytes;
        const size_t n = (std::min)(mip0, static_cast<size_t>(texture_byte_count));
        h = fnv1aMixBytes(h, src, n);
    } else if (desc.linear) {
        const uint32_t bpp = desc.bits_per_pixel / 8u;
        const size_t row_bytes = static_cast<size_t>(desc.width) * (bpp ? bpp : 4u);
        const size_t pitch = desc.pitch >= row_bytes ? desc.pitch : row_bytes;
        for (uint32_t y = 0u; y < desc.height; ++y) {
            const size_t off = static_cast<size_t>(y) * pitch;
            if (off + row_bytes > texture_byte_count) break;
            h = fnv1aMixBytes(h, src + off, row_bytes);
        }
    } else {
        const uint32_t bpp = (desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_P8)
            ? 1u : (desc.bits_per_pixel / 8u);
        const size_t mip0 = static_cast<size_t>(desc.width) * desc.height * (bpp ? bpp : 4u);
        const size_t n = (std::min)(mip0, static_cast<size_t>(texture_byte_count));
        h = fnv1aMixBytes(h, src, n);
        if (desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_P8 && palette_bytes && palette_byte_count > 0u) {
            uint8_t pal[1024]{};
            const size_t copy_n = (std::min)(static_cast<size_t>(palette_byte_count), sizeof(pal));
            std::memcpy(pal, palette_bytes, copy_n);
            h = fnv1aMixBytes(h, pal, sizeof(pal));
        }
    }
    return h ? h : 1u;
}

std::string recomp_custom_texture_filename_stem(
    const RecompD3dTextureDesc &desc, uint64_t content_hash)
{
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%02x_%ux%u_%016llx",
                  static_cast<unsigned>(desc.format_byte & 0xffu),
                  static_cast<unsigned>(desc.width),
                  static_cast<unsigned>(desc.height),
                  static_cast<unsigned long long>(content_hash));
    return std::string(buf);
}

bool recomp_custom_textures_parse_dds(const uint8_t *data, size_t size, RecompCustomTextureImage &out)
{
    if (!data || size < 128u) return false;
    if (std::memcmp(data, "DDS ", 4u) != 0) return false;
    const uint32_t hdr_size = rd32le(data + 4u);
    if (hdr_size != 124u) return false;

    const uint32_t height = rd32le(data + 12u);
    const uint32_t width = rd32le(data + 16u);
    const uint32_t mip_raw = rd32le(data + 28u);
    const uint32_t mips = (mip_raw >= 1u && mip_raw <= 14u) ? mip_raw : 1u;
    if (width == 0u || height == 0u || width > kMaxCustomTextureDim || height > kMaxCustomTextureDim) {
        return false;
    }

    const uint32_t pf_flags = rd32le(data + 80u);
    const uint32_t fourcc = rd32le(data + 84u);
    const uint32_t rgb_bits = rd32le(data + 88u);
    const uint32_t r_mask = rd32le(data + 92u);
    const uint32_t g_mask = rd32le(data + 96u);
    const uint32_t b_mask = rd32le(data + 100u);
    const uint32_t a_mask = rd32le(data + 104u);

    size_t payload_off = 128u;
    RecompCustomTextureFormat fmt = RecompCustomTextureFormat::BGRA8;
    if (pf_flags & 0x04u) { // DDPF_FOURCC
        if (fourcc == 0x31545844u) { // "DXT1"
            fmt = RecompCustomTextureFormat::BC1;
        } else if (fourcc == 0x33545844u) { // "DXT3"
            fmt = RecompCustomTextureFormat::BC2;
        } else if (fourcc == 0x35545844u) { // "DXT5"
            fmt = RecompCustomTextureFormat::BC3;
        } else if (fourcc == 0x30315844u) { // "DX10"
            if (size < 148u) return false;
            payload_off = 148u;
            const uint32_t dxgi = rd32le(data + 128u);
            switch (dxgi) {
            case 71u: case 72u: fmt = RecompCustomTextureFormat::BC1; break;
            case 74u: case 75u: fmt = RecompCustomTextureFormat::BC2; break;
            case 77u: case 78u: fmt = RecompCustomTextureFormat::BC3; break;
            case 98u: case 99u: fmt = RecompCustomTextureFormat::BC7; break;
            case 87u: case 91u: fmt = RecompCustomTextureFormat::BGRA8; break;
            case 28u: case 29u: fmt = RecompCustomTextureFormat::RGBA8; break;
            default: return false;
            }
        } else {
            return false;
        }
    } else if ((pf_flags & 0x40u) && rgb_bits == 32u) { // DDPF_RGB
        if (r_mask == 0x00ff0000u && g_mask == 0x0000ff00u && b_mask == 0x000000ffu &&
            (a_mask == 0xff000000u || a_mask == 0u)) {
            fmt = RecompCustomTextureFormat::BGRA8;
        } else if (r_mask == 0x000000ffu && g_mask == 0x0000ff00u && b_mask == 0x00ff0000u &&
                   (a_mask == 0xff000000u || a_mask == 0u)) {
            fmt = RecompCustomTextureFormat::RGBA8;
        } else {
            return false;
        }
    } else {
        return false;
    }

    const size_t need = computeMipChainBytes(fmt, width, height, mips);
    if (need == 0u || payload_off + need > size) return false;

    out.format = fmt;
    out.width = width;
    out.height = height;
    out.mip_levels = mips;
    out.pixels.assign(data + payload_off, data + payload_off + need);
    return true;
}

bool recomp_custom_textures_parse_ptex(const uint8_t *data, size_t size, RecompCustomTextureImage &out)
{
    if (!data || size < 24u) return false;
    if (std::memcmp(data, "PTEX", 4u) != 0) return false;
    const uint32_t ver = rd32le(data + 4u);
    const uint32_t fmt_u32 = rd32le(data + 8u);
    const uint32_t width = rd32le(data + 12u);
    const uint32_t height = rd32le(data + 16u);
    const uint32_t mips = rd32le(data + 20u);
    if (ver != 1u || fmt_u32 > 5u || width == 0u || height == 0u ||
        width > kMaxCustomTextureDim || height > kMaxCustomTextureDim ||
        mips == 0u || mips > 14u) {
        return false;
    }
    const auto fmt = static_cast<RecompCustomTextureFormat>(fmt_u32);
    const size_t need = computeMipChainBytes(fmt, width, height, mips);
    if (need == 0u || 24u + need > size) return false;

    out.format = fmt;
    out.width = width;
    out.height = height;
    out.mip_levels = mips;
    out.pixels.assign(data + 24u, data + 24u + need);
    return true;
}

void recomp_custom_textures_init(float render_scale)
{
    auto &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.index.clear();
    s.dumped_hashes.clear();
    s.stat_hits.store(0u, std::memory_order_relaxed);
    s.stat_loads_ok.store(0u, std::memory_order_relaxed);
    s.stat_loads_failed.store(0u, std::memory_order_relaxed);
    s.stat_dumped.store(0u, std::memory_order_relaxed);
    s.active_tier = "off";
    s.root_dir.clear();
    s.dump_dir.clear();
    s.dump_enabled = false;
    s.anisotropy = 1.0f;
    s.initialized = true;

    const char *disc_dir = std::getenv("RECOMP_DISC_DIR");
    const char *custom_env = std::getenv("RECOMP_CUSTOM_TEXTURES");
    if (custom_env && custom_env[0] != '\0') {
        s.root_dir = custom_env;
    } else if (disc_dir && disc_dir[0] != '\0') {
        const auto candidate = std::filesystem::path(disc_dir) / "custom_textures";
        std::error_code ec;
        if (std::filesystem::exists(candidate, ec) && std::filesystem::is_directory(candidate, ec)) {
            s.root_dir = candidate.string();
        }
    }

    // Texture dumping configuration
    const char *dump_env = std::getenv("RECOMP_DUMP_TEXTURES");
    if (dump_env && std::strcmp(dump_env, "1") == 0) {
        s.dump_enabled = true;
        const char *dump_dir_env = std::getenv("RECOMP_DUMP_TEXTURES_DIR");
        if (dump_dir_env && dump_dir_env[0] != '\0') {
            s.dump_dir = dump_dir_env;
        } else if (!s.root_dir.empty()) {
            s.dump_dir = (std::filesystem::path(s.root_dir) / "dump").string();
        } else if (disc_dir && disc_dir[0] != '\0') {
            s.dump_dir = (std::filesystem::path(disc_dir) / "custom_textures" / "dump").string();
        } else {
            s.dump_dir = "texture_dump";
        }
        std::error_code ec;
        std::filesystem::create_directories(s.dump_dir, ec);
        std::fprintf(stderr, "[custom-textures] texture dumping ENABLED -> %s\n", s.dump_dir.c_str());
    }

    // Tier selection: auto | off | 1080p | 2k | 4k
    std::string req_tier = "auto";
    if (const char *tier_env = std::getenv("RECOMP_TEXTURE_TIER")) {
        if (tier_env[0] != '\0') req_tier = toLowerAscii(tier_env);
    }

    if (!s.root_dir.empty() && req_tier != "off") {
        const std::filesystem::path root(s.root_dir);
        std::error_code ec;
        const auto has_dir = [&](const char *name) {
            return std::filesystem::exists(root / name, ec) &&
                   std::filesystem::is_directory(root / name, ec);
        };

        std::string chosen = "custom";
        if (req_tier == "4k" || req_tier == "2k" || req_tier == "1080p") {
            chosen = req_tier;
        } else {
            // Auto-select best tier based on target resolution scale & platform.
#ifdef __ANDROID__
            const char *order[3] = {"1080p", "2k", "4k"};
            if (render_scale >= 3.0f) { order[0] = "2k"; order[1] = "1080p"; order[2] = "4k"; }
#else
            const char *order[3] = {"1080p", "2k", "4k"};
            if (render_scale >= 4.0f) { order[0] = "4k"; order[1] = "2k"; order[2] = "1080p"; }
            else if (render_scale >= 3.0f) { order[0] = "2k"; order[1] = "1080p"; order[2] = "4k"; }
#endif
            for (const char *cand : order) {
                if (has_dir(cand)) { chosen = cand; break; }
            }
        }

        // Scan with layered fallback so partial HD packs fall back cleanly:
        // root (rank 1) < lower tiers < chosen tier (highest rank).
        scanDirectoryIntoIndex(root, 1u, s.index);
        if (chosen == "1080p") {
            scanDirectoryIntoIndex(root / "1080p", 4u, s.index);
        } else if (chosen == "2k") {
            scanDirectoryIntoIndex(root / "1080p", 2u, s.index);
            scanDirectoryIntoIndex(root / "2k", 4u, s.index);
        } else if (chosen == "4k") {
            scanDirectoryIntoIndex(root / "1080p", 2u, s.index);
            scanDirectoryIntoIndex(root / "2k", 3u, s.index);
            scanDirectoryIntoIndex(root / "4k", 4u, s.index);
        }
        if (!s.index.empty()) {
            s.active_tier = chosen;
            s.anisotropy = 8.0f;
            std::fprintf(stderr, "[custom-textures] active tier=%s root=%s indexed=%zu textures\n",
                         s.active_tier.c_str(), s.root_dir.c_str(), s.index.size());
#ifdef __ANDROID__
            __android_log_print(ANDROID_LOG_INFO, "ProjectTenshin",
                                "Custom textures active: tier=%s root=%s count=%zu",
                                s.active_tier.c_str(), s.root_dir.c_str(), s.index.size());
#endif
        }
    }

    if (const char *aniso_env = std::getenv("RECOMP_ANISOTROPY")) {
        const float val = static_cast<float>(std::atof(aniso_env));
        if (val >= 1.0f && val <= 16.0f) {
            s.anisotropy = val;
        }
    }
}

void recomp_custom_textures_shutdown()
{
    auto &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.initialized && (!s.index.empty() || s.dump_enabled)) {
        std::fprintf(stderr,
            "[custom-textures] summary tier=%s indexed=%zu hits=%llu loaded=%llu failed=%llu dumped=%llu\n",
            s.active_tier.c_str(), s.index.size(),
            static_cast<unsigned long long>(s.stat_hits.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(s.stat_loads_ok.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(s.stat_loads_failed.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(s.stat_dumped.load(std::memory_order_relaxed)));
    }
    s.index.clear();
    s.dumped_hashes.clear();
    s.initialized = false;
    s.dump_enabled = false;
    s.active_tier = "off";
}

bool recomp_custom_textures_active()
{
    auto &s = state();
    return s.initialized && !s.index.empty();
}

bool recomp_custom_textures_dump_enabled()
{
    return state().dump_enabled;
}

uint32_t recomp_custom_textures_indexed_count()
{
    return static_cast<uint32_t>(state().index.size());
}

const char *recomp_custom_textures_active_tier()
{
    return state().active_tier.c_str();
}

float recomp_custom_textures_anisotropy()
{
    return state().anisotropy;
}

bool recomp_custom_textures_load(uint64_t content_hash, RecompCustomTextureImage &out)
{
    if (content_hash == 0u) return false;
    auto &s = state();
    if (!s.initialized || s.index.empty()) return false;

    IndexedEntry entry{};
    {
        auto it = s.index.find(content_hash);
        if (it == s.index.end()) return false;
        entry = it->second;
    }
    s.stat_hits.fetch_add(1u, std::memory_order_relaxed);

    bool ok = false;
    if (entry.kind == FileKind::DDS) {
        std::vector<uint8_t> raw;
        if (readFileBytes(entry.path, raw)) {
            ok = recomp_custom_textures_parse_dds(raw.data(), raw.size(), out);
        }
    } else if (entry.kind == FileKind::PTEX) {
        std::vector<uint8_t> raw;
        if (readFileBytes(entry.path, raw)) {
            ok = recomp_custom_textures_parse_ptex(raw.data(), raw.size(), out);
        }
    } else {
        ok = loadPngFile(entry.path, out);
    }

    if (ok) {
        s.stat_loads_ok.fetch_add(1u, std::memory_order_relaxed);
    } else {
        s.stat_loads_failed.fetch_add(1u, std::memory_order_relaxed);
        std::fprintf(stderr, "[custom-textures] failed to load replacement: %s\n", entry.path.c_str());
    }
    return ok;
}

bool recomp_custom_textures_write_png_bgra8(
    const char *path, const uint8_t *bgra, uint32_t width, uint32_t height)
{
    if (!path || !bgra || width == 0u || height == 0u ||
        width > kMaxCustomTextureDim || height > kMaxCustomTextureDim) {
        return false;
    }

    const size_t stride = 1u + static_cast<size_t>(width) * 4u;
    const size_t raw_size = stride * height;
    std::vector<uint8_t> raw(raw_size);
    uint32_t adler_a = 1u, adler_b = 0u;
    for (uint32_t y = 0u; y < height; ++y) {
        uint8_t *dst = raw.data() + static_cast<size_t>(y) * stride;
        const uint8_t *src = bgra + static_cast<size_t>(y) * width * 4u;
        dst[0] = 0u; // PNG filter type 0 (None)
        for (uint32_t x = 0u; x < width; ++x) {
            dst[1u + x * 4u + 0u] = src[x * 4u + 2u]; // R
            dst[1u + x * 4u + 1u] = src[x * 4u + 1u]; // G
            dst[1u + x * 4u + 2u] = src[x * 4u + 0u]; // B
            dst[1u + x * 4u + 3u] = src[x * 4u + 3u]; // A
        }
        for (size_t i = 0u; i < stride; ++i) {
            adler_a = (adler_a + dst[i]) % 65521u;
            adler_b = (adler_b + adler_a) % 65521u;
        }
    }

    // Wrap raw scanlines in valid uncompressed zlib blocks (max 65535 bytes each).
    std::vector<uint8_t> zdata;
    zdata.reserve(raw_size + (raw_size / 65535u + 2u) * 5u + 8u);
    zdata.push_back(0x78u);
    zdata.push_back(0x01u);
    size_t pos = 0u;
    while (pos < raw_size) {
        const uint16_t chunk = static_cast<uint16_t>((std::min)(raw_size - pos, static_cast<size_t>(65535u)));
        const bool last = (pos + chunk >= raw_size);
        zdata.push_back(last ? 0x01u : 0x00u);
        zdata.push_back(static_cast<uint8_t>(chunk & 0xffu));
        zdata.push_back(static_cast<uint8_t>((chunk >> 8u) & 0xffu));
        const uint16_t nlen = static_cast<uint16_t>(~chunk);
        zdata.push_back(static_cast<uint8_t>(nlen & 0xffu));
        zdata.push_back(static_cast<uint8_t>((nlen >> 8u) & 0xffu));
        zdata.insert(zdata.end(), raw.data() + pos, raw.data() + pos + chunk);
        pos += chunk;
    }
    writeBe32(zdata, (adler_b << 16u) | adler_a);

    std::vector<uint8_t> png;
    png.reserve(zdata.size() + 64u);
    static const uint8_t kSig[8] = {137u, 80u, 78u, 71u, 13u, 10u, 26u, 10u};
    png.insert(png.end(), kSig, kSig + 8u);

    std::vector<uint8_t> ihdr;
    ihdr.reserve(13u);
    writeBe32(ihdr, width);
    writeBe32(ihdr, height);
    ihdr.push_back(8u); // 8-bit depth
    ihdr.push_back(6u); // RGBA (color type 6)
    ihdr.push_back(0u); // deflate
    ihdr.push_back(0u); // standard filter
    ihdr.push_back(0u); // no interlace
    appendPngChunk(png, "IHDR", ihdr.data(), ihdr.size());
    appendPngChunk(png, "IDAT", zdata.data(), zdata.size());
    appendPngChunk(png, "IEND", nullptr, 0u);

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char *>(png.data()), static_cast<std::streamsize>(png.size()));
    return out.good();
}

bool recomp_custom_textures_dump_bgra8(
    const RecompD3dTextureDesc &desc,
    uint64_t content_hash,
    const uint8_t *bgra,
    uint32_t width,
    uint32_t height)
{
    auto &s = state();
    if (!s.dump_enabled || content_hash == 0u || !bgra || width == 0u || height == 0u) {
        return false;
    }
    std::string out_path;
    std::string manifest_path;
    const std::string stem = recomp_custom_texture_filename_stem(desc, content_hash);
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.dumped_hashes.insert(content_hash).second) {
            return false; // Already dumped this session
        }
        out_path = (std::filesystem::path(s.dump_dir) / (stem + ".png")).string();
        manifest_path = (std::filesystem::path(s.dump_dir) / "dump_manifest.jsonl").string();
    }

    std::error_code ec;
    if (std::filesystem::exists(out_path, ec)) {
        return true; // Already on disk from a prior session
    }
    if (!recomp_custom_textures_write_png_bgra8(out_path.c_str(), bgra, width, height)) {
        return false;
    }
    s.stat_dumped.fetch_add(1u, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        std::ofstream mf(manifest_path, std::ios::app);
        if (mf) {
            mf << "{\"hash\":\"" << stem.substr(stem.rfind('_') + 1u)
               << "\",\"fmt\":" << desc.format_byte
               << ",\"w\":" << width << ",\"h\":" << height
               << ",\"linear\":" << (desc.linear ? 1 : 0)
               << ",\"mips\":" << desc.mip_levels
               << ",\"file\":\"" << stem << ".png\"}\n";
        }
    }
    return true;
}
