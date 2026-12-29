// SPDX-License-Identifier: GPL-3.0-or-later
#include "d3d_presenter.h"
#include "custom_textures.h"
#include "input_keyboard_win32.h"
#include "overlay_sdl_gpu.h"
#include "screenshot.h"
#include "d3d_draw_model.h"
#include "d3d_dxt_decode.h"
#include "d3d_texture_model.h"
#include "d3d_vertex_program.h"
#include "widescreen.h"
#include "../platform/linux/vulkan_freedreno.h"
#ifdef __ANDROID__
#include "../platform/linux/thread_affinity.h"
#endif

#include <SDL3/SDL.h>
#ifdef __ANDROID__
#include "audio_output.h"
#include <android/log.h>
#include <dlfcn.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

constexpr uint32_t kTextureSlots = 4096u;
constexpr uint32_t kPaletteBytes = 256u * 4u;
constexpr uint64_t kTargetByteLimit = 64u * 1024u * 1024u;
#ifdef __ANDROID__
constexpr uint32_t kInitialVertexCapacity = 8u * 1024u * 1024u;  // 8 MB (Adreno 3-frame staging)
constexpr uint32_t kInitialIndexCapacity = 4u * 1024u * 1024u;   // 4 MB
#else
constexpr uint32_t kInitialVertexCapacity = 32u * 1024u * 1024u; // 32 MB
constexpr uint32_t kInitialIndexCapacity = 16u * 1024u * 1024u;  // 16 MB
#endif
// TransformUniforms in floats: the header every draw pushes, then the
// fixed-function lighting block. SDL's Vulkan backend binds 4 KB per uniform
// slot, so vertex program constants live in their own slot.
constexpr uint32_t kHeaderUniformFloats = 248u;  // water block, then fog_params, fog_color, texcoord_clamp
constexpr uint32_t kLightingUniformFloats = kHeaderUniformFloats;
constexpr uint32_t kTransformUniformFloats = 580u;
constexpr uint32_t kProgramConstantFloats = 192u * 4u;
constexpr uint32_t kTexTransformFloats = 104u;
constexpr uint32_t kExtraFragmentFloats = 164u;
constexpr uint32_t kNoProgramConstants = UINT32_MAX;

constexpr uint32_t kBootDrawFvfs[] = {
    0x002u, 0x042u, 0x044u, 0x102u, 0x104u, 0x112u, 0x116u, 0x118u, 0x11Au,
    0x142u, 0x144u, 0x152u, 0x1C2u, 0x1C4u, 0x1D2u, 0x212u, 0x216u, 0x21Au,
    0x242u, 0x244u, 0x252u, 0x2C2u, 0x302u, 0x312u, 0x342u, 0x404u, 0x442u,
    0x4C2u
};

constexpr char kMslShaderPrologue[] = R"(#include <metal_stdlib>
using namespace metal;

struct TransformUniforms {
    float4x4 wvp[4];
    float4 draw_flags;
    float4 blend_flags;
    float4 texture_factor;
    float4 lighting_flags;
    float4 texture_flags;
    float4x4 reflection_world_view;
    float4x4 reflection_normal;
    float4x4 reflection_transform;
    float4 reflection_diffuse;
    float4 reflection_flags;
    float4 directional_flags;
    float4 light_stage;
    float4x4 water_world;
    float4 water_eye;
    float4 water_sun;
    float4 water_sky;
    float4x4 water_view_proj;
    float4x4 water_inv_view_proj;
    float4x4 water_view;
    float4 water_flow;
    float4 water_scene;
    float4 water_sun_color;
    float4 fog_params;
    float4 fog_color;
    float4 texcoord_clamp;
    float4x4 directional_normals[4];
    float4 directional_base;
    float4 directional_material;
    float4 directional_directions[8];
    float4 directional_colors[8];
    float4x4 light_world[4];
    float4 light_positions[8];
    float4 light_attenuation[8];
    float4 light_ambient[8];
    float4 light_specular[8];
    float4 light_view;
};

struct ProgramConstants {
    float4 vc[192];
};

struct TexTransformUniforms {
    float4x4 tex_mat[4];
    float4 tex_flags;
    float4 tex_coord_idx;
    float4x4 texgen_world_view;
    float4x4 texgen_normal_view;
};

struct ExtraFragmentUniforms {
    float4 ps_c0[8];
    float4 ps_c1[8];
    float4 ps_fc0;
    float4 ps_fc1;
    float4 tex_scale_01;
    float4 tex_scale_23;
    float4 tex_bound;
    float4 bump_mat[4];
    float4 bump_lum[4];
    float4 ff_color[4];
    float4 ff_alpha[4];
    float4 ff_extra[4];
};

// Modern water, as in the D3D11 presenter: eight sharp-crested travelling waves advected by a current
// (slope, crest height and the variance of waves too fine for the pixel), Dave Hoskins' tileable
// caustic, and a reflected ray marched through the scene depth.
float4 water_surface(float2 p, float t, float footprint, float2 flow, float k, float a) {
    float2 g = float2(0.0);
    float h = 0.0, variance = 0.0, a0 = a;
    bool current = dot(flow, flow) > 0.0;
    float base = current ? atan2(flow.y, flow.x) : 0.0, spread = current ? 0.9 : 3.14159;
    for (int i = 0; i < 8; ++i) {
        float angle = base + spread * sin(2.39996 * float(i) + 0.4);
        float2 d = float2(cos(angle), sin(angle));
        float fade = saturate(1.5 - k * footprint);
        float x = k * dot(d, p - flow * t) + 0.8 * sqrt(k) * t;
        float s = exp(sin(x) - 1.0);
        h += a * s * fade;
        g += (a * k * s * cos(x) * fade) * d;
        variance += 0.25 * a * a * k * k * (1.0 - fade * fade);
        k *= 1.31; a *= 0.72;
    }
    return float4(g, h / (3.6 * a0), variance);
}
float water_caustic(float2 xz, float t) {
    float2 p = fract(xz * 0.3) * 6.28318 - 250.0, i = p;
    float c = 1.0;
    for (int n = 0; n < 4; ++n) {
        float tt = t * (1.0 - 3.5 / float(n + 1));
        i = p + float2(cos(tt - i.x) + sin(tt + i.y), sin(tt - i.y) + cos(tt + i.x));
        c += 1.0 / length(float2(p.x / (sin(i.x + tt) / 0.005), p.y / (cos(i.y + tt) / 0.005)));
    }
    c = 1.17 - pow(c / 4.0, 1.4);
    return saturate(pow(abs(c), 8.0));
}
float water_depth_at(float2 uv, constant TransformUniforms &u, depth2d<float> depth) {
    int2 size = int2(round(1.0 / u.water_flow.zw));
    return depth.read(uint2(clamp(int2(uv * float2(size)), int2(0), size - 1)));
}
float3 water_world_at(float2 uv, float d, constant TransformUniforms &u) {
    float4 w = u.water_inv_view_proj * float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);
    return w.xyz / w.w;
}
float2 water_project(float3 p, thread float &z, constant TransformUniforms &u) {
    float4 c = u.water_view_proj * float4(p, 1.0);
    z = c.w > 0.0 ? c.z / c.w : -1.0;
    return float2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5);
}
float3 water_trace(float3 p, float3 r, float2 pixel, thread float &hit, constant TransformUniforms &u,
                   texture2d<float> color, sampler color_sampler, depth2d<float> depth) {
    hit = 0.0;
    float stride = 0.06, travelled = stride * fract(52.9829 * fract(dot(pixel, float2(0.06711, 0.00584))));
    float3 last = p;
    for (int i = 0; i < 24; ++i) {
        float3 q = p + r * travelled;
        float z; float2 uv = water_project(q, z, u);
        if (any(uv < 0.0) || any(uv > 1.0) || z < 0.0 || z > 1.0) break;
        float scene = water_depth_at(uv, u, depth);
        float3 seen = water_world_at(uv, scene, u);
        // The scene depth holds the bed under the water; a hit there is not a reflection.
        if (z > scene && seen.y > p.y - 0.02 && distance(seen, q) < 2.0 * stride + 0.05) {
            float3 a = last, b = q;
            for (int j = 0; j < 4; ++j) {
                float3 m = 0.5 * (a + b); float mz; float2 muv = water_project(m, mz, u);
                if (mz > water_depth_at(muv, u, depth)) b = m; else a = m;
            }
            uv = water_project(b, z, u);
            float2 edge = saturate((0.5 - abs(uv - 0.5)) * 12.0);
            hit = edge.x * edge.y;
            return color.sample(color_sampler, uv, level(0.0)).rgb;
        }
        last = q; travelled += stride; stride *= 1.25;
    }
    return float3(0.0);
}
)";

struct TextureEntry {
    bool used = false;
    bool is_custom = false;
    uint32_t data = 0;
    uint32_t format_byte = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t mip_levels = 0;
    uint32_t raw_mip_levels = 0;
    uint8_t palette[kPaletteBytes]{};
    uint64_t fingerprint = 0;
    uint64_t last_verified_present = UINT64_MAX;
    SDL_GPUTexture *texture = nullptr;
};

struct RenderTargetEntry {
    RecompD3dTextureDesc desc{};
    SDL_GPUTexture *texture = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
};

struct DepthTargetEntry {
    RecompD3dTextureDesc desc{};
    SDL_GPUTexture *texture = nullptr;
    uint64_t bytes = 0;      // charged to the offscreen budget
    bool host_main = false;  // created at the scaled/MSAA main target size
    bool sampleable = false; // created with SDL_GPU_TEXTUREUSAGE_SAMPLER
};

SDL_GPUBlendFactor hostBlendFactor(RecompD3dBlendFactor factor, bool alpha_channel)
{
    switch (factor) {
    case RECOMP_D3D_BLEND_ZERO: return SDL_GPU_BLENDFACTOR_ZERO;
    case RECOMP_D3D_BLEND_ONE: return SDL_GPU_BLENDFACTOR_ONE;
    case RECOMP_D3D_BLEND_SRC_COLOR:
        return alpha_channel ? SDL_GPU_BLENDFACTOR_SRC_ALPHA : SDL_GPU_BLENDFACTOR_SRC_COLOR;
    case RECOMP_D3D_BLEND_INV_SRC_COLOR:
        return alpha_channel ? SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA : SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
    case RECOMP_D3D_BLEND_SRC_ALPHA: return SDL_GPU_BLENDFACTOR_SRC_ALPHA;
    case RECOMP_D3D_BLEND_INV_SRC_ALPHA: return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    case RECOMP_D3D_BLEND_DST_ALPHA: return SDL_GPU_BLENDFACTOR_DST_ALPHA;
    case RECOMP_D3D_BLEND_INV_DST_ALPHA: return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA;
    case RECOMP_D3D_BLEND_DST_COLOR:
        return alpha_channel ? SDL_GPU_BLENDFACTOR_DST_ALPHA : SDL_GPU_BLENDFACTOR_DST_COLOR;
    case RECOMP_D3D_BLEND_INV_DST_COLOR:
        return alpha_channel ? SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA : SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_COLOR;
    case RECOMP_D3D_BLEND_SRC_ALPHA_SATURATE: return SDL_GPU_BLENDFACTOR_SRC_ALPHA_SATURATE;
    case RECOMP_D3D_BLEND_CONSTANT_COLOR:
    case RECOMP_D3D_BLEND_CONSTANT_ALPHA: return SDL_GPU_BLENDFACTOR_CONSTANT_COLOR;
    case RECOMP_D3D_BLEND_INV_CONSTANT_COLOR:
    case RECOMP_D3D_BLEND_INV_CONSTANT_ALPHA: return SDL_GPU_BLENDFACTOR_ONE_MINUS_CONSTANT_COLOR;
    default: return SDL_GPU_BLENDFACTOR_ONE;
    }
}

SDL_GPUBlendOp hostBlendOp(RecompD3dBlendOp op)
{
    switch (op) {
    case RECOMP_D3D_BLEND_OP_MIN: return SDL_GPU_BLENDOP_MIN;
    case RECOMP_D3D_BLEND_OP_MAX: return SDL_GPU_BLENDOP_MAX;
    case RECOMP_D3D_BLEND_OP_SUBTRACT: return SDL_GPU_BLENDOP_SUBTRACT;
    case RECOMP_D3D_BLEND_OP_REVERSE_SUBTRACT: return SDL_GPU_BLENDOP_REVERSE_SUBTRACT;
    case RECOMP_D3D_BLEND_OP_ADD:
    default: return SDL_GPU_BLENDOP_ADD;
    }
}

SDL_GPUCompareOp hostCompareOp(RecompD3dCompareFunc func)
{
    switch (func) {
    case RECOMP_D3D_COMPARE_NEVER: return SDL_GPU_COMPAREOP_NEVER;
    case RECOMP_D3D_COMPARE_LESS: return SDL_GPU_COMPAREOP_LESS;
    case RECOMP_D3D_COMPARE_EQUAL: return SDL_GPU_COMPAREOP_EQUAL;
    case RECOMP_D3D_COMPARE_LESS_EQUAL: return SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
    case RECOMP_D3D_COMPARE_GREATER: return SDL_GPU_COMPAREOP_GREATER;
    case RECOMP_D3D_COMPARE_NOT_EQUAL: return SDL_GPU_COMPAREOP_NOT_EQUAL;
    case RECOMP_D3D_COMPARE_GREATER_EQUAL: return SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
    case RECOMP_D3D_COMPARE_ALWAYS: return SDL_GPU_COMPAREOP_ALWAYS;
    default: return SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
    }
}

SDL_GPUStencilOp hostStencilOp(RecompD3dStencilOp op)
{
    switch (op) {
    case RECOMP_D3D_STENCIL_KEEP: return SDL_GPU_STENCILOP_KEEP;
    case RECOMP_D3D_STENCIL_ZERO: return SDL_GPU_STENCILOP_ZERO;
    case RECOMP_D3D_STENCIL_REPLACE: return SDL_GPU_STENCILOP_REPLACE;
    case RECOMP_D3D_STENCIL_INCRSAT: return SDL_GPU_STENCILOP_INCREMENT_AND_CLAMP;
    case RECOMP_D3D_STENCIL_DECRSAT: return SDL_GPU_STENCILOP_DECREMENT_AND_CLAMP;
    case RECOMP_D3D_STENCIL_INVERT: return SDL_GPU_STENCILOP_INVERT;
    case RECOMP_D3D_STENCIL_INCRWRAP: return SDL_GPU_STENCILOP_INCREMENT_AND_WRAP;
    case RECOMP_D3D_STENCIL_DECRWRAP: return SDL_GPU_STENCILOP_DECREMENT_AND_WRAP;
    default: return SDL_GPU_STENCILOP_KEEP;
    }
}

SDL_GPUSamplerAddressMode hostAddressMode(uint32_t mode)
{
    switch (mode) {
    case 1: return SDL_GPU_SAMPLERADDRESSMODE_REPEAT;          // WRAP
    case 2: return SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT; // MIRROR
    case 3: return SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;    // CLAMP
    case 4: return SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;    // BORDER: SDL_GPU has no border color
    case 5: return SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;    // CLAMPTOEDGE
    default: return SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    }
}

uint64_t textureFingerprint(const void *bytes, uint32_t count)
{
    const auto *data = static_cast<const uint8_t *>(bytes);
    uint64_t hash = 0xcbf29ce484222325ull ^ count;
    if (count < 8u) {
        for (uint32_t i = 0u; i < count; ++i) hash = (hash ^ data[i]) * 0x100000001b3ull;
        return hash;
    }
#ifdef __ANDROID__
    constexpr uint32_t kSamples = 32u;
#else
    constexpr uint32_t kSamples = 128u;
#endif
    for (uint32_t i = 0u; i < kSamples; ++i) {
        uint64_t word;
        std::memcpy(&word, data + static_cast<uint64_t>(count - 8u) * i / (kSamples - 1u), 8u);
        hash = (hash ^ word) * 0x100000001b3ull;
    }
    return hash;
}

// Vertex programs key shaders and pipelines, so every token counts; the
// sampled texture fingerprint would let two programs share one shader.
uint64_t programHash(const uint32_t (*tokens)[4], uint32_t count)
{
    uint64_t hash = 0xcbf29ce484222325ull ^ count;
    const auto *words = reinterpret_cast<const uint64_t *>(tokens);
    const uint32_t word_count = count * 2u;
    for (uint32_t i = 0u; i < word_count; ++i) {
        hash = (hash ^ words[i]) * 0x100000001b3ull;
    }
    return hash;
}

SDL_GPUTextureFormat hostTextureFormat(uint32_t format_byte)
{
    switch (format_byte) {
    case RECOMP_D3D_TEXTURE_FORMAT_DXT1: return SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM;
    case RECOMP_D3D_TEXTURE_FORMAT_DXT3: return SDL_GPU_TEXTUREFORMAT_BC2_RGBA_UNORM;
    case RECOMP_D3D_TEXTURE_FORMAT_DXT5: return SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM;
    case RECOMP_D3D_TEXTURE_FORMAT_L8:
    case RECOMP_D3D_TEXTURE_FORMAT_AL8:
    case RECOMP_D3D_TEXTURE_FORMAT_A1R5G5B5:
    case RECOMP_D3D_TEXTURE_FORMAT_X1R5G5B5:
    case RECOMP_D3D_TEXTURE_FORMAT_A4R4G4B4:
    case RECOMP_D3D_TEXTURE_FORMAT_R5G6B5:
    case RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_X8R8G8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_P8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_A1R5G5B5:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_R5G6B5:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_A8R8G8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_L8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_R8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_G8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_A8L8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_AL8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_X1R5G5B5:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_A4R4G4B4:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_X8R8G8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_A8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_A8L8:
    case RECOMP_D3D_TEXTURE_FORMAT_YUY2:
    case RECOMP_D3D_TEXTURE_FORMAT_UYVY:
    case RECOMP_D3D_TEXTURE_FORMAT_L6V5U5:
    case RECOMP_D3D_TEXTURE_FORMAT_V8U8:
    case RECOMP_D3D_TEXTURE_FORMAT_R8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_L16:
    case RECOMP_D3D_TEXTURE_FORMAT_V16U16:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_L16:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_V16U16:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_L6V5U5:
    case RECOMP_D3D_TEXTURE_FORMAT_A8B8G8R8:
    case RECOMP_D3D_TEXTURE_FORMAT_B8G8R8A8:
    case RECOMP_D3D_TEXTURE_FORMAT_R8G8B8A8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_A8B8G8R8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_B8G8R8A8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_R8G8B8A8:
        return SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    case RECOMP_D3D_TEXTURE_FORMAT_A8: return SDL_GPU_TEXTUREFORMAT_A8_UNORM;
    default: return SDL_GPU_TEXTUREFORMAT_INVALID;
    }
}

bool isLinearTextureFormat(uint32_t format_byte)
{
    switch (format_byte) {
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_A1R5G5B5:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_R5G6B5:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_A8R8G8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_L8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_R8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_G8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_AL8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_X1R5G5B5:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_A4R4G4B4:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_X8R8G8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_A8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_A8L8:
    case RECOMP_D3D_TEXTURE_FORMAT_YUY2:
    case RECOMP_D3D_TEXTURE_FORMAT_UYVY:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_L16:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_V16U16:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_L6V5U5:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_A8B8G8R8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_B8G8R8A8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_R8G8B8A8:
        return true;
    default:
        return false;
    }
}

bool isSwizzledTextureFormat(uint32_t format_byte)
{
    switch (format_byte) {
    case RECOMP_D3D_TEXTURE_FORMAT_L8:
    case RECOMP_D3D_TEXTURE_FORMAT_AL8:
    case RECOMP_D3D_TEXTURE_FORMAT_A1R5G5B5:
    case RECOMP_D3D_TEXTURE_FORMAT_X1R5G5B5:
    case RECOMP_D3D_TEXTURE_FORMAT_A4R4G4B4:
    case RECOMP_D3D_TEXTURE_FORMAT_R5G6B5:
    case RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_X8R8G8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_A8:
    case RECOMP_D3D_TEXTURE_FORMAT_A8L8:
    case RECOMP_D3D_TEXTURE_FORMAT_L6V5U5:
    case RECOMP_D3D_TEXTURE_FORMAT_V8U8:
    case RECOMP_D3D_TEXTURE_FORMAT_R8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_L16:
    case RECOMP_D3D_TEXTURE_FORMAT_V16U16:
    case RECOMP_D3D_TEXTURE_FORMAT_A8B8G8R8:
    case RECOMP_D3D_TEXTURE_FORMAT_B8G8R8A8:
    case RECOMP_D3D_TEXTURE_FORMAT_R8G8B8A8:
        return true;
    default:
        return false;
    }
}

void convertRowMajorToBgra8(uint32_t format_byte, const uint8_t *src, uint32_t texel_count, uint8_t *dst)
{
    switch (format_byte) {
    case RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_A8R8G8B8:
        std::memcpy(dst, src, static_cast<size_t>(texel_count) * 4u);
        break;
    case RECOMP_D3D_TEXTURE_FORMAT_X8R8G8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_X8R8G8B8:
        for (uint32_t i = 0u; i < texel_count; ++i) {
            dst[i * 4u + 0u] = src[i * 4u + 0u];
            dst[i * 4u + 1u] = src[i * 4u + 1u];
            dst[i * 4u + 2u] = src[i * 4u + 2u];
            dst[i * 4u + 3u] = 0xffu;
        }
        break;
    case RECOMP_D3D_TEXTURE_FORMAT_A8B8G8R8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_A8B8G8R8:
        for (uint32_t i = 0u; i < texel_count; ++i) {
            dst[i * 4u + 0u] = src[i * 4u + 2u];
            dst[i * 4u + 1u] = src[i * 4u + 1u];
            dst[i * 4u + 2u] = src[i * 4u + 0u];
            dst[i * 4u + 3u] = src[i * 4u + 3u];
        }
        break;
    case RECOMP_D3D_TEXTURE_FORMAT_B8G8R8A8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_B8G8R8A8:
        for (uint32_t i = 0u; i < texel_count; ++i) {
            dst[i * 4u + 0u] = src[i * 4u + 3u];
            dst[i * 4u + 1u] = src[i * 4u + 2u];
            dst[i * 4u + 2u] = src[i * 4u + 1u];
            dst[i * 4u + 3u] = src[i * 4u + 0u];
        }
        break;
    case RECOMP_D3D_TEXTURE_FORMAT_R8G8B8A8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_R8G8B8A8:
        for (uint32_t i = 0u; i < texel_count; ++i) {
            dst[i * 4u + 0u] = src[i * 4u + 1u];
            dst[i * 4u + 1u] = src[i * 4u + 2u];
            dst[i * 4u + 2u] = src[i * 4u + 3u];
            dst[i * 4u + 3u] = src[i * 4u + 0u];
        }
        break;
    case RECOMP_D3D_TEXTURE_FORMAT_A4R4G4B4:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_A4R4G4B4:
        for (uint32_t i = 0u; i < texel_count; ++i) {
            const uint16_t v = static_cast<uint16_t>(src[i * 2u] | (src[i * 2u + 1u] << 8u));
            dst[i * 4u + 0u] = static_cast<uint8_t>((v & 0x0fu) * 17u);
            dst[i * 4u + 1u] = static_cast<uint8_t>(((v >> 4u) & 0x0fu) * 17u);
            dst[i * 4u + 2u] = static_cast<uint8_t>(((v >> 8u) & 0x0fu) * 17u);
            dst[i * 4u + 3u] = static_cast<uint8_t>(((v >> 12u) & 0x0fu) * 17u);
        }
        break;
    case RECOMP_D3D_TEXTURE_FORMAT_A1R5G5B5:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_A1R5G5B5:
        for (uint32_t i = 0u; i < texel_count; ++i) {
            const uint16_t v = static_cast<uint16_t>(src[i * 2u] | (src[i * 2u + 1u] << 8u));
            dst[i * 4u + 0u] = static_cast<uint8_t>(((v & 0x1fu) * 255u + 15u) / 31u);
            dst[i * 4u + 1u] = static_cast<uint8_t>((((v >> 5u) & 0x1fu) * 255u + 15u) / 31u);
            dst[i * 4u + 2u] = static_cast<uint8_t>((((v >> 10u) & 0x1fu) * 255u + 15u) / 31u);
            dst[i * 4u + 3u] = (v & 0x8000u) ? 0xffu : 0x00u;
        }
        break;
    case RECOMP_D3D_TEXTURE_FORMAT_X1R5G5B5:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_X1R5G5B5:
        for (uint32_t i = 0u; i < texel_count; ++i) {
            const uint16_t v = static_cast<uint16_t>(src[i * 2u] | (src[i * 2u + 1u] << 8u));
            dst[i * 4u + 0u] = static_cast<uint8_t>(((v & 0x1fu) * 255u + 15u) / 31u);
            dst[i * 4u + 1u] = static_cast<uint8_t>((((v >> 5u) & 0x1fu) * 255u + 15u) / 31u);
            dst[i * 4u + 2u] = static_cast<uint8_t>((((v >> 10u) & 0x1fu) * 255u + 15u) / 31u);
            dst[i * 4u + 3u] = 0xffu;
        }
        break;
    case RECOMP_D3D_TEXTURE_FORMAT_R5G6B5:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_R5G6B5:
        for (uint32_t i = 0u; i < texel_count; ++i) {
            const uint16_t v = static_cast<uint16_t>(src[i * 2u] | (src[i * 2u + 1u] << 8u));
            dst[i * 4u + 0u] = static_cast<uint8_t>(((v & 0x1fu) * 255u + 15u) / 31u);
            dst[i * 4u + 1u] = static_cast<uint8_t>((((v >> 5u) & 0x3fu) * 255u + 31u) / 63u);
            dst[i * 4u + 2u] = static_cast<uint8_t>((((v >> 11u) & 0x1fu) * 255u + 15u) / 31u);
            dst[i * 4u + 3u] = 0xffu;
        }
        break;
    case RECOMP_D3D_TEXTURE_FORMAT_L8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_L8:
        for (uint32_t i = 0u; i < texel_count; ++i) {
            dst[i * 4u + 0u] = src[i];
            dst[i * 4u + 1u] = src[i];
            dst[i * 4u + 2u] = src[i];
            dst[i * 4u + 3u] = 0xffu;
        }
        break;
    case RECOMP_D3D_TEXTURE_FORMAT_AL8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_AL8:
        for (uint32_t i = 0u; i < texel_count; ++i) {
            dst[i * 4u + 0u] = src[i];
            dst[i * 4u + 1u] = src[i];
            dst[i * 4u + 2u] = src[i];
            dst[i * 4u + 3u] = src[i];
        }
        break;
    case RECOMP_D3D_TEXTURE_FORMAT_A8L8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_A8L8:
        for (uint32_t i = 0u; i < texel_count; ++i) {
            const uint8_t l = src[i * 2u];
            const uint8_t a = src[i * 2u + 1u];
            dst[i * 4u + 0u] = l;
            dst[i * 4u + 1u] = l;
            dst[i * 4u + 2u] = l;
            dst[i * 4u + 3u] = a;
        }
        break;
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_A8:
        for (uint32_t i = 0u; i < texel_count; ++i) {
            dst[i * 4u + 0u] = 0xffu;
            dst[i * 4u + 1u] = 0xffu;
            dst[i * 4u + 2u] = 0xffu;
            dst[i * 4u + 3u] = src[i];
        }
        break;
    case RECOMP_D3D_TEXTURE_FORMAT_V8U8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_G8B8:
        for (uint32_t i = 0u; i < texel_count; ++i) {
            const uint8_t u = static_cast<uint8_t>(src[i * 2u] + 128u);
            const uint8_t v = static_cast<uint8_t>(src[i * 2u + 1u] + 128u);
            dst[i * 4u + 0u] = 0xffu;
            dst[i * 4u + 1u] = v;
            dst[i * 4u + 2u] = u;
            dst[i * 4u + 3u] = 0xffu;
        }
        break;
    case RECOMP_D3D_TEXTURE_FORMAT_R8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_R8B8:
        for (uint32_t i = 0u; i < texel_count; ++i) {
            dst[i * 4u + 0u] = src[i * 2u];
            dst[i * 4u + 1u] = 0u;
            dst[i * 4u + 2u] = src[i * 2u + 1u];
            dst[i * 4u + 3u] = 0xffu;
        }
        break;
    case RECOMP_D3D_TEXTURE_FORMAT_L6V5U5:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_L6V5U5:
        for (uint32_t i = 0u; i < texel_count; ++i) {
            const uint16_t v = static_cast<uint16_t>(src[i * 2u] | (src[i * 2u + 1u] << 8u));
            const int8_t u5 = static_cast<int8_t>((v & 0x1fu) << 3) >> 3;
            const int8_t v5 = static_cast<int8_t>(((v >> 5u) & 0x1fu) << 3) >> 3;
            const uint8_t l6 = static_cast<uint8_t>((v >> 10u) & 0x3fu);
            dst[i * 4u + 0u] = static_cast<uint8_t>((l6 << 2) | (l6 >> 4));
            dst[i * 4u + 1u] = static_cast<uint8_t>(v5 * 8 + 128);
            dst[i * 4u + 2u] = static_cast<uint8_t>(u5 * 8 + 128);
            dst[i * 4u + 3u] = 0xffu;
        }
        break;
    case RECOMP_D3D_TEXTURE_FORMAT_L16:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_L16:
        for (uint32_t i = 0u; i < texel_count; ++i) {
            const uint8_t hi = src[i * 2u + 1u];
            dst[i * 4u + 0u] = hi;
            dst[i * 4u + 1u] = hi;
            dst[i * 4u + 2u] = hi;
            dst[i * 4u + 3u] = 0xffu;
        }
        break;
    case RECOMP_D3D_TEXTURE_FORMAT_V16U16:
    case RECOMP_D3D_TEXTURE_FORMAT_LIN_V16U16:
        for (uint32_t i = 0u; i < texel_count; ++i) {
            const uint8_t u = static_cast<uint8_t>(src[i * 4u + 1u] + 128u);
            const uint8_t v = static_cast<uint8_t>(src[i * 4u + 3u] + 128u);
            dst[i * 4u + 0u] = 0xffu;
            dst[i * 4u + 1u] = v;
            dst[i * 4u + 2u] = u;
            dst[i * 4u + 3u] = 0xffu;
        }
        break;
    case RECOMP_D3D_TEXTURE_FORMAT_YUY2:
    case RECOMP_D3D_TEXTURE_FORMAT_UYVY: {
        const bool uyvy = (format_byte == RECOMP_D3D_TEXTURE_FORMAT_UYVY);
        const auto clamp_u8 = [](int x) -> uint8_t {
            return static_cast<uint8_t>(x < 0 ? 0 : (x > 255 ? 255 : x));
        };
        for (uint32_t i = 0u; i < texel_count; i += 2u) {
            const uint8_t *p = src + (i / 2u) * 4u;
            const int y0 = uyvy ? p[1] : p[0];
            const int u  = (uyvy ? p[0] : p[1]) - 128;
            const int y1 = uyvy ? p[3] : p[2];
            const int v  = (uyvy ? p[2] : p[3]) - 128;
            const auto write_yuv = [&](uint32_t idx, int y) {
                if (idx >= texel_count) return;
                const int c = y - 16;
                const int r = (298 * c + 409 * v + 128) >> 8;
                const int g = (298 * c - 100 * u - 208 * v + 128) >> 8;
                const int b = (298 * c + 516 * u + 128) >> 8;
                dst[idx * 4u + 0u] = clamp_u8(b);
                dst[idx * 4u + 1u] = clamp_u8(g);
                dst[idx * 4u + 2u] = clamp_u8(r);
                dst[idx * 4u + 3u] = 0xffu;
            };
            write_yuv(i, y0);
            write_yuv(i + 1u, y1);
        }
        break;
    }
    default:
        std::memset(dst, 0xff, static_cast<size_t>(texel_count) * 4u);
        break;
    }
}

void unpackLinearTextureToBgra8(const RecompD3dTextureDesc &desc, const uint8_t *src, uint8_t *dst)
{
    const uint32_t bpp_bytes = desc.bits_per_pixel / 8u;
    if (desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_LIN_A8R8G8B8) {
        for (uint32_t y = 0u; y < desc.height; ++y) {
            std::memcpy(dst + static_cast<size_t>(y) * desc.width * 4u,
                        src + static_cast<size_t>(y) * desc.pitch,
                        static_cast<size_t>(desc.width) * 4u);
        }
        return;
    }
    for (uint32_t y = 0u; y < desc.height; ++y) {
        convertRowMajorToBgra8(desc.format_byte,
                               src + static_cast<size_t>(y) * desc.pitch,
                               desc.width,
                               dst + static_cast<size_t>(y) * desc.width * 4u);
    }
    (void)bpp_bytes;
}

struct QueuedDraw {
    SDL_GPUGraphicsPipeline *pipeline = nullptr;
    uint32_t vertex_offset = 0;
    uint32_t vertex_size = 0;
    uint32_t index_offset = 0;
    uint32_t index_size = 0;
    uint32_t index_count = 0;
    int32_t base_vertex = 0;
    SDL_GPUTexture *texture = nullptr;
    SDL_GPUTexture *mask_texture = nullptr;
    SDL_GPUTexture *stage2_texture = nullptr;
    SDL_GPUTexture *stage3_texture = nullptr;
    SDL_GPUSampler *sampler0 = nullptr;
    SDL_GPUSampler *sampler1 = nullptr;
    SDL_GPUSampler *sampler2 = nullptr;
    SDL_GPUSampler *sampler3 = nullptr;
    bool use_extra_stages = false;
    uint32_t constant_color = 0;
    // D3D8 constant alpha: all four blend constants take the color's alpha.
    bool constant_alpha = false;
    uint8_t stencil_ref = 0;
    // Guest sub-rect viewport in host target pixels; zero width keeps the target.
    SDL_GPUViewport viewport{};
    uint32_t uniform_offset = 0;
    uint32_t vs_uniform_size = 0;
    uint32_t fs_uniform_size = 0;
    uint32_t program_offset = kNoProgramConstants;
    uint32_t vs_extra_size = 0;
    uint32_t fs_extra_offset = kNoProgramConstants;
    uint32_t fs_extra_size = 0;
    // Modern water: this draw reads the scene textures, or also renders into water_depth.
    bool water_scene = false;
    SDL_GPUGraphicsPipeline *water_depth_pipeline = nullptr;
};

struct DrawSegment {
    struct SliceCacheEntry {
        const void *src = nullptr;
        uint32_t size = 0u;
        uint32_t offset = 0u;
    };
    SDL_GPUTexture *target_color = nullptr;
    SDL_GPUTexture *target_depth = nullptr;
    float target_w = 0.0f;
    float target_h = 0.0f;
    bool water_depth_pending = false;  // a draw has a water_depth_pipeline
    std::vector<uint8_t> vertex_data;
    std::vector<uint8_t> index_data;
    std::vector<float> uniform_data;
    std::vector<QueuedDraw> draws;
    SliceCacheEntry vb_cache[64]{};
    SliceCacheEntry ib_cache[64]{};
};

struct ShaderPair {
    SDL_GPUShader *vertex_shader = nullptr;
    SDL_GPUShader *fragment_shader = nullptr;
};

struct PipelineKey {
    uint32_t fvf = 0;
    uint32_t vertex_stride = 0;
    uint32_t program_count = 0;
    uint64_t program_hash = 0;
    bool has_program_attrs = false;
    uint64_t program_attrs_hash = 0;
    uint64_t pixel_shader_hash = 0;
    bool has_fixed_stages = false;
    bool has_tex_transforms = false;
    SDL_GPUPrimitiveType primitive = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    RecompD3dCullMode cull_mode = RECOMP_D3D_CULL_NONE;
    SDL_GPUTextureFormat color_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_GPUTextureFormat depth_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_GPUSampleCount sample_count = SDL_GPU_SAMPLECOUNT_1;
    bool alpha_to_coverage = false;

    bool depth_test_enable = false;
    bool depth_write_enable = false;
    RecompD3dCompareFunc depth_func = RECOMP_D3D_COMPARE_LESS_EQUAL;
    bool stencil_enable = false;
    uint8_t stencil_read_mask = 0xff;
    uint8_t stencil_write_mask = 0xff;
    RecompD3dCompareFunc stencil_func = RECOMP_D3D_COMPARE_ALWAYS;
    RecompD3dStencilOp stencil_fail = RECOMP_D3D_STENCIL_KEEP;
    RecompD3dStencilOp stencil_zfail = RECOMP_D3D_STENCIL_KEEP;
    RecompD3dStencilOp stencil_pass = RECOMP_D3D_STENCIL_KEEP;

    bool blend_enable = false;
    uint8_t color_write_mask = 0x0f;
    RecompD3dBlendFactor src_factor = RECOMP_D3D_BLEND_ONE;
    RecompD3dBlendFactor dst_factor = RECOMP_D3D_BLEND_ZERO;
    RecompD3dBlendOp blend_op = RECOMP_D3D_BLEND_OP_ADD;

    bool operator==(const PipelineKey &o) const {
        return fvf == o.fvf &&
               vertex_stride == o.vertex_stride &&
               program_count == o.program_count &&
               program_hash == o.program_hash &&
               has_program_attrs == o.has_program_attrs &&
               program_attrs_hash == o.program_attrs_hash &&
               pixel_shader_hash == o.pixel_shader_hash &&
               has_fixed_stages == o.has_fixed_stages &&
               has_tex_transforms == o.has_tex_transforms &&
               primitive == o.primitive &&
               cull_mode == o.cull_mode &&
               color_format == o.color_format &&
               depth_format == o.depth_format &&
               sample_count == o.sample_count &&
               alpha_to_coverage == o.alpha_to_coverage &&
               depth_test_enable == o.depth_test_enable &&
               depth_write_enable == o.depth_write_enable &&
               depth_func == o.depth_func &&
               stencil_enable == o.stencil_enable &&
               stencil_read_mask == o.stencil_read_mask &&
               stencil_write_mask == o.stencil_write_mask &&
               stencil_func == o.stencil_func &&
               stencil_fail == o.stencil_fail &&
               stencil_zfail == o.stencil_zfail &&
               stencil_pass == o.stencil_pass &&
               blend_enable == o.blend_enable &&
               color_write_mask == o.color_write_mask &&
               src_factor == o.src_factor &&
               dst_factor == o.dst_factor &&
               blend_op == o.blend_op;
    }
};

struct PipelineKeyHash {
    size_t operator()(const PipelineKey &k) const {
        size_t h = k.fvf ^ (static_cast<size_t>(k.vertex_stride) << 8) ^ (static_cast<size_t>(k.program_count) << 16) ^ k.program_hash;
        h ^= k.program_attrs_hash * 0x9e3779b97f4a7c15ull;
        h ^= k.pixel_shader_hash * 0xbf58476d1ce4e5b9ull;
        h ^= (static_cast<size_t>(k.has_program_attrs) << 3) ^ (static_cast<size_t>(k.has_fixed_stages) << 5) ^ (static_cast<size_t>(k.has_tex_transforms) << 7);
        h ^= (static_cast<size_t>(k.primitive) << 24) ^ (static_cast<size_t>(k.cull_mode) << 28);
        h ^= (static_cast<size_t>(k.color_format) << 4) ^ (static_cast<size_t>(k.depth_format) << 12);
        h ^= (static_cast<size_t>(k.sample_count) << 30);
        h ^= (static_cast<size_t>(k.color_write_mask) << 20) ^ (static_cast<size_t>(k.blend_enable) << 27);
        h ^= (static_cast<size_t>(k.src_factor) << 2) ^ (static_cast<size_t>(k.dst_factor) << 6);
        h ^= (static_cast<size_t>(k.depth_test_enable) << 1) ^ (static_cast<size_t>(k.depth_func) << 8);
        h ^= (static_cast<size_t>(k.stencil_enable) << 15) ^ (static_cast<size_t>(k.stencil_func) << 18);
        return h;
    }
};

#ifdef __ANDROID__
// Android Dynamic Performance Framework (ADPF) via dlsym so minSdk 26 stays
// compatible while Android 12+ (Snapdragon 8s Gen 4 / HyperOS / ColorOS / Dimensity)
// boosts CPU & GPU clocks dynamically to maintain locked 60 FPS (16.67 ms target).
struct AndroidAdpfHint {
    void *manager = nullptr;
    void *session = nullptr;
    void (*report_work)(void *, int64_t) = nullptr;
    void (*close_session)(void *) = nullptr;
    std::chrono::steady_clock::time_point frame_start{};
    bool frame_started = false;

    void init(int32_t guest_tid, int32_t render_tid) {
        void *lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return;
        using GetMgrFn = void *(*)();
        using CreateFn = void *(*)(void *, const int32_t *, size_t, int64_t);
        using ReportFn = void (*)(void *, int64_t);
        using CloseFn = void (*)(void *);
        auto get_mgr = reinterpret_cast<GetMgrFn>(dlsym(lib, "APerformanceHint_getManager"));
        auto create = reinterpret_cast<CreateFn>(dlsym(lib, "APerformanceHint_createSession"));
        report_work = reinterpret_cast<ReportFn>(dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
        close_session = reinterpret_cast<CloseFn>(dlsym(lib, "APerformanceHint_closeSession"));
        if (!get_mgr || !create || !report_work) return;
        manager = get_mgr();
        if (!manager) return;
        int32_t tids[2] = {guest_tid, render_tid};
        const size_t count = (render_tid > 0 && render_tid != guest_tid) ? 2u : 1u;
        // 13.5 ms target work duration gives 3.17 ms headroom below 16.67 ms so
        // Qualcomm WALT / HyperOS keeps Prime + Big cores boosted on heavy stages.
        session = create(manager, tids, count, 13500000LL);
        if (session) {
            __android_log_print(ANDROID_LOG_INFO, "ProjectTenshinPerf",
                                "ADPF PerformanceHint session active (guest=%d render=%d target=13.5ms)",
                                guest_tid, render_tid);
        }
    }

    void onPresent() {
        const auto now = std::chrono::steady_clock::now();
        if (session && report_work && frame_started) {
            const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - frame_start).count();
            if (ns > 0 && ns < 500000000LL) {
                report_work(session, ns);
            }
        }
        frame_start = now;
        frame_started = true;
    }

    void shutdown() {
        if (session && close_session) {
            close_session(session);
        }
        session = nullptr;
    }
};

struct AsyncRenderJob {
    enum class Kind { Clear, CopyBackbuffer, UploadTexture, Gamma, Flush, Present } kind = Kind::Flush;
    SDL_GPUTexture *clear_color_tex = nullptr;
    SDL_GPUTexture *clear_depth_tex = nullptr;
    SDL_GPUTexture *copy_dst = nullptr;
    SDL_GPUTexture *upload_dst = nullptr;
    std::vector<uint8_t> upload_data;
    uint32_t upload_w = 0u;
    uint32_t upload_h = 0u;
    uint32_t upload_levels = 1u;
    uint32_t upload_block_bytes = 0u;
    uint8_t upload_bpp = 4u;
    bool upload_decompress_dxt = false;
    bool upload_gen_mips = false;
    bool gamma_enabled = false;
    std::vector<float> gamma_ramp;
    bool clear_color = false;
    bool clear_depth = false;
    bool clear_stencil = false;
    uint32_t color = 0u;
    float z = 1.0f;
    uint32_t stencil = 0u;
    DrawSegment segment;
    std::vector<SDL_GPUTexture *> retired;
    RecompOverlayText overlay{};
};
#endif

} // namespace

struct RecompD3dPresenter {
    RecompD3dPresenterConfig config{};
    std::thread::id owner_thread;
    SDL_Window *window = nullptr;
    SDL_GPUDevice *device = nullptr;
    SDL_GPUTexture *backbuffer_color = nullptr;
    SDL_GPUTexture *backbuffer_depth = nullptr;
    SDL_GPUTexture *backbuffer_resolve = nullptr;
    SDL_GPUTexture *backbuffer_copy = nullptr;
    bool copy_mips = false;  // backbuffer_copy and frontbuffer_copy carry mip chains
    bool frontbuffer_used = false;  // Present refreshes frontbuffer_copy once a draw reads it
    SDL_GPUTexture *frontbuffer_copy = nullptr;
    SDL_GPUTexture *present_texture = nullptr;  // the shown picture with mips, for a smaller window
    bool present_texture_failed = false;  // creation failed once; blit from mip 0 from then on
    SDL_GPUTexture *dummy_texture = nullptr;
    uint32_t msaa_count = 1u;
    SDL_GPUSampleCount msaa_samples = SDL_GPU_SAMPLECOUNT_1;

    // Persistent samplers
    SDL_GPUSampler *point_sampler = nullptr;
    SDL_GPUSampler *filter_sampler = nullptr;
    SDL_GPUSampler *program_mask_sampler = nullptr;
    SDL_GPUSampler *address_samplers[6][6][4]{}; // [address_u][address_v][filter_bits]

    // Persistent dynamic ring buffers
    SDL_GPUBuffer *draw_vertex_buffer = nullptr;
    SDL_GPUBuffer *draw_index_buffer = nullptr;
    SDL_GPUTransferBuffer *draw_vertex_transfer = nullptr;
    SDL_GPUTransferBuffer *draw_index_transfer = nullptr;
    SDL_GPUTransferBuffer *tex_upload_transfer = nullptr;
    uint32_t tex_upload_capacity = 0u;
    uint32_t draw_vertex_capacity = kInitialVertexCapacity;
    uint32_t draw_index_capacity = kInitialIndexCapacity;
    uint32_t draw_vertex_used = 0u;
    uint32_t draw_index_used = 0u;

    // Current segment batch
    DrawSegment segment;

    // Active command buffer
    SDL_GPUCommandBuffer *current_command_buffer = nullptr;

    // Shader & Pipeline caches
    std::mutex shader_mutex;
    std::mutex pipeline_mutex;
    std::unordered_map<uint64_t, ShaderPair> shader_cache;
    std::unordered_map<uint64_t, SDL_GPUShader *> vs_cache;
    std::unordered_map<uint64_t, SDL_GPUShader *> fs_cache;
    std::unordered_map<PipelineKey, SDL_GPUGraphicsPipeline *, PipelineKeyHash> pipelines;
    std::atomic<bool> precompile_stop{false};

    // Texture cache
    std::vector<TextureEntry> textures = std::vector<TextureEntry>(kTextureSlots);
    std::unordered_multimap<uint32_t, uint32_t> texture_index;
    uint32_t texture_count = 0u;
    uint32_t next_texture_slot = 0u;
    // Fast direct-mapped L1 texture cache (static non-linear, non-palettized textures)
    struct TexL1Entry {
        uint32_t data = 0u;
        uint32_t slot = UINT32_MAX;
    };
    TexL1Entry tex_l1[128]{};
    // Cache textures replaced while queued draws still bind them; flushSegment
    // releases them once those draws are recorded.
    std::vector<SDL_GPUTexture *> retired_textures;

    // Render / depth targets
    std::vector<RenderTargetEntry> render_targets;
    std::vector<DepthTargetEntry> depth_targets;
    uint32_t rt_addrs[32]{};
    uint32_t rt_addr_count = 0u;
    uint64_t target_bytes = 0u;

    bool close_requested = false;
    uint32_t present_count = 0u;
    uint32_t draw_count = 0u;

    // RECOMP_PERF_COUNTER: present rate and gaps, reported once per second.
    bool performance_counter = false;
    std::chrono::steady_clock::time_point second_start{}, last_present{};
    uint32_t second_presents = 0u;
    double second_max_ms = 0.0;
    uint32_t second_flushes = 0u;
    uint32_t second_tex_uploads = 0u;
    uint32_t second_pipes = 0u;
    double second_flush_ms = 0.0;
    double second_draw_ms = 0.0;
    double second_swap_ms = 0.0;
    double second_submit_ms = 0.0;
    double second_drain_ms = 0.0;
    double second_wait_ms = 0.0;
#ifdef __ANDROID__
    AndroidAdpfHint adpf;
    // Dedicated Vulkan render thread offloading flushSegment + Present off the guest core.
    std::thread render_thread;
    std::mutex render_mutex;
    std::condition_variable render_cv;
    std::deque<AsyncRenderJob> render_queue;
    std::vector<DrawSegment> render_free_segments;
    std::atomic<int32_t> render_tid{0};
    std::atomic<bool> app_backgrounded{false};
    bool render_busy = false;
    bool render_stop = false;
    uint32_t render_pending_presents = 0u;
#endif

    float scale = 1.0f;
    bool widescreen = false;
    uint32_t aspect_w = 16u, aspect_h = 9u; // widescreen shape, from RECOMP_D3D_WIDESCREEN

    // SetGammaRamp applies when a frame is shown; guest reads stay uncorrected.
    bool gamma_enabled = false;
    float gamma_ramp[256][4]{};
    SDL_GPUGraphicsPipeline *gamma_pipeline = nullptr;
    SDL_GPUTexture *gamma_target = nullptr;
    unsigned frame_dump_count = 0u;
    uint64_t next_frame_dump_ms = 0u;
    bool use_spirv = false;
    bool backbuffer_resolved = false;
    SDL_GPUTextureFormat depth_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT;
    bool a8_supported = true;
    bool bc1_supported = true;
    bool bc2_supported = true;
    bool bc3_supported = true;
    bool bc7_supported = false;
    bool simple_water = false;

    /* Modern water reads the scene drawn before it: a color copy taken at
       the frame's first water draw, and a single-sample depth that the
       depth-writing draws render into a second time, since SDL_GPU cannot
       sample multisampled depth. That second pass runs while water was drawn
       this frame or the last. */
    SDL_GPUTexture *water_color = nullptr;
    SDL_GPUTexture *water_depth = nullptr;
    uint32_t water_present = UINT32_MAX;       // present_count at the last water draw
    uint32_t water_copy_present = UINT32_MAX;  // present_count whose scene water_color holds
    bool water_depth_live = false;             // water_depth was cleared with the main depth this frame

    // Consecutive draws usually share a pipeline; skip the map lookup.
    PipelineKey last_pkey{};
    SDL_GPUGraphicsPipeline *last_pipeline = nullptr;
    struct PipeL1Entry {
        PipelineKey key{};
        SDL_GPUGraphicsPipeline *pipe = nullptr;
    };
    PipeL1Entry pipe_l1[128]{};
};

inline uint32_t mainHeight(const RecompD3dPresenter *p) {
    return static_cast<uint32_t>(p->config.height * p->scale + 0.5f);
}

inline uint32_t presentClientWidth(const RecompD3dPresenter *p, uint32_t height) {
    return static_cast<uint32_t>(p->widescreen
        ? (height * p->aspect_w + p->aspect_h - 1u) / p->aspect_h
        : (height * 4u + 1u) / 3u);
}

inline uint32_t mainWidth(const RecompD3dPresenter *p) {
    return p->scale == 1.0f
        ? p->config.width
        : presentClientWidth(p, mainHeight(p));
}

inline RecompWidescreen2dScale widescreen2dScale(const RecompD3dPresenter *p,
    float left, float right, float top, float bottom) {
    return recomp_widescreen_2d_scale(static_cast<float>(p->config.width),
        static_cast<float>(p->config.height), p->aspect_w, p->aspect_h,
        left, right, top, bottom);
}

namespace {

RecompD3dPresenter *active_presenter = nullptr;
bool immediate_present_setting = false;

// The guest paces itself to 60 Hz. On Linux (gamescope on Steam Deck),
// MAILBOX presents without a second wait for the swapchain.
bool preferMailbox(bool immediate)
{
#ifdef __linux__
    (void)immediate;
    return true;
#else
    return immediate;
#endif
}

/* The Windows virtual-key code of each key the keyboard model tracks, so it
   latches presses between samples as on Windows. */
uint32_t virtualKey(SDL_Scancode code)
{
    if (code >= SDL_SCANCODE_A && code <= SDL_SCANCODE_Z) return 'A' + (code - SDL_SCANCODE_A);
    switch (code) {
    case SDL_SCANCODE_BACKSPACE: return 0x08u;
    case SDL_SCANCODE_RETURN: return 0x0du;
    case SDL_SCANCODE_ESCAPE: return 0x1bu;
    case SDL_SCANCODE_LEFT: return 0x25u;
    case SDL_SCANCODE_UP: return 0x26u;
    case SDL_SCANCODE_RIGHT: return 0x27u;
    case SDL_SCANCODE_DOWN: return 0x28u;
    default: return RECOMP_INPUT_KEY_COUNT;
    }
}

#if defined(__ANDROID__) && defined(RECOMP_ANDROID_TOUCH_OVERLAY)
extern "C" void recomp_android_touch_handle_event(const SDL_Event *event, int width, int height);
#endif

void pumpEvents(RecompD3dPresenter *presenter)
{
    SDL_PumpEvents();
#if defined(__ANDROID__) && defined(RECOMP_ANDROID_TOUCH_OVERLAY)
    // Poll SDL gamepads on the real presenter thread so Bluetooth/USB hotplug
    // is detected immediately on Android and the touch overlay hides cleanly.
    {
        static Uint64 last_pad_poll = 0u;
        const Uint64 now = SDL_GetTicks();
        if (now - last_pad_poll >= 500u) {
            last_pad_poll = now;
            SDL_UpdateGamepads();
        }
    }
#endif
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
#if defined(__ANDROID__) && defined(RECOMP_ANDROID_TOUCH_OVERLAY)
        if (event.type == SDL_EVENT_FINGER_DOWN ||
            event.type == SDL_EVENT_FINGER_MOTION ||
            event.type == SDL_EVENT_FINGER_UP ||
            event.type == SDL_EVENT_FINGER_CANCELED) {
            int w = 0, h = 0;
            if (presenter->window) SDL_GetWindowSizeInPixels(presenter->window, &w, &h);
            recomp_android_touch_handle_event(&event, w, h);
        }
#endif
        // F11 and Alt+Enter switch fullscreen and never reach the game.
        if (event.type == SDL_EVENT_KEY_DOWN && (event.key.key == SDLK_F11 ||
                ((event.key.mod & SDL_KMOD_ALT) != 0 && (event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER)))) {
            if (!event.key.repeat)
                SDL_SetWindowFullscreen(presenter->window, (SDL_GetWindowFlags(presenter->window) & SDL_WINDOW_FULLSCREEN) == 0);
            continue;
        }
        if (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) {
            const uint32_t key = virtualKey(event.key.scancode);
            const bool down = event.type == SDL_EVENT_KEY_DOWN;
            if (!event.key.repeat) recomp_input_keyboard_event(key, down);
            // Backspace, Enter and Esc are typed text too, as WM_CHAR sends them.
            if (down && (key == 0x08u || key == 0x0du || key == 0x1bu)) recomp_input_keyboard_char(key);
        } else if (event.type == SDL_EVENT_TEXT_INPUT) {
            for (const char *c = event.text.text; *c != '\0'; ++c)
                recomp_input_keyboard_char(static_cast<unsigned char>(*c));
        } else if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST) {
            recomp_input_keyboard_reset();
        } else if (event.type == SDL_EVENT_QUIT) {
            presenter->close_requested = true;
        } else if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
            if (!presenter->window || event.window.windowID == 0 ||
                event.window.windowID == SDL_GetWindowID(presenter->window)) {
                presenter->close_requested = true;
            }
        }
    }
}

void reportPerformance(RecompD3dPresenter *presenter)
{
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    if (presenter->second_presents++ == 0u) presenter->second_start = now;
    else presenter->second_max_ms = std::max(presenter->second_max_ms,
        std::chrono::duration<double, std::milli>(now - presenter->last_present).count());
    presenter->last_present = now;
    const double elapsed_ms = std::chrono::duration<double, std::milli>(now - presenter->second_start).count();
    if (elapsed_ms < 1000.0) return;
    const uint32_t frames = presenter->second_presents - 1u;
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "ProjectTenshinPerf",
        "present=%u fps=%.2f frame_ms=%.2f max_ms=%.1f draws=%u flushes=%u tex_up=%u pipes=%u draw_ms=%.2f flush_ms=%.2f swap_ms=%.2f submit_ms=%.2f drain_ms=%.2f wait_ms=%.2f",
        presenter->present_count, frames * 1000.0 / elapsed_ms, elapsed_ms / frames,
        presenter->second_max_ms, presenter->draw_count / frames,
        presenter->second_flushes / frames, presenter->second_tex_uploads,
        presenter->second_pipes, presenter->second_draw_ms / frames,
        presenter->second_flush_ms / frames,
        presenter->second_swap_ms / frames, presenter->second_submit_ms / frames,
        presenter->second_drain_ms / frames, presenter->second_wait_ms / frames);
#else
    std::fprintf(stderr, "recomp performance: present=%u fps=%.2f frame_ms=%.3f max_ms=%.1f draws=%u pipes=%u\n",
        presenter->present_count, frames * 1000.0 / elapsed_ms, elapsed_ms / frames,
        presenter->second_max_ms, presenter->draw_count / frames, presenter->second_pipes);
#endif
    presenter->second_presents = 1u;
    presenter->second_start = now;
    presenter->second_max_ms = 0.0;
    presenter->second_flushes = 0u;
    presenter->second_tex_uploads = 0u;
    presenter->second_pipes = 0u;
    presenter->second_draw_ms = 0.0;
    presenter->second_flush_ms = 0.0;
    presenter->second_swap_ms = 0.0;
    presenter->second_submit_ms = 0.0;
    presenter->second_drain_ms = 0.0;
    presenter->second_wait_ms = 0.0;
    presenter->draw_count = 0u;
}

/* RECOMP_D3D_FRAME_DUMP: which dump, if any, this present writes, with the
   same _AT, _COUNT and _INTERVAL_MS rules as the D3D11 presenter. */
const char *frameDumpPath(RecompD3dPresenter *presenter, uint32_t present_count, char (&burst)[1024])
{
    const char *path = std::getenv("RECOMP_D3D_FRAME_DUMP");
    if (path == nullptr) return nullptr;
    const char *count_text = std::getenv("RECOMP_D3D_FRAME_DUMP_COUNT");
    const unsigned count = count_text ? static_cast<unsigned>(std::strtoul(count_text, nullptr, 10)) : 1u;
    if (presenter->frame_dump_count >= (count == 0u ? 1u : count)) return nullptr;
    const char *at_text = std::getenv("RECOMP_D3D_FRAME_DUMP_AT");
    const unsigned at = at_text ? static_cast<unsigned>(std::strtoul(at_text, nullptr, 10)) : 1u;
    if (present_count < at) return nullptr;
    const char *interval_text = std::getenv("RECOMP_D3D_FRAME_DUMP_INTERVAL_MS");
    const uint64_t interval_ms = interval_text ? std::strtoul(interval_text, nullptr, 10) : 0u;
    const uint64_t now = SDL_GetTicks();
    if (now < presenter->next_frame_dump_ms) return nullptr;
    presenter->next_frame_dump_ms = now + interval_ms;
    const unsigned index = presenter->frame_dump_count++;
    if (count > 1u) {
        std::snprintf(burst, sizeof burst, "%s.%03u.bmp", path, index);
        return burst;
    }
    return path;
}

/* Writes BGRA rows, top row first, as a bottom-up 24-bit BMP. */
void writeBmp(const char *path, const uint8_t *pixels, uint32_t width, uint32_t height)
{
    const uint32_t row_bytes = width * 3u;
    const uint32_t padded = (row_bytes + 3u) & ~3u;
    const uint32_t image_bytes = padded * height;
    FILE *file = std::fopen(path, "wb");
    if (file == nullptr) return;
    uint8_t header[54]{};
    const uint32_t total = 54u + image_bytes, offset = 54u, info_size = 40u;
    const uint16_t planes = 1u, bpp = 24u;
    header[0] = 'B';
    header[1] = 'M';
    std::memcpy(header + 2, &total, 4);
    std::memcpy(header + 10, &offset, 4);
    std::memcpy(header + 14, &info_size, 4);
    std::memcpy(header + 18, &width, 4);
    std::memcpy(header + 22, &height, 4);
    std::memcpy(header + 26, &planes, 2);
    std::memcpy(header + 28, &bpp, 2);
    std::memcpy(header + 34, &image_bytes, 4);
    std::fwrite(header, 1, sizeof header, file);
    std::vector<uint8_t> row(padded, 0u);
    for (uint32_t y = 0u; y < height; ++y) {
        const uint8_t *src = pixels + static_cast<size_t>(height - 1u - y) * width * 4u;
        for (uint32_t x = 0u; x < width; ++x) std::memcpy(&row[x * 3u], src + x * 4u, 3u);
        std::fwrite(row.data(), 1, padded, file);
    }
    std::fclose(file);
}

SDL_GPUCommandBuffer *getCommandBuffer(RecompD3dPresenter *presenter)
{
    if (!presenter->current_command_buffer) {
        presenter->current_command_buffer = SDL_AcquireGPUCommandBuffer(presenter->device);
    }
    return presenter->current_command_buffer;
}

void ensureBackbufferResolved(RecompD3dPresenter *presenter)
{
    if (!presenter->backbuffer_resolved && presenter->msaa_samples != SDL_GPU_SAMPLECOUNT_1 &&
        presenter->backbuffer_resolve && presenter->backbuffer_color &&
        presenter->backbuffer_resolve != presenter->backbuffer_color) {
        SDL_GPUCommandBuffer *cmdbuf = getCommandBuffer(presenter);
        SDL_GPUColorTargetInfo color_info{};
        color_info.texture = presenter->backbuffer_color;
        color_info.load_op = SDL_GPU_LOADOP_LOAD;
        color_info.store_op = SDL_GPU_STOREOP_RESOLVE_AND_STORE;
        color_info.resolve_texture = presenter->backbuffer_resolve;
        SDL_GPURenderPass *rpass = SDL_BeginGPURenderPass(cmdbuf, &color_info, 1, nullptr);
        if (rpass) {
            SDL_EndGPURenderPass(rpass);
        }
        presenter->backbuffer_resolved = true;
    }
}

uint32_t mipLevels(uint32_t width, uint32_t height)
{
    uint32_t levels = 1u;
    while (((std::max)(width, height) >> levels) != 0u) ++levels;
    return levels;
}

/* The mip whose texels cover the window's pixels, so the blit averages what it
   drops instead of taking one bilinear tap from level 0. An upscale keeps 0.
   Outside the anonymous namespace so the presenter test can call it. */
} // namespace
uint32_t presentMipLevel(uint32_t width, uint32_t height,
    uint32_t destination_width, uint32_t destination_height)
{
    if (destination_width == 0u || destination_height == 0u) return 0u;
    const float ratio = (std::max)(static_cast<float>(width) / destination_width,
        static_cast<float>(height) / destination_height);
    if (ratio < 2.0f) return 0u;
    const uint32_t last = mipLevels(width, height) - 1u;
    return (std::min)(static_cast<uint32_t>(std::floor(std::log2(ratio))), last);
}
namespace {

// Creates the mipped present copy once per main target size (a shape change drops it).
bool ensurePresentTexture(RecompD3dPresenter *presenter)
{
    if (presenter->present_texture != nullptr) return true;
    if (presenter->present_texture_failed) return false;
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    info.width = mainWidth(presenter);
    info.height = mainHeight(presenter);
    info.layer_count_or_depth = 1;
    info.num_levels = mipLevels(info.width, info.height);
    presenter->present_texture = SDL_CreateGPUTexture(presenter->device, &info);
    if (presenter->present_texture == nullptr) {
        presenter->present_texture_failed = true;  // no full-size allocation retry every present
        std::fprintf(stderr, "recomp d3d presenter: present mips unavailable: %s\n", SDL_GetError());
        return false;
    }
    return true;
}

// Modern water's depth pass runs while water was drawn this frame or the last.
bool waterDepthWanted(const RecompD3dPresenter *p)
{
    return p->water_present != UINT32_MAX && p->present_count - p->water_present <= 1u;
}

// Creates modern water's scene textures once; false when the device cannot.
bool ensureWaterTargets(RecompD3dPresenter *p)
{
    if (p->water_depth) return true;
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    info.width = mainWidth(p);
    info.height = mainHeight(p);
    info.layer_count_or_depth = 1;
    info.num_levels = 1;
    if (!p->water_color) p->water_color = SDL_CreateGPUTexture(p->device, &info);
    info.format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
    if (p->water_color && SDL_GPUTextureSupportsFormat(p->device, info.format, info.type, info.usage)) {
        p->water_depth = SDL_CreateGPUTexture(p->device, &info);
    }
    return p->water_depth != nullptr;
}

void unindexTexture(RecompD3dPresenter *presenter, uint32_t slot)
{
    const uint32_t data = presenter->textures[slot].data;
    auto &l1 = presenter->tex_l1[(data >> 6u) & 127u];
    if (l1.slot == slot) {
        l1.data = 0u;
        l1.slot = UINT32_MAX;
    }
    const auto range = presenter->texture_index.equal_range(data);
    for (auto it = range.first; it != range.second; ++it) {
        if (it->second == slot) {
            presenter->texture_index.erase(it);
            return;
        }
    }
}

void retireTexture(RecompD3dPresenter *presenter, TextureEntry &entry)
{
    if (entry.texture) presenter->retired_textures.push_back(entry.texture);
    entry.texture = nullptr;
}

void releaseRetiredTextures(RecompD3dPresenter *presenter)
{
    for (SDL_GPUTexture *texture : presenter->retired_textures) {
        SDL_ReleaseGPUTexture(presenter->device, texture);
    }
    presenter->retired_textures.clear();
}

inline bool hasRenderTargetAddress(const RecompD3dPresenter *presenter, uint32_t data)
{
    const uint32_t n = presenter->rt_addr_count;
    for (uint32_t i = 0u; i < n; ++i) {
        if (presenter->rt_addrs[i] == data) return true;
    }
    return n >= 32u;
}

RenderTargetEntry *findRenderTarget(RecompD3dPresenter *presenter, const RecompD3dTextureDesc &desc)
{
    if (!hasRenderTargetAddress(presenter, desc.data)) return nullptr;
    for (auto &entry : presenter->render_targets) {
        if (entry.desc.data == desc.data && entry.desc.width == desc.width && entry.desc.height == desc.height) {
            return &entry;
        }
    }
    return nullptr;
}

/* As in the D3D11 presenter, a target that cannot be created declines the
   clear or draw; falling back to the back buffer would put it on screen. */
RecompD3dPresenterError findOrCreateRenderTarget(
    RecompD3dPresenter *presenter, const RecompD3dTextureDesc &desc, RenderTargetEntry *&entry)
{
    entry = findRenderTarget(presenter, desc);
    if (entry) return RECOMP_D3D_PRESENTER_OK;
    const uint64_t bytes = static_cast<uint64_t>(desc.width) * desc.height * 4u;
    if (bytes > kTargetByteLimit - presenter->target_bytes) {
        std::fprintf(stderr, "recomp d3d presenter: target memory budget exhausted\n");
        return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
    }
    SDL_GPUTextureCreateInfo rt_info{};
    rt_info.type = SDL_GPU_TEXTURETYPE_2D;
    rt_info.format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    rt_info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    rt_info.width = desc.width;
    rt_info.height = desc.height;
    rt_info.layer_count_or_depth = 1;
    rt_info.num_levels = 1;
    SDL_GPUTexture *texture = SDL_CreateGPUTexture(presenter->device, &rt_info);
    if (!texture) {
        std::fprintf(stderr, "recomp d3d presenter: render target create failed data=0x%08X size=%ux%u: %s\n",
            desc.data, desc.width, desc.height, SDL_GetError());
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    presenter->render_targets.push_back({desc, texture, desc.width, desc.height});
    if (presenter->rt_addr_count < 32u) {
        bool seen = false;
        for (uint32_t i = 0u; i < presenter->rt_addr_count; ++i) {
            if (presenter->rt_addrs[i] == desc.data) { seen = true; break; }
        }
        if (!seen) presenter->rt_addrs[presenter->rt_addr_count++] = desc.data;
    }
    presenter->target_bytes += bytes;
    // Invalidate L1 texture slot so a newly created RT never aliases a stale CPU texture.
    auto &l1 = presenter->tex_l1[(desc.data >> 6u) & 127u];
    if (l1.data == desc.data) {
        l1.data = 0u;
        l1.slot = UINT32_MAX;
    }
    entry = &presenter->render_targets.back();
    return RECOMP_D3D_PRESENTER_OK;
}

SDL_GPUTexture *lookupDepthTarget(
    RecompD3dPresenter *presenter,
    const RecompD3dPresenterTarget &target)
{
    if (target.no_depth) {
        return nullptr;
    }
    if (!target.custom_depth && !target.offscreen) {
        return presenter->backbuffer_depth;
    }

    const uint32_t guest_width = target.offscreen ? target.color.width : presenter->config.width;
    const uint32_t guest_height = target.offscreen ? target.color.height : presenter->config.height;
    if (guest_width == 0u || guest_height == 0u) {
        return nullptr;
    }

    RecompD3dTextureDesc key_desc{};
    if (target.custom_depth) {
        key_desc = target.depth;
        if (key_desc.data == 0u || key_desc.width < guest_width || key_desc.height < guest_height) {
            return nullptr;
        }
        key_desc.width = guest_width;
        key_desc.height = guest_height;
    } else {
        /* Xbox allows an offscreen color RT (e.g. PDO's 512x384 main 3D scene)
           to pair with the device's default depth buffer. Host Vulkan/Metal
           require matching attachment dimensions, so allocate an offscreen
           depth target keyed by (data=0, guest_width, guest_height). */
        key_desc.data = 0u;
        key_desc.width = guest_width;
        key_desc.height = guest_height;
        key_desc.depth = true;
    }

    /* A custom depth bound with the main target must match its host size and
       samples, as in the D3D11 presenter; like the main target, it is outside
       the offscreen budget. */
    const bool host_main = !target.offscreen &&
        (presenter->scale != 1.0f || presenter->msaa_count > 1u);
    for (const auto &entry : presenter->depth_targets) {
        if (entry.desc.data == key_desc.data && entry.desc.width == key_desc.width &&
            entry.desc.height == key_desc.height && entry.host_main == host_main) {
            return entry.texture;
        }
    }

    const uint32_t width = host_main ? mainWidth(presenter) : key_desc.width;
    const uint32_t height = host_main ? mainHeight(presenter) : key_desc.height;
    const uint64_t bytes = host_main ? 0u : static_cast<uint64_t>(width) * height * 4u;
    if (bytes > kTargetByteLimit - presenter->target_bytes) {
        return nullptr;
    }

    SDL_GPUTextureCreateInfo dt_info{};
    dt_info.type = SDL_GPU_TEXTURETYPE_2D;
    dt_info.format = presenter->depth_format;
    dt_info.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
    const bool sampleable = !host_main &&
        SDL_GPUTextureSupportsFormat(presenter->device, presenter->depth_format, SDL_GPU_TEXTURETYPE_2D,
                                     SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    if (sampleable) {
        dt_info.usage |= SDL_GPU_TEXTUREUSAGE_SAMPLER;
    }
    dt_info.width = width;
    dt_info.height = height;
    dt_info.layer_count_or_depth = 1;
    dt_info.num_levels = 1;
    dt_info.sample_count = host_main ? presenter->msaa_samples : SDL_GPU_SAMPLECOUNT_1;
    SDL_GPUTexture *new_dt = SDL_CreateGPUTexture(presenter->device, &dt_info);
    if (!new_dt) return nullptr;

    presenter->depth_targets.push_back({key_desc, new_dt, bytes, host_main, sampleable});
    presenter->target_bytes += bytes;
    return new_dt;
}

SDL_GPUSampler *lookupDrawSampler(RecompD3dPresenter *presenter, uint32_t address_u, uint32_t address_v,
                                  uint8_t mag_filter = 0u, uint8_t min_filter = 0u, uint8_t mip_filter = 2u)
{
    uint32_t u = address_u <= 5u ? address_u : 1u;
    uint32_t v = address_v <= 5u ? address_v : 1u;
    const bool point = (mag_filter == 1u && min_filter == 1u);
    const bool no_mip = (mip_filter == 0u);
    const uint32_t fidx = (point ? 1u : 0u) | (no_mip ? 2u : 0u);
    if (presenter->address_samplers[u][v][fidx] != nullptr) {
        return presenter->address_samplers[u][v][fidx];
    }

    SDL_GPUSamplerCreateInfo desc{};
    desc.min_filter = point ? SDL_GPU_FILTER_NEAREST : SDL_GPU_FILTER_LINEAR;
    desc.mag_filter = point ? SDL_GPU_FILTER_NEAREST : SDL_GPU_FILTER_LINEAR;
    desc.mipmap_mode = point ? SDL_GPU_SAMPLERMIPMAPMODE_NEAREST : SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
    desc.address_mode_u = hostAddressMode(u);
    desc.address_mode_v = hostAddressMode(v);
    desc.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    const float aniso = (!point && !no_mip) ? recomp_custom_textures_anisotropy() : 1.0f;
    desc.enable_anisotropy = aniso > 1.0f;
    desc.max_anisotropy = aniso > 1.0f ? aniso : 1.0f;
    desc.max_lod = no_mip ? 0.0f : 1000.0f;
    presenter->address_samplers[u][v][fidx] = SDL_CreateGPUSampler(presenter->device, &desc);
    return presenter->address_samplers[u][v][fidx] ? presenter->address_samplers[u][v][fidx] : presenter->filter_sampler;
}

bool ensureDynamicBuffers(RecompD3dPresenter *presenter, uint32_t req_vbytes, uint32_t req_ibytes)
{
    if (req_vbytes > presenter->draw_vertex_capacity) {
        if (presenter->current_command_buffer) {
            SDL_SubmitGPUCommandBuffer(presenter->current_command_buffer);
            presenter->current_command_buffer = nullptr;
        }
        uint32_t new_cap = std::max(req_vbytes * 2u, presenter->draw_vertex_capacity * 2u);
        if (presenter->draw_vertex_buffer) SDL_ReleaseGPUBuffer(presenter->device, presenter->draw_vertex_buffer);
        if (presenter->draw_vertex_transfer) SDL_ReleaseGPUTransferBuffer(presenter->device, presenter->draw_vertex_transfer);

        SDL_GPUBufferCreateInfo binfo{SDL_GPU_BUFFERUSAGE_VERTEX, new_cap, 0};
        presenter->draw_vertex_buffer = SDL_CreateGPUBuffer(presenter->device, &binfo);
        SDL_GPUTransferBufferCreateInfo tinfo{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, new_cap, 0};
        presenter->draw_vertex_transfer = SDL_CreateGPUTransferBuffer(presenter->device, &tinfo);
        presenter->draw_vertex_capacity = new_cap;
        presenter->draw_vertex_used = 0u;
        if (!presenter->draw_vertex_buffer || !presenter->draw_vertex_transfer) {
            presenter->draw_vertex_capacity = 0u;  // the next flush retries the allocation
            return false;
        }
    }

    if (req_ibytes > presenter->draw_index_capacity) {
        if (presenter->current_command_buffer) {
            SDL_SubmitGPUCommandBuffer(presenter->current_command_buffer);
            presenter->current_command_buffer = nullptr;
        }
        uint32_t new_cap = std::max(req_ibytes * 2u, presenter->draw_index_capacity * 2u);
        if (presenter->draw_index_buffer) SDL_ReleaseGPUBuffer(presenter->device, presenter->draw_index_buffer);
        if (presenter->draw_index_transfer) SDL_ReleaseGPUTransferBuffer(presenter->device, presenter->draw_index_transfer);

        SDL_GPUBufferCreateInfo binfo{SDL_GPU_BUFFERUSAGE_INDEX, new_cap, 0};
        presenter->draw_index_buffer = SDL_CreateGPUBuffer(presenter->device, &binfo);
        SDL_GPUTransferBufferCreateInfo tinfo{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, new_cap, 0};
        presenter->draw_index_transfer = SDL_CreateGPUTransferBuffer(presenter->device, &tinfo);
        presenter->draw_index_capacity = new_cap;
        presenter->draw_index_used = 0u;
        if (!presenter->draw_index_buffer || !presenter->draw_index_transfer) {
            presenter->draw_index_capacity = 0u;
            return false;
        }
    }
    return true;
}

void flushSegment(RecompD3dPresenter *presenter);
void drainRenderThread(RecompD3dPresenter *presenter);

SDL_GPUTransferBuffer *acquireTexTransfer(RecompD3dPresenter *presenter, uint32_t bytes)
{
    if (bytes == 0u) return nullptr;
    if (!presenter->tex_upload_transfer || presenter->tex_upload_capacity < bytes) {
        if (presenter->tex_upload_transfer) {
            SDL_ReleaseGPUTransferBuffer(presenter->device, presenter->tex_upload_transfer);
            presenter->tex_upload_transfer = nullptr;
            presenter->tex_upload_capacity = 0u;
        }
        const uint32_t cap = std::max(bytes, 4u * 1024u * 1024u);
        SDL_GPUTransferBufferCreateInfo tbuf_info{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, cap, 0};
        presenter->tex_upload_transfer = SDL_CreateGPUTransferBuffer(presenter->device, &tbuf_info);
        if (presenter->tex_upload_transfer) presenter->tex_upload_capacity = cap;
    }
    return presenter->tex_upload_transfer;
}

struct TextureView {
    const RecompD3dTextureDesc *desc = nullptr;
    const void *texture_bytes = nullptr;
    uint32_t texture_byte_count = 0u;
    const void *palette_bytes = nullptr;
    uint32_t palette_byte_count = 0u;
    bool is_backbuffer = false;
    bool is_front_buffer = false;
};

static bool decodeGuestMip0ToBgra8(
    const RecompD3dTextureDesc &desc,
    const void *texture_bytes,
    uint32_t texture_byte_count,
    const uint8_t *padded_palette,
    std::vector<uint8_t> &out_bgra)
{
    if (!texture_bytes || desc.width == 0u || desc.height == 0u) return false;
    const size_t texels = static_cast<size_t>(desc.width) * desc.height;
    out_bgra.resize(texels * 4u);
    const auto *src = static_cast<const uint8_t *>(texture_bytes);
    const bool palettized = desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_P8;
    const bool linear_tex = desc.linear && isLinearTextureFormat(desc.format_byte);
    const bool compressed = desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT1 ||
                            desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT3 ||
                            desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT5;
    if (compressed) {
        const uint32_t block_bytes = (desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT1) ? 8u : 16u;
        const size_t need = static_cast<size_t>((desc.width + 3u) / 4u) * ((desc.height + 3u) / 4u) * block_bytes;
        if (need > texture_byte_count) return false;
        decodeDxtMipToBgra8(desc.format_byte, src, out_bgra.data(), desc.width, desc.height);
        return true;
    }
    if (linear_tex) {
        unpackLinearTextureToBgra8(desc, src, out_bgra.data());
        return true;
    }
    if (palettized) {
        if (!padded_palette || texels > texture_byte_count) return false;
        std::vector<uint8_t> idx(texels);
        if (!recomp_d3d_texture_unswizzle(src, idx.data(), desc.width, desc.height, 1u)) return false;
        for (size_t i = 0u; i < texels; ++i) {
            std::memcpy(out_bgra.data() + i * 4u, padded_palette + idx[i] * 4u, 4u);
        }
        return true;
    }
    if (!desc.linear && isSwizzledTextureFormat(desc.format_byte)) {
        const uint32_t texel_bytes = desc.bits_per_pixel / 8u;
        if (texel_bytes == 0u || texels * texel_bytes > texture_byte_count) return false;
        if (desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8) {
            return recomp_d3d_texture_unswizzle(src, out_bgra.data(), desc.width, desc.height, 4u);
        }
        std::vector<uint8_t> raw(texels * texel_bytes);
        if (!recomp_d3d_texture_unswizzle(src, raw.data(), desc.width, desc.height, texel_bytes)) return false;
        if (desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_A8) {
            for (size_t i = 0u; i < texels; ++i) {
                out_bgra[i * 4u + 0u] = 0xffu;
                out_bgra[i * 4u + 1u] = 0xffu;
                out_bgra[i * 4u + 2u] = 0xffu;
                out_bgra[i * 4u + 3u] = raw[i];
            }
            return true;
        }
        convertRowMajorToBgra8(desc.format_byte, raw.data(), static_cast<uint32_t>(texels), out_bgra.data());
        return true;
    }
    return false;
}

SDL_GPUTexture *prepareTextureView(RecompD3dPresenter *presenter, const TextureView &view)
{
    if (!view.desc || view.desc->data == 0u || view.desc->width == 0u || view.desc->height == 0u) {
        return nullptr;
    }
    const RecompD3dTextureDesc &desc = *view.desc;
    if (view.is_backbuffer) {
        /* GetBackBuffer(-1) is the frame Present last showed, and Present
           refreshes it. As in the D3D11 presenter, the first read snapshots
           this frame into it. */
        const bool front = view.is_front_buffer;
        SDL_GPUTexture *copy = front ? presenter->frontbuffer_copy : presenter->backbuffer_copy;
        if (front && presenter->frontbuffer_used) return copy;
#ifdef __ANDROID__
        if (presenter->render_thread.joinable()) {
            if (front) presenter->frontbuffer_used = true;
            AsyncRenderJob job{};
            job.kind = AsyncRenderJob::Kind::CopyBackbuffer;
            job.copy_dst = copy;
            {
                std::lock_guard<std::mutex> lock(presenter->render_mutex);
                presenter->render_queue.push_back(std::move(job));
            }
            presenter->render_cv.notify_one();
            return copy;
        }
#endif
        drainRenderThread(presenter);
        if (front) presenter->frontbuffer_used = true;
        ensureBackbufferResolved(presenter);
        SDL_GPUCommandBuffer *cmdbuf = getCommandBuffer(presenter);
        SDL_GPUCopyPass *copypass = SDL_BeginGPUCopyPass(cmdbuf);
        if (copypass) {
            SDL_GPUTextureLocation src_loc{presenter->backbuffer_resolve, 0, 0, 0, 0};
            SDL_GPUTextureLocation dst_loc{copy, 0, 0, 0, 0};
            SDL_CopyGPUTextureToTexture(copypass, &src_loc, &dst_loc, mainWidth(presenter), mainHeight(presenter), 1, false);
            SDL_EndGPUCopyPass(copypass);
            if (presenter->copy_mips) SDL_GenerateMipmapsForGPUTexture(cmdbuf, copy);
        }
        return copy;
    }
    const bool palettized = desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_P8;
    const bool linear_tex = desc.linear && isLinearTextureFormat(desc.format_byte);
    const bool compressed = desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT1 ||
                            desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT3 ||
                            desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT5;
    const bool swizzled_uncomp = !desc.linear && isSwizzledTextureFormat(desc.format_byte);

    // Ultra-fast L1 direct-mapped cache for already-verified static textures this frame:
    // skips findRenderTarget(), mip-span recalculation, and unordered_multimap lookup
    // on >99% of 3D draw calls while remaining 100% safe for depth targets and RTs.
    if (!desc.depth && !linear_tex && !palettized && view.texture_bytes != nullptr &&
        !hasRenderTargetAddress(presenter, desc.data)) {
        const auto &l1 = presenter->tex_l1[(desc.data >> 6u) & 127u];
        if (l1.data == desc.data && l1.slot < kTextureSlots) {
            TextureEntry &entry = presenter->textures[l1.slot];
            if (entry.used && entry.data == desc.data &&
                entry.format_byte == desc.format_byte &&
                entry.width == desc.width && entry.height == desc.height &&
                entry.raw_mip_levels == desc.mip_levels &&
                entry.last_verified_present == presenter->present_count) {
                return entry.texture;
            }
        }
    }

    if (desc.depth) {
        for (const auto &entry : presenter->depth_targets) {
            if (!entry.host_main && entry.sampleable && entry.texture &&
                entry.desc.data == desc.data &&
                entry.desc.width == desc.width &&
                entry.desc.height == desc.height) {
                return entry.texture;
            }
        }
        return nullptr;
    }

    RenderTargetEntry *rt = findRenderTarget(presenter, desc);
    if (rt && rt->texture) {
        return rt->texture;
    }

    uint32_t levels = 1u;
    if (compressed && desc.mip_levels > 1u) {
        levels = desc.mip_levels;
    } else if ((swizzled_uncomp || palettized) && desc.mip_levels > 1u) {
        const uint32_t bpt = palettized ? 1u : (desc.bits_per_pixel / 8u);
        const uint32_t mip_span = recomp_d3d_texture_swizzled_mip_span(&desc, bpt);
        if (mip_span > 0u && mip_span <= view.texture_byte_count) {
            uint32_t max_l = 1u, m = (std::max)(desc.width, desc.height);
            while (m > 1u) { m >>= 1u; ++max_l; }
            levels = (std::min)(desc.mip_levels, max_l);
        }
    }

    /* The D3D11 presenter's size checks: a short guest view must not be read
       past its end, nor uploaded from past the end of a transfer buffer. */
    if (compressed) {
        const uint32_t span = recomp_d3d_texture_compressed_mip_span(&desc);
        if (span == 0u || span > view.texture_byte_count) return nullptr;
    }
    if (linear_tex) {
        const uint32_t bpp_bytes = desc.bits_per_pixel / 8u;
        if (desc.depth || bpp_bytes == 0u ||
            desc.pitch < desc.width * bpp_bytes || view.texture_bytes == nullptr ||
            static_cast<uint64_t>(desc.height - 1u) * desc.pitch + static_cast<uint64_t>(desc.width) * bpp_bytes >
                view.texture_byte_count) {
            return nullptr;
        }
    }

    uint8_t padded_palette[kPaletteBytes]{};
    if (palettized) {
        if (view.palette_bytes == nullptr || view.palette_byte_count == 0u ||
            view.palette_byte_count > kPaletteBytes || (view.palette_byte_count & 3u) != 0u) {
            return nullptr;
        }
        std::memcpy(padded_palette, view.palette_bytes, view.palette_byte_count);
    }

    const auto cached = presenter->texture_index.equal_range(desc.data);
    const bool fingerprinted = !linear_tex && view.texture_bytes != nullptr;
    bool fingerprint_computed = false;
    uint64_t fingerprint = 0u;
    const auto get_fingerprint = [&]() -> uint64_t {
        if (!fingerprint_computed) {
            fingerprint = textureFingerprint(view.texture_bytes, view.texture_byte_count);
            fingerprint_computed = true;
        }
        return fingerprint;
    };

    for (auto it = cached.first; it != cached.second; ++it) {
        TextureEntry &entry = presenter->textures[it->second];
        if (entry.format_byte == desc.format_byte &&
            entry.width == desc.width && entry.height == desc.height && entry.mip_levels == levels &&
            (!palettized || std::memcmp(entry.palette, padded_palette, kPaletteBytes) == 0)) {
            if (fingerprinted) {
                // Within the same frame, static swizzled/compressed textures do not mutate;
                // skip re-hashing 128 guest-RAM cache lines on every draw call.
                if (entry.last_verified_present != presenter->present_count) {
                    const uint64_t fp = get_fingerprint();
                    if (entry.fingerprint != fp) {
                        unindexTexture(presenter, it->second);
                        retireTexture(presenter, entry);
                        entry.used = false;
                        break;
                    }
                    entry.last_verified_present = presenter->present_count;
                }
                if (!palettized) {
                    presenter->tex_l1[(desc.data >> 6u) & 127u] = {desc.data, it->second};
                }
            }
            if (linear_tex && view.texture_bytes != nullptr && view.texture_byte_count > 0u) {
                const uint64_t fp = get_fingerprint();
                if (entry.fingerprint != fp) {
                    if (entry.is_custom) {
                        unindexTexture(presenter, it->second);
                        retireTexture(presenter, entry);
                        entry.used = false;
                        break;
                    }
                    // Queued draws sampled the old contents; record them before the upload.
                    if (!presenter->segment.draws.empty()) flushSegment(presenter);
                    const uint32_t tbuf_size = desc.width * desc.height * 4u;
                    ++presenter->second_tex_uploads;
#ifdef __ANDROID__
                    if (presenter->render_thread.joinable()) {
                        AsyncRenderJob job{};
                        job.kind = AsyncRenderJob::Kind::UploadTexture;
                        job.upload_dst = entry.texture;
                        job.upload_w = desc.width;
                        job.upload_h = desc.height;
                        job.upload_levels = 1u;
                        job.upload_data.resize(tbuf_size);
                        unpackLinearTextureToBgra8(desc, static_cast<const uint8_t *>(view.texture_bytes), job.upload_data.data());
                        {
                            std::lock_guard<std::mutex> lock(presenter->render_mutex);
                            presenter->render_queue.push_back(std::move(job));
                        }
                        presenter->render_cv.notify_one();
                        entry.fingerprint = fp;
                        return entry.texture;
                    }
#endif
                    drainRenderThread(presenter);
                    SDL_GPUTransferBuffer *tbuf = acquireTexTransfer(presenter, tbuf_size);
                    if (tbuf) {
                        void *map = SDL_MapGPUTransferBuffer(presenter->device, tbuf, true);
                        if (map) {
                            unpackLinearTextureToBgra8(desc, static_cast<const uint8_t *>(view.texture_bytes), static_cast<uint8_t *>(map));
                            SDL_UnmapGPUTransferBuffer(presenter->device, tbuf);
                            SDL_GPUCommandBuffer *cmdbuf = getCommandBuffer(presenter);
                            SDL_GPUCopyPass *cpass = SDL_BeginGPUCopyPass(cmdbuf);
                            if (cpass) {
                                SDL_GPUTextureTransferInfo src_info{tbuf, 0, desc.width, desc.height};
                                SDL_GPUTextureRegion dst_reg{entry.texture, 0, 0, 0, 0, 0, desc.width, desc.height, 1};
                                SDL_UploadToGPUTexture(cpass, &src_info, &dst_reg, false);
                                SDL_EndGPUCopyPass(cpass);
                            }
                        }
                    }
                    entry.fingerprint = fp;
                }
            }
            return entry.texture;
        }
    }

    // Custom HD texture dump & replacement (cache-miss path only: zero overhead on hits)
    bool uploaded_custom = false;
    SDL_GPUTexture *custom_gpu_tex = nullptr;
    const bool custom_active = recomp_custom_textures_active();
    const bool dump_enabled = recomp_custom_textures_dump_enabled();
    if ((custom_active || dump_enabled) && view.texture_bytes != nullptr && view.texture_byte_count > 0u) {
        const uint64_t content_hash = recomp_custom_texture_hash(
            desc, view.texture_bytes, view.texture_byte_count,
            palettized ? padded_palette : nullptr, palettized ? kPaletteBytes : 0u);
        if (dump_enabled && content_hash != 0u) {
            std::vector<uint8_t> dump_bgra;
            if (decodeGuestMip0ToBgra8(desc, view.texture_bytes, view.texture_byte_count,
                                       palettized ? padded_palette : nullptr, dump_bgra)) {
                recomp_custom_textures_dump_bgra8(desc, content_hash, dump_bgra.data(), desc.width, desc.height);
            }
        }
        RecompCustomTextureImage hd;
        if (custom_active && content_hash != 0u && recomp_custom_textures_load(content_hash, hd) &&
            hd.width > 0u && hd.height > 0u && !hd.pixels.empty()) {
            SDL_GPUTextureFormat hd_fmt = SDL_GPU_TEXTUREFORMAT_INVALID;
            uint32_t hd_block_bytes = 0u;
            bool hd_sw_decode = false;
            uint32_t hd_sw_dxt_fmt = 0u;
            switch (hd.format) {
            case RecompCustomTextureFormat::BGRA8:
                hd_fmt = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
                break;
            case RecompCustomTextureFormat::RGBA8:
                hd_fmt = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
                break;
            case RecompCustomTextureFormat::BC1:
                if (presenter->bc1_supported) { hd_fmt = SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM; hd_block_bytes = 8u; }
                else { hd_fmt = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM; hd_sw_decode = true; hd_sw_dxt_fmt = RECOMP_D3D_TEXTURE_FORMAT_DXT1; }
                break;
            case RecompCustomTextureFormat::BC2:
                if (presenter->bc2_supported) { hd_fmt = SDL_GPU_TEXTUREFORMAT_BC2_RGBA_UNORM; hd_block_bytes = 16u; }
                else { hd_fmt = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM; hd_sw_decode = true; hd_sw_dxt_fmt = RECOMP_D3D_TEXTURE_FORMAT_DXT3; }
                break;
            case RecompCustomTextureFormat::BC3:
                if (presenter->bc3_supported) { hd_fmt = SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM; hd_block_bytes = 16u; }
                else { hd_fmt = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM; hd_sw_decode = true; hd_sw_dxt_fmt = RECOMP_D3D_TEXTURE_FORMAT_DXT5; }
                break;
            case RecompCustomTextureFormat::BC7:
                if (presenter->bc7_supported) { hd_fmt = SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM; hd_block_bytes = 16u; }
                break;
            }
            if (hd_sw_decode) {
                std::vector<uint8_t> decoded;
                size_t total_bgra = 0u;
                {
                    uint32_t cw = hd.width, ch = hd.height;
                    for (uint32_t lvl = 0u; lvl < hd.mip_levels; ++lvl) {
                        total_bgra += static_cast<size_t>(cw) * ch * 4u;
                        cw = cw > 1u ? cw / 2u : 1u;
                        ch = ch > 1u ? ch / 2u : 1u;
                    }
                }
                decoded.resize(total_bgra);
                const uint32_t bsz = (hd_sw_dxt_fmt == RECOMP_D3D_TEXTURE_FORMAT_DXT1) ? 8u : 16u;
                uint32_t cw = hd.width, ch = hd.height;
                size_t soff = 0u, doff = 0u;
                for (uint32_t lvl = 0u; lvl < hd.mip_levels; ++lvl) {
                    const size_t msz = static_cast<size_t>((cw + 3u) / 4u) * ((ch + 3u) / 4u) * bsz;
                    if (soff + msz > hd.pixels.size()) break;
                    decodeDxtMipToBgra8(hd_sw_dxt_fmt, hd.pixels.data() + soff, decoded.data() + doff, cw, ch);
                    soff += msz;
                    doff += static_cast<size_t>(cw) * ch * 4u;
                    cw = cw > 1u ? cw / 2u : 1u;
                    ch = ch > 1u ? ch / 2u : 1u;
                }
                hd.pixels = std::move(decoded);
            }
            if (hd_fmt != SDL_GPU_TEXTUREFORMAT_INVALID) {
                uint32_t tex_levels = hd.mip_levels;
                SDL_GPUTextureUsageFlags tex_usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
                bool gen_mips = false;
                if (hd_block_bytes == 0u && hd.mip_levels == 1u && (hd.width > 1u || hd.height > 1u) &&
                    SDL_GPUTextureSupportsFormat(presenter->device, hd_fmt, SDL_GPU_TEXTURETYPE_2D,
                        SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET)) {
                    uint32_t max_l = 1u, m = (std::max)(hd.width, hd.height);
                    while (m > 1u) { m >>= 1u; ++max_l; }
                    tex_levels = max_l;
                    tex_usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
                    gen_mips = true;
                }
                SDL_GPUTextureCreateInfo hd_info{};
                hd_info.type = SDL_GPU_TEXTURETYPE_2D;
                hd_info.format = hd_fmt;
                hd_info.usage = tex_usage;
                hd_info.width = hd.width;
                hd_info.height = hd.height;
                hd_info.layer_count_or_depth = 1u;
                hd_info.num_levels = tex_levels;
                custom_gpu_tex = SDL_CreateGPUTexture(presenter->device, &hd_info);
                if (custom_gpu_tex) {
                    ++presenter->second_tex_uploads;
#ifdef __ANDROID__
                    if (presenter->render_thread.joinable()) {
                        AsyncRenderJob job{};
                        job.kind = AsyncRenderJob::Kind::UploadTexture;
                        job.upload_dst = custom_gpu_tex;
                        job.upload_w = hd.width;
                        job.upload_h = hd.height;
                        job.upload_levels = hd.mip_levels;
                        job.upload_block_bytes = hd_block_bytes;
                        job.upload_bpp = 4u;
                        job.upload_decompress_dxt = (hd_block_bytes == 0u && hd.mip_levels > 1u);
                        job.upload_gen_mips = gen_mips;
                        job.upload_data = std::move(hd.pixels);
                        {
                            std::lock_guard<std::mutex> lock(presenter->render_mutex);
                            presenter->render_queue.push_back(std::move(job));
                        }
                        presenter->render_cv.notify_one();
                        uploaded_custom = true;
                    } else
#endif
                    {
                        drainRenderThread(presenter);
                        SDL_GPUTransferBuffer *tbuf = acquireTexTransfer(
                            presenter, static_cast<uint32_t>(hd.pixels.size()));
                        if (tbuf) {
                            void *map = SDL_MapGPUTransferBuffer(presenter->device, tbuf, true);
                            if (map) {
                                std::memcpy(map, hd.pixels.data(), hd.pixels.size());
                                SDL_UnmapGPUTransferBuffer(presenter->device, tbuf);
                                SDL_GPUCommandBuffer *cmdbuf = getCommandBuffer(presenter);
                                SDL_GPUCopyPass *cpass = SDL_BeginGPUCopyPass(cmdbuf);
                                if (cpass) {
                                    if (hd_block_bytes > 0u) {
                                        uint32_t cw = hd.width, ch = hd.height, coff = 0u;
                                        for (uint32_t lvl = 0u; lvl < hd.mip_levels; ++lvl) {
                                            SDL_GPUTextureTransferInfo src_info{tbuf, coff, 0, 0};
                                            SDL_GPUTextureRegion dst_reg{custom_gpu_tex, lvl, 0, 0, 0, 0, cw, ch, 1};
                                            SDL_UploadToGPUTexture(cpass, &src_info, &dst_reg, false);
                                            coff += ((cw + 3u) / 4u) * hd_block_bytes * ((ch + 3u) / 4u);
                                            cw = cw > 1u ? cw / 2u : 1u;
                                            ch = ch > 1u ? ch / 2u : 1u;
                                        }
                                    } else if (hd.mip_levels > 1u) {
                                        uint32_t cw = hd.width, ch = hd.height, coff = 0u;
                                        for (uint32_t lvl = 0u; lvl < hd.mip_levels; ++lvl) {
                                            SDL_GPUTextureTransferInfo src_info{tbuf, coff, cw, ch};
                                            SDL_GPUTextureRegion dst_reg{custom_gpu_tex, lvl, 0, 0, 0, 0, cw, ch, 1};
                                            SDL_UploadToGPUTexture(cpass, &src_info, &dst_reg, false);
                                            coff += cw * ch * 4u;
                                            cw = cw > 1u ? cw / 2u : 1u;
                                            ch = ch > 1u ? ch / 2u : 1u;
                                        }
                                    } else {
                                        SDL_GPUTextureTransferInfo src_info{tbuf, 0, hd.width, hd.height};
                                        SDL_GPUTextureRegion dst_reg{custom_gpu_tex, 0, 0, 0, 0, 0, hd.width, hd.height, 1};
                                        SDL_UploadToGPUTexture(cpass, &src_info, &dst_reg, false);
                                    }
                                    SDL_EndGPUCopyPass(cpass);
                                    if (gen_mips) SDL_GenerateMipmapsForGPUTexture(cmdbuf, custom_gpu_tex);
                                    uploaded_custom = true;
                                }
                            }
                        }
                        if (!uploaded_custom) {
                            SDL_ReleaseGPUTexture(presenter->device, custom_gpu_tex);
                            custom_gpu_tex = nullptr;
                        }
                    }
                }
            }
        }
    }

    SDL_GPUTexture *gpu_tex = custom_gpu_tex;
    if (!uploaded_custom) {
    const bool expand_a8 = desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_A8 && !presenter->a8_supported;
    const bool decompress_dxt =
        (desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT1 && !presenter->bc1_supported) ||
        (desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT3 && !presenter->bc2_supported) ||
        (desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT5 && !presenter->bc3_supported);
    const SDL_GPUTextureFormat format = (linear_tex || expand_a8 || decompress_dxt)
        ? SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM : hostTextureFormat(desc.format_byte);
    if (format == SDL_GPU_TEXTUREFORMAT_INVALID || view.texture_bytes == nullptr ||
        view.texture_byte_count == 0u || (desc.linear && !linear_tex)) {
        return nullptr;
    }

    std::vector<uint8_t> unswizzled;
    const void *upload_bytes = view.texture_bytes;
    uint32_t upload_size = view.texture_byte_count;

    if (decompress_dxt) {
        size_t total_bgra = 0u;
        {
            uint32_t cw = desc.width, ch = desc.height;
            for (uint32_t lvl = 0u; lvl < levels; ++lvl) {
                total_bgra += static_cast<size_t>(cw) * ch * 4u;
                cw = cw > 1u ? cw / 2u : 1u;
                ch = ch > 1u ? ch / 2u : 1u;
            }
        }
        unswizzled.resize(total_bgra);
        const uint32_t block_bytes = (desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT1) ? 8u : 16u;
        const auto *src_all = static_cast<const uint8_t *>(view.texture_bytes);
        uint32_t cw = desc.width, ch = desc.height;
        size_t src_off = 0u, dst_off = 0u;
        for (uint32_t lvl = 0u; lvl < levels; ++lvl) {
            const size_t mip_src_bytes =
                static_cast<size_t>((cw + 3u) / 4u) * ((ch + 3u) / 4u) * block_bytes;
            if (src_off + mip_src_bytes > view.texture_byte_count) break;
            decodeDxtMipToBgra8(desc.format_byte, src_all + src_off, unswizzled.data() + dst_off, cw, ch);
            src_off += mip_src_bytes;
            dst_off += static_cast<size_t>(cw) * ch * 4u;
            cw = cw > 1u ? cw / 2u : 1u;
            ch = ch > 1u ? ch / 2u : 1u;
        }
        upload_bytes = unswizzled.data();
        upload_size = static_cast<uint32_t>(unswizzled.size());
    } else if (linear_tex) {
        const size_t packed_size = static_cast<size_t>(desc.width) * desc.height * 4u;
        unswizzled.resize(packed_size);
        unpackLinearTextureToBgra8(desc, static_cast<const uint8_t *>(view.texture_bytes), unswizzled.data());
        upload_bytes = unswizzled.data();
        upload_size = static_cast<uint32_t>(packed_size);
    } else if (palettized) {
        size_t total_out = 0u;
        {
            uint32_t cw = desc.width, ch = desc.height;
            for (uint32_t lvl = 0u; lvl < levels; ++lvl) {
                total_out += static_cast<size_t>(cw) * ch * 4u;
                cw = cw > 1u ? cw / 2u : 1u;
                ch = ch > 1u ? ch / 2u : 1u;
            }
        }
        unswizzled.resize(total_out);
        const auto *src_all = static_cast<const uint8_t *>(view.texture_bytes);
        uint32_t cw = desc.width, ch = desc.height;
        size_t src_off = 0u, dst_off = 0u;
        for (uint32_t lvl = 0u; lvl < levels; ++lvl) {
            const size_t texels = static_cast<size_t>(cw) * ch;
            if (src_off + texels > view.texture_byte_count) return nullptr;
            std::vector<uint8_t> indices(texels);
            if (!recomp_d3d_texture_unswizzle(src_all + src_off, indices.data(), cw, ch, 1u)) {
                return nullptr;
            }
            for (size_t i = 0u; i < texels; ++i) {
                std::memcpy(unswizzled.data() + dst_off + i * 4u, padded_palette + indices[i] * 4u, 4u);
            }
            src_off += texels;
            dst_off += texels * 4u;
            cw = cw > 1u ? cw / 2u : 1u;
            ch = ch > 1u ? ch / 2u : 1u;
        }
        upload_bytes = unswizzled.data();
        upload_size = static_cast<uint32_t>(unswizzled.size());
    } else if (swizzled_uncomp) {
        const size_t texel_bytes = desc.bits_per_pixel / 8u;
        const size_t out_bpp = (desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_A8 && !expand_a8) ? 1u : 4u;
        size_t total_out = 0u;
        {
            uint32_t cw = desc.width, ch = desc.height;
            for (uint32_t lvl = 0u; lvl < levels; ++lvl) {
                total_out += static_cast<size_t>(cw) * ch * out_bpp;
                cw = cw > 1u ? cw / 2u : 1u;
                ch = ch > 1u ? ch / 2u : 1u;
            }
        }
        unswizzled.resize(total_out);
        const auto *src_all = static_cast<const uint8_t *>(view.texture_bytes);
        uint32_t cw = desc.width, ch = desc.height;
        size_t src_off = 0u, dst_off = 0u;
        for (uint32_t lvl = 0u; lvl < levels; ++lvl) {
            const size_t texels = static_cast<size_t>(cw) * ch;
            const size_t mip_src = texels * texel_bytes;
            if (src_off + mip_src > view.texture_byte_count) return nullptr;
            if (desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8 ||
                (desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_A8 && !expand_a8)) {
                if (!recomp_d3d_texture_unswizzle(src_all + src_off, unswizzled.data() + dst_off,
                        cw, ch, static_cast<uint32_t>(texel_bytes))) {
                    return nullptr;
                }
            } else {
                std::vector<uint8_t> raw_mip(mip_src);
                if (!recomp_d3d_texture_unswizzle(src_all + src_off, raw_mip.data(),
                        cw, ch, static_cast<uint32_t>(texel_bytes))) {
                    return nullptr;
                }
                if (desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_A8) {
                    uint8_t *bgra = unswizzled.data() + dst_off;
                    for (size_t i = 0u; i < texels; ++i) {
                        bgra[i * 4u + 0u] = 0xffu;
                        bgra[i * 4u + 1u] = 0xffu;
                        bgra[i * 4u + 2u] = 0xffu;
                        bgra[i * 4u + 3u] = raw_mip[i];
                    }
                } else {
                    convertRowMajorToBgra8(desc.format_byte, raw_mip.data(),
                        static_cast<uint32_t>(texels), unswizzled.data() + dst_off);
                }
            }
            src_off += mip_src;
            dst_off += texels * out_bpp;
            cw = cw > 1u ? cw / 2u : 1u;
            ch = ch > 1u ? ch / 2u : 1u;
        }
        upload_bytes = unswizzled.data();
        upload_size = static_cast<uint32_t>(unswizzled.size());
    }

    SDL_GPUTextureCreateInfo tex_info{};
    tex_info.type = SDL_GPU_TEXTURETYPE_2D;
    tex_info.format = format;
    tex_info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    tex_info.width = desc.width;
    tex_info.height = desc.height;
    tex_info.layer_count_or_depth = 1;
    tex_info.num_levels = levels;
    gpu_tex = SDL_CreateGPUTexture(presenter->device, &tex_info);
    if (!gpu_tex) return nullptr;

    ++presenter->second_tex_uploads;
#ifdef __ANDROID__
    if (presenter->render_thread.joinable()) {
        AsyncRenderJob job{};
        job.kind = AsyncRenderJob::Kind::UploadTexture;
        job.upload_dst = gpu_tex;
        job.upload_w = desc.width;
        job.upload_h = desc.height;
        job.upload_levels = levels;
        job.upload_block_bytes = (compressed && !decompress_dxt)
            ? ((desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT1) ? 8u : 16u) : 0u;
        job.upload_bpp = (format == SDL_GPU_TEXTUREFORMAT_A8_UNORM) ? 1u : 4u;
        job.upload_decompress_dxt = decompress_dxt || (levels > 1u && !compressed);
        if (!unswizzled.empty() && upload_bytes == unswizzled.data()) {
            job.upload_data = std::move(unswizzled);
        } else {
            const auto *raw = static_cast<const uint8_t *>(upload_bytes);
            job.upload_data.assign(raw, raw + upload_size);
        }
        {
            std::lock_guard<std::mutex> lock(presenter->render_mutex);
            presenter->render_queue.push_back(std::move(job));
        }
        presenter->render_cv.notify_one();
    } else
#endif
    {
        drainRenderThread(presenter);
        SDL_GPUTransferBuffer *tbuf = acquireTexTransfer(presenter, upload_size);
        if (!tbuf) {
            SDL_ReleaseGPUTexture(presenter->device, gpu_tex);
            return nullptr;
        }

        void *map = SDL_MapGPUTransferBuffer(presenter->device, tbuf, true);
        if (map) {
            std::memcpy(map, upload_bytes, upload_size);
            SDL_UnmapGPUTransferBuffer(presenter->device, tbuf);

            SDL_GPUCommandBuffer *cmdbuf = getCommandBuffer(presenter);
            SDL_GPUCopyPass *cpass = SDL_BeginGPUCopyPass(cmdbuf);
            if (cpass) {
                if (compressed && !decompress_dxt) {
                    const uint32_t block_bytes = (desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT1) ? 8u : 16u;
                    uint32_t cur_w = desc.width, cur_h = desc.height, cur_offset = 0u;
                    for (uint32_t lvl = 0; lvl < levels; ++lvl) {
                        SDL_GPUTextureTransferInfo src_info{tbuf, cur_offset, 0, 0};
                        SDL_GPUTextureRegion dst_reg{gpu_tex, lvl, 0, 0, 0, 0, cur_w, cur_h, 1};
                        SDL_UploadToGPUTexture(cpass, &src_info, &dst_reg, false);

                        uint32_t row_pitch = ((cur_w + 3u) / 4u) * block_bytes;
                        cur_offset += row_pitch * ((cur_h + 3u) / 4u);
                        cur_w = cur_w > 1u ? cur_w / 2u : 1u;
                        cur_h = cur_h > 1u ? cur_h / 2u : 1u;
                    }
                } else if (decompress_dxt || levels > 1u) {
                    const uint32_t out_bpp = (format == SDL_GPU_TEXTUREFORMAT_A8_UNORM) ? 1u : 4u;
                    uint32_t cur_w = desc.width, cur_h = desc.height, cur_offset = 0u;
                    for (uint32_t lvl = 0; lvl < levels; ++lvl) {
                        SDL_GPUTextureTransferInfo src_info{tbuf, cur_offset, cur_w, cur_h};
                        SDL_GPUTextureRegion dst_reg{gpu_tex, lvl, 0, 0, 0, 0, cur_w, cur_h, 1};
                        SDL_UploadToGPUTexture(cpass, &src_info, &dst_reg, false);

                        cur_offset += cur_w * cur_h * out_bpp;
                        cur_w = cur_w > 1u ? cur_w / 2u : 1u;
                        cur_h = cur_h > 1u ? cur_h / 2u : 1u;
                    }
                } else {
                    SDL_GPUTextureTransferInfo src_info{tbuf, 0, desc.width, desc.height};
                    SDL_GPUTextureRegion dst_reg{gpu_tex, 0, 0, 0, 0, 0, desc.width, desc.height, 1};
                    SDL_UploadToGPUTexture(cpass, &src_info, &dst_reg, false);
                }
                SDL_EndGPUCopyPass(cpass);
            }
        }
    }
    } // !uploaded_custom

    const uint32_t slot = presenter->next_texture_slot;
    TextureEntry &entry = presenter->textures[slot];
    if (entry.used) {
        unindexTexture(presenter, slot);
        retireTexture(presenter, entry);
    }
    entry.used = true;
    entry.is_custom = uploaded_custom;
    entry.data = desc.data;
    entry.format_byte = desc.format_byte;
    entry.width = desc.width;
    entry.height = desc.height;
    entry.mip_levels = levels;
    entry.raw_mip_levels = desc.mip_levels;
    entry.fingerprint = (fingerprinted || linear_tex) ? get_fingerprint() : 0u;
    entry.last_verified_present = presenter->present_count;
    entry.texture = gpu_tex;
    if (palettized) std::memcpy(entry.palette, padded_palette, kPaletteBytes);

    presenter->texture_index.insert({desc.data, slot});
    if (!linear_tex && !palettized) {
        presenter->tex_l1[(desc.data >> 6u) & 127u] = {desc.data, slot};
    }
    presenter->next_texture_slot = (presenter->next_texture_slot + 1u) % kTextureSlots;
    if (presenter->texture_count < kTextureSlots) ++presenter->texture_count;
    return gpu_tex;
}

SDL_GPUTexture *prepareTexture(RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &draw)
{
    if (!draw.has_texture) return nullptr;
    TextureView view{};
    view.desc = &draw.texture;
    view.texture_bytes = draw.texture_bytes;
    view.texture_byte_count = draw.texture_byte_count;
    view.palette_bytes = draw.palette_bytes;
    view.palette_byte_count = draw.palette_byte_count;
    view.is_backbuffer = draw.texture_is_backbuffer;
    view.is_front_buffer = draw.texture_is_front_buffer;
    return prepareTextureView(presenter, view);
}

struct ShaderDesc {
    uint32_t fvf = 0;
    uint32_t program_count = 0;
    const uint32_t (*program_tokens)[4] = nullptr;
    bool has_program_attrs = false;
    const RecompD3dProgramAttr *program_attrs = nullptr;
    bool has_pixel_shader = false;
    const RecompD3dPixelShader *pixel_shader = nullptr;
    bool has_fixed_stages = false;
    bool has_tex_transforms = false;
    bool is_point_list = false;
};

SDL_GPUVertexElementFormat programAttrElementFormat(uint8_t type)
{
    switch (type) {
    case 0x12u: return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT;
    case 0x22u: return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
    case 0x32u: return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3;
    case 0x42u: return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
    case 0x40u: return SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM;
    case 0x44u: return SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM;
    case 0x21u: return SDL_GPU_VERTEXELEMENTFORMAT_SHORT2;
    case 0x41u: return SDL_GPU_VERTEXELEMENTFORMAT_SHORT4;
    case 0x25u: return SDL_GPU_VERTEXELEMENTFORMAT_SHORT2_NORM;
    case 0x45u: return SDL_GPU_VERTEXELEMENTFORMAT_SHORT4_NORM;
    default: return SDL_GPU_VERTEXELEMENTFORMAT_INVALID;
    }
}

const char *programAttrGlslType(uint8_t type)
{
    switch (type) {
    case 0x12u: return "float";
    case 0x22u:
    case 0x25u: return "vec2";
    case 0x32u: return "vec3";
    case 0x42u:
    case 0x40u:
    case 0x44u:
    case 0x45u: return "vec4";
    case 0x21u: return "ivec2";
    case 0x41u: return "ivec4";
    default: return nullptr;
    }
}

const char *programAttrMslType(uint8_t type)
{
    switch (type) {
    case 0x12u: return "float";
    case 0x22u:
    case 0x25u: return "float2";
    case 0x32u: return "float3";
    case 0x42u:
    case 0x40u:
    case 0x44u:
    case 0x45u: return "float4";
    case 0x21u: return "int2";
    case 0x41u: return "int4";
    default: return nullptr;
    }
}

void appendFixedStageHelperGlsl(std::string &s)
{
    s += R"(
vec4 ff_select_arg(int arg, vec4 cur, vec4 diff, vec4 tex, vec4 tfac, vec3 spec, vec4 tmp) {
    int base = arg & 15;
    vec4 v = cur;
    if (base == 0) v = diff;
    else if (base == 1) v = cur;
    else if (base == 2) v = tex;
    else if (base == 3) v = tfac;
    else if (base == 4) v = vec4(spec, 1.0);
    else if (base == 5) v = tmp;
    if ((arg & 16) != 0) v = vec4(1.0) - v;
    if ((arg & 32) != 0) v = v.aaaa;
    return v;
}
vec3 ff_eval_rgb(int op, vec4 a0, vec4 a1, vec4 a2, vec4 cur, vec4 diff, vec4 tex, vec4 tfac) {
    if (op == 2) return a1.rgb;
    if (op == 3) return a2.rgb;
    if (op == 4) return a1.rgb * a2.rgb;
    if (op == 5) return clamp(a1.rgb * a2.rgb * 2.0, 0.0, 1.0);
    if (op == 6) return clamp(a1.rgb * a2.rgb * 4.0, 0.0, 1.0);
    if (op == 7) return clamp(a1.rgb + a2.rgb, 0.0, 1.0);
    if (op == 8) return clamp(a1.rgb + a2.rgb - vec3(0.5), 0.0, 1.0);
    if (op == 9) return clamp((a1.rgb + a2.rgb - vec3(0.5)) * 2.0, 0.0, 1.0);
    if (op == 10) return clamp(a1.rgb - a2.rgb, 0.0, 1.0);
    if (op == 11) return clamp(a1.rgb + a2.rgb - a1.rgb * a2.rgb, 0.0, 1.0);
    if (op == 12) return mix(a2.rgb, a1.rgb, diff.a);
    if (op == 13) return mix(a2.rgb, a1.rgb, cur.a);
    if (op == 14) return mix(a2.rgb, a1.rgb, tex.a);
    if (op == 15) return mix(a2.rgb, a1.rgb, tfac.a);
    if (op == 16) return clamp(a1.rgb + a2.rgb * (1.0 - tex.a), 0.0, 1.0);
    if (op == 17) return a1.rgb * a2.rgb;
    if (op == 18) return clamp(a1.rgb + a1.a * a2.rgb, 0.0, 1.0);
    if (op == 19) return clamp(a1.rgb * a2.rgb + vec3(a1.a), 0.0, 1.0);
    if (op == 20) return clamp((1.0 - a1.a) * a2.rgb + a1.rgb, 0.0, 1.0);
    if (op == 21) return clamp((1.0 - a1.rgb) * a2.rgb + vec3(a1.a), 0.0, 1.0);
    if (op == 22) return vec3(clamp(dot(a1.rgb * 2.0 - 1.0, a2.rgb * 2.0 - 1.0), 0.0, 1.0));
    if (op == 23) return clamp(a0.rgb + a1.rgb * a2.rgb, 0.0, 1.0);
    if (op == 24) return mix(a2.rgb, a1.rgb, a0.rgb);
    return a1.rgb * a2.rgb;
}
float ff_eval_alpha(int op, vec4 a0, vec4 a1, vec4 a2, vec4 cur, vec4 diff, vec4 tex, vec4 tfac) {
    if (op <= 1) return cur.a;
    if (op == 2) return a1.a;
    if (op == 3) return a2.a;
    if (op == 4) return a1.a * a2.a;
    if (op == 5) return clamp(a1.a * a2.a * 2.0, 0.0, 1.0);
    if (op == 6) return clamp(a1.a * a2.a * 4.0, 0.0, 1.0);
    if (op == 7) return clamp(a1.a + a2.a, 0.0, 1.0);
    if (op == 8) return clamp(a1.a + a2.a - 0.5, 0.0, 1.0);
    if (op == 9) return clamp((a1.a + a2.a - 0.5) * 2.0, 0.0, 1.0);
    if (op == 10) return clamp(a1.a - a2.a, 0.0, 1.0);
    if (op == 11) return clamp(a1.a + a2.a - a1.a * a2.a, 0.0, 1.0);
    if (op == 12) return mix(a2.a, a1.a, diff.a);
    if (op == 13) return mix(a2.a, a1.a, cur.a);
    if (op == 14) return mix(a2.a, a1.a, tex.a);
    if (op == 15) return mix(a2.a, a1.a, tfac.a);
    if (op == 16) return clamp(a1.a + a2.a * (1.0 - tex.a), 0.0, 1.0);
    if (op == 23) return clamp(a0.a + a1.a * a2.a, 0.0, 1.0);
    if (op == 24) return mix(a2.a, a1.a, a0.a);
    return a1.a * a2.a;
}
)";
}

void appendFixedStageHelperMsl(std::string &s)
{
    s += R"(
float4 ff_select_arg(int arg, float4 cur, float4 diff, float4 tex, float4 tfac, float3 spec, float4 tmp) {
    int base = arg & 15;
    float4 v = cur;
    if (base == 0) v = diff;
    else if (base == 1) v = cur;
    else if (base == 2) v = tex;
    else if (base == 3) v = tfac;
    else if (base == 4) v = float4(spec, 1.0);
    else if (base == 5) v = tmp;
    if ((arg & 16) != 0) v = float4(1.0) - v;
    if ((arg & 32) != 0) v = v.aaaa;
    return v;
}
float3 ff_eval_rgb(int op, float4 a0, float4 a1, float4 a2, float4 cur, float4 diff, float4 tex, float4 tfac) {
    if (op == 2) return a1.rgb;
    if (op == 3) return a2.rgb;
    if (op == 4) return a1.rgb * a2.rgb;
    if (op == 5) return saturate(a1.rgb * a2.rgb * 2.0);
    if (op == 6) return saturate(a1.rgb * a2.rgb * 4.0);
    if (op == 7) return saturate(a1.rgb + a2.rgb);
    if (op == 8) return saturate(a1.rgb + a2.rgb - float3(0.5));
    if (op == 9) return saturate((a1.rgb + a2.rgb - float3(0.5)) * 2.0);
    if (op == 10) return saturate(a1.rgb - a2.rgb);
    if (op == 11) return saturate(a1.rgb + a2.rgb - a1.rgb * a2.rgb);
    if (op == 12) return mix(a2.rgb, a1.rgb, diff.a);
    if (op == 13) return mix(a2.rgb, a1.rgb, cur.a);
    if (op == 14) return mix(a2.rgb, a1.rgb, tex.a);
    if (op == 15) return mix(a2.rgb, a1.rgb, tfac.a);
    if (op == 16) return saturate(a1.rgb + a2.rgb * (1.0 - tex.a));
    if (op == 17) return a1.rgb * a2.rgb;
    if (op == 18) return saturate(a1.rgb + a1.a * a2.rgb);
    if (op == 19) return saturate(a1.rgb * a2.rgb + float3(a1.a));
    if (op == 20) return saturate((1.0 - a1.a) * a2.rgb + a1.rgb);
    if (op == 21) return saturate((1.0 - a1.rgb) * a2.rgb + float3(a1.a));
    if (op == 22) return float3(saturate(dot(a1.rgb * 2.0 - 1.0, a2.rgb * 2.0 - 1.0)));
    if (op == 23) return saturate(a0.rgb + a1.rgb * a2.rgb);
    if (op == 24) return mix(a2.rgb, a1.rgb, a0.rgb);
    return a1.rgb * a2.rgb;
}
float ff_eval_alpha(int op, float4 a0, float4 a1, float4 a2, float4 cur, float4 diff, float4 tex, float4 tfac) {
    if (op <= 1) return cur.a;
    if (op == 2) return a1.a;
    if (op == 3) return a2.a;
    if (op == 4) return a1.a * a2.a;
    if (op == 5) return saturate(a1.a * a2.a * 2.0);
    if (op == 6) return saturate(a1.a * a2.a * 4.0);
    if (op == 7) return saturate(a1.a + a2.a);
    if (op == 8) return saturate(a1.a + a2.a - 0.5);
    if (op == 9) return saturate((a1.a + a2.a - 0.5) * 2.0);
    if (op == 10) return saturate(a1.a - a2.a);
    if (op == 11) return saturate(a1.a + a2.a - a1.a * a2.a);
    if (op == 12) return mix(a2.a, a1.a, diff.a);
    if (op == 13) return mix(a2.a, a1.a, cur.a);
    if (op == 14) return mix(a2.a, a1.a, tex.a);
    if (op == 15) return mix(a2.a, a1.a, tfac.a);
    if (op == 16) return saturate(a1.a + a2.a * (1.0 - tex.a));
    if (op == 23) return saturate(a0.a + a1.a * a2.a);
    if (op == 24) return mix(a2.a, a1.a, a0.a);
    return a1.a * a2.a;
}
)";
}

std::string buildMslShader(const RecompD3dVertexLayout &layout, const ShaderDesc &desc)
{
    const uint32_t program_count = desc.program_count;
    const uint32_t (*program_tokens)[4] = desc.program_tokens;
    const bool use_extra_stages = desc.has_pixel_shader || desc.has_fixed_stages;
    const bool emit_tc4 = desc.has_program_attrs || use_extra_stages || desc.has_tex_transforms;
    const bool two_sided = desc.has_program_attrs && program_count &&
        recomp_d3d_vertex_program_uses_back_color(program_tokens, program_count);
    const bool has_normal = !desc.has_program_attrs && layout.normal_offset != RECOMP_D3D_FVF_ABSENT;
    const bool has_diffuse = !desc.has_program_attrs && layout.diffuse_offset != RECOMP_D3D_FVF_ABSENT;
    const bool has_specular = !desc.has_program_attrs && layout.specular_offset != RECOMP_D3D_FVF_ABSENT;
    const bool has_texcoord = !desc.has_program_attrs && layout.texcoord_offset != RECOMP_D3D_FVF_ABSENT;
    const bool four_coords = !desc.has_program_attrs && (layout.texcoord_count == 4u);
    const bool three_coords = !desc.has_program_attrs && (layout.texcoord_count == 3u);
    const bool two_coords = !desc.has_program_attrs && (layout.texcoord_count == 2u);

    std::string s;
    s.reserve(6144);
    s += kMslShaderPrologue;
    if (desc.has_fixed_stages && !desc.has_pixel_shader) {
        appendFixedStageHelperMsl(s);
    }

    // VSIn
    s += "struct VSIn {\n";
    if (desc.has_program_attrs && desc.program_attrs) {
        for (uint32_t i = 0u; i < 16u; ++i) {
            const uint8_t t = desc.program_attrs[i].type;
            if (t == 0u || t == 2u) continue;
            const char *mtype = programAttrMslType(t);
            if (!mtype) return {};
            s += "    " + std::string(mtype) + " v" + std::to_string(i) + " [[attribute(" + std::to_string(i) + ")]];\n";
        }
    } else {
        s += layout.pretransformed ? "    float4 position [[attribute(0)]];\n" : "    float3 position [[attribute(0)]];\n";
        if (layout.blend_weight_count == 1u) {
            s += "    float weights [[attribute(1)]];\n";
        } else if (layout.blend_weight_count == 2u) {
            s += "    float2 weights [[attribute(1)]];\n";
        } else if (layout.blend_weight_count == 3u) {
            s += "    float3 weights [[attribute(1)]];\n";
        }
        if (has_normal) s += "    float3 normal [[attribute(2)]];\n";
        if (has_diffuse) s += "    float4 diffuse [[attribute(3)]];\n";
        if (has_texcoord) s += "    float2 texcoord [[attribute(4)]];\n";
        if (four_coords) {
            s += "    float2 texcoord1 [[attribute(5)]];\n";
            s += "    float2 texcoord2 [[attribute(6)]];\n";
            s += "    float2 texcoord3 [[attribute(7)]];\n";
        } else if (three_coords) {
            s += "    float2 texcoord1 [[attribute(5)]];\n";
            s += "    float2 texcoord2 [[attribute(6)]];\n";
        } else if (two_coords) {
            s += "    float2 texcoord1 [[attribute(5)]];\n";
        }
        if (has_specular) s += "    float4 specular [[attribute(8)]];\n";
    }
    s += "};\n";

    // VSOut
    s += "struct VSOut {\n";
    s += "    float4 position [[position]];\n";
    if (desc.is_point_list) {
        s += "    float point_size [[point_size]];\n";
    }
    s += "    float4 color [[user(col0)]];\n";
    s += "    float2 texcoord [[user(uv0)]];\n";
    s += "    float2 reflection_coord [[user(refl_uv)]];\n";
    s += "    float3 lit_specular [[user(lit_spec)]];\n";
    s += "    float fog [[user(fog)]];\n";
    s += "    float3 water_pos [[user(water_pos)]];\n";
    s += "    float2 water_tilt [[user(water_tilt)]];\n";
    if (four_coords) {
        s += "    float2 texcoord1 [[user(uv1)]];\n";
        s += "    float2 texcoord2 [[user(uv2)]];\n";
        s += "    float2 texcoord3 [[user(uv3)]];\n";
    } else if (two_coords) {
        s += "    float2 texcoord1 [[user(uv1)]];\n";
    }
    if (program_count) {
        s += "    float2 program_q [[user(prog_q)]];\n";
    }
    if (emit_tc4) {
        s += "    float4 tc0 [[user(tc0)]];\n";
        s += "    float4 tc1 [[user(tc1)]];\n";
        s += "    float4 tc2 [[user(tc2)]];\n";
        s += "    float4 tc3 [[user(tc3)]];\n";
    }
    if (two_sided) {
        s += "    float4 back_color [[user(bcol0)]];\n";
        s += "    float3 back_specular [[user(bspec0)]];\n";
    }
    s += "};\n";

    // vs_main
    if (program_count) {
        s += "vertex VSOut vs_main(VSIn in [[stage_in]], constant TransformUniforms &u [[buffer(0)]],\n"
             "                    constant ProgramConstants &pc [[buffer(1)]]) {\n";
    } else if (desc.has_tex_transforms) {
        s += "vertex VSOut vs_main(VSIn in [[stage_in]], constant TransformUniforms &u [[buffer(0)]],\n"
             "                    constant TexTransformUniforms &tt [[buffer(1)]]) {\n";
    } else {
        s += "vertex VSOut vs_main(VSIn in [[stage_in]], constant TransformUniforms &u [[buffer(0)]]) {\n";
    }
    s += "    VSOut out = {};\n";
    s += "    out.fog = 1.0;\n";

    bool has_prog = false;
    if (program_count) {
        std::string prog_body;
        const bool ok = desc.has_program_attrs
            ? recomp_d3d_vertex_program_msl_source_ex(program_tokens, program_count, desc.program_attrs, desc.is_point_list, prog_body)
            : recomp_d3d_vertex_program_msl_source(program_tokens, program_count, prog_body);
        if (ok) {
            s += prog_body;
            s += "    return out;\n";
            s += "}\n";
            has_prog = true;
        }
        // Like the D3D11 presenter, skip a draw whose program does not translate.
        if (!has_prog) return {};
    }
    if (!has_prog) {
        if (layout.pretransformed) {
            s += "    out.position = (u.wvp[0] * float4(in.position.xyz, 1.0)) / in.position.w;\n";
        } else if (layout.blend_weight_count != 0u) {
            s += "    if (u.blend_flags.x > 0.5) {\n";
            s += "        float4 p = float4(0.0);\n";
            s += "        float remainder = 1.0;\n";
            if (layout.blend_weight_count == 1u) {
                s += "        p += in.weights * (u.wvp[0] * float4(in.position, 1.0));\n";
                s += "        remainder -= in.weights;\n";
            } else {
                for (uint32_t i = 0u; i < layout.blend_weight_count; ++i) {
                    s += "        p += in.weights[" + std::to_string(i) + "] * (u.wvp[" + std::to_string(i) + "] * float4(in.position, 1.0));\n";
                    s += "        remainder -= in.weights[" + std::to_string(i) + "];\n";
                }
            }
            s += "        p += remainder * (u.wvp[" + std::to_string(layout.blend_weight_count) + "] * float4(in.position, 1.0));\n";
            s += "        out.position = p;\n";
            s += "    } else {\n";
            s += "        out.position = u.wvp[0] * float4(in.position, 1.0);\n";
            s += "    }\n";
        } else {
            s += "    out.position = u.wvp[0] * float4(in.position, 1.0);\n";
        }

        // Color & lighting
        if (has_normal && !layout.pretransformed) {
            s += "    if (u.directional_flags.x > 0.5) {\n";
            s += "        float3 n = (u.directional_normals[0] * float4(in.normal, 0.0)).xyz;\n";
            s += "        float3 world_pos = (u.light_world[0] * float4(in.position, 1.0)).xyz;\n";
            if (layout.blend_weight_count != 0u) {
                s += "        if (u.blend_flags.x > 0.5) {\n";
                s += "            n = float3(0.0);\n";
                s += "            world_pos = float3(0.0);\n";
                s += "            float remainder = 1.0;\n";
                if (layout.blend_weight_count == 1u) {
                    s += "            n += in.weights * (u.directional_normals[0] * float4(in.normal, 0.0)).xyz;\n";
                    s += "            world_pos += in.weights * (u.light_world[0] * float4(in.position, 1.0)).xyz;\n";
                    s += "            remainder -= in.weights;\n";
                } else {
                    for (uint32_t i = 0u; i < layout.blend_weight_count; ++i) {
                        s += "            n += in.weights[" + std::to_string(i) + "] * (u.directional_normals[" + std::to_string(i) + "] * float4(in.normal, 0.0)).xyz;\n";
                        s += "            world_pos += in.weights[" + std::to_string(i) + "] * (u.light_world[" + std::to_string(i) + "] * float4(in.position, 1.0)).xyz;\n";
                        s += "            remainder -= in.weights[" + std::to_string(i) + "];\n";
                    }
                }
                s += "            n += remainder * (u.directional_normals[" + std::to_string(layout.blend_weight_count) + "] * float4(in.normal, 0.0)).xyz;\n";
                s += "            world_pos += remainder * (u.light_world[" + std::to_string(layout.blend_weight_count) + "] * float4(in.position, 1.0)).xyz;\n";
                s += "        }\n";
            }
            s += "        if (u.directional_flags.y > 0.5 && dot(n, n) > 0.0) n = normalize(n);\n";
            s += "        int _csrc = int(u.directional_base.w + 0.5);\n";
            if (has_diffuse) {
                s += "        float4 mat_diff = ((_csrc & 1) != 0) ? in.diffuse.zyxw : u.directional_material;\n";
            } else {
                s += "        float4 mat_diff = u.directional_material;\n";
            }
            s += "        float3 mat_spec = float3(1.0);\n";
            if (has_specular) {
                s += "        if ((_csrc >> 1) == 2) mat_spec = in.specular.zyx;\n";
            }
            if (has_diffuse) {
                s += "        if ((_csrc >> 1) == 1) mat_spec = in.diffuse.zyx;\n";
            }
            s += "        float3 rgb = u.directional_base.rgb;\n";
            s += "        float3 spec = float3(0.0);\n";
            s += "        uint light_cnt = uint(u.directional_flags.z);\n";
            s += "        for (uint i = 0; i < light_cnt; ++i) {\n";
            s += "            float3 l = u.directional_directions[i].xyz;\n";
            s += "            float atten = 1.0;\n";
            s += "            if (u.light_positions[i].w > 0.5) {\n";
            s += "                l = u.light_positions[i].xyz - world_pos;\n";
            s += "                float d = length(l);\n";
            s += "                float denominator = dot(u.light_attenuation[i].xyz, float3(1.0, d, d * d));\n";
            s += "                atten = (d <= u.light_attenuation[i].w && denominator > 0.0) ? 1.0 / denominator : 0.0;\n";
            s += "                l = d > 0.0 ? l / d : float3(0.0);\n";
            s += "            }\n";
            s += "            float ndotl = dot(n, l);\n";
            s += "            rgb += (mat_diff.rgb * u.directional_colors[i].rgb * max(0.0, ndotl) + u.light_ambient[i].rgb) * atten;\n";
            s += "            if (u.light_view.w > 0.0 && ndotl > 0.0)\n";
            s += "                spec += atten * mat_spec * u.light_specular[i].rgb * pow(max(dot(n, normalize(l + u.light_view.xyz)), 1e-6), u.light_view.w);\n";
            s += "        }\n";
            s += "        out.color = float4(saturate(rgb), 1.0);\n";
            s += "        if (u.directional_flags.w > 0.5) out.color.a = mat_diff.a;\n";
            s += "        out.lit_specular = saturate(spec);\n";
            s += "    } else {\n";
            if (has_diffuse) {
                s += "        out.color = in.diffuse.zyxw;\n";
            } else {
                s += use_extra_stages ? "        out.color = float4(1.0);\n" : "        out.color = float4(abs(normalize(in.normal)), 1.0);\n";
            }
            if (has_specular) {
                s += "        out.lit_specular = in.specular.zyx;\n";
            }
            s += "    }\n";
        } else if (has_diffuse) {
            s += "    out.color = in.diffuse.zyxw;\n";
            if (has_specular) {
                s += "    out.lit_specular = in.specular.zyx;\n";
            }
        } else {
            s += use_extra_stages ? "    out.color = float4(1.0);\n" : "    out.color = float4(0.75, 0.75, 0.78, 1.0);\n";
            if (has_specular) {
                s += "    out.lit_specular = in.specular.zyx;\n";
            }
        }
        s += has_texcoord ? "    out.texcoord = in.texcoord;\n" : "    out.texcoord = float2(0.0);\n";
        if (four_coords) {
            s += "    out.texcoord1 = in.texcoord1;\n";
            s += "    out.texcoord2 = in.texcoord2;\n";
            s += "    out.texcoord3 = in.texcoord3;\n";
        } else if (two_coords) {
            s += "    out.texcoord1 = in.texcoord1;\n";
        }

        if (emit_tc4) {
            s += "    float2 _uv[4];\n";
            s += has_texcoord ? "    _uv[0] = in.texcoord;\n" : "    _uv[0] = float2(0.0);\n";
            if (four_coords) {
                s += "    _uv[1] = in.texcoord1; _uv[2] = in.texcoord2; _uv[3] = in.texcoord3;\n";
            } else if (three_coords) {
                s += "    _uv[1] = in.texcoord1; _uv[2] = in.texcoord2; _uv[3] = _uv[0];\n";
            } else if (two_coords) {
                s += "    _uv[1] = in.texcoord1; _uv[2] = _uv[0]; _uv[3] = _uv[0];\n";
            } else {
                s += "    _uv[1] = _uv[0]; _uv[2] = _uv[0]; _uv[3] = _uv[0];\n";
            }
            if (desc.has_tex_transforms) {
                s += "    float4 _tcout[4];\n";
                s += "    float3 _cam_pos = (tt.texgen_world_view * float4(in.position.xyz, 1.0)).xyz;\n";
                if (has_normal) {
                    s += "    float3 _cam_nrm_raw = (tt.texgen_normal_view * float4(in.normal, 0.0)).xyz;\n";
                    s += "    float3 _cam_nrm = dot(_cam_nrm_raw, _cam_nrm_raw) > 1e-12 ? normalize(_cam_nrm_raw) : float3(0.0, 0.0, 1.0);\n";
                } else {
                    s += "    float3 _cam_nrm = float3(0.0, 0.0, 1.0);\n";
                }
                s += "    for (int _s = 0; _s < 4; ++_s) {\n";
                s += "        uint _tci = uint(tt.tex_coord_idx[_s]);\n";
                s += "        uint _tmode = _tci >> 16u;\n";
                s += "        float4 _base_in;\n";
                s += "        if (_tmode == 2u) {\n";
                s += "            _base_in = float4(_cam_pos, 1.0);\n";
                s += "        } else if (_tmode == 1u) {\n";
                s += "            _base_in = float4(_cam_nrm, 1.0);\n";
                s += "        } else if (_tmode == 3u) {\n";
                s += "            float3 _cpn = dot(_cam_pos, _cam_pos) > 1e-12 ? normalize(_cam_pos) : float3(0.0, 0.0, 1.0);\n";
                s += "            _base_in = float4(reflect(_cpn, _cam_nrm), 1.0);\n";
                s += "        } else if (_tmode == 4u) {\n";
                s += "            float3 _cpn = dot(_cam_pos, _cam_pos) > 1e-12 ? normalize(_cam_pos) : float3(0.0, 0.0, 1.0);\n";
                s += "            float3 _r = reflect(_cpn, _cam_nrm);\n";
                s += "            float _m = 2.0 * sqrt(_r.x * _r.x + _r.y * _r.y + (_r.z - 1.0) * (_r.z - 1.0));\n";
                s += "            _base_in = float4(_m > 1e-6 ? float2(_r.x / _m + 0.5, -_r.y / _m + 0.5) : float2(0.5), 0.0, 1.0);\n";
                s += "        } else {\n";
                s += "            _base_in = float4(_uv[_tci & 3u], 1.0, 0.0);\n";
                s += "        }\n";
                s += "        uint _tf = uint(tt.tex_flags[_s]);\n";
                s += "        uint _cnt = _tf & 255u;\n";
                s += "        if (_cnt >= 2u) {\n";
                s += "            float4 _tr = tt.tex_mat[_s] * _base_in;\n";
                s += "            if ((_tf & 256u) != 0u) {\n";
                s += "                if (_cnt == 3u) _tr = float4(_tr.xy, 0.0, _tr.z);\n";
                s += "            } else { _tr.w = 1.0; }\n";
                s += "            _tcout[_s] = _tr;\n";
                s += "        } else if (_tmode != 0u) {\n";
                s += "            _tcout[_s] = float4(_base_in.xyz, 1.0);\n";
                s += "        } else {\n";
                s += "            _tcout[_s] = float4(_uv[_tci & 3u], 0.0, 1.0);\n";
                s += "        }\n";
                s += "    }\n";
                s += "    out.tc0 = _tcout[0]; out.tc1 = _tcout[1]; out.tc2 = _tcout[2]; out.tc3 = _tcout[3];\n";
                s += "    out.texcoord = out.tc0.xy / (abs(out.tc0.w) > 1e-6 ? out.tc0.w : 1.0);\n";
            } else {
                s += "    out.tc0 = float4(_uv[0], 0.0, 1.0);\n";
                s += "    out.tc1 = float4(_uv[1], 0.0, 1.0);\n";
                s += "    out.tc2 = float4(_uv[2], 0.0, 1.0);\n";
                s += "    out.tc3 = float4(_uv[3], 0.0, 1.0);\n";
            }
        }

        s += "    out.reflection_coord = float2(0.0);\n";
        if (has_texcoord && !layout.pretransformed) {
            s += "    out.water_pos = (u.water_world * float4(in.position, 1.0)).xyz;\n";
            if (has_normal) {
                s += "    float3 water_normal = in.normal.x * u.water_world[0].xyz / dot(u.water_world[0].xyz, u.water_world[0].xyz)\n";
                s += "        + in.normal.y * u.water_world[1].xyz / dot(u.water_world[1].xyz, u.water_world[1].xyz)\n";
                s += "        + in.normal.z * u.water_world[2].xyz / dot(u.water_world[2].xyz, u.water_world[2].xyz);\n";
                s += "    if (in.normal.y > 0.5 && water_normal.y > 0.0) out.water_tilt = water_normal.xz / water_normal.y;\n";
            }
        }
        if (has_texcoord && !layout.pretransformed) {
            if (has_normal) {
                s += "    if (u.reflection_flags.x == 2.0) {\n";
                s += "        out.reflection_coord = in.texcoord;\n";
                s += "    } else if (u.reflection_flags.x > 0.5) {\n";
                s += "        float3 eye = (u.reflection_world_view * float4(in.position, 1.0)).xyz;\n";
                s += "        float3 n = (u.reflection_normal * float4(in.normal, 0.0)).xyz;\n";
                s += "        if (u.reflection_flags.y > 0.5) n = normalize(n);\n";
                s += "        float3 r = reflect(normalize(eye), n);\n";
                s += "        float2 coord = (u.reflection_transform * float4(r, 1.0)).xy;\n";
                s += "        if (u.reflection_flags.x == 3.0) {\n";
                s += "            out.reflection_coord = in.texcoord;\n";
                s += "            out.texcoord = coord;\n";
                s += "        } else out.reflection_coord = coord;\n";
                s += "    }\n";
            } else {
                s += "    if (u.reflection_flags.x > 1.5) {\n";
                s += "        out.reflection_coord = in.texcoord;\n";
                s += "    } else if (u.reflection_flags.x > 0.5) {\n";
                s += "        float3 eye = (u.reflection_world_view * float4(in.position, 1.0)).xyz;\n";
                s += "        float3 r = normalize(eye);\n";
                s += "        out.reflection_coord = (u.reflection_transform * float4(r, 1.0)).xy;\n";
                s += "    }\n";
            }
        }
        s += "    if (u.fog_params.x > 0.5 && u.fog_params.x < 3.5) {\n";
        s += "        float d = max(out.position.w, 0.0);\n";
        s += "        float f = u.fog_params.x < 1.5 ? (u.fog_params.y - d) * u.fog_params.z\n";
        s += "            : u.fog_params.x < 2.5 ? exp(-d * u.fog_params.y)\n";
        s += "            : exp(-d * d * u.fog_params.y * u.fog_params.y);\n";
        s += "        out.fog = saturate(f);\n";
        s += "    }\n";
        s += "    return out;\n";
        s += "}\n";
    }

    // ps_main
    if (use_extra_stages) {
        s += "fragment float4 ps_main(VSOut in [[stage_in]],\n";
        if (two_sided) {
            s += "                        bool front_facing [[front_facing]],\n";
        }
        if (desc.is_point_list) {
            s += "                        float2 pt_coord [[point_coord]],\n";
        }
        s += "                        constant TransformUniforms &u [[buffer(0)]],\n";
        s += "                        constant ExtraFragmentUniforms &ef [[buffer(1)]],\n";
        s += "                        texture2d<float> guest_texture [[texture(0)]],\n";
        s += "                        sampler guest_sampler [[sampler(0)]],\n";
        s += "                        texture2d<float> alpha_mask [[texture(1)]],\n";
        s += "                        sampler mask_sampler [[sampler(1)]],\n";
        s += "                        texture2d<float> stage2_tex [[texture(2)]],\n";
        s += "                        sampler stage2_sampler [[sampler(2)]],\n";
        s += "                        texture2d<float> stage3_tex [[texture(3)]],\n";
        s += "                        sampler stage3_sampler [[sampler(3)]]) {\n";
        s += "    float4 shaded = in.color;\n";
        if (desc.has_pixel_shader && desc.pixel_shader) {
            std::string ps_body;
            if (!recomp_d3d_pixel_program_msl_source(*desc.pixel_shader, ps_body, two_sided)) return {};
            s += ps_body;
        } else {
            s += "    float2 _uv0 = " + std::string(desc.is_point_list ? "pt_coord" : "(in.tc0.xy / (abs(in.tc0.w) > 1e-6 ? in.tc0.w : 1.0))") + ";\n";
            if (layout.pretransformed && !desc.is_point_list) {
                s += "    _uv0 = clamp(_uv0, u.texcoord_clamp.xy, u.texcoord_clamp.zw);\n";
            }
            s += "    float4 _t0 = ef.tex_bound.x > 0.5 ? guest_texture.sample(guest_sampler, _uv0 * ef.tex_scale_01.xy) : float4(1.0);\n";
            s += "    float4 _diff = (ef.ff_color[0].w > 0.5) ? in.color : float4(1.0);\n";
            s += "    float4 _cur = _diff;\n";
            s += "    int _cop0 = int(ef.ff_color[0].x);\n";
            s += "    int _cop1 = int(ef.ff_color[1].x);\n";
            s += "    if (_cop0 == 4 && _cop1 <= 1 && ef.ff_alpha[0].w < 0.5 && int(ef.ff_extra[0].z) != 5 &&\n";
            s += "        int(ef.ff_color[0].y) == 2 && int(ef.ff_color[0].z) <= 1 && int(ef.ff_alpha[0].x) == 4 && int(ef.ff_alpha[0].y) == 2 && int(ef.ff_alpha[0].z) <= 1) {\n";
            s += "        _cur = _t0 * _diff;\n";
            s += "    } else if (_cop0 == 2 && _cop1 <= 1 && ef.ff_alpha[0].w < 0.5 && int(ef.ff_extra[0].z) != 5 &&\n";
            s += "        int(ef.ff_color[0].y) == 2 && int(ef.ff_alpha[0].x) == 2 && int(ef.ff_alpha[0].y) == 2) {\n";
            s += "        _cur = _t0;\n";
            s += "    } else if (_cop0 > 1) {\n";
            s += "        float _tb[4] = { ef.tex_bound.x, ef.tex_bound.y, ef.tex_bound.z, ef.tex_bound.w };\n";
            s += "        float4 _tmp = float4(0.0);\n";
            s += "        for (int _st = 0; _st < 4; ++_st) {\n";
            s += "            int _cop = int(ef.ff_color[_st].x);\n";
            s += "            if (_cop <= 1) break;\n";
            s += "            float4 _ts;\n";
            s += "            if (_st == 0) _ts = _t0;\n";
            s += "            else if (_st == 1) { float2 _uv1 = in.tc1.xy / (abs(in.tc1.w) > 1e-6 ? in.tc1.w : 1.0); _ts = ef.tex_bound.y > 0.5 ? alpha_mask.sample(mask_sampler, _uv1 * ef.tex_scale_01.zw) : float4(1.0); }\n";
            s += "            else if (_st == 2) { float2 _uv2 = in.tc2.xy / (abs(in.tc2.w) > 1e-6 ? in.tc2.w : 1.0); _ts = ef.tex_bound.z > 0.5 ? stage2_tex.sample(stage2_sampler, _uv2 * ef.tex_scale_23.xy) : float4(1.0); }\n";
            s += "            else { float2 _uv3 = " + std::string(desc.is_point_list ? "pt_coord" : "(in.tc3.xy / (abs(in.tc3.w) > 1e-6 ? in.tc3.w : 1.0))") + "; _ts = ef.tex_bound.w > 0.5 ? stage3_tex.sample(stage3_sampler, _uv3 * ef.tex_scale_23.zw) : float4(1.0); }\n";
            s += "            if (ef.ff_alpha[_st].w > 0.5 && _tb[_st] > 0.5 && _ts.a < (0.5 / 255.0)) discard_fragment();\n";
            s += "            float4 _ca0 = ff_select_arg(int(ef.ff_extra[_st].x), _cur, _diff, _ts, u.texture_factor, in.lit_specular, _tmp);\n";
            s += "            float4 _ca1 = ff_select_arg(int(ef.ff_color[_st].y), _cur, _diff, _ts, u.texture_factor, in.lit_specular, _tmp);\n";
            s += "            float4 _ca2 = ff_select_arg(int(ef.ff_color[_st].z), _cur, _diff, _ts, u.texture_factor, in.lit_specular, _tmp);\n";
            s += "            int _aop = int(ef.ff_alpha[_st].x);\n";
            s += "            float4 _aa0 = ff_select_arg(int(ef.ff_extra[_st].y), _cur, _diff, _ts, u.texture_factor, in.lit_specular, _tmp);\n";
            s += "            float4 _aa1 = ff_select_arg(int(ef.ff_alpha[_st].y), _cur, _diff, _ts, u.texture_factor, in.lit_specular, _tmp);\n";
            s += "            float4 _aa2 = ff_select_arg(int(ef.ff_alpha[_st].z), _cur, _diff, _ts, u.texture_factor, in.lit_specular, _tmp);\n";
            s += "            float3 _nrgb = ff_eval_rgb(_cop, _ca0, _ca1, _ca2, _cur, _diff, _ts, u.texture_factor);\n";
            s += "            float _na = ff_eval_alpha(_aop, _aa0, _aa1, _aa2, _cur, _diff, _ts, u.texture_factor);\n";
            s += "            if (int(ef.ff_extra[_st].z) == 5) _tmp = float4(_nrgb, _na); else _cur = float4(_nrgb, _na);\n";
            s += "        }\n";
            s += "    }\n";
            s += "    shaded = _cur;\n";
            s += has_specular ? "    shaded.rgb += in.lit_specular;\n"
                              : "    if (u.directional_flags.w > 0.5) shaded.rgb += in.lit_specular;\n";
            s += "    if (u.fog_params.x > 0.5) shaded.rgb = mix(u.fog_color.rgb, shaded.rgb, in.fog);\n";
        }
        s += "    if (u.draw_flags.y > 0.5) {\n";
        s += "        float alpha = round(saturate(shaded.a) * 255.0);\n";
        s += "        float ref = u.draw_flags.w;\n";
        s += "        int func = int(u.draw_flags.z);\n";
        s += "        bool alpha_pass = (func == 7) ||\n";
        s += "            (func == 1 && alpha < ref) ||\n";
        s += "            (func == 2 && alpha == ref) ||\n";
        s += "            (func == 3 && alpha <= ref) ||\n";
        s += "            (func == 4 && alpha > ref) ||\n";
        s += "            (func == 5 && alpha != ref) ||\n";
        s += "            (func == 6 && alpha >= ref);\n";
        s += "        if (!alpha_pass) discard_fragment();\n";
        s += "    }\n";
        s += "    return shaded;\n";
        s += "}\n";
        return s;
    }

    s += "fragment float4 ps_main(VSOut in [[stage_in]],\n";
    s += "                        constant TransformUniforms &u [[buffer(0)]],\n";
    s += "                        texture2d<float> guest_texture [[texture(0)]],\n";
    s += "                        sampler guest_sampler [[sampler(0)]],\n";
    s += "                        texture2d<float> alpha_mask [[texture(1)]],\n";
    s += "                        sampler mask_sampler [[sampler(1)]],\n";
    s += "                        texture2d<float> scene_color [[texture(2)]],\n";
    s += "                        sampler scene_sampler [[sampler(2)]],\n";
    s += "                        depth2d<float> scene_depth [[texture(3)]]) {\n";
    if (program_count) {
        s += "    in.texcoord /= (abs(in.program_q.x) > 1e-6 ? in.program_q.x : 1.0);\n";
        s += "    if (u.reflection_flags.z > 0.5) in.reflection_coord /= (abs(in.program_q.y) > 1e-6 ? in.program_q.y : 1.0);\n";
    }
    s += "    float4 shaded = in.color;\n";
    s += "    float water_fresnel = 0.0, water_crest = 0.0;\n";
    s += "    float3 water_n = float3(0.0, 1.0, 0.0), water_v = float3(0.0, 1.0, 0.0), water_spec = float3(0.0), water_scatter = float3(0.0);\n";
    s += "    float water_footprint = length(fwidth(in.water_pos.xz));\n";
    s += "    if (u.water_sun.w > 0.5) {\n";
    s += "        bool sea = u.water_sun.w > 1.5;\n";
    s += "        float4 w = water_surface(in.water_pos.xz, u.water_eye.w, water_footprint, u.water_flow.xy,\n";
    s += "            sea ? 1.6 : 7.0, sea ? 0.05 : 0.03);\n";
    s += "        w.xy -= in.water_tilt;\n";
    s += "        water_n = normalize(float3(-w.x, 1.0, -w.y));\n";
    s += "        water_v = normalize(u.water_eye.xyz - in.water_pos);\n";
    s += "        float3 hv = normalize(water_v + u.water_sun.xyz);\n";
    s += "        float nv = max(dot(water_n, water_v), 0.001), nh = saturate(dot(water_n, hv));\n";
    s += "        water_fresnel = 0.02 + 0.98 * pow(1.0 - nv, 5.0);\n";
    s += "        float a2 = 0.002 + 2.0 * w.w, dn = nh * nh * (a2 - 1.0) + 1.0;\n";
    s += "        float sun_fresnel = 0.02 + 0.98 * pow(1.0 - saturate(dot(water_v, hv)), 5.0);\n";
    s += "        water_spec = u.water_sun_color.rgb * (4.0 * a2 / (3.14159 * dn * dn) * sun_fresnel *\n";
    s += "            saturate(dot(water_n, u.water_sun.xyz)) / (4.0 * nv));\n";
    s += "        if (u.fog_params.x > 0.5) water_spec *= in.fog;\n";
    s += "        float back = pow(saturate(dot(normalize(-water_v.xz + 0.0001), normalize(u.water_sun.xz + 0.0001))), 4.0);\n";
    s += "        water_crest = saturate(w.z);\n";
    s += "        water_scatter = u.water_sun_color.rgb * (water_crest * water_crest * (0.3 + 0.7 * back));\n";
    s += "        float3 r = (u.water_view * float4(reflect(-water_v, water_n), 0.0)).xyz;\n";
    s += "        in.texcoord = (u.reflection_transform * float4(r, 1.0)).xy;\n";
    s += "    }\n";
    s += "    if (u.reflection_flags.x > 0.5 && u.reflection_flags.x < 2.5) {\n";
    s += "        float4 base = guest_texture.sample(guest_sampler, in.texcoord);\n";
    s += "        base.a *= u.reflection_diffuse.a;\n";
    s += "        float4 env = alpha_mask.sample(guest_sampler, in.reflection_coord);\n";
    s += "        float4 diffuse = u.reflection_diffuse;\n";
    s += "        if (u.directional_flags.x > 0.5) diffuse.rgb = in.color.rgb;\n";
    s += "        shaded = mix(base, env, env.a) * diffuse;\n";
    s += "    } else\n";
    if (four_coords) {
        s += "    if (u.texture_flags.z > 0.5) {\n";
        s += "        float4 t0 = guest_texture.sample(guest_sampler, in.texcoord * u.texture_flags.xy);\n";
        s += "        float4 t1 = guest_texture.sample(guest_sampler, in.texcoord1 * u.texture_flags.xy);\n";
        s += "        float4 t2 = guest_texture.sample(guest_sampler, in.texcoord2 * u.texture_flags.xy);\n";
        s += "        float4 t3 = guest_texture.sample(guest_sampler, in.texcoord3 * u.texture_flags.xy);\n";
        s += "        shaded = 0.5 * (saturate((128.0 / 255.0) * (t0 + t1)) + saturate((128.0 / 255.0) * (t2 + t3)));\n";
        s += "    } else\n";
    } else if (two_coords) {
        s += "    if (u.texture_flags.w > 0.5) {\n";
        s += "        float3 rgb = guest_texture.sample(guest_sampler, in.texcoord1 * u.texture_flags.xy).rgb;\n";
        s += "        float alpha = alpha_mask.sample(mask_sampler, in.texcoord * u.lighting_flags.zw).a;\n";
        s += "        shaded = in.color * float4(rgb, alpha);\n";
        s += "    } else\n";
    }
    s += "    if (u.blend_flags.y == 1.0) {\n";
    s += "        shaded = u.texture_factor;\n";
    s += "    } else if (u.draw_flags.x > 0.5) {\n";
    s += "        float4 sampled = guest_texture.sample(guest_sampler,\n";
    s += "            clamp(in.texcoord, u.texcoord_clamp.xy, u.texcoord_clamp.zw) * u.texture_flags.xy);\n";
    s += "        if (u.lighting_flags.y > 0.5) sampled.rgb = float3(1.0);\n";
    s += has_diffuse ? "        shaded *= sampled;\n" : "        shaded = sampled;\n";
    // Stage 0 combines the texture and lit diffuse as the guest's color and alpha ops select.
    s += "        if (u.directional_flags.w > 0.5) {\n";
    s += "            shaded.rgb = (u.light_stage.x > 0.5 ? sampled.rgb : float3(1.0)) *\n";
    s += "                (u.light_stage.y > 0.5 ? in.color.rgb : float3(1.0)) *\n";
    s += "                (u.light_stage.y > 1.5 ? in.color.rgb : float3(1.0));\n";
    s += "            shaded.a = (u.light_stage.z > 0.5 ? sampled.a : 1.0) *\n";
    s += "                (u.light_stage.w > 0.5 ? in.color.a : 1.0) *\n";
    s += "                (u.light_stage.w > 1.5 ? in.color.a : 1.0);\n";
    s += "        } else if (u.directional_flags.x > 0.5) shaded.rgb *= in.color.rgb;\n";
    s += "        if (u.lighting_flags.x > 0.5) shaded.rgb = float3(0.0);\n";
    s += "        shaded.a = (u.blend_flags.w > 0.5) ? u.blend_flags.z : (shaded.a * u.blend_flags.z);\n";
    s += "        if (u.blend_flags.y > 1.5) shaded *= u.texture_factor;\n";
    s += "    } else if (u.directional_flags.w > 0.5) {\n";
    s += "        if (u.light_stage.y > 1.5) shaded.rgb *= in.color.rgb;\n";
    s += "        if (u.light_stage.w > 1.5) shaded.a *= in.color.a;\n";
    s += "    }\n";
    // Fixed function adds specular after the texture stages, textured or not.
    s += "    if (u.directional_flags.w > 0.5) shaded.rgb += in.lit_specular;\n";
    s += "    if (u.fog_params.x > 0.5) shaded.rgb = mix(u.fog_color.rgb, shaded.rgb, in.fog);\n";
    s += "    if (u.reflection_flags.z > 1.5) {\n";
    s += "        shaded.a *= alpha_mask.sample(mask_sampler, in.reflection_coord).a;\n";
    s += "    } else if (u.reflection_flags.z > 0.5) {\n";
    s += "        shaded.a *= alpha_mask.sample(mask_sampler, in.reflection_coord, bias(u.reflection_flags.w)).a;\n";
    s += "    }\n";
    s += "    if (u.draw_flags.y > 0.5) {\n";
    s += "        float alpha = round(saturate(shaded.a) * 255.0);\n";
    s += "        float ref = u.draw_flags.w;\n";
    s += "        int func = int(u.draw_flags.z);\n";
    s += "        bool alpha_pass = (func == 7) ||\n";
    s += "            (func == 1 && alpha < ref) ||\n";
    s += "            (func == 2 && alpha == ref) ||\n";
    s += "            (func == 3 && alpha <= ref) ||\n";
    s += "            (func == 4 && alpha > ref) ||\n";
    s += "            (func == 5 && alpha != ref) ||\n";
    s += "            (func == 6 && alpha >= ref);\n";
    s += "        if (!alpha_pass) discard_fragment();\n";
    s += "    }\n";
    s += "    if (u.water_sun.w > 0.5) {\n";
    s += "        bool sea = u.water_sun.w > 1.5, film = u.water_sun.w > 2.5 && u.water_sun.w < 3.5;\n";
    s += "        float cover = film ? saturate(in.color.a * 3.0) : u.water_sun.w > 3.5 ?\n";
    s += "            saturate((in.color.a - 0.2) * 5.0) : sea ? 1.0 : saturate(shaded.a);\n";
    s += "        float3 r = reflect(-water_v, water_n);\n";
    s += "        r = normalize(float3(r.x, max(r.y, 0.02), r.z));\n";
    s += "        float3 sky = mix(u.water_sky.rgb, u.water_sky.rgb * float3(0.55, 0.7, 1.0), saturate(r.y));\n";
    s += "        float3 mirror = sea ? sky : shaded.rgb * 0.9;\n";
    s += "        float3 absorb = sea ? float3(0.9, 0.16, 0.11) : float3(1.2, 0.55, 0.7);\n";
    s += "        float3 body = dot(u.water_sky.rgb, float3(0.333)) * (sea ? float3(0.02, 0.3, 0.34) : float3(0.02, 0.05, 0.04));\n";
    s += "        float3 under = body;\n";
    s += "        float depth = 10.0, opacity = 0.5 + 0.5 * water_fresnel;\n";
    s += "        if (u.water_scene.x > 0.5) {\n";
    s += "            float2 uv = in.position.xy * u.water_flow.zw;\n";
    s += "            float3 bed = water_world_at(uv, water_depth_at(uv, u, scene_depth), u);\n";
    s += "            depth = film ? 0.02 + 0.12 * cover : in.water_pos.y - bed.y;\n";
    s += "            float2 bent = uv + water_n.xz * 0.03 * saturate(depth);\n";
    s += "            float3 bent_bed = water_world_at(bent, water_depth_at(bent, u, scene_depth), u);\n";
    s += "            if (!film && bent_bed.y > in.water_pos.y) { bent = uv; bent_bed = bed; }\n";
    s += "            float3 bed_color = scene_color.sample(scene_sampler, bent, level(0.0)).rgb;\n";
    s += "            if (sea) bed_color *= 1.0 + 1.5 * water_caustic(bent_bed.xz, u.water_eye.w) *\n";
    s += "                exp(-1.5 * depth) * u.water_sun_color.rgb * saturate(2.0 * u.water_sun.y);\n";
    s += "            float3 through = exp(-absorb * (film ? depth / max(water_v.y, 0.1) : distance(bent_bed, in.water_pos)));\n";
    s += "            under = bed_color * through + body * (1.0 - through);\n";
    s += "            float hit;\n";
    s += "            float3 traced = water_trace(in.water_pos, r, in.position.xy, hit, u, scene_color, scene_sampler, scene_depth);\n";
    s += "            mirror = mix(mirror, traced, hit);\n";
    s += "            opacity = 1.0;\n";
    s += "        }\n";
    s += "        float reflectance = max(water_fresnel, sea ? 0.04 : 0.55);\n";
    s += "        float3 color = mix(under + body * water_scatter * 3.0, mirror, reflectance) + water_spec;\n";
    s += "        float foam = film || u.water_sun.w > 3.5\n";
    s += "            ? saturate(1.0 - cover / 0.3) * saturate(cover / 0.05) * saturate(0.3 + water_crest)\n";
    s += "            : saturate(1.0 - depth / 0.06) * saturate(0.4 + water_crest);\n";
    s += "        color = mix(color, dot(u.water_sky.rgb, float3(0.333)) * 1.1 + 0.2 * u.water_sun_color.rgb, 0.8 * foam);\n";
    s += "        float alpha = cover * max(opacity * saturate(depth / 0.02), 0.8 * foam);\n";
    s += "        shaded = float4(color * alpha, alpha);\n";
    s += "    }\n";
    s += "    return shaded;\n";
    s += "}\n";

    return s;
}

static const char kGlslUniformsVertex[] = R"(
layout(set = 1, binding = 0, std140) uniform TransformUniforms {
    mat4 wvp[4];
    vec4 draw_flags;
    vec4 blend_flags;
    vec4 texture_factor;
    vec4 lighting_flags;
    vec4 texture_flags;
    mat4 reflection_world_view;
    mat4 reflection_normal;
    mat4 reflection_transform;
    vec4 reflection_diffuse;
    vec4 reflection_flags;
    vec4 directional_flags;
    vec4 light_stage;
    mat4 water_world;
    vec4 water_eye;
    vec4 water_sun;
    vec4 water_sky;
    mat4 water_view_proj;
    mat4 water_inv_view_proj;
    mat4 water_view;
    vec4 water_flow;
    vec4 water_scene;
    vec4 water_sun_color;
    vec4 fog_params;
    vec4 fog_color;
    vec4 texcoord_clamp;
    mat4 directional_normals[4];
    vec4 directional_base;
    vec4 directional_material;
    vec4 directional_directions[8];
    vec4 directional_colors[8];
    mat4 light_world[4];
    vec4 light_positions[8];
    vec4 light_attenuation[8];
    vec4 light_ambient[8];
    vec4 light_specular[8];
    vec4 light_view;
} u;
)";

static const char kGlslUniformsFragmentHeader[] = R"(
layout(set = 3, binding = 0, std140) uniform TransformUniforms {
    mat4 wvp[4];
    vec4 draw_flags;
    vec4 blend_flags;
    vec4 texture_factor;
    vec4 lighting_flags;
    vec4 texture_flags;
    mat4 reflection_world_view;
    mat4 reflection_normal;
    mat4 reflection_transform;
    vec4 reflection_diffuse;
    vec4 reflection_flags;
    vec4 directional_flags;
    vec4 light_stage;
    mat4 water_world;
    vec4 water_eye;
    vec4 water_sun;
    vec4 water_sky;
    mat4 water_view_proj;
    mat4 water_inv_view_proj;
    mat4 water_view;
    vec4 water_flow;
    vec4 water_scene;
    vec4 water_sun_color;
    vec4 fog_params;
    vec4 fog_color;
    vec4 texcoord_clamp;
    mat4 directional_normals[4];
    vec4 directional_base;
    vec4 directional_material;
    vec4 directional_directions[8];
    vec4 directional_colors[8];
    mat4 light_world[4];
    vec4 light_positions[8];
    vec4 light_attenuation[8];
    vec4 light_ambient[8];
    vec4 light_specular[8];
    vec4 light_view;
} u;
)";

static const char kGlslWaterFragmentHelpers[] = R"(
layout(set = 2, binding = 2) uniform sampler2D scene_color;
layout(set = 2, binding = 3) uniform sampler2D scene_depth;

// Modern water, as in the D3D11 presenter: eight sharp-crested travelling waves advected by a current
// (slope, crest height and the variance of waves too fine for the pixel), Dave Hoskins' tileable
// caustic, and a reflected ray marched through the scene depth.
vec4 water_surface(vec2 p, float t, float footprint, vec2 flow, float k, float a) {
    vec2 g = vec2(0.0);
    float h = 0.0, variance = 0.0, a0 = a;
    bool current = dot(flow, flow) > 0.0;
    float base = current ? atan(flow.y, flow.x) : 0.0, spread = current ? 0.9 : 3.14159;
    for (int i = 0; i < 8; ++i) {
        float angle = base + spread * sin(2.39996 * float(i) + 0.4);
        vec2 d = vec2(cos(angle), sin(angle));
        float fade = clamp(1.5 - k * footprint, 0.0, 1.0);
        float x = k * dot(d, p - flow * t) + 0.8 * sqrt(k) * t;
        float s = exp(sin(x) - 1.0);
        h += a * s * fade;
        g += (a * k * s * cos(x) * fade) * d;
        variance += 0.25 * a * a * k * k * (1.0 - fade * fade);
        k *= 1.31; a *= 0.72;
    }
    return vec4(g, h / (3.6 * a0), variance);
}
float water_caustic(vec2 xz, float t) {
    vec2 p = fract(xz * 0.3) * 6.28318 - 250.0, i = p;
    float c = 1.0;
    for (int n = 0; n < 4; ++n) {
        float tt = t * (1.0 - 3.5 / float(n + 1));
        i = p + vec2(cos(tt - i.x) + sin(tt + i.y), sin(tt - i.y) + cos(tt + i.x));
        c += 1.0 / length(vec2(p.x / (sin(i.x + tt) / 0.005), p.y / (cos(i.y + tt) / 0.005)));
    }
    c = 1.17 - pow(c / 4.0, 1.4);
    return clamp(pow(abs(c), 8.0), 0.0, 1.0);
}
float water_depth_at(vec2 uv) {
    ivec2 size = ivec2(round(1.0 / u.water_flow.zw));
    return texelFetch(scene_depth, clamp(ivec2(uv * vec2(size)), ivec2(0), size - 1), 0).r;
}
vec3 water_world_at(vec2 uv, float d) {
    vec4 w = u.water_inv_view_proj * vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);
    return w.xyz / w.w;
}
vec2 water_project(vec3 p, out float z) {
    vec4 c = u.water_view_proj * vec4(p, 1.0);
    z = c.w > 0.0 ? c.z / c.w : -1.0;
    return vec2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5);
}
vec3 water_trace(vec3 p, vec3 r, vec2 pixel, out float hit) {
    hit = 0.0;
    float stride = 0.06, travelled = stride * fract(52.9829 * fract(dot(pixel, vec2(0.06711, 0.00584))));
    vec3 last = p;
    for (int i = 0; i < 24; ++i) {
        vec3 q = p + r * travelled;
        float z; vec2 uv = water_project(q, z);
        if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0))) || z < 0.0 || z > 1.0) break;
        float scene = water_depth_at(uv);
        vec3 seen = water_world_at(uv, scene);
        // The scene depth holds the bed under the water; a hit there is not a reflection.
        if (z > scene && seen.y > p.y - 0.02 && distance(seen, q) < 2.0 * stride + 0.05) {
            vec3 a = last, b = q;
            for (int j = 0; j < 4; ++j) {
                vec3 m = 0.5 * (a + b); float mz; vec2 muv = water_project(m, mz);
                if (mz > water_depth_at(muv)) b = m; else a = m;
            }
            uv = water_project(b, z);
            vec2 edge = clamp((0.5 - abs(uv - 0.5)) * 12.0, 0.0, 1.0);
            hit = edge.x * edge.y;
            return textureLod(scene_color, uv, 0.0).rgb;
        }
        last = q; travelled += stride; stride *= 1.25;
    }
    return vec3(0.0);
}
)";

std::string buildGlslVertexShader(const RecompD3dVertexLayout &layout, const ShaderDesc &desc,
                                  bool simple_water)
{
    const uint32_t program_count = desc.program_count;
    const uint32_t (*program_tokens)[4] = desc.program_tokens;
    const bool use_extra_stages = desc.has_pixel_shader || desc.has_fixed_stages;
    const bool emit_tc4 = desc.has_program_attrs || use_extra_stages || desc.has_tex_transforms;
    const bool emit_water = !simple_water && !use_extra_stages && !desc.has_program_attrs;
    const bool two_sided = desc.has_program_attrs && program_count &&
        recomp_d3d_vertex_program_uses_back_color(program_tokens, program_count);
    const bool has_normal = !desc.has_program_attrs && layout.normal_offset != RECOMP_D3D_FVF_ABSENT;
    const bool has_diffuse = !desc.has_program_attrs && layout.diffuse_offset != RECOMP_D3D_FVF_ABSENT;
    const bool has_specular = !desc.has_program_attrs && layout.specular_offset != RECOMP_D3D_FVF_ABSENT;
    const bool has_texcoord = !desc.has_program_attrs && layout.texcoord_offset != RECOMP_D3D_FVF_ABSENT;
    const bool four_coords = !desc.has_program_attrs && (layout.texcoord_count == 4u);
    const bool three_coords = !desc.has_program_attrs && (layout.texcoord_count == 3u);
    const bool two_coords = !desc.has_program_attrs && (layout.texcoord_count == 2u);

    std::string s;
    s.reserve(4096);
    s += "#version 450\n";
    s += kGlslUniformsVertex;
    if (program_count) {
        s += "layout(set = 1, binding = 1, std140) uniform ProgramConstants { vec4 vc[192]; } pc;\n";
    } else if (desc.has_tex_transforms) {
        s += "layout(set = 1, binding = 1, std140) uniform TexTransformUniforms {\n"
             "    mat4 tex_mat[4];\n"
             "    vec4 tex_flags;\n"
             "    vec4 tex_coord_idx;\n"
             "    mat4 texgen_world_view;\n"
             "    mat4 texgen_normal_view;\n"
             "} tt;\n";
    }

    if (desc.has_program_attrs && desc.program_attrs) {
        for (uint32_t i = 0u; i < 16u; ++i) {
            const uint8_t t = desc.program_attrs[i].type;
            if (t == 0u || t == 2u) continue;
            const char *gtype = programAttrGlslType(t);
            if (!gtype) return {};
            s += "layout(location = " + std::to_string(i) + ") in " + std::string(gtype) + " in_v" + std::to_string(i) + ";\n";
        }
    } else {
        if (layout.pretransformed) {
            s += "layout(location = 0) in vec4 in_position;\n";
        } else {
            s += "layout(location = 0) in vec3 in_position;\n";
        }

        if (layout.blend_weight_count == 1u) {
            s += "layout(location = 1) in float in_weights;\n";
        } else if (layout.blend_weight_count == 2u) {
            s += "layout(location = 1) in vec2 in_weights;\n";
        } else if (layout.blend_weight_count == 3u) {
            s += "layout(location = 1) in vec3 in_weights;\n";
        }

        if (has_normal) s += "layout(location = 2) in vec3 in_normal;\n";
        if (has_diffuse) s += "layout(location = 3) in vec4 in_diffuse;\n";
        if (has_texcoord) s += "layout(location = 4) in vec2 in_texcoord;\n";
        if (four_coords) {
            s += "layout(location = 5) in vec2 in_texcoord1;\n";
            s += "layout(location = 6) in vec2 in_texcoord2;\n";
            s += "layout(location = 7) in vec2 in_texcoord3;\n";
        } else if (three_coords) {
            s += "layout(location = 5) in vec2 in_texcoord1;\n";
            s += "layout(location = 6) in vec2 in_texcoord2;\n";
        } else if (two_coords) {
            s += "layout(location = 5) in vec2 in_texcoord1;\n";
        }
        if (has_specular) s += "layout(location = 8) in vec4 in_specular;\n";
    }

    s += "layout(location = 0) out vec4 v_color;\n";
    s += "layout(location = 1) out vec2 v_texcoord;\n";
    s += "layout(location = 2) out vec2 v_reflection_coord;\n";
    if (four_coords) {
        s += "layout(location = 3) out vec2 v_texcoord1;\n";
        s += "layout(location = 4) out vec2 v_texcoord2;\n";
        s += "layout(location = 5) out vec2 v_texcoord3;\n";
    } else if (two_coords) {
        s += "layout(location = 3) out vec2 v_texcoord1;\n";
    }
    if (program_count) {
        s += "layout(location = 6) out vec2 v_program_q;\n";
    }
    s += "layout(location = 7) out vec3 v_lit_specular;\n";
    s += "layout(location = 8) out float v_fog;\n";
    if (emit_water) {
        s += "layout(location = 9) out vec3 v_water_pos;\n";
        s += "layout(location = 10) out vec2 v_water_tilt;\n";
    } else if (two_sided) {
        s += "layout(location = 9) out vec4 v_back_color;\n";
        s += "layout(location = 10) out vec3 v_back_specular;\n";
    }
    if (emit_tc4) {
        s += "layout(location = 11) out vec4 v_tc0;\n";
        s += "layout(location = 12) out vec4 v_tc1;\n";
        s += "layout(location = 13) out vec4 v_tc2;\n";
        s += "layout(location = 14) out vec4 v_tc3;\n";
    }

    s += "void main() {\n";
    s += "    v_lit_specular = vec3(0.0);\n";
    s += "    v_fog = 1.0;\n";
    if (emit_water) {
        s += "    v_water_pos = vec3(0.0);\n";
        s += "    v_water_tilt = vec2(0.0);\n";
    }

    bool has_prog = false;
    if (program_count) {
        std::string prog_body;
        const bool ok = desc.has_program_attrs
            ? recomp_d3d_vertex_program_glsl_source_ex(program_tokens, program_count, desc.program_attrs, desc.is_point_list, prog_body)
            : recomp_d3d_vertex_program_glsl_source(program_tokens, program_count, prog_body);
        if (ok) {
            s += prog_body;
            s += "}\n";
            has_prog = true;
        }
        // Like the D3D11 presenter, skip a draw whose program does not translate.
        if (!has_prog) return {};
    }

    if (!has_prog) {
        if (layout.pretransformed) {
            s += "    gl_Position = (u.wvp[0] * vec4(in_position.xyz, 1.0)) / in_position.w;\n";
        } else if (layout.blend_weight_count != 0u) {
            s += "    if (u.blend_flags.x > 0.5) {\n";
            s += "        vec4 p = vec4(0.0);\n";
            s += "        float remainder = 1.0;\n";
            if (layout.blend_weight_count == 1u) {
                s += "        p += in_weights * (u.wvp[0] * vec4(in_position, 1.0));\n";
                s += "        remainder -= in_weights;\n";
            } else {
                for (uint32_t i = 0u; i < layout.blend_weight_count; ++i) {
                    s += "        p += in_weights[" + std::to_string(i) + "] * (u.wvp[" + std::to_string(i) + "] * vec4(in_position, 1.0));\n";
                    s += "        remainder -= in_weights[" + std::to_string(i) + "];\n";
                }
            }
            s += "        p += remainder * (u.wvp[" + std::to_string(layout.blend_weight_count) + "] * vec4(in_position, 1.0));\n";
            s += "        gl_Position = p;\n";
            s += "    } else {\n";
            s += "        gl_Position = u.wvp[0] * vec4(in_position, 1.0);\n";
            s += "    }\n";
        } else {
            s += "    gl_Position = u.wvp[0] * vec4(in_position, 1.0);\n";
        }

        // Color & lighting
        if (has_normal && !layout.pretransformed) {
            s += "    if (u.directional_flags.x > 0.5) {\n";
            s += "        vec3 n = (u.directional_normals[0] * vec4(in_normal, 0.0)).xyz;\n";
            s += "        vec3 world_pos = (u.light_world[0] * vec4(in_position, 1.0)).xyz;\n";
            if (layout.blend_weight_count != 0u) {
                s += "        if (u.blend_flags.x > 0.5) {\n";
                s += "            n = vec3(0.0);\n";
                s += "            world_pos = vec3(0.0);\n";
                s += "            float remainder = 1.0;\n";
                if (layout.blend_weight_count == 1u) {
                    s += "            n += in_weights * (u.directional_normals[0] * vec4(in_normal, 0.0)).xyz;\n";
                    s += "            world_pos += in_weights * (u.light_world[0] * vec4(in_position, 1.0)).xyz;\n";
                    s += "            remainder -= in_weights;\n";
                } else {
                    for (uint32_t i = 0u; i < layout.blend_weight_count; ++i) {
                        s += "            n += in_weights[" + std::to_string(i) + "] * (u.directional_normals[" + std::to_string(i) + "] * vec4(in_normal, 0.0)).xyz;\n";
                        s += "            world_pos += in_weights[" + std::to_string(i) + "] * (u.light_world[" + std::to_string(i) + "] * vec4(in_position, 1.0)).xyz;\n";
                        s += "            remainder -= in_weights[" + std::to_string(i) + "];\n";
                    }
                }
                s += "            n += remainder * (u.directional_normals[" + std::to_string(layout.blend_weight_count) + "] * vec4(in_normal, 0.0)).xyz;\n";
                s += "            world_pos += remainder * (u.light_world[" + std::to_string(layout.blend_weight_count) + "] * vec4(in_position, 1.0)).xyz;\n";
                s += "        }\n";
            }
            s += "        if (u.directional_flags.y > 0.5 && dot(n, n) > 0.0) n = normalize(n);\n";
            s += "        int _csrc = int(u.directional_base.w + 0.5);\n";
            if (has_diffuse) {
                s += "        vec4 mat_diff = ((_csrc & 1) != 0) ? in_diffuse.zyxw : u.directional_material;\n";
            } else {
                s += "        vec4 mat_diff = u.directional_material;\n";
            }
            s += "        vec3 mat_spec = vec3(1.0);\n";
            if (has_specular) {
                s += "        if ((_csrc >> 1) == 2) mat_spec = in_specular.zyx;\n";
            }
            if (has_diffuse) {
                s += "        if ((_csrc >> 1) == 1) mat_spec = in_diffuse.zyx;\n";
            }
            s += "        vec3 rgb = u.directional_base.rgb;\n";
            s += "        vec3 spec = vec3(0.0);\n";
            s += "        uint light_cnt = uint(u.directional_flags.z);\n";
            s += "        for (uint i = 0u; i < light_cnt; ++i) {\n";
            s += "            vec3 l = u.directional_directions[i].xyz;\n";
            s += "            float atten = 1.0;\n";
            s += "            if (u.light_positions[i].w > 0.5) {\n";
            s += "                l = u.light_positions[i].xyz - world_pos;\n";
            s += "                float d = length(l);\n";
            s += "                float denominator = dot(u.light_attenuation[i].xyz, vec3(1.0, d, d * d));\n";
            s += "                atten = (d <= u.light_attenuation[i].w && denominator > 0.0) ? 1.0 / denominator : 0.0;\n";
            s += "                l = d > 0.0 ? l / d : vec3(0.0);\n";
            s += "            }\n";
            s += "            float ndotl = dot(n, l);\n";
            s += "            rgb += (mat_diff.rgb * u.directional_colors[i].rgb * max(0.0, ndotl) + u.light_ambient[i].rgb) * atten;\n";
            s += "            if (u.light_view.w > 0.0 && ndotl > 0.0)\n";
            s += "                spec += atten * mat_spec * u.light_specular[i].rgb * pow(max(dot(n, normalize(l + u.light_view.xyz)), 1e-6), u.light_view.w);\n";
            s += "        }\n";
            s += "        v_color = vec4(clamp(rgb, 0.0, 1.0), 1.0);\n";
            s += "        if (u.directional_flags.w > 0.5) v_color.a = mat_diff.a;\n";
            s += "        v_lit_specular = clamp(spec, 0.0, 1.0);\n";
            s += "    } else {\n";
            if (has_diffuse) {
                s += "        v_color = in_diffuse.zyxw;\n";
            } else {
                s += use_extra_stages ? "        v_color = vec4(1.0);\n" : "        v_color = vec4(abs(normalize(in_normal)), 1.0);\n";
            }
            if (has_specular) {
                s += "        v_lit_specular = in_specular.zyx;\n";
            }
            s += "    }\n";
        } else if (has_diffuse) {
            s += "    v_color = in_diffuse.zyxw;\n";
            if (has_specular) {
                s += "    v_lit_specular = in_specular.zyx;\n";
            }
        } else {
            s += use_extra_stages ? "    v_color = vec4(1.0);\n" : "    v_color = vec4(0.75, 0.75, 0.78, 1.0);\n";
            if (has_specular) {
                s += "    v_lit_specular = in_specular.zyx;\n";
            }
        }
        s += has_texcoord ? "    v_texcoord = in_texcoord;\n" : "    v_texcoord = vec2(0.0);\n";
        if (four_coords) {
            s += "    v_texcoord1 = in_texcoord1;\n";
            s += "    v_texcoord2 = in_texcoord2;\n";
            s += "    v_texcoord3 = in_texcoord3;\n";
        } else if (two_coords) {
            s += "    v_texcoord1 = in_texcoord1;\n";
        }

        if (emit_tc4) {
            s += "    vec2 _uv[4];\n";
            s += has_texcoord ? "    _uv[0] = in_texcoord;\n" : "    _uv[0] = vec2(0.0);\n";
            if (four_coords) {
                s += "    _uv[1] = in_texcoord1; _uv[2] = in_texcoord2; _uv[3] = in_texcoord3;\n";
            } else if (three_coords) {
                s += "    _uv[1] = in_texcoord1; _uv[2] = in_texcoord2; _uv[3] = _uv[0];\n";
            } else if (two_coords) {
                s += "    _uv[1] = in_texcoord1; _uv[2] = _uv[0]; _uv[3] = _uv[0];\n";
            } else {
                s += "    _uv[1] = _uv[0]; _uv[2] = _uv[0]; _uv[3] = _uv[0];\n";
            }
            if (desc.has_tex_transforms) {
                s += "    vec4 _tcout[4];\n";
                s += "    vec3 _cam_pos = (tt.texgen_world_view * vec4(in_position.xyz, 1.0)).xyz;\n";
                if (has_normal) {
                    s += "    vec3 _cam_nrm_raw = (tt.texgen_normal_view * vec4(in_normal, 0.0)).xyz;\n";
                    s += "    vec3 _cam_nrm = dot(_cam_nrm_raw, _cam_nrm_raw) > 1e-12 ? normalize(_cam_nrm_raw) : vec3(0.0, 0.0, 1.0);\n";
                } else {
                    s += "    vec3 _cam_nrm = vec3(0.0, 0.0, 1.0);\n";
                }
                s += "    for (int _s = 0; _s < 4; ++_s) {\n";
                s += "        uint _tci = uint(tt.tex_coord_idx[_s]);\n";
                s += "        uint _tmode = _tci >> 16u;\n";
                s += "        vec4 _base_in;\n";
                s += "        if (_tmode == 2u) {\n";
                s += "            _base_in = vec4(_cam_pos, 1.0);\n";
                s += "        } else if (_tmode == 1u) {\n";
                s += "            _base_in = vec4(_cam_nrm, 1.0);\n";
                s += "        } else if (_tmode == 3u) {\n";
                s += "            vec3 _cpn = dot(_cam_pos, _cam_pos) > 1e-12 ? normalize(_cam_pos) : vec3(0.0, 0.0, 1.0);\n";
                s += "            _base_in = vec4(reflect(_cpn, _cam_nrm), 1.0);\n";
                s += "        } else if (_tmode == 4u) {\n";
                s += "            vec3 _cpn = dot(_cam_pos, _cam_pos) > 1e-12 ? normalize(_cam_pos) : vec3(0.0, 0.0, 1.0);\n";
                s += "            vec3 _r = reflect(_cpn, _cam_nrm);\n";
                s += "            float _m = 2.0 * sqrt(_r.x * _r.x + _r.y * _r.y + (_r.z - 1.0) * (_r.z - 1.0));\n";
                s += "            _base_in = vec4(_m > 1e-6 ? vec2(_r.x / _m + 0.5, -_r.y / _m + 0.5) : vec2(0.5), 0.0, 1.0);\n";
                s += "        } else {\n";
                s += "            _base_in = vec4(_uv[_tci & 3u], 1.0, 0.0);\n";
                s += "        }\n";
                s += "        uint _tf = uint(tt.tex_flags[_s]);\n";
                s += "        uint _cnt = _tf & 255u;\n";
                s += "        if (_cnt >= 2u) {\n";
                s += "            vec4 _tr = tt.tex_mat[_s] * _base_in;\n";
                s += "            if ((_tf & 256u) != 0u) {\n";
                s += "                if (_cnt == 3u) _tr = vec4(_tr.xy, 0.0, _tr.z);\n";
                s += "            } else { _tr.w = 1.0; }\n";
                s += "            _tcout[_s] = _tr;\n";
                s += "        } else if (_tmode != 0u) {\n";
                s += "            _tcout[_s] = vec4(_base_in.xyz, 1.0);\n";
                s += "        } else {\n";
                s += "            _tcout[_s] = vec4(_uv[_tci & 3u], 0.0, 1.0);\n";
                s += "        }\n";
                s += "    }\n";
                s += "    v_tc0 = _tcout[0]; v_tc1 = _tcout[1]; v_tc2 = _tcout[2]; v_tc3 = _tcout[3];\n";
                s += "    v_texcoord = v_tc0.xy / (abs(v_tc0.w) > 1e-6 ? v_tc0.w : 1.0);\n";
            } else {
                s += "    v_tc0 = vec4(_uv[0], 0.0, 1.0);\n";
                s += "    v_tc1 = vec4(_uv[1], 0.0, 1.0);\n";
                s += "    v_tc2 = vec4(_uv[2], 0.0, 1.0);\n";
                s += "    v_tc3 = vec4(_uv[3], 0.0, 1.0);\n";
            }
        }

        s += "    v_reflection_coord = vec2(0.0);\n";
        // As in the MSL source above.
        if (emit_water && has_texcoord && !layout.pretransformed) {
            s += "    v_water_pos = (u.water_world * vec4(in_position, 1.0)).xyz;\n";
            if (has_normal) {
                s += "    vec3 water_normal = in_normal.x * u.water_world[0].xyz / dot(u.water_world[0].xyz, u.water_world[0].xyz)\n";
                s += "        + in_normal.y * u.water_world[1].xyz / dot(u.water_world[1].xyz, u.water_world[1].xyz)\n";
                s += "        + in_normal.z * u.water_world[2].xyz / dot(u.water_world[2].xyz, u.water_world[2].xyz);\n";
                s += "    if (in_normal.y > 0.5 && water_normal.y > 0.0) v_water_tilt = water_normal.xz / water_normal.y;\n";
            }
        }
        if (has_texcoord && !layout.pretransformed) {
            if (has_normal) {
                s += "    if (u.reflection_flags.x == 2.0) {\n";
                s += "        v_reflection_coord = in_texcoord;\n";
                s += "    } else if (u.reflection_flags.x > 0.5) {\n";
                s += "        vec3 eye = (u.reflection_world_view * vec4(in_position, 1.0)).xyz;\n";
                s += "        vec3 n = (u.reflection_normal * vec4(in_normal, 0.0)).xyz;\n";
                s += "        if (u.reflection_flags.y > 0.5) n = normalize(n);\n";
                s += "        vec3 r = reflect(normalize(eye), n);\n";
                s += "        vec2 coord = (u.reflection_transform * vec4(r, 1.0)).xy;\n";
                s += "        if (u.reflection_flags.x == 3.0) {\n";
                s += "            v_reflection_coord = in_texcoord;\n";
                s += "            v_texcoord = coord;\n";
                s += "        } else v_reflection_coord = coord;\n";
                s += "    }\n";
            } else {
                s += "    if (u.reflection_flags.x > 1.5) {\n";
                s += "        v_reflection_coord = in_texcoord;\n";
                s += "    } else if (u.reflection_flags.x > 0.5) {\n";
                s += "        vec3 eye = (u.reflection_world_view * vec4(in_position, 1.0)).xyz;\n";
                s += "        vec3 r = normalize(eye);\n";
                s += "        v_reflection_coord = (u.reflection_transform * vec4(r, 1.0)).xy;\n";
                s += "    }\n";
            }
        }
        s += "    if (u.fog_params.x > 0.5 && u.fog_params.x < 3.5) {\n";
        s += "        float d = max(gl_Position.w, 0.0);\n";
        s += "        float f = u.fog_params.x < 1.5 ? (u.fog_params.y - d) * u.fog_params.z\n";
        s += "            : u.fog_params.x < 2.5 ? exp(-d * u.fog_params.y)\n";
        s += "            : exp(-d * d * u.fog_params.y * u.fog_params.y);\n";
        s += "        v_fog = clamp(f, 0.0, 1.0);\n";
        s += "    }\n";
        s += "}\n";
    }
    return s;
}

std::string buildGlslFragmentShader(const RecompD3dVertexLayout &layout, const ShaderDesc &desc,
                                    bool simple_water)
{
    const uint32_t program_count = desc.program_count;
    const bool use_extra_stages = desc.has_pixel_shader || desc.has_fixed_stages;
    const bool emit_tc4 = desc.has_program_attrs || use_extra_stages || desc.has_tex_transforms;
    const bool emit_water = !simple_water && !use_extra_stages && !desc.has_program_attrs;
    const bool two_sided = desc.has_program_attrs && program_count &&
        recomp_d3d_vertex_program_uses_back_color(desc.program_tokens, program_count);
    const bool has_diffuse = !desc.has_program_attrs && layout.diffuse_offset != RECOMP_D3D_FVF_ABSENT;
    const bool four_coords = !desc.has_program_attrs && (layout.texcoord_count == 4u);
    const bool two_coords = !desc.has_program_attrs && (layout.texcoord_count == 2u);

    std::string s;
    s.reserve(use_extra_stages ? 6144 : (simple_water ? 2560 : 6144));
    s += "#version 450\n";
    s += kGlslUniformsFragmentHeader;
    if (use_extra_stages) {
        s += "layout(set = 3, binding = 1, std140) uniform ExtraFragmentUniforms {\n"
             "    vec4 ps_c0[8];\n"
             "    vec4 ps_c1[8];\n"
             "    vec4 ps_fc0;\n"
             "    vec4 ps_fc1;\n"
             "    vec4 tex_scale_01;\n"
             "    vec4 tex_scale_23;\n"
             "    vec4 tex_bound;\n"
             "    vec4 bump_mat[4];\n"
             "    vec4 bump_lum[4];\n"
             "    vec4 ff_color[4];\n"
             "    vec4 ff_alpha[4];\n"
             "    vec4 ff_extra[4];\n"
             "} ef;\n";
        s += "layout(set = 2, binding = 0) uniform sampler2D guest_texture;\n";
        s += "layout(set = 2, binding = 1) uniform sampler2D stage1_tex;\n";
        s += "layout(set = 2, binding = 2) uniform sampler2D stage2_tex;\n";
        s += "layout(set = 2, binding = 3) uniform sampler2D stage3_tex;\n";
        if (desc.has_fixed_stages && !desc.has_pixel_shader) {
            appendFixedStageHelperGlsl(s);
        }
    } else {
        if (emit_water) {
            s += kGlslWaterFragmentHelpers;
        }
        s += "layout(set = 2, binding = 0) uniform sampler2D guest_texture;\n";
        s += "layout(set = 2, binding = 1) uniform sampler2D alpha_mask;\n";
    }
    s += "layout(location = 0) in vec4 v_color;\n";
    if (!use_extra_stages) {
        s += "layout(location = 1) in vec2 v_texcoord;\n";
        s += "layout(location = 2) in vec2 v_reflection_coord;\n";
        if (four_coords) {
            s += "layout(location = 3) in vec2 v_texcoord1;\n";
            s += "layout(location = 4) in vec2 v_texcoord2;\n";
            s += "layout(location = 5) in vec2 v_texcoord3;\n";
        } else if (two_coords) {
            s += "layout(location = 3) in vec2 v_texcoord1;\n";
        }
        if (program_count) {
            s += "layout(location = 6) in vec2 v_program_q;\n";
        }
    }
    s += "layout(location = 7) in vec3 v_lit_specular;\n";
    s += "layout(location = 8) in float v_fog;\n";
    if (emit_water) {
        s += "layout(location = 9) in vec3 v_water_pos;\n";
        s += "layout(location = 10) in vec2 v_water_tilt;\n";
    } else if (two_sided) {
        s += "layout(location = 9) in vec4 v_back_color;\n";
        s += "layout(location = 10) in vec3 v_back_specular;\n";
    }
    if (emit_tc4) {
        s += "layout(location = 11) in vec4 v_tc0;\n";
        s += "layout(location = 12) in vec4 v_tc1;\n";
        s += "layout(location = 13) in vec4 v_tc2;\n";
        s += "layout(location = 14) in vec4 v_tc3;\n";
    }

    s += "layout(location = 0) out vec4 out_color;\n";
    s += "void main() {\n";
    if (use_extra_stages) {
        s += "    vec4 shaded = v_color;\n";
        if (desc.has_pixel_shader && desc.pixel_shader) {
            std::string ps_body;
            if (!recomp_d3d_pixel_program_glsl_source(*desc.pixel_shader, ps_body, two_sided)) return {};
            s += ps_body;
        } else {
            s += "    vec2 _uv0 = " + std::string(desc.is_point_list ? "gl_PointCoord" : "(v_tc0.xy / (abs(v_tc0.w) > 1e-6 ? v_tc0.w : 1.0))") + ";\n";
            if (layout.pretransformed && !desc.is_point_list) {
                s += "    _uv0 = clamp(_uv0, u.texcoord_clamp.xy, u.texcoord_clamp.zw);\n";
            }
            s += "    vec4 _t0 = ef.tex_bound.x > 0.5 ? texture(guest_texture, _uv0 * ef.tex_scale_01.xy) : vec4(1.0);\n";
            s += "    vec4 _diff = (ef.ff_color[0].w > 0.5) ? v_color : vec4(1.0);\n";
            s += "    vec4 _cur = _diff;\n";
            s += "    int _cop0 = int(ef.ff_color[0].x);\n";
            s += "    int _cop1 = int(ef.ff_color[1].x);\n";
            s += "    if (_cop0 == 4 && _cop1 <= 1 && ef.ff_alpha[0].w < 0.5 && int(ef.ff_extra[0].z) != 5 &&\n";
            s += "        int(ef.ff_color[0].y) == 2 && int(ef.ff_color[0].z) <= 1 && int(ef.ff_alpha[0].x) == 4 && int(ef.ff_alpha[0].y) == 2 && int(ef.ff_alpha[0].z) <= 1) {\n";
            s += "        _cur = _t0 * _diff;\n";
            s += "    } else if (_cop0 == 2 && _cop1 <= 1 && ef.ff_alpha[0].w < 0.5 && int(ef.ff_extra[0].z) != 5 &&\n";
            s += "        int(ef.ff_color[0].y) == 2 && int(ef.ff_alpha[0].x) == 2 && int(ef.ff_alpha[0].y) == 2) {\n";
            s += "        _cur = _t0;\n";
            s += "    } else if (_cop0 > 1) {\n";
            s += "        float _tb[4] = float[4](ef.tex_bound.x, ef.tex_bound.y, ef.tex_bound.z, ef.tex_bound.w);\n";
            s += "        vec4 _tmp = vec4(0.0);\n";
            s += "        for (int _st = 0; _st < 4; ++_st) {\n";
            s += "            int _cop = int(ef.ff_color[_st].x);\n";
            s += "            if (_cop <= 1) break;\n";
            s += "            vec4 _ts;\n";
            s += "            if (_st == 0) _ts = _t0;\n";
            s += "            else if (_st == 1) { vec2 _uv1 = v_tc1.xy / (abs(v_tc1.w) > 1e-6 ? v_tc1.w : 1.0); _ts = ef.tex_bound.y > 0.5 ? texture(stage1_tex, _uv1 * ef.tex_scale_01.zw) : vec4(1.0); }\n";
            s += "            else if (_st == 2) { vec2 _uv2 = v_tc2.xy / (abs(v_tc2.w) > 1e-6 ? v_tc2.w : 1.0); _ts = ef.tex_bound.z > 0.5 ? texture(stage2_tex, _uv2 * ef.tex_scale_23.xy) : vec4(1.0); }\n";
            s += "            else { vec2 _uv3 = " + std::string(desc.is_point_list ? "gl_PointCoord" : "(v_tc3.xy / (abs(v_tc3.w) > 1e-6 ? v_tc3.w : 1.0))") + "; _ts = ef.tex_bound.w > 0.5 ? texture(stage3_tex, _uv3 * ef.tex_scale_23.zw) : vec4(1.0); }\n";
            s += "            if (ef.ff_alpha[_st].w > 0.5 && _tb[_st] > 0.5 && _ts.a < (0.5 / 255.0)) discard;\n";
            s += "            vec4 _ca0 = ff_select_arg(int(ef.ff_extra[_st].x), _cur, _diff, _ts, u.texture_factor, v_lit_specular, _tmp);\n";
            s += "            vec4 _ca1 = ff_select_arg(int(ef.ff_color[_st].y), _cur, _diff, _ts, u.texture_factor, v_lit_specular, _tmp);\n";
            s += "            vec4 _ca2 = ff_select_arg(int(ef.ff_color[_st].z), _cur, _diff, _ts, u.texture_factor, v_lit_specular, _tmp);\n";
            s += "            int _aop = int(ef.ff_alpha[_st].x);\n";
            s += "            vec4 _aa0 = ff_select_arg(int(ef.ff_extra[_st].y), _cur, _diff, _ts, u.texture_factor, v_lit_specular, _tmp);\n";
            s += "            vec4 _aa1 = ff_select_arg(int(ef.ff_alpha[_st].y), _cur, _diff, _ts, u.texture_factor, v_lit_specular, _tmp);\n";
            s += "            vec4 _aa2 = ff_select_arg(int(ef.ff_alpha[_st].z), _cur, _diff, _ts, u.texture_factor, v_lit_specular, _tmp);\n";
            s += "            vec3 _nrgb = ff_eval_rgb(_cop, _ca0, _ca1, _ca2, _cur, _diff, _ts, u.texture_factor);\n";
            s += "            float _na = ff_eval_alpha(_aop, _aa0, _aa1, _aa2, _cur, _diff, _ts, u.texture_factor);\n";
            s += "            if (int(ef.ff_extra[_st].z) == 5) _tmp = vec4(_nrgb, _na); else _cur = vec4(_nrgb, _na);\n";
            s += "        }\n";
            s += "    }\n";
            const bool has_specular = !desc.has_program_attrs && layout.specular_offset != RECOMP_D3D_FVF_ABSENT;
            s += "    shaded = _cur;\n";
            s += has_specular ? "    shaded.rgb += v_lit_specular;\n"
                              : "    if (u.directional_flags.w > 0.5) shaded.rgb += v_lit_specular;\n";
            s += "    if (u.fog_params.x > 0.5) shaded.rgb = mix(u.fog_color.rgb, shaded.rgb, v_fog);\n";
        }
        s += "    if (u.draw_flags.y > 0.5) {\n";
        s += "        float alpha = round(clamp(shaded.a, 0.0, 1.0) * 255.0);\n";
        s += "        float ref = u.draw_flags.w;\n";
        s += "        int func = int(u.draw_flags.z);\n";
        s += "        bool alpha_pass = (func == 7) ||\n";
        s += "            (func == 1 && alpha < ref) ||\n";
        s += "            (func == 2 && alpha == ref) ||\n";
        s += "            (func == 3 && alpha <= ref) ||\n";
        s += "            (func == 4 && alpha > ref) ||\n";
        s += "            (func == 5 && alpha != ref) ||\n";
        s += "            (func == 6 && alpha >= ref);\n";
        s += "        if (!alpha_pass) discard;\n";
        s += "    }\n";
        s += "    out_color = shaded;\n";
        s += "}\n";
        return s;
    }

    s += "    vec2 tc = v_texcoord;\n";
    s += "    vec2 refl_tc = v_reflection_coord;\n";
    if (program_count) {
        s += "    tc /= (abs(v_program_q.x) > 1e-6 ? v_program_q.x : 1.0);\n";
        s += "    if (u.reflection_flags.z > 0.5) refl_tc /= (abs(v_program_q.y) > 1e-6 ? v_program_q.y : 1.0);\n";
    }
    s += "    vec4 shaded = v_color;\n";
    if (emit_water) {
        s += "    float water_fresnel = 0.0, water_crest = 0.0;\n";
        s += "    vec3 water_n = vec3(0.0, 1.0, 0.0), water_v = vec3(0.0, 1.0, 0.0), water_spec = vec3(0.0), water_scatter = vec3(0.0);\n";
        s += "    float water_footprint = length(fwidth(v_water_pos.xz));\n";
        s += "    if (u.water_sun.w > 0.5) {\n";
        s += "        bool sea = u.water_sun.w > 1.5;\n";
        s += "        vec4 w = water_surface(v_water_pos.xz, u.water_eye.w, water_footprint, u.water_flow.xy,\n";
        s += "            sea ? 1.6 : 7.0, sea ? 0.05 : 0.03);\n";
        s += "        w.xy -= v_water_tilt;\n";
        s += "        water_n = normalize(vec3(-w.x, 1.0, -w.y));\n";
        s += "        water_v = normalize(u.water_eye.xyz - v_water_pos);\n";
        s += "        vec3 hv = normalize(water_v + u.water_sun.xyz);\n";
        s += "        float nv = max(dot(water_n, water_v), 0.001), nh = clamp(dot(water_n, hv), 0.0, 1.0);\n";
        s += "        water_fresnel = 0.02 + 0.98 * pow(1.0 - nv, 5.0);\n";
        s += "        float a2 = 0.002 + 2.0 * w.w, dn = nh * nh * (a2 - 1.0) + 1.0;\n";
        s += "        float sun_fresnel = 0.02 + 0.98 * pow(1.0 - clamp(dot(water_v, hv), 0.0, 1.0), 5.0);\n";
        s += "        water_spec = u.water_sun_color.rgb * (4.0 * a2 / (3.14159 * dn * dn) * sun_fresnel *\n";
        s += "            clamp(dot(water_n, u.water_sun.xyz), 0.0, 1.0) / (4.0 * nv));\n";
        s += "        if (u.fog_params.x > 0.5) water_spec *= v_fog;\n";
        s += "        float back = pow(clamp(dot(normalize(-water_v.xz + 0.0001), normalize(u.water_sun.xz + 0.0001)), 0.0, 1.0), 4.0);\n";
        s += "        water_crest = clamp(w.z, 0.0, 1.0);\n";
        s += "        water_scatter = u.water_sun_color.rgb * (water_crest * water_crest * (0.3 + 0.7 * back));\n";
        s += "        vec3 r = (u.water_view * vec4(reflect(-water_v, water_n), 0.0)).xyz;\n";
        s += "        tc = (u.reflection_transform * vec4(r, 1.0)).xy;\n";
        s += "    }\n";
    }
    s += "    if (u.reflection_flags.x > 0.5 && u.reflection_flags.x < 2.5) {\n";
    s += "        vec4 base = texture(guest_texture, tc);\n";
    s += "        base.a *= u.reflection_diffuse.a;\n";
    s += "        vec4 env = texture(alpha_mask, refl_tc);\n";
    s += "        vec4 diffuse = u.reflection_diffuse;\n";
    s += "        if (u.directional_flags.x > 0.5) diffuse.rgb = v_color.rgb;\n";
    s += "        shaded = mix(base, env, env.a) * diffuse;\n";
    s += "    } else\n";
    if (four_coords) {
        s += "    if (u.texture_flags.z > 0.5) {\n";
        s += "        vec4 t0 = texture(guest_texture, tc * u.texture_flags.xy);\n";
        s += "        vec4 t1 = texture(guest_texture, v_texcoord1 * u.texture_flags.xy);\n";
        s += "        vec4 t2 = texture(guest_texture, v_texcoord2 * u.texture_flags.xy);\n";
        s += "        vec4 t3 = texture(guest_texture, v_texcoord3 * u.texture_flags.xy);\n";
        s += "        shaded = 0.5 * (clamp((128.0 / 255.0) * (t0 + t1), 0.0, 1.0) + clamp((128.0 / 255.0) * (t2 + t3), 0.0, 1.0));\n";
        s += "    } else\n";
    } else if (two_coords) {
        s += "    if (u.texture_flags.w > 0.5) {\n";
        s += "        vec3 rgb = texture(guest_texture, v_texcoord1 * u.texture_flags.xy).rgb;\n";
        s += "        float alpha = texture(alpha_mask, tc * u.lighting_flags.zw).a;\n";
        s += "        shaded = v_color * vec4(rgb, alpha);\n";
        s += "    } else\n";
    }
    s += "    if (u.blend_flags.y == 1.0) {\n";
    s += "        shaded = u.texture_factor;\n";
    s += "    } else if (u.draw_flags.x > 0.5) {\n";
    s += "        vec4 sampled = texture(guest_texture,\n";
    s += "            clamp(tc, u.texcoord_clamp.xy, u.texcoord_clamp.zw) * u.texture_flags.xy);\n";
    s += "        if (u.lighting_flags.y > 0.5) sampled.rgb = vec3(1.0);\n";
    s += has_diffuse ? "        shaded *= sampled;\n" : "        shaded = sampled;\n";
    // Stage 0 combines the texture and lit diffuse as the guest's color and alpha ops select.
    s += "        if (u.directional_flags.w > 0.5) {\n";
    s += "            shaded.rgb = (u.light_stage.x > 0.5 ? sampled.rgb : vec3(1.0)) *\n";
    s += "                (u.light_stage.y > 0.5 ? v_color.rgb : vec3(1.0)) *\n";
    s += "                (u.light_stage.y > 1.5 ? v_color.rgb : vec3(1.0));\n";
    s += "            shaded.a = (u.light_stage.z > 0.5 ? sampled.a : 1.0) *\n";
    s += "                (u.light_stage.w > 0.5 ? v_color.a : 1.0) *\n";
    s += "                (u.light_stage.w > 1.5 ? v_color.a : 1.0);\n";
    s += "        } else if (u.directional_flags.x > 0.5) shaded.rgb *= v_color.rgb;\n";
    s += "        if (u.lighting_flags.x > 0.5) shaded.rgb = vec3(0.0);\n";
    s += "        shaded.a = (u.blend_flags.w > 0.5) ? u.blend_flags.z : (shaded.a * u.blend_flags.z);\n";
    s += "        if (u.blend_flags.y > 1.5) shaded *= u.texture_factor;\n";
    s += "    } else if (u.directional_flags.w > 0.5) {\n";
    s += "        if (u.light_stage.y > 1.5) shaded.rgb *= v_color.rgb;\n";
    s += "        if (u.light_stage.w > 1.5) shaded.a *= v_color.a;\n";
    s += "    }\n";
    s += "    if (u.directional_flags.w > 0.5) shaded.rgb += v_lit_specular;\n";
    s += "    if (u.fog_params.x > 0.5) shaded.rgb = mix(u.fog_color.rgb, shaded.rgb, v_fog);\n";
    s += "    if (u.reflection_flags.z > 1.5) {\n";
    s += "        shaded.a *= texture(alpha_mask, refl_tc).a;\n";
    s += "    } else if (u.reflection_flags.z > 0.5) {\n";
    s += "        shaded.a *= texture(alpha_mask, refl_tc, u.reflection_flags.w).a;\n";
    s += "    }\n";
    s += "    if (u.draw_flags.y > 0.5) {\n";
    s += "        float alpha = round(clamp(shaded.a, 0.0, 1.0) * 255.0);\n";
    s += "        float ref = u.draw_flags.w;\n";
    s += "        int func = int(u.draw_flags.z);\n";
    s += "        bool alpha_pass = (func == 7) ||\n";
    s += "            (func == 1 && alpha < ref) ||\n";
    s += "            (func == 2 && alpha == ref) ||\n";
    s += "            (func == 3 && alpha <= ref) ||\n";
    s += "            (func == 4 && alpha > ref) ||\n";
    s += "            (func == 5 && alpha != ref) ||\n";
    s += "            (func == 6 && alpha >= ref);\n";
    s += "        if (!alpha_pass) discard;\n";
    s += "    }\n";
    if (emit_water) {
        s += "    if (u.water_sun.w > 0.5) {\n";
        s += "        bool sea = u.water_sun.w > 1.5, film = u.water_sun.w > 2.5 && u.water_sun.w < 3.5;\n";
        s += "        float cover = film ? clamp(v_color.a * 3.0, 0.0, 1.0) : u.water_sun.w > 3.5 ?\n";
        s += "            clamp((v_color.a - 0.2) * 5.0, 0.0, 1.0) : sea ? 1.0 : clamp(shaded.a, 0.0, 1.0);\n";
        s += "        vec3 r = reflect(-water_v, water_n);\n";
        s += "        r = normalize(vec3(r.x, max(r.y, 0.02), r.z));\n";
        s += "        vec3 sky = mix(u.water_sky.rgb, u.water_sky.rgb * vec3(0.55, 0.7, 1.0), clamp(r.y, 0.0, 1.0));\n";
        s += "        vec3 mirror = sea ? sky : shaded.rgb * 0.9;\n";
        s += "        vec3 absorb = sea ? vec3(0.9, 0.16, 0.11) : vec3(1.2, 0.55, 0.7);\n";
        s += "        vec3 body = dot(u.water_sky.rgb, vec3(0.333)) * (sea ? vec3(0.02, 0.3, 0.34) : vec3(0.02, 0.05, 0.04));\n";
        s += "        vec3 under = body;\n";
        s += "        float depth = 10.0, opacity = 0.5 + 0.5 * water_fresnel;\n";
        s += "        if (u.water_scene.x > 0.5) {\n";
        s += "            vec2 uv = gl_FragCoord.xy * u.water_flow.zw;\n";
        s += "            vec3 bed = water_world_at(uv, water_depth_at(uv));\n";
        s += "            depth = film ? 0.02 + 0.12 * cover : v_water_pos.y - bed.y;\n";
        s += "            vec2 bent = uv + water_n.xz * 0.03 * clamp(depth, 0.0, 1.0);\n";
        s += "            vec3 bent_bed = water_world_at(bent, water_depth_at(bent));\n";
        s += "            if (!film && bent_bed.y > v_water_pos.y) { bent = uv; bent_bed = bed; }\n";
        s += "            vec3 bed_color = textureLod(scene_color, bent, 0.0).rgb;\n";
        s += "            if (sea) bed_color *= 1.0 + 1.5 * water_caustic(bent_bed.xz, u.water_eye.w) *\n";
        s += "                exp(-1.5 * depth) * u.water_sun_color.rgb * clamp(2.0 * u.water_sun.y, 0.0, 1.0);\n";
        s += "            vec3 through = exp(-absorb * (film ? depth / max(water_v.y, 0.1) : distance(bent_bed, v_water_pos)));\n";
        s += "            under = bed_color * through + body * (1.0 - through);\n";
        s += "            float hit;\n";
        s += "            vec3 traced = water_trace(v_water_pos, r, gl_FragCoord.xy, hit);\n";
        s += "            mirror = mix(mirror, traced, hit);\n";
        s += "            opacity = 1.0;\n";
        s += "        }\n";
        s += "        float reflectance = max(water_fresnel, sea ? 0.04 : 0.55);\n";
        s += "        vec3 color = mix(under + body * water_scatter * 3.0, mirror, reflectance) + water_spec;\n";
        s += "        float foam = film || u.water_sun.w > 3.5\n";
        s += "            ? clamp(1.0 - cover / 0.3, 0.0, 1.0) * clamp(cover / 0.05, 0.0, 1.0) * clamp(0.3 + water_crest, 0.0, 1.0)\n";
        s += "            : clamp(1.0 - depth / 0.06, 0.0, 1.0) * clamp(0.4 + water_crest, 0.0, 1.0);\n";
        s += "        color = mix(color, dot(u.water_sky.rgb, vec3(0.333)) * 1.1 + 0.2 * u.water_sun_color.rgb, 0.8 * foam);\n";
        s += "        float alpha = cover * max(opacity * clamp(depth / 0.02, 0.0, 1.0), 0.8 * foam);\n";
        s += "        shaded = vec4(color * alpha, alpha);\n";
        s += "    }\n";
    }
    s += "    out_color = shaded;\n";
    s += "}\n";

    return s;
}

// Vulkan takes SPIR-V; the generated GLSL is compiled at runtime by shaderc,
// loaded on demand so the runner has no build-time dependency on it. SteamOS
// and most distributions ship libshaderc_shared; the Windows build copies
// shaderc.dll beside the runner.
typedef void *(*ShadercCompilerInitFn)();
typedef void (*ShadercCompilerReleaseFn)(void *);
typedef void *(*ShadercCompileOptionsInitFn)();
typedef void (*ShadercCompileOptionsReleaseFn)(void *);
typedef void (*ShadercCompileOptionsSetOptLevelFn)(void *, int);
typedef void *(*ShadercCompileIntoSpvFn)(void *, const char *, size_t, int, const char *, const char *, void *);
typedef int (*ShadercResultStatusFn)(void *);
typedef const char *(*ShadercResultErrorFn)(void *);
typedef const char *(*ShadercResultBytesFn)(void *);
typedef size_t (*ShadercResultLengthFn)(void *);
typedef void (*ShadercResultReleaseFn)(void *);

static ShadercCompilerInitFn s_shaderc_init = nullptr;
static ShadercCompilerReleaseFn s_shaderc_release = nullptr;
static ShadercCompileOptionsInitFn s_shaderc_opt_init = nullptr;
static ShadercCompileOptionsReleaseFn s_shaderc_opt_release = nullptr;
static ShadercCompileOptionsSetOptLevelFn s_shaderc_opt_set_level = nullptr;
static ShadercCompileIntoSpvFn s_shaderc_compile = nullptr;
static ShadercResultStatusFn s_shaderc_status = nullptr;
static ShadercResultErrorFn s_shaderc_error = nullptr;
static ShadercResultBytesFn s_shaderc_bytes = nullptr;
static ShadercResultLengthFn s_shaderc_length = nullptr;
static ShadercResultReleaseFn s_shaderc_res_release = nullptr;

#ifdef RECOMP_SHADERC_STATIC
extern "C" {
void *shaderc_compiler_initialize(void);
void shaderc_compiler_release(void *);
void *shaderc_compile_options_initialize(void);
void shaderc_compile_options_release(void *);
void shaderc_compile_options_set_optimization_level(void *, int);
void *shaderc_compile_into_spv(void *, const char *, size_t, int, const char *, const char *, void *);
int shaderc_result_get_compilation_status(void *);
const char *shaderc_result_get_error_message(void *);
const char *shaderc_result_get_bytes(void *);
size_t shaderc_result_get_length(void *);
void shaderc_result_release(void *);
}
#endif

static bool loadShadercSymbols() {
#ifdef RECOMP_SHADERC_STATIC
    s_shaderc_init = shaderc_compiler_initialize;
    s_shaderc_release = shaderc_compiler_release;
    s_shaderc_opt_init = shaderc_compile_options_initialize;
    s_shaderc_opt_release = shaderc_compile_options_release;
    s_shaderc_opt_set_level = shaderc_compile_options_set_optimization_level;
    s_shaderc_compile = shaderc_compile_into_spv;
    s_shaderc_status = shaderc_result_get_compilation_status;
    s_shaderc_error = shaderc_result_get_error_message;
    s_shaderc_bytes = shaderc_result_get_bytes;
    s_shaderc_length = shaderc_result_get_length;
    s_shaderc_res_release = shaderc_result_release;
    return true;
#else
#ifdef _WIN32
    SDL_SharedObject *h = SDL_LoadObject("shaderc.dll");
#elif defined(__ANDROID__)
    // Android APK jniLibs/arm64-v8a ships unversioned shared objects.
    SDL_SharedObject *h = SDL_LoadObject("libshaderc_shared.so");
    if (!h) h = SDL_LoadObject("libshaderc.so");
#else
    SDL_SharedObject *h = SDL_LoadObject("libshaderc_shared.so.1");
    if (!h) h = SDL_LoadObject("libshaderc_shared.so");
    if (!h) h = SDL_LoadObject("libshaderc.so.1");  // Debian and Ubuntu name
    if (!h) h = SDL_LoadObject("libshaderc.so");
    // A package that ships its own copy, beside the runner: libs.aarch64 on a
    // Snapdragon device, libs.x86_64 on an x86_64 handheld or desktop.
    if (!h) h = SDL_LoadObject("./libs.aarch64/libshaderc_shared.so.1");
    if (!h) h = SDL_LoadObject("./libs.x86_64/libshaderc_shared.so.1");
#endif
    if (!h) return false;
    s_shaderc_init = (ShadercCompilerInitFn)SDL_LoadFunction(h, "shaderc_compiler_initialize");
    s_shaderc_release = (ShadercCompilerReleaseFn)SDL_LoadFunction(h, "shaderc_compiler_release");
    s_shaderc_opt_init = (ShadercCompileOptionsInitFn)SDL_LoadFunction(h, "shaderc_compile_options_initialize");
    s_shaderc_opt_release = (ShadercCompileOptionsReleaseFn)SDL_LoadFunction(h, "shaderc_compile_options_release");
    s_shaderc_opt_set_level = (ShadercCompileOptionsSetOptLevelFn)SDL_LoadFunction(h, "shaderc_compile_options_set_optimization_level");
    s_shaderc_compile = (ShadercCompileIntoSpvFn)SDL_LoadFunction(h, "shaderc_compile_into_spv");
    s_shaderc_status = (ShadercResultStatusFn)SDL_LoadFunction(h, "shaderc_result_get_compilation_status");
    s_shaderc_error = (ShadercResultErrorFn)SDL_LoadFunction(h, "shaderc_result_get_error_message");
    s_shaderc_bytes = (ShadercResultBytesFn)SDL_LoadFunction(h, "shaderc_result_get_bytes");
    s_shaderc_length = (ShadercResultLengthFn)SDL_LoadFunction(h, "shaderc_result_get_length");
    s_shaderc_res_release = (ShadercResultReleaseFn)SDL_LoadFunction(h, "shaderc_result_release");
    if (!s_shaderc_init || !s_shaderc_compile || !s_shaderc_status || !s_shaderc_bytes ||
        !s_shaderc_length || !s_shaderc_res_release) {
        s_shaderc_compile = nullptr;
        return false;
    }
    return true;
#endif
}

// Worker threads and the render thread all compile in parallel; load shaderc once.
static bool loadShaderc() {
    static const bool loaded = loadShadercSymbols();
    return loaded;
}

// Thread-local shaderc compiler & options for lock-free multi-core compilation.
struct ThreadShaderc {
    void *compiler = nullptr;
    void *options = nullptr;

    void ensure() {
        if (compiler) return;
        compiler = s_shaderc_init();
        if (s_shaderc_opt_init) {
            options = s_shaderc_opt_init();
            if (options && s_shaderc_opt_set_level) {
#ifdef __ANDROID__
                // shaderc_optimization_level_zero = 0 (fast compile; Adreno backend optimizes)
                s_shaderc_opt_set_level(options, 0);
#else
                // shaderc_optimization_level_performance = 2
                s_shaderc_opt_set_level(options, 2);
#endif
            }
        }
    }

    ~ThreadShaderc() {
        if (options && s_shaderc_opt_release) s_shaderc_opt_release(options);
        if (compiler && s_shaderc_release) s_shaderc_release(compiler);
    }
};

static std::vector<uint32_t> compileGlslToSpirv(const std::string &source, SDL_GPUShaderStage stage,
                                                bool *out_cached = nullptr) {
    if (out_cached) *out_cached = false;
    std::vector<uint32_t> spv;
    const uint32_t stage_id = (stage == SDL_GPU_SHADERSTAGE_VERTEX) ? 0u : 1u;
#ifdef __ANDROID__
    // On mobile Vulkan (Adreno/Mali), the GPU driver runs its own optimizing
    // backend compiler; skipping CPU-side SPIRV-Opt cuts first-time shader
    // compile stalls by ~8-10x (60-114 ms -> ~6-12 ms) with identical GPU perf.
    const std::string cache_source = source + "\n// opt=zero\n";
#else
    // Salt cache key with opt=perf so previously cached -O0 SPIR-V shaders upgrade cleanly.
    const std::string cache_source = source + "\n// opt=perf\n";
#endif
    if (projecttenshin::vulkan::spirv_cache_load(cache_source, stage_id, spv)) {
        if (out_cached) *out_cached = true;
        return spv;
    }
    if (!loadShaderc()) {
#ifdef _WIN32
        std::fprintf(stderr, "[presenter] Vulkan shaders need shaderc.dll beside the runner\n");
#else
        std::fprintf(stderr, "[presenter] Vulkan shaders need shaderc (libshaderc_shared.so.1, "
                             "or libshaderc.so.1 from the libshaderc1 package; pacman -S shaderc "
                             "on Arch, or bundle it in libs.x86_64/)\n");
#endif
        return spv;
    }
    thread_local ThreadShaderc tls;
    tls.ensure();
    if (!tls.compiler) return spv;
    const int kind = static_cast<int>(stage_id); // shaderc_vertex_shader, shaderc_fragment_shader
    void *result = s_shaderc_compile(tls.compiler, source.c_str(), source.size(), kind, "main.glsl", "main", tls.options);
    if (!result) return spv;
    if (s_shaderc_status(result) == 0) {
        const size_t len = s_shaderc_length(result);
        if (len >= 4 && (len % 4 == 0)) {
            spv.resize(len / 4);
            std::memcpy(spv.data(), s_shaderc_bytes(result), len);
            projecttenshin::vulkan::spirv_cache_save(cache_source, stage_id, spv);
        }
    } else if (s_shaderc_error) {
        std::fprintf(stderr, "[presenter] shaderc compilation failed: %s\n", s_shaderc_error(result));
    }
    s_shaderc_res_release(result);
    return spv;
}

// Failures are cached too, so a shader that cannot build is not retried on every draw.
ShaderPair rememberShaderPair(RecompD3dPresenter *presenter, uint64_t key, ShaderPair pair)
{
    std::lock_guard<std::mutex> lock(presenter->shader_mutex);
    const auto [it, inserted] = presenter->shader_cache.emplace(key, pair);
    if (!inserted) {
        if (pair.vertex_shader) SDL_ReleaseGPUShader(presenter->device, pair.vertex_shader);
        if (pair.fragment_shader) SDL_ReleaseGPUShader(presenter->device, pair.fragment_shader);
    }
    return it->second;
}

SDL_GPUShader *rememberSpirvShader(RecompD3dPresenter *presenter,
                                   std::unordered_map<uint64_t, SDL_GPUShader *> &cache,
                                   uint64_t key, SDL_GPUShader *shader)
{
    std::lock_guard<std::mutex> lock(presenter->shader_mutex);
    const auto [it, inserted] = cache.emplace(key, shader);
    if (!inserted && shader) {
        SDL_ReleaseGPUShader(presenter->device, shader);
    }
    return it->second;
}

thread_local bool precompiling; // precompile worker threads, whose builds hold up no frame

// A build on the render thread holds up the frame that needed it; logged on every return.
struct ShaderBuildLog {
    uint32_t fvf;
    uint64_t key;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~ShaderBuildLog()
    {
        if (precompiling) return;
        std::fprintf(stderr, "recomp d3d presenter: built draw shader fvf=0x%03X %016llx in %.1f ms\n", fvf,
            static_cast<unsigned long long>(key),
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
};

uint64_t computeSpirvVsKey(const ShaderDesc &desc, bool simple_water)
{
    const bool use_extra_stages = desc.has_pixel_shader || desc.has_fixed_stages;
    uint64_t k = 0xcbf29ce484222325ull;
    const auto mix64 = [&](uint64_t v) { k ^= v; k *= 0x100000001b3ull; };
    mix64(desc.has_program_attrs ? 0u : desc.fvf);
    mix64(desc.program_count);
    if (desc.program_count && desc.program_tokens) {
        mix64(programHash(desc.program_tokens, desc.program_count));
    }
    if (desc.has_program_attrs && desc.program_attrs) {
        mix64(recomp_d3d_program_attrs_hash(desc.program_attrs));
    }
    const uint64_t flags =
        (static_cast<uint64_t>(desc.has_program_attrs) << 0) |
        (static_cast<uint64_t>(use_extra_stages) << 1) |
        (static_cast<uint64_t>(!desc.program_count && desc.has_tex_transforms) << 2) |
        (static_cast<uint64_t>(desc.is_point_list) << 3) |
        (static_cast<uint64_t>(!use_extra_stages && !desc.has_program_attrs && simple_water) << 4);
    mix64(flags);
    return k;
}

uint64_t computeSpirvFsKey(const RecompD3dVertexLayout &layout, const ShaderDesc &desc, bool simple_water)
{
    const bool use_extra_stages = desc.has_pixel_shader || desc.has_fixed_stages;
    const bool two_sided = desc.has_program_attrs && desc.program_count && desc.program_tokens &&
        recomp_d3d_vertex_program_uses_back_color(desc.program_tokens, desc.program_count);
    uint64_t k = 0x84222325cbf29ce4ull;
    const auto mix64 = [&](uint64_t v) { k ^= v; k *= 0x100000001b3ull; };
    if (use_extra_stages) {
        if (desc.has_pixel_shader && desc.pixel_shader) {
            mix64(1u);
            mix64(recomp_d3d_pixel_shader_hash(*desc.pixel_shader));
            mix64(two_sided ? 1u : 0u);
        } else {
            const bool has_specular = !desc.has_program_attrs && layout.specular_offset != RECOMP_D3D_FVF_ABSENT;
            mix64(2u);
            mix64((static_cast<uint64_t>(layout.pretransformed) << 0) |
                  (static_cast<uint64_t>(has_specular) << 1) |
                  (static_cast<uint64_t>(desc.is_point_list) << 2));
        }
    } else {
        const bool has_diffuse = !desc.has_program_attrs && layout.diffuse_offset != RECOMP_D3D_FVF_ABSENT;
        const bool four_coords = !desc.has_program_attrs && (layout.texcoord_count == 4u);
        const bool two_coords = !desc.has_program_attrs && (layout.texcoord_count == 2u);
        mix64(3u);
        mix64((static_cast<uint64_t>(has_diffuse) << 0) |
              (static_cast<uint64_t>(four_coords) << 1) |
              (static_cast<uint64_t>(two_coords) << 2) |
              (static_cast<uint64_t>(desc.program_count != 0u) << 3) |
              (static_cast<uint64_t>(simple_water) << 4) |
              (static_cast<uint64_t>(desc.has_program_attrs) << 5) |
              (static_cast<uint64_t>(desc.has_tex_transforms) << 6));
    }
    return k;
}

SDL_GPUShader *getOrCreateSpirvVertexShader(RecompD3dPresenter *presenter,
                                            const RecompD3dVertexLayout &layout,
                                            const ShaderDesc &desc,
                                            bool *out_cached = nullptr,
                                            bool *out_built = nullptr)
{
    if (out_cached) *out_cached = true;
    if (out_built) *out_built = false;
    if (desc.program_count && !desc.has_program_attrs && desc.fvf != 0x112u) {
        return nullptr;
    }
    const uint64_t vs_key = computeSpirvVsKey(desc, presenter->simple_water);
    {
        std::lock_guard<std::mutex> lock(presenter->shader_mutex);
        auto it = presenter->vs_cache.find(vs_key);
        if (it != presenter->vs_cache.end()) {
            return it->second;
        }
    }
    if (out_built) *out_built = true;
    const ShaderBuildLog log{desc.fvf, vs_key};
    const std::string vs_source = buildGlslVertexShader(layout, desc, presenter->simple_water);
    if (vs_source.empty()) return rememberSpirvShader(presenter, presenter->vs_cache, vs_key, nullptr);
    const std::vector<uint32_t> vs_spv = compileGlslToSpirv(vs_source, SDL_GPU_SHADERSTAGE_VERTEX, out_cached);
    if (vs_spv.empty()) {
        std::fprintf(stderr, "[presenter] failed to compile GLSL->SPIR-V VS fvf=0x%08X\n", desc.fvf);
        return rememberSpirvShader(presenter, presenter->vs_cache, vs_key, nullptr);
    }
    const Uint32 vs_ubos = (desc.program_count || desc.has_tex_transforms) ? 2u : 1u;
    SDL_GPUShaderCreateInfo vs_info{};
    vs_info.code_size = vs_spv.size() * sizeof(uint32_t);
    vs_info.code = reinterpret_cast<const Uint8 *>(vs_spv.data());
    vs_info.entrypoint = "main";
    vs_info.format = SDL_GPU_SHADERFORMAT_SPIRV;
    vs_info.stage = SDL_GPU_SHADERSTAGE_VERTEX;
    vs_info.num_uniform_buffers = vs_ubos;
    SDL_GPUShader *vs = SDL_CreateGPUShader(presenter->device, &vs_info);
    if (!vs) {
        std::fprintf(stderr, "[presenter] failed to create SPIR-V VS fvf=0x%08X: %s\n", desc.fvf, SDL_GetError());
        return rememberSpirvShader(presenter, presenter->vs_cache, vs_key, nullptr);
    }
    return rememberSpirvShader(presenter, presenter->vs_cache, vs_key, vs);
}

SDL_GPUShader *getOrCreateSpirvFragmentShader(RecompD3dPresenter *presenter,
                                              const RecompD3dVertexLayout &layout,
                                              const ShaderDesc &desc,
                                              bool *out_cached = nullptr,
                                              bool *out_built = nullptr)
{
    if (out_cached) *out_cached = true;
    if (out_built) *out_built = false;
    const uint64_t fs_key = computeSpirvFsKey(layout, desc, presenter->simple_water);
    {
        std::lock_guard<std::mutex> lock(presenter->shader_mutex);
        auto it = presenter->fs_cache.find(fs_key);
        if (it != presenter->fs_cache.end()) {
            return it->second;
        }
    }
    if (out_built) *out_built = true;
    const ShaderBuildLog log{desc.fvf, fs_key};
    const std::string fs_source = buildGlslFragmentShader(layout, desc, presenter->simple_water);
    if (fs_source.empty()) return rememberSpirvShader(presenter, presenter->fs_cache, fs_key, nullptr);
    const std::vector<uint32_t> fs_spv = compileGlslToSpirv(fs_source, SDL_GPU_SHADERSTAGE_FRAGMENT, out_cached);
    if (fs_spv.empty()) {
        std::fprintf(stderr, "[presenter] failed to compile GLSL->SPIR-V FS fvf=0x%08X\n", desc.fvf);
        return rememberSpirvShader(presenter, presenter->fs_cache, fs_key, nullptr);
    }
    const bool use_extra_stages = desc.has_pixel_shader || desc.has_fixed_stages;
    const Uint32 fs_ubos = use_extra_stages ? 2u : 1u;
    const Uint32 fs_samplers = use_extra_stages ? 4u : (presenter->simple_water ? 2u : 4u);
    SDL_GPUShaderCreateInfo fs_info{};
    fs_info.code_size = fs_spv.size() * sizeof(uint32_t);
    fs_info.code = reinterpret_cast<const Uint8 *>(fs_spv.data());
    fs_info.entrypoint = "main";
    fs_info.format = SDL_GPU_SHADERFORMAT_SPIRV;
    fs_info.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    fs_info.num_samplers = fs_samplers;
    fs_info.num_uniform_buffers = fs_ubos;
    SDL_GPUShader *fs = SDL_CreateGPUShader(presenter->device, &fs_info);
    if (!fs) {
        std::fprintf(stderr, "[presenter] failed to create SPIR-V FS fvf=0x%08X: %s\n", desc.fvf, SDL_GetError());
        return rememberSpirvShader(presenter, presenter->fs_cache, fs_key, nullptr);
    }
    return rememberSpirvShader(presenter, presenter->fs_cache, fs_key, fs);
}

ShaderPair getOrCreateShaderPair(RecompD3dPresenter *presenter, const RecompD3dVertexLayout &layout,
                                 const ShaderDesc &desc)
{
    if (presenter->use_spirv) {
        SDL_GPUShader *vs = getOrCreateSpirvVertexShader(presenter, layout, desc);
        if (!vs) return {};
        SDL_GPUShader *fs = getOrCreateSpirvFragmentShader(presenter, layout, desc);
        if (!fs) return {};
        return {vs, fs};
    }

    uint64_t shader_key = desc.fvf ^ (static_cast<uint64_t>(desc.program_count) << 32);
    if (desc.program_count && desc.program_tokens) {
        shader_key ^= programHash(desc.program_tokens, desc.program_count);
    }
    if (desc.has_program_attrs && desc.program_attrs) {
        shader_key ^= recomp_d3d_program_attrs_hash(desc.program_attrs) * 0x9e3779b97f4a7c15ull;
    }
    if (desc.has_pixel_shader && desc.pixel_shader) {
        shader_key ^= recomp_d3d_pixel_shader_hash(*desc.pixel_shader) * 0xbf58476d1ce4e5b9ull;
    }
    shader_key ^= (static_cast<uint64_t>(desc.has_program_attrs) << 56) |
                  (static_cast<uint64_t>(desc.has_pixel_shader) << 57) |
                  (static_cast<uint64_t>(desc.has_fixed_stages) << 58) |
                  (static_cast<uint64_t>(desc.has_tex_transforms) << 59) |
                  (static_cast<uint64_t>(desc.is_point_list) << 60);
    {
        std::lock_guard<std::mutex> lock(presenter->shader_mutex);
        auto it = presenter->shader_cache.find(shader_key);
        if (it != presenter->shader_cache.end()) {
            return it->second;
        }
    }
    const ShaderBuildLog log{desc.fvf, shader_key};
    // Legacy DOA3 vertex programs (without program_attrs) accept only FVF 0x112.
    if (desc.program_count && !desc.has_program_attrs && desc.fvf != 0x112u) {
        return rememberShaderPair(presenter, shader_key, {});
    }

    const bool use_extra_stages = desc.has_pixel_shader || desc.has_fixed_stages;
    const Uint32 vs_ubos = (desc.program_count || desc.has_tex_transforms) ? 2u : 1u;
    const Uint32 fs_ubos = use_extra_stages ? 2u : 1u;

    std::string msl = buildMslShader(layout, desc);
    if (msl.empty()) return rememberShaderPair(presenter, shader_key, {});
    SDL_GPUShaderCreateInfo vs_info{};
    vs_info.code_size = msl.size();
    vs_info.code = reinterpret_cast<const Uint8 *>(msl.c_str());
    vs_info.entrypoint = "vs_main";
    vs_info.format = SDL_GPU_SHADERFORMAT_MSL;
    vs_info.stage = SDL_GPU_SHADERSTAGE_VERTEX;
    vs_info.num_uniform_buffers = vs_ubos;
    SDL_GPUShader *vs = SDL_CreateGPUShader(presenter->device, &vs_info);

    SDL_GPUShaderCreateInfo fs_info{};
    fs_info.code_size = msl.size();
    fs_info.code = reinterpret_cast<const Uint8 *>(fs_info.code_size ? msl.c_str() : "");
    fs_info.entrypoint = "ps_main";
    fs_info.format = SDL_GPU_SHADERFORMAT_MSL;
    fs_info.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    fs_info.num_samplers = 4;
    fs_info.num_uniform_buffers = fs_ubos;
    SDL_GPUShader *fs = SDL_CreateGPUShader(presenter->device, &fs_info);

    if (!vs || !fs) {
        std::fprintf(stderr, "[presenter] failed to compile MSL shader fvf=0x%08X: %s\n", desc.fvf, SDL_GetError());
        if (vs) SDL_ReleaseGPUShader(presenter->device, vs);
        if (fs) SDL_ReleaseGPUShader(presenter->device, fs);
        return rememberShaderPair(presenter, shader_key, {});
    }

    return rememberShaderPair(presenter, shader_key, {vs, fs});
}

constexpr uint32_t kPipelineCacheMagic = 0x50545037u; // "PTP7"

std::string pipelineCachePath()
{
    const std::string dir = projecttenshin::vulkan::resolve_shader_cache_dir();
    if (dir.empty()) return {};
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir + "/pipelines_v7.bin";
}

void appendPipelineCacheRecord(const PipelineKey &pkey,
                               const uint32_t (*program_tokens)[4],
                               const RecompD3dProgramAttr *program_attrs,
                               const RecompD3dPixelShader *pixel_shader)
{
    const std::string path = pipelineCachePath();
    if (path.empty()) return;
    static std::mutex file_mutex;
    std::lock_guard<std::mutex> lock(file_mutex);
    std::ofstream out(path, std::ios::binary | std::ios::app);
    if (!out) return;
    const uint32_t magic = kPipelineCacheMagic;
    out.write(reinterpret_cast<const char *>(&magic), sizeof(magic));
    out.write(reinterpret_cast<const char *>(&pkey), sizeof(pkey));
    if (pkey.program_count > 0u && program_tokens != nullptr) {
        out.write(reinterpret_cast<const char *>(program_tokens),
                  static_cast<std::streamsize>(pkey.program_count) * 4 * sizeof(uint32_t));
    }
    if (pkey.has_program_attrs && program_attrs != nullptr) {
        out.write(reinterpret_cast<const char *>(program_attrs),
                  static_cast<std::streamsize>(16u * sizeof(RecompD3dProgramAttr)));
    }
    if (pkey.pixel_shader_hash != 0u && pixel_shader != nullptr) {
        out.write(reinterpret_cast<const char *>(pixel_shader),
                  static_cast<std::streamsize>(sizeof(RecompD3dPixelShader)));
    }
}

SDL_GPUGraphicsPipeline *createPipelineForKey(RecompD3dPresenter *presenter,
                                              const PipelineKey &pkey,
                                              const RecompD3dVertexLayout &layout,
                                              const uint32_t (*program_tokens)[4],
                                              const RecompD3dProgramAttr *program_attrs,
                                              const RecompD3dPixelShader *pixel_shader,
                                              bool record_on_disk)
{
    {
        std::lock_guard<std::mutex> lock(presenter->pipeline_mutex);
        auto it = presenter->pipelines.find(pkey);
        if (it != presenter->pipelines.end()) {
            return it->second;
        }
    }

    ShaderDesc sdesc{};
    sdesc.fvf = pkey.fvf;
    sdesc.program_count = pkey.program_count;
    sdesc.program_tokens = pkey.program_count ? program_tokens : nullptr;
    sdesc.has_program_attrs = pkey.has_program_attrs;
    sdesc.program_attrs = pkey.has_program_attrs ? program_attrs : nullptr;
    sdesc.has_pixel_shader = pkey.pixel_shader_hash != 0u && pixel_shader != nullptr && pixel_shader->enabled;
    sdesc.pixel_shader = sdesc.has_pixel_shader ? pixel_shader : nullptr;
    sdesc.has_fixed_stages = pkey.has_fixed_stages;
    sdesc.has_tex_transforms = pkey.has_tex_transforms;
    sdesc.is_point_list = (pkey.primitive == SDL_GPU_PRIMITIVETYPE_POINTLIST);

    ShaderPair shaders = getOrCreateShaderPair(presenter, layout, sdesc);
    if (!shaders.vertex_shader || !shaders.fragment_shader) {
        std::lock_guard<std::mutex> lock(presenter->pipeline_mutex);
        presenter->pipelines.emplace(pkey, nullptr);
        return nullptr;
    }

    SDL_GPUGraphicsPipelineCreateInfo pinfo{};
    pinfo.vertex_shader = shaders.vertex_shader;
    pinfo.fragment_shader = shaders.fragment_shader;
    pinfo.primitive_type = pkey.primitive;
    pinfo.multisample_state.sample_count = pkey.sample_count;
    pinfo.multisample_state.enable_alpha_to_coverage = pkey.alpha_to_coverage;

    pinfo.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    if (pkey.cull_mode == RECOMP_D3D_CULL_NONE) {
        pinfo.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
        pinfo.rasterizer_state.front_face = SDL_GPU_FRONTFACE_CLOCKWISE;
    } else if (pkey.cull_mode == RECOMP_D3D_CULL_CLOCKWISE) {
        pinfo.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_BACK;
        pinfo.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    } else {
        pinfo.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_BACK;
        pinfo.rasterizer_state.front_face = SDL_GPU_FRONTFACE_CLOCKWISE;
    }

    pinfo.depth_stencil_state.enable_depth_test = pkey.depth_test_enable;
    pinfo.depth_stencil_state.enable_depth_write = pkey.depth_write_enable;
    pinfo.depth_stencil_state.compare_op = hostCompareOp(pkey.depth_func);
    pinfo.depth_stencil_state.enable_stencil_test = pkey.stencil_enable;
    pinfo.depth_stencil_state.compare_mask = pkey.stencil_read_mask;
    pinfo.depth_stencil_state.write_mask = pkey.stencil_write_mask;
    pinfo.depth_stencil_state.front_stencil_state.fail_op = hostStencilOp(pkey.stencil_fail);
    pinfo.depth_stencil_state.front_stencil_state.pass_op = hostStencilOp(pkey.stencil_pass);
    pinfo.depth_stencil_state.front_stencil_state.depth_fail_op = hostStencilOp(pkey.stencil_zfail);
    pinfo.depth_stencil_state.front_stencil_state.compare_op = hostCompareOp(pkey.stencil_func);
    pinfo.depth_stencil_state.back_stencil_state = pinfo.depth_stencil_state.front_stencil_state;

    SDL_GPUColorTargetDescription color_desc{};
    color_desc.format = pkey.color_format;
    color_desc.blend_state.enable_blend = pkey.blend_enable;
    color_desc.blend_state.src_color_blendfactor = hostBlendFactor(pkey.src_factor, false);
    color_desc.blend_state.dst_color_blendfactor = hostBlendFactor(pkey.dst_factor, false);
    color_desc.blend_state.color_blend_op = hostBlendOp(pkey.blend_op);
    color_desc.blend_state.src_alpha_blendfactor = hostBlendFactor(pkey.src_factor, true);
    color_desc.blend_state.dst_alpha_blendfactor = hostBlendFactor(pkey.dst_factor, true);
    color_desc.blend_state.alpha_blend_op = hostBlendOp(pkey.blend_op);
    color_desc.blend_state.color_write_mask = pkey.color_write_mask;
    color_desc.blend_state.enable_color_write_mask = true;

    pinfo.target_info.color_target_descriptions = &color_desc;
    pinfo.target_info.num_color_targets = pkey.color_format != SDL_GPU_TEXTUREFORMAT_INVALID ? 1 : 0;
    pinfo.target_info.depth_stencil_format = pkey.depth_format;
    pinfo.target_info.has_depth_stencil_target = (pkey.depth_format != SDL_GPU_TEXTUREFORMAT_INVALID);

    SDL_GPUVertexBufferDescription vb_desc{};
    vb_desc.slot = 0;
    vb_desc.pitch = pkey.vertex_stride;
    vb_desc.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;

    SDL_GPUVertexAttribute attributes[16]{};
    Uint32 attr_count = 0;

    if (pkey.has_program_attrs && program_attrs) {
        for (uint32_t i = 0u; i < 16u; ++i) {
            const uint8_t t = program_attrs[i].type;
            if (t == 0u || t == 2u) continue;
            const SDL_GPUVertexElementFormat fmt = programAttrElementFormat(t);
            if (fmt == SDL_GPU_VERTEXELEMENTFORMAT_INVALID) {
                std::lock_guard<std::mutex> lock(presenter->pipeline_mutex);
                presenter->pipelines.emplace(pkey, nullptr);
                return nullptr;
            }
            attributes[attr_count].location = i;
            attributes[attr_count].buffer_slot = 0;
            attributes[attr_count].format = fmt;
            attributes[attr_count].offset = program_attrs[i].offset;
            ++attr_count;
        }
    } else {
        attributes[attr_count].location = 0;
        attributes[attr_count].buffer_slot = 0;
        attributes[attr_count].format = layout.pretransformed ? SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4 : SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3;
        attributes[attr_count].offset = layout.position_offset;
        ++attr_count;

        if (layout.blend_weight_count != 0u) {
            attributes[attr_count].location = 1;
            attributes[attr_count].buffer_slot = 0;
            attributes[attr_count].format = (layout.blend_weight_count == 1u) ? SDL_GPU_VERTEXELEMENTFORMAT_FLOAT :
                ((layout.blend_weight_count == 2u) ? SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2 : SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3);
            attributes[attr_count].offset = 12u;
            ++attr_count;
        }

        if (layout.normal_offset != RECOMP_D3D_FVF_ABSENT) {
            attributes[attr_count].location = 2;
            attributes[attr_count].buffer_slot = 0;
            attributes[attr_count].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3;
            attributes[attr_count].offset = layout.normal_offset;
            ++attr_count;
        }

        if (layout.diffuse_offset != RECOMP_D3D_FVF_ABSENT) {
            attributes[attr_count].location = 3;
            attributes[attr_count].buffer_slot = 0;
            attributes[attr_count].format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM;
            attributes[attr_count].offset = layout.diffuse_offset;
            ++attr_count;
        }

        if (layout.texcoord_offset != RECOMP_D3D_FVF_ABSENT) {
            const uint32_t tc_count = std::min(layout.texcoord_count, 4u);
            for (uint32_t i = 0u; i < tc_count; ++i) {
                attributes[attr_count].location = 4u + i;
                attributes[attr_count].buffer_slot = 0;
                attributes[attr_count].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
                attributes[attr_count].offset = layout.texcoord_offset + i * 8u;
                ++attr_count;
            }
        }

        if (layout.specular_offset != RECOMP_D3D_FVF_ABSENT) {
            attributes[attr_count].location = 8u;
            attributes[attr_count].buffer_slot = 0;
            attributes[attr_count].format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM;
            attributes[attr_count].offset = layout.specular_offset;
            ++attr_count;
        }
    }

    pinfo.vertex_input_state.vertex_buffer_descriptions = &vb_desc;
    pinfo.vertex_input_state.num_vertex_buffers = 1;
    pinfo.vertex_input_state.vertex_attributes = attributes;
    pinfo.vertex_input_state.num_vertex_attributes = attr_count;

    SDL_GPUGraphicsPipeline *pipe = SDL_CreateGPUGraphicsPipeline(presenter->device, &pinfo);
    if (!pipe) {
        std::fprintf(stderr, "[presenter] failed to create pipeline fvf=0x%08X: %s\n", pkey.fvf, SDL_GetError());
        std::lock_guard<std::mutex> lock(presenter->pipeline_mutex);
        presenter->pipelines.emplace(pkey, nullptr);
        return nullptr;
    }

    SDL_GPUGraphicsPipeline *result = pipe;
    bool inserted_new = false;
    {
        std::lock_guard<std::mutex> lock(presenter->pipeline_mutex);
        const auto [it, inserted] = presenter->pipelines.emplace(pkey, pipe);
        if (!inserted) {
            SDL_ReleaseGPUGraphicsPipeline(presenter->device, pipe);
            result = it->second;
        } else {
            inserted_new = true;
            if (!precompiling) ++presenter->second_pipes;
        }
    }
    if (inserted_new && record_on_disk) {
        appendPipelineCacheRecord(pkey, program_tokens, program_attrs, pixel_shader);
    }
    return result;
}

struct ShpVertexShaderEntry {
    uint32_t index = 0u;
    uint32_t fvf = 0u;
    uint32_t stride = 0u;
    uint32_t count = 0u;
    bool two_sided = false;
    bool writes_point_size = false;
    RecompD3dProgramAttr attrs[16]{};
    uint64_t attrs_hash = 0u;
    uint64_t prog_hash = 0u;
    std::vector<uint32_t> tokens; // count * 4
};

struct ShpPixelShaderEntry {
    uint32_t index = 0u;
    RecompD3dPixelShader ps{};
    uint64_t ps_hash = 0u;
};

struct ShpPack {
    std::vector<ShpVertexShaderEntry> vs; // indexed by SHP1 VS index (count==0 if empty)
    std::vector<ShpPixelShaderEntry> ps;  // indexed by SHP1 PS index (enabled==false if empty)
    uint32_t valid_vs = 0u;
    uint32_t valid_ps = 0u;
};

// Matches XDK 4928 D3DXDeclaratorFromFVF (stream_count = 1) exactly.
uint32_t buildPdoProgramAttrsFromFvf(uint32_t fvf, RecompD3dProgramAttr attrs[16])
{
    std::memset(attrs, 0, 16u * sizeof(RecompD3dProgramAttr));
    uint32_t reg = 0u;
    uint32_t off = 0u;
    const auto add = [&](uint8_t type, uint32_t size) {
        if (reg < 16u) {
            attrs[reg].type = type;
            attrs[reg].stream = 0u;
            attrs[reg].offset = static_cast<uint16_t>(off);
        }
        ++reg;
        off += size;
    };
    const uint32_t pos = fvf & 0x0eu;
    const bool last_ub4 = (fvf & 0x1000u) != 0u;
    switch (pos) {
    case 0x02u: add(0x32u, 12u); break;
    case 0x04u: add(0x42u, 16u); break;
    case 0x06u:
        add(0x32u, 12u);
        add(last_ub4 ? 0x44u : 0x12u, 4u);
        break;
    case 0x08u:
        add(0x32u, 12u);
        if (last_ub4) { add(0x12u, 4u); add(0x44u, 4u); } else { add(0x22u, 8u); }
        break;
    case 0x0au:
        add(0x32u, 12u);
        if (last_ub4) { add(0x22u, 8u); add(0x44u, 4u); } else { add(0x32u, 12u); }
        break;
    case 0x0cu:
        add(0x32u, 12u);
        if (last_ub4) { add(0x32u, 12u); add(0x44u, 4u); } else { add(0x42u, 16u); }
        break;
    default:
        return 0u;
    }
    if (fvf & 0x10u) add(0x32u, 12u);
    if (fvf & 0x40u) add(0x40u, 4u);
    if (fvf & 0x80u) add(0x40u, 4u);
    const uint32_t ntex = (fvf & 0x0f00u) >> 8u;
    for (uint32_t t = 0u; t < ntex && t < 4u; ++t) add(0x22u, 8u);
    return off;
}

bool loadShpShaderPack(ShpPack &out)
{
    const char *disc_dir = std::getenv("RECOMP_DISC_DIR");
    if (!disc_dir || disc_dir[0] == '\0') return false;
    std::filesystem::path shp_path = std::filesystem::path(disc_dir) / "shader_all.shp";
    std::error_code ec;
    if (!std::filesystem::exists(shp_path, ec)) {
        shp_path = std::filesystem::path(disc_dir) / "SHADER_ALL.SHP";
        if (!std::filesystem::exists(shp_path, ec)) return false;
    }
    std::ifstream in(shp_path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const std::streamsize file_sz = in.tellg();
    if (file_sz < 32 || file_sz > 16 * 1024 * 1024) return false;
    std::vector<uint8_t> data(static_cast<size_t>(file_sz));
    in.seekg(0, std::ios::beg);
    if (!in.read(reinterpret_cast<char *>(data.data()), file_sz)) return false;

    if (std::memcmp(data.data(), "SHP1", 4u) != 0) return false;
    auto rd32 = [&](size_t off) -> uint32_t {
        uint32_t v = 0u;
        std::memcpy(&v, data.data() + off, 4u);
        return v;
    };
    const uint32_t hdr_sz = rd32(4u);
    const uint32_t vs_ent_sz = rd32(8u);
    const uint32_t ps_ent_sz = rd32(12u);
    const uint32_t n_vs = rd32(16u);
    const uint32_t n_ps = rd32(20u);
    const uint32_t vs_off = rd32(24u);
    const uint32_t ps_off = rd32(28u);
    if (hdr_sz < 32u || vs_ent_sz < 8u || ps_ent_sz < 4u || n_vs > 1024u || n_ps > 1024u) return false;
    const size_t ps_tbl_off = static_cast<size_t>(hdr_sz) + static_cast<size_t>(n_vs) * vs_ent_sz;
    if (ps_tbl_off + static_cast<size_t>(n_ps) * ps_ent_sz > data.size()) return false;

    out.vs.resize(n_vs);
    size_t cur = vs_off;
    for (uint32_t i = 0u; i < n_vs; ++i) {
        const size_t eoff = static_cast<size_t>(hdr_sz) + static_cast<size_t>(i) * vs_ent_sz;
        const uint32_t sz = rd32(eoff);
        const uint32_t fvf = rd32(eoff + 4u);
        if (sz == 0u) continue;
        if (cur + sz > data.size()) break;
        if (sz >= 20u && data[cur] == 0x78u && data[cur + 1u] == 0x20u) {
            const uint32_t cnt = data[cur + 2u];
            if (cnt > 0u && cnt <= 136u && 4u + cnt * 16u <= sz) {
                ShpVertexShaderEntry &e = out.vs[i];
                e.index = i;
                e.fvf = fvf;
                e.stride = buildPdoProgramAttrsFromFvf(fvf, e.attrs);
                if (e.stride > 0u) {
                    e.count = cnt;
                    e.tokens.resize(static_cast<size_t>(cnt) * 4u);
                    std::memcpy(e.tokens.data(), data.data() + cur + 4u, static_cast<size_t>(cnt) * 16u);
                    const auto toks = reinterpret_cast<const uint32_t (*)[4]>(e.tokens.data());
                    e.prog_hash = programHash(toks, cnt);
                    e.attrs_hash = recomp_d3d_program_attrs_hash(e.attrs);
                    e.two_sided = recomp_d3d_vertex_program_uses_back_color(toks, cnt);
                    e.writes_point_size = recomp_d3d_vertex_program_writes_point_size(toks, cnt);
                    ++out.valid_vs;
                }
            }
        }
        cur += sz;
    }

    out.ps.resize(n_ps);
    cur = ps_off;
    for (uint32_t i = 0u; i < n_ps; ++i) {
        const uint32_t sz = rd32(ps_tbl_off + static_cast<size_t>(i) * ps_ent_sz);
        if (sz == 0u) continue;
        if (cur + sz > data.size()) break;
        if (sz >= 0xf4u && std::memcmp(data.data() + cur, "PSB0", 4u) == 0) {
            const uint8_t *src = data.data() + cur + 4u;
            ShpPixelShaderEntry &e = out.ps[i];
            e.index = i;
            RecompD3dPixelShader &ps = e.ps;
            ps = {};
            std::memcpy(ps.alpha_inputs, src + 0x00u, 32u);
            std::memcpy(&ps.final_abcd, src + 0x20u, 4u);
            std::memcpy(&ps.final_efg, src + 0x24u, 4u);
            std::memcpy(ps.constant0, src + 0x28u, 32u);
            std::memcpy(ps.constant1, src + 0x48u, 32u);
            std::memcpy(ps.alpha_outputs, src + 0x68u, 32u);
            std::memcpy(ps.rgb_inputs, src + 0x88u, 32u);
            std::memcpy(&ps.compare_mode, src + 0xa8u, 4u);
            std::memcpy(&ps.final_constant0, src + 0xacu, 4u);
            std::memcpy(&ps.final_constant1, src + 0xb0u, 4u);
            std::memcpy(ps.rgb_outputs, src + 0xb4u, 32u);
            std::memcpy(&ps.combiner_count, src + 0xd4u, 4u);
            std::memcpy(&ps.texture_modes, src + 0xd8u, 4u);
            std::memcpy(&ps.dot_mapping, src + 0xdcu, 4u);
            std::memcpy(&ps.input_texture, src + 0xe0u, 4u);
            ps.enabled = true;
            e.ps_hash = recomp_d3d_pixel_shader_hash(ps);
            ++out.valid_ps;
        }
        cur += sz;
    }
    return out.valid_vs > 0u || out.valid_ps > 0u;
}

// ROM-free integer index hints for common Panzer Dragoon Orta Menu & Episode 1
// pipeline states so even the very first launch pre-warms Vulkan pipelines
// without mid-gameplay stalls (all actual shaders come from the user's disc).
struct PdoPipelineHint {
    uint32_t fvf;
    int16_t vs_idx;
    int16_t ps_idx;
    uint8_t tex_tf;
    uint8_t prim;    // 0=TRILIST, 1=TRISTRIP, 2=LINELIST, 4=POINTLIST
    uint8_t cull;    // 0=NONE, 1=CW, 2=CCW
    uint8_t dt;
    uint8_t dw;
    uint8_t dfunc;   // 3=LEQUAL, 7=ALWAYS
    uint8_t stencil;
    uint8_t st_func; // 7=ALWAYS, 2=EQUAL, 5=NOTEQUAL
    uint8_t st_pass; // 0=KEEP, 2=REPLACE
    uint8_t blend;
    uint8_t src_f;
    uint8_t dst_f;
    uint8_t cwm;
};

constexpr PdoPipelineHint kPdoFirstRunPipelineHints[] = {
    // 2D HUD / menus / overlays / stencil masks
    {0x1C4u, -1, -1, 0, 0, 0, 1, 0, 7, 0, 7, 0, 1, 4, 5, 15},
    {0x1C4u, -1, -1, 0, 1, 0, 1, 0, 7, 0, 7, 0, 1, 4, 5, 15},
    {0x1C4u, -1, -1, 0, 1, 0, 1, 0, 7, 0, 7, 0, 0, 1, 0, 15},
    {0x1C4u, -1, -1, 0, 0, 0, 1, 0, 7, 0, 7, 0, 1, 4, 1, 15},
    {0x1C4u, -1, -1, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x104u, -1, -1, 0, 1, 2, 1, 0, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x144u, -1, -1, 0, 1, 0, 1, 0, 7, 0, 7, 0, 0, 1, 0, 15},
    {0x144u, -1, -1, 0, 1, 0, 1, 0, 7, 0, 7, 0, 1, 4, 5, 15},
    {0x044u, -1, -1, 0, 0, 0, 1, 0, 7, 1, 7, 2, 0, 1, 0, 0},
    // Fixed-function 3D meshes, particles, lasers (LINELIST), shadow/stencil passes
    {0x042u, -1, -1, 0, 1, 0, 1, 0, 3, 0, 7, 0, 1, 4, 1, 15},
    {0x042u, -1, -1, 0, 1, 2, 1, 0, 3, 0, 7, 0, 1, 4, 1, 15},
    {0x042u, -1, -1, 0, 1, 0, 1, 1, 3, 0, 7, 0, 1, 4, 1, 15},
    {0x042u, -1, -1, 0, 1, 0, 1, 1, 3, 1, 2, 0, 1, 4, 1, 15},
    {0x042u, -1, -1, 0, 2, 0, 1, 0, 3, 0, 7, 0, 1, 4, 1, 15},
    {0x042u, -1, -1, 1, 1, 0, 1, 0, 3, 0, 7, 0, 1, 4, 1, 15},
    {0x042u, -1, -1, 1, 1, 1, 1, 0, 3, 0, 7, 0, 1, 4, 1, 15},
    {0x042u, -1, -1, 1, 1, 2, 1, 0, 3, 0, 7, 0, 1, 4, 1, 15},
    {0x042u, -1, -1, 1, 2, 0, 1, 0, 3, 0, 7, 0, 1, 4, 1, 15},
    {0x112u, -1, -1, 0, 1, 0, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u, -1, -1, 0, 1, 0, 1, 1, 3, 0, 7, 0, 0, 1, 0, 0},
    {0x112u, -1, -1, 0, 1, 0, 1, 1, 3, 1, 5, 0, 0, 1, 0, 15},
    {0x112u, -1, -1, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 0},
    {0x112u, -1, -1, 1, 1, 0, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u, -1, -1, 1, 1, 0, 1, 1, 3, 0, 7, 0, 0, 1, 0, 0},
    {0x112u, -1, -1, 1, 1, 0, 1, 1, 3, 1, 5, 0, 0, 1, 0, 15},
    {0x112u, -1, -1, 1, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u, -1, -1, 1, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 0},
    {0x112u, -1, -1, 1, 1, 2, 1, 1, 3, 0, 7, 0, 1, 4, 5, 15},
    {0x112u, -1, -1, 1, 1, 2, 1, 1, 3, 1, 5, 0, 0, 1, 0, 15},
    {0x142u, -1, -1, 0, 0, 0, 1, 0, 3, 0, 7, 0, 1, 4, 1, 15},
    {0x142u, -1, -1, 0, 0, 0, 1, 0, 3, 0, 7, 0, 1, 4, 5, 15},
    {0x142u, -1, -1, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x142u, -1, -1, 1, 1, 0, 1, 0, 3, 0, 7, 0, 1, 4, 1, 15},
    {0x142u, -1, -1, 1, 1, 0, 1, 1, 7, 0, 7, 0, 1, 4, 1, 15},
    {0x142u, -1, -1, 1, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x142u, -1, -1, 1, 1, 2, 1, 0, 3, 0, 7, 0, 1, 4, 1, 15},
    {0x142u, -1, -1, 1, 1, 2, 1, 1, 7, 0, 7, 0, 1, 4, 1, 15},
    {0x142u, -1, -1, 1, 1, 2, 1, 1, 3, 0, 7, 0, 1, 4, 5, 15},
    {0x1D2u, -1, -1, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x1D2u, -1, -1, 1, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x242u, -1, -1, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x242u, -1, -1, 1, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x242u, -1, -1, 1, 1, 2, 1, 0, 3, 0, 7, 0, 1, 4, 5, 15},
    {0x342u, -1, -1, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x342u, -1, -1, 1, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x442u, -1, -1, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x442u, -1, -1, 1, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    // Fixed-function VS + SHP1 PS
    {0x112u, -1,  0, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u, -1,  0, 1, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u, -1,  3, 1, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u, -1,  3, 1, 1, 2, 1, 1, 3, 1, 2, 0, 0, 1, 0, 15},
    {0x112u, -1, 10, 1, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u, -1, 10, 1, 1, 2, 1, 1, 3, 1, 2, 0, 0, 1, 0, 15},
    {0x242u, -1, 55, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x242u, -1, 55, 1, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x2C2u, -1, 66, 1, 0, 2, 1, 1, 3, 0, 7, 0, 1, 4, 5, 15},
    {0x342u, -1, 53, 1, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x442u, -1, 54, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x4C2u, -1, 44, 1, 1, 2, 1, 0, 3, 0, 7, 0, 1, 4, 5, 15},
    // Skinned / programmable SHP1 VS + PS & point sprites (standard + stencil variants)
    {0x112u,  41,  0, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u,  42,  0, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u,  43,  0, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u,  43,  0, 0, 1, 2, 1, 1, 3, 1, 5, 0, 0, 1, 0, 15},
    {0x112u,  44,  0, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u,  44,  0, 0, 1, 2, 1, 1, 3, 1, 5, 0, 0, 1, 0, 15},
    {0x112u,  45,  0, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u,  45,  0, 0, 1, 2, 1, 1, 3, 1, 5, 0, 0, 1, 0, 15},
    {0x112u,  46, 19, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u,  47, 19, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u,  48, 19, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u, 147,  5, 0, 1, 0, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u, 148,  5, 0, 1, 0, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u, 149,  5, 0, 1, 0, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u, 149,  5, 0, 1, 0, 1, 1, 3, 1, 2, 0, 0, 1, 0, 15},
    {0x112u, 150,  5, 0, 1, 0, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u, 150,  5, 0, 1, 0, 1, 1, 3, 1, 2, 0, 0, 1, 0, 15},
    {0x112u, 151,  5, 0, 1, 0, 1, 1, 3, 0, 7, 0, 0, 1, 0, 15},
    {0x112u, 151,  5, 0, 1, 0, 1, 1, 3, 1, 2, 0, 0, 1, 0, 15},
    {0x112u, 152, -1, 0, 1, 2, 1, 1, 3, 0, 7, 0, 0, 1, 0, 0},
    {0x112u, 168, -1, 0, 4, 0, 1, 0, 3, 0, 7, 0, 1, 4, 1, 15},
    {0x112u, 168, -1, 0, 4, 0, 1, 0, 3, 0, 7, 0, 1, 4, 5, 15},
    {0x112u, 169, -1, 0, 4, 0, 1, 0, 3, 0, 7, 0, 1, 4, 1, 15},
};

struct PrecompilePipelineJob {
    PipelineKey pkey{};
    RecompD3dVertexLayout layout{};
    std::vector<uint32_t> tokens;
    bool has_attrs = false;
    RecompD3dProgramAttr attrs[16]{};
    bool has_ps = false;
    RecompD3dPixelShader ps{};
};

void drawPrecompileProgressFrame(RecompD3dPresenter *p, const char *phase,
                                 uint32_t done, uint32_t total,
                                 uint32_t sh_cached, uint32_t sh_compiled,
                                 uint32_t pipes_done, uint32_t pipes_total)
{
    SDL_GPUCommandBuffer *cmdbuf = SDL_AcquireGPUCommandBuffer(p->device);
    if (!cmdbuf) return;
    SDL_GPUTexture *swap_tex = nullptr;
    Uint32 swap_w = 0u, swap_h = 0u;
    if (SDL_WaitAndAcquireGPUSwapchainTexture(cmdbuf, p->window, &swap_tex, &swap_w, &swap_h) &&
        swap_tex && swap_w > 0u && swap_h > 0u) {
        SDL_GPUColorTargetInfo clear_info{};
        clear_info.texture = swap_tex;
        clear_info.load_op = SDL_GPU_LOADOP_CLEAR;
        clear_info.store_op = SDL_GPU_STOREOP_STORE;
        clear_info.clear_color = {0.03f, 0.05f, 0.09f, 1.0f};
        if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmdbuf, &clear_info, 1, nullptr)) {
            SDL_EndGPURenderPass(pass);
        }
        RecompOverlayText text{};
        recomp_overlay_clear(&text);
        recomp_overlay_set_title(&text, "REPLICANT DRAGOON — SHADER CACHE");
        const uint32_t pct = total > 0u ? (std::min)(100u, (done * 100u) / total) : 100u;
        char bar[25];
        const uint32_t filled = (pct * 20u) / 100u;
        bar[0] = '[';
        for (uint32_t i = 0u; i < 20u; ++i) bar[1u + i] = (i < filled) ? '#' : '-';
        bar[21] = ']';
        bar[22] = '\0';
        recomp_overlay_add_line(&text, "%s", phase);
        recomp_overlay_add_line(&text, "%s %3u%%", bar, pct);
        recomp_overlay_add_line(&text, "Shaders: %u cached | %u compiled", sh_cached, sh_compiled);
        if (pipes_total > 0u) {
            recomp_overlay_add_line(&text, "Pipelines: %u / %u ready", pipes_done, pipes_total);
        }
        recomp_overlay_set_hint(&text, "Precompiling shaders for locked 60 FPS — existing cache is skipped automatically.");
        recomp_overlay_sdl_gpu_draw(p->device, p->window, cmdbuf, swap_tex, swap_w, swap_h, &text);
    }
    SDL_SubmitGPUCommandBuffer(cmdbuf);
}

void precompileAllBeforeBoot(RecompD3dPresenter *p, bool headless)
{
    const char *skip_env = std::getenv("RECOMP_SKIP_PRECOMPILE");
    if (skip_env && std::strcmp(skip_env, "1") == 0) return;
    const char *force_env = std::getenv("RECOMP_FORCE_PRECOMPILE");
    const bool force_run = force_env && std::strcmp(force_env, "1") == 0;
    if (headless && !force_run) return;

    const auto t_start = std::chrono::steady_clock::now();
    p->precompile_stop.store(false, std::memory_order_relaxed);

    // 1. Load optional SHP1 shader pack from the user's legal disc folder (100% ROM-free).
    ShpPack shp{};
    const bool has_shp = loadShpShaderPack(shp);

    // 2. Build independent VS & FS shader work queues (SPIR-V) or MSL pair queue.
    struct ShaderJob {
        bool is_fs = false;
        RecompD3dVertexLayout layout{};
        ShaderDesc desc{};
        // Owning storage indices into shp (-1 if fixed-function)
        int32_t shp_vs_idx = -1;
        int32_t shp_ps_idx = -1;
    };
    std::vector<ShaderJob> shader_jobs;
    shader_jobs.reserve(512u);

    if (p->use_spirv) {
        // Fixed-function VS variants
        for (const uint32_t fvf : kBootDrawFvfs) {
            RecompD3dVertexLayout layout{};
            if (!recomp_d3d_fvf_layout(fvf, &layout)) continue;
            if (has_shp) {
                ShaderJob j{};
                j.is_fs = false;
                j.layout = layout;
                j.desc.fvf = fvf;
                j.desc.has_fixed_stages = true;
                shader_jobs.push_back(j);
                if (!layout.pretransformed) {
                    j.desc.has_tex_transforms = true;
                    shader_jobs.push_back(j);
                }
            } else {
                ShaderJob j{};
                j.is_fs = false;
                j.layout = layout;
                j.desc.fvf = fvf;
                shader_jobs.push_back(j);
                j.desc.has_fixed_stages = true;
                shader_jobs.push_back(j);
                if (!layout.pretransformed) {
                    j.desc.has_tex_transforms = true;
                    shader_jobs.push_back(j);
                }
            }
        }
        // Fixed-function FS variants (PDO uses only 6 unique FS for all fixed-function draws!)
        {
            const uint32_t ff_fs_fvfs[4] = {0x142u, 0x1D2u, 0x144u, 0x1C4u};
            for (uint32_t fvf : ff_fs_fvfs) {
                RecompD3dVertexLayout layout{};
                if (!recomp_d3d_fvf_layout(fvf, &layout)) continue;
                ShaderJob j{};
                j.is_fs = true;
                j.layout = layout;
                j.desc.fvf = fvf;
                j.desc.has_fixed_stages = true;
                shader_jobs.push_back(j);
            }
            // Point-list fixed-function FS
            {
                RecompD3dVertexLayout layout{};
                layout.normal_offset = RECOMP_D3D_FVF_ABSENT;
                layout.diffuse_offset = RECOMP_D3D_FVF_ABSENT;
                layout.specular_offset = RECOMP_D3D_FVF_ABSENT;
                layout.texcoord_offset = RECOMP_D3D_FVF_ABSENT;
                ShaderJob j{};
                j.is_fs = true;
                j.layout = layout;
                j.desc.fvf = 0x112u;
                j.desc.has_program_attrs = true;
                j.desc.has_fixed_stages = true;
                j.desc.is_point_list = true;
                shader_jobs.push_back(j);
            }
        }
        // All 181 VS + all 89 PS from disc/shader_all.shp
        if (has_shp) {
            for (const auto &v : shp.vs) {
                if (v.count == 0u) continue;
                ShaderJob j{};
                j.is_fs = false;
                j.shp_vs_idx = static_cast<int32_t>(v.index);
                j.layout.stride = v.stride;
                j.layout.normal_offset = RECOMP_D3D_FVF_ABSENT;
                j.layout.diffuse_offset = RECOMP_D3D_FVF_ABSENT;
                j.layout.specular_offset = RECOMP_D3D_FVF_ABSENT;
                j.layout.texcoord_offset = RECOMP_D3D_FVF_ABSENT;
                j.desc.fvf = 0x112u;
                j.desc.program_count = v.count;
                j.desc.has_program_attrs = true;
                j.desc.has_fixed_stages = true;
                shader_jobs.push_back(j);
                if (v.writes_point_size || v.index == 168u || v.index == 169u) {
                    j.desc.is_point_list = true;
                    shader_jobs.push_back(j);
                }
            }
            // Find any two-sided VS index so we can also precompile two_sided FS variants cleanly
            int32_t any_two_sided_vs = -1;
            for (const auto &v : shp.vs) {
                if (v.count > 0u && v.two_sided) {
                    any_two_sided_vs = static_cast<int32_t>(v.index);
                    break;
                }
            }
            for (const auto &ps : shp.ps) {
                if (!ps.ps.enabled) continue;
                ShaderJob j{};
                j.is_fs = true;
                j.shp_ps_idx = static_cast<int32_t>(ps.index);
                j.layout.normal_offset = RECOMP_D3D_FVF_ABSENT;
                j.layout.diffuse_offset = RECOMP_D3D_FVF_ABSENT;
                j.layout.specular_offset = RECOMP_D3D_FVF_ABSENT;
                j.layout.texcoord_offset = RECOMP_D3D_FVF_ABSENT;
                j.desc.fvf = 0x112u;
                j.desc.has_pixel_shader = true;
                shader_jobs.push_back(j);
                if (any_two_sided_vs >= 0 && ps.index < 24u) {
                    j.shp_vs_idx = any_two_sided_vs;
                    j.desc.has_program_attrs = true;
                    j.desc.program_count = shp.vs[static_cast<size_t>(any_two_sided_vs)].count;
                    shader_jobs.push_back(j);
                }
            }
        }
    }

    // 3. Load persisted pipelines from pipelines_v7.bin (deduplicating & adapting depth/MSAA).
    std::vector<PrecompilePipelineJob> pipe_jobs;
    std::unordered_set<PipelineKey, PipelineKeyHash> seen_pipes;
    const std::string pcache_path = pipelineCachePath();
    bool had_duplicates = false;
    if (!pcache_path.empty()) {
        std::ifstream in(pcache_path, std::ios::binary);
        if (in) {
            while (in) {
                uint32_t magic = 0u;
                PipelineKey pkey{};
                if (!in.read(reinterpret_cast<char *>(&magic), sizeof(magic))) break;
                if (magic != kPipelineCacheMagic) break;
                if (!in.read(reinterpret_cast<char *>(&pkey), sizeof(pkey))) break;
                if (pkey.program_count > 136u) break;
                PrecompilePipelineJob pj{};
                pj.pkey = pkey;
                if (pkey.program_count > 0u) {
                    pj.tokens.resize(static_cast<size_t>(pkey.program_count) * 4u);
                    if (!in.read(reinterpret_cast<char *>(pj.tokens.data()),
                                 static_cast<std::streamsize>(pj.tokens.size() * sizeof(uint32_t)))) break;
                }
                if (pkey.has_program_attrs) {
                    if (!in.read(reinterpret_cast<char *>(pj.attrs), sizeof(pj.attrs))) break;
                    pj.has_attrs = true;
                }
                if (pkey.pixel_shader_hash != 0u) {
                    if (!in.read(reinterpret_cast<char *>(&pj.ps), sizeof(pj.ps))) break;
                    pj.has_ps = true;
                }
                // Adapt cached depth format if user switched depth preference (e.g. D32S8 <-> D24S8).
                if (pj.pkey.depth_format != SDL_GPU_TEXTUREFORMAT_INVALID &&
                    pj.pkey.depth_format != SDL_GPU_TEXTUREFORMAT_D32_FLOAT) {
                    pj.pkey.depth_format = p->depth_format;
                }
                if (pj.pkey.has_program_attrs) {
                    pj.layout.stride = pj.pkey.vertex_stride;
                    pj.layout.normal_offset = RECOMP_D3D_FVF_ABSENT;
                    pj.layout.diffuse_offset = RECOMP_D3D_FVF_ABSENT;
                    pj.layout.specular_offset = RECOMP_D3D_FVF_ABSENT;
                    pj.layout.texcoord_offset = RECOMP_D3D_FVF_ABSENT;
                } else if (!recomp_d3d_fvf_layout(pj.pkey.fvf, &pj.layout)) {
                    continue;
                }
                if (seen_pipes.insert(pj.pkey).second) {
                    pipe_jobs.push_back(std::move(pj));
                } else {
                    had_duplicates = true;
                }
            }
        }
    }
    if (had_duplicates && !pcache_path.empty()) {
        // Compact duplicate records out of pipelines_v7.bin atomically.
        const std::string tmp = pcache_path + ".compact";
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (out) {
            for (const auto &pj : pipe_jobs) {
                const uint32_t magic = kPipelineCacheMagic;
                out.write(reinterpret_cast<const char *>(&magic), sizeof(magic));
                out.write(reinterpret_cast<const char *>(&pj.pkey), sizeof(pj.pkey));
                if (pj.pkey.program_count > 0u) {
                    out.write(reinterpret_cast<const char *>(pj.tokens.data()),
                              static_cast<std::streamsize>(pj.tokens.size() * sizeof(uint32_t)));
                }
                if (pj.has_attrs) {
                    out.write(reinterpret_cast<const char *>(pj.attrs), sizeof(pj.attrs));
                }
                if (pj.has_ps) {
                    out.write(reinterpret_cast<const char *>(&pj.ps), sizeof(pj.ps));
                }
            }
            out.close();
            std::error_code ec;
            std::filesystem::rename(tmp, pcache_path, ec);
        }
    }

    // 4. Add first-run ROM-free PDO pipeline hints (deduplicated against pipelines_v7.bin).
    if (has_shp) {
        for (const auto &h : kPdoFirstRunPipelineHints) {
            PrecompilePipelineJob pj{};
            PipelineKey &k = pj.pkey;
            k.fvf = h.fvf;
            k.color_format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
            k.depth_format = p->depth_format;
            k.sample_count = p->msaa_samples;
            k.primitive = static_cast<SDL_GPUPrimitiveType>(h.prim);
            k.cull_mode = (k.primitive == SDL_GPU_PRIMITIVETYPE_POINTLIST ||
                           k.primitive == SDL_GPU_PRIMITIVETYPE_LINELIST)
                ? RECOMP_D3D_CULL_NONE : static_cast<RecompD3dCullMode>(h.cull);
            k.depth_test_enable = (h.dt != 0u);
            k.depth_write_enable = (h.dw != 0u);
            k.depth_func = static_cast<RecompD3dCompareFunc>(h.dfunc);
            k.stencil_enable = (h.stencil != 0u);
            if (k.stencil_enable) {
                k.stencil_func = static_cast<RecompD3dCompareFunc>(h.st_func);
                k.stencil_pass = static_cast<RecompD3dStencilOp>(h.st_pass);
            }
            k.blend_enable = (h.blend != 0u);
            k.src_factor = k.blend_enable ? static_cast<RecompD3dBlendFactor>(h.src_f) : RECOMP_D3D_BLEND_ONE;
            k.dst_factor = k.blend_enable ? static_cast<RecompD3dBlendFactor>(h.dst_f) : RECOMP_D3D_BLEND_ZERO;
            k.blend_op = RECOMP_D3D_BLEND_OP_ADD;
            k.color_write_mask = h.cwm;

            if (h.vs_idx >= 0) {
                const size_t vi = static_cast<size_t>(h.vs_idx);
                if (vi >= shp.vs.size() || shp.vs[vi].count == 0u) continue;
                const auto &v = shp.vs[vi];
                k.vertex_stride = v.stride;
                k.program_count = v.count;
                k.program_hash = v.prog_hash;
                k.has_program_attrs = true;
                k.program_attrs_hash = v.attrs_hash;
                pj.tokens = v.tokens;
                std::memcpy(pj.attrs, v.attrs, sizeof(pj.attrs));
                pj.has_attrs = true;
                pj.layout.stride = v.stride;
                pj.layout.normal_offset = RECOMP_D3D_FVF_ABSENT;
                pj.layout.diffuse_offset = RECOMP_D3D_FVF_ABSENT;
                pj.layout.specular_offset = RECOMP_D3D_FVF_ABSENT;
                pj.layout.texcoord_offset = RECOMP_D3D_FVF_ABSENT;
            } else {
                if (!recomp_d3d_fvf_layout(h.fvf, &pj.layout)) continue;
                k.vertex_stride = pj.layout.stride;
                k.has_tex_transforms = (h.tex_tf != 0u);
            }

            if (h.ps_idx >= 0) {
                const size_t pi = static_cast<size_t>(h.ps_idx);
                if (pi >= shp.ps.size() || !shp.ps[pi].ps.enabled) continue;
                k.pixel_shader_hash = shp.ps[pi].ps_hash;
                k.has_fixed_stages = false;
                pj.ps = shp.ps[pi].ps;
                pj.has_ps = true;
            } else {
                k.has_fixed_stages = true;
            }

            if (seen_pipes.insert(k).second) {
                pipe_jobs.push_back(std::move(pj));
            }
        }

        // 4b. One-time driver ISA warm-up: compile at least one VkPipeline per
        // remaining VS (181) and PS (89) in shader_all.shp so Adreno's persistent
        // VkPipelineCache compiles all QCOM ISA binaries before gameplay begins.
        // Skipped automatically on subsequent launches once vk_pipeline_cache.bin exists.
        bool vk_isa_cached = false;
        {
            const std::string cdir = projecttenshin::vulkan::resolve_shader_cache_dir();
            if (!cdir.empty()) {
                std::error_code ec;
                const auto vkc = std::filesystem::path(cdir) / "vk_pipeline_cache.bin";
                if (std::filesystem::exists(vkc, ec) && std::filesystem::file_size(vkc, ec) >= 65536u) {
                    vk_isa_cached = true;
                }
            }
        }
        if (p->use_spirv && !vk_isa_cached) {
            std::unordered_set<uint64_t> warmed_vs, warmed_ps;
            for (const auto &pj : pipe_jobs) {
                if (pj.pkey.program_hash != 0u) warmed_vs.insert(pj.pkey.program_hash);
                if (pj.pkey.pixel_shader_hash != 0u) warmed_ps.insert(pj.pkey.pixel_shader_hash);
            }
            // Pair each unwarmed VS with an unwarmed PS (or fixed-function) so we
            // warm both VS and PS QCOM ISA in a minimal number of pipelines.
            std::vector<size_t> rem_vs, rem_ps;
            for (size_t i = 0u; i < shp.vs.size(); ++i) {
                if (shp.vs[i].count > 0u && !warmed_vs.count(shp.vs[i].prog_hash)) rem_vs.push_back(i);
            }
            for (size_t i = 0u; i < shp.ps.size(); ++i) {
                if (shp.ps[i].ps.enabled && !warmed_ps.count(shp.ps[i].ps_hash)) rem_ps.push_back(i);
            }
            const size_t pairs = std::max(rem_vs.size(), rem_ps.size());
            for (size_t idx = 0u; idx < pairs; ++idx) {
                PrecompilePipelineJob pj{};
                PipelineKey &k = pj.pkey;
                k.fvf = 0x112u;
                k.color_format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
                k.depth_format = p->depth_format;
                k.sample_count = p->msaa_samples;
                k.primitive = SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP;
                k.cull_mode = RECOMP_D3D_CULL_COUNTER_CLOCKWISE;
                k.depth_test_enable = true;
                k.depth_write_enable = true;
                k.depth_func = RECOMP_D3D_COMPARE_LESS_EQUAL;
                k.blend_enable = false;
                k.src_factor = RECOMP_D3D_BLEND_ONE;
                k.dst_factor = RECOMP_D3D_BLEND_ZERO;
                k.blend_op = RECOMP_D3D_BLEND_OP_ADD;
                k.color_write_mask = 0x0fu;
                if (idx < rem_vs.size()) {
                    const auto &v = shp.vs[rem_vs[idx]];
                    k.vertex_stride = v.stride;
                    k.program_count = v.count;
                    k.program_hash = v.prog_hash;
                    k.has_program_attrs = true;
                    k.program_attrs_hash = v.attrs_hash;
                    pj.tokens = v.tokens;
                    std::memcpy(pj.attrs, v.attrs, sizeof(pj.attrs));
                    pj.has_attrs = true;
                    pj.layout.stride = v.stride;
                    pj.layout.normal_offset = RECOMP_D3D_FVF_ABSENT;
                    pj.layout.diffuse_offset = RECOMP_D3D_FVF_ABSENT;
                    pj.layout.specular_offset = RECOMP_D3D_FVF_ABSENT;
                    pj.layout.texcoord_offset = RECOMP_D3D_FVF_ABSENT;
                } else {
                    if (!recomp_d3d_fvf_layout(0x112u, &pj.layout)) continue;
                    k.vertex_stride = pj.layout.stride;
                    k.has_tex_transforms = true;
                }
                if (idx < rem_ps.size()) {
                    const auto &ps = shp.ps[rem_ps[idx]];
                    k.pixel_shader_hash = ps.ps_hash;
                    k.has_fixed_stages = false;
                    pj.ps = ps.ps;
                    pj.has_ps = true;
                } else {
                    k.has_fixed_stages = true;
                }
                if (seen_pipes.insert(k).second) {
                    pipe_jobs.push_back(std::move(pj));
                }
            }
        }
    }

    const uint32_t total_shaders = static_cast<uint32_t>(shader_jobs.size());
    const uint32_t total_pipes = static_cast<uint32_t>(pipe_jobs.size());
    if (total_shaders == 0u && total_pipes == 0u) return;

    const unsigned hw = std::max(2u, std::thread::hardware_concurrency());
#ifdef __ANDROID__
    const unsigned num_threads = std::clamp(hw > 2u ? hw - 2u : 2u, 2u, 6u);
#else
    const unsigned num_threads = std::clamp(hw, 2u, 8u);
#endif

    std::atomic<uint32_t> next_shader{0u};
    std::atomic<uint32_t> shaders_done{0u};
    std::atomic<uint32_t> shaders_cached{0u};
    std::atomic<uint32_t> shaders_compiled{0u};
    std::atomic<uint32_t> next_pipe{0u};
    std::atomic<uint32_t> pipes_done{0u};
    std::atomic<uint32_t> pipes_ok{0u};
    std::atomic<uint32_t> phase_flag{0u}; // 0=shaders, 1=pipelines
    std::atomic<uint32_t> workers_done_phase0{0u};
    std::atomic<unsigned> spawned_workers{0u};
    std::atomic<bool> workers_ready{false};

    auto worker_fn = [&]() {
        precompiling = true;
        while (!workers_ready.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        const unsigned total_w = spawned_workers.load(std::memory_order_acquire);
        // Phase 1: compile/load all VS & FS shaders in parallel (cached .ptspv are skipped!)
        for (;;) {
            if (p->precompile_stop.load(std::memory_order_relaxed)) break;
            const uint32_t idx = next_shader.fetch_add(1u, std::memory_order_relaxed);
            if (idx >= total_shaders) break;
            const ShaderJob &job = shader_jobs[idx];
            ShaderDesc desc = job.desc;
            if (job.shp_vs_idx >= 0) {
                const auto &v = shp.vs[static_cast<size_t>(job.shp_vs_idx)];
                desc.program_tokens = reinterpret_cast<const uint32_t (*)[4]>(v.tokens.data());
                desc.program_attrs = v.attrs;
            }
            if (job.shp_ps_idx >= 0) {
                desc.pixel_shader = &shp.ps[static_cast<size_t>(job.shp_ps_idx)].ps;
            }
            bool cached = true;
            bool built = false;
            if (job.is_fs) {
                getOrCreateSpirvFragmentShader(p, job.layout, desc, &cached, &built);
            } else {
                getOrCreateSpirvVertexShader(p, job.layout, desc, &cached, &built);
            }
            if (built) {
                if (cached) shaders_cached.fetch_add(1u, std::memory_order_relaxed);
                else shaders_compiled.fetch_add(1u, std::memory_order_relaxed);
            } else {
                shaders_cached.fetch_add(1u, std::memory_order_relaxed);
            }
            shaders_done.fetch_add(1u, std::memory_order_relaxed);
        }
        // Barrier before Phase 2 so pipelines hit warm vs_cache / fs_cache
        if (workers_done_phase0.fetch_add(1u, std::memory_order_acq_rel) + 1u >= total_w) {
            phase_flag.store(1u, std::memory_order_release);
        } else {
            while (phase_flag.load(std::memory_order_acquire) == 0u &&
                   !p->precompile_stop.load(std::memory_order_relaxed)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        // Phase 2: build Vulkan graphics pipelines in parallel across all cores
        for (;;) {
            if (p->precompile_stop.load(std::memory_order_relaxed)) break;
            const uint32_t idx = next_pipe.fetch_add(1u, std::memory_order_relaxed);
            if (idx >= total_pipes) break;
            const PrecompilePipelineJob &pj = pipe_jobs[idx];
            const uint32_t (*toks)[4] = pj.tokens.empty()
                ? nullptr : reinterpret_cast<const uint32_t (*)[4]>(pj.tokens.data());
            const RecompD3dProgramAttr *attrs = pj.has_attrs ? pj.attrs : nullptr;
            const RecompD3dPixelShader *ps = pj.has_ps ? &pj.ps : nullptr;
            if (createPipelineForKey(p, pj.pkey, pj.layout, toks, attrs, ps, false) != nullptr) {
                pipes_ok.fetch_add(1u, std::memory_order_relaxed);
            }
            pipes_done.fetch_add(1u, std::memory_order_relaxed);
        }
    };

    std::vector<std::thread> workers;
    workers.reserve(num_threads);
    for (unsigned i = 0u; i < num_threads; ++i) {
        try {
            workers.emplace_back(worker_fn);
        } catch (const std::system_error &) {
            break;
        }
    }
    if (workers.empty()) {
        spawned_workers.store(1u, std::memory_order_release);
        workers_ready.store(true, std::memory_order_release);
        worker_fn();
    } else {
        spawned_workers.store(static_cast<unsigned>(workers.size()), std::memory_order_release);
        workers_ready.store(true, std::memory_order_release);
        bool drew_ui = false;
        while (shaders_done.load(std::memory_order_relaxed) < total_shaders ||
               pipes_done.load(std::memory_order_relaxed) < total_pipes) {
            if (!headless) {
                pumpEvents(p);
                if (p->close_requested) {
                    p->precompile_stop.store(true, std::memory_order_relaxed);
                    break;
                }
                const double elapsed = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t_start).count();
                if (elapsed >= 80.0) {
                    const uint32_t sd = shaders_done.load(std::memory_order_relaxed);
                    const uint32_t pd = pipes_done.load(std::memory_order_relaxed);
                    const uint32_t ph = phase_flag.load(std::memory_order_relaxed);
                    const char *label = (ph == 0u) ? "Phase 1/2: Precompiling Shaders..." : "Phase 2/2: Building Pipelines...";
                    drawPrecompileProgressFrame(
                        p, label, sd + pd, total_shaders + total_pipes,
                        shaders_cached.load(std::memory_order_relaxed),
                        shaders_compiled.load(std::memory_order_relaxed),
                        pd, total_pipes);
                    drew_ui = true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(headless ? 5 : 30));
        }
        for (auto &t : workers) {
            if (t.joinable()) t.join();
        }
        if (drew_ui && !p->close_requested) {
            drawPrecompileProgressFrame(
                p, "Shader cache ready — launching!", total_shaders + total_pipes, total_shaders + total_pipes,
                shaders_cached.load(std::memory_order_relaxed),
                shaders_compiled.load(std::memory_order_relaxed),
                pipes_ok.load(std::memory_order_relaxed), total_pipes);
        }
    }
    // Always wait for GPU idle after precompile so SDL3's persistent VkPipelineCache
    // flushes newly compiled driver ISA binaries atomically to disk before gameplay.
    SDL_WaitForGPUIdle(p->device);

    const double total_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t_start).count();
    std::fprintf(stderr,
        "[presenter] precompile done in %.1f ms (%u threads, shp=%d): %u shaders (%u cached/skipped, %u compiled), %u/%u pipelines ready\n",
        total_ms, static_cast<unsigned>(workers.empty() ? 1u : workers.size()),
        has_shp ? 1 : 0,
        shaders_done.load(std::memory_order_relaxed),
        shaders_cached.load(std::memory_order_relaxed),
        shaders_compiled.load(std::memory_order_relaxed),
        pipes_ok.load(std::memory_order_relaxed), total_pipes);
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "ProjectTenshinPerf",
        "Precompile done in %.1f ms (%u threads, shp=%d): %u shaders (%u cached/skipped, %u compiled), %u/%u pipelines ready",
        total_ms, static_cast<unsigned>(workers.empty() ? 1u : workers.size()),
        has_shp ? 1 : 0,
        shaders_done.load(std::memory_order_relaxed),
        shaders_cached.load(std::memory_order_relaxed),
        shaders_compiled.load(std::memory_order_relaxed),
        pipes_ok.load(std::memory_order_relaxed), total_pipes);
#endif
}

/* The D3D11 presenter's gamma pass: each channel indexes its own ramp. */
constexpr char kGammaMsl[] = R"(#include <metal_stdlib>
using namespace metal;
struct GammaRamp { float4 ramp[256]; };
struct GammaOut { float4 position [[position]]; };
vertex GammaOut gamma_vs(uint id [[vertex_id]]) {
    float2 p = float2(float((id << 1u) & 2u), float(id & 2u));
    GammaOut out;
    out.position = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return out;
}
fragment float4 gamma_ps(GammaOut in [[stage_in]], texture2d<float> pixels [[texture(0)]],
                         sampler pixel_sampler [[sampler(0)]], constant GammaRamp &g [[buffer(0)]]) {
    float4 c = pixels.read(uint2(in.position.xy));
    uint3 i = uint3(saturate(c.rgb) * 255.0 + 0.5);
    return float4(g.ramp[i.r].r, g.ramp[i.g].g, g.ramp[i.b].b, c.a);
}
)";

constexpr char kGammaGlslVertex[] = R"(#version 450
void main() {
    vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    gl_Position = vec4(p * vec2(2.0, -2.0) + vec2(-1.0, 1.0), 0.0, 1.0);
}
)";

constexpr char kGammaGlslFragment[] = R"(#version 450
layout(set = 2, binding = 0) uniform sampler2D pixels;
layout(set = 3, binding = 0, std140) uniform GammaRamp { vec4 ramp[256]; } g;
layout(location = 0) out vec4 out_color;
void main() {
    vec4 c = texelFetch(pixels, ivec2(gl_FragCoord.xy), 0);
    uvec3 i = uvec3(clamp(c.rgb, 0.0, 1.0) * 255.0 + 0.5);
    out_color = vec4(g.ramp[i.r].r, g.ramp[i.g].g, g.ramp[i.b].b, c.a);
}
)";

bool ensureGammaPass(RecompD3dPresenter *p)
{
    if (p->gamma_pipeline) return true;
    SDL_GPUShaderCreateInfo vs_info{};
    SDL_GPUShaderCreateInfo fs_info{};
    std::vector<uint32_t> vs_spv, fs_spv;
    if (p->use_spirv) {
        vs_spv = compileGlslToSpirv(kGammaGlslVertex, SDL_GPU_SHADERSTAGE_VERTEX);
        fs_spv = compileGlslToSpirv(kGammaGlslFragment, SDL_GPU_SHADERSTAGE_FRAGMENT);
        if (vs_spv.empty() || fs_spv.empty()) return false;
        vs_info.code = reinterpret_cast<const Uint8 *>(vs_spv.data());
        vs_info.code_size = vs_spv.size() * sizeof(uint32_t);
        vs_info.entrypoint = "main";
        vs_info.format = SDL_GPU_SHADERFORMAT_SPIRV;
        fs_info.code = reinterpret_cast<const Uint8 *>(fs_spv.data());
        fs_info.code_size = fs_spv.size() * sizeof(uint32_t);
        fs_info.entrypoint = "main";
        fs_info.format = SDL_GPU_SHADERFORMAT_SPIRV;
    } else {
        vs_info.code = reinterpret_cast<const Uint8 *>(kGammaMsl);
        vs_info.code_size = sizeof kGammaMsl - 1u;
        vs_info.entrypoint = "gamma_vs";
        vs_info.format = SDL_GPU_SHADERFORMAT_MSL;
        fs_info.code = vs_info.code;
        fs_info.code_size = vs_info.code_size;
        fs_info.entrypoint = "gamma_ps";
        fs_info.format = SDL_GPU_SHADERFORMAT_MSL;
    }
    vs_info.stage = SDL_GPU_SHADERSTAGE_VERTEX;
    fs_info.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    fs_info.num_samplers = 1;
    fs_info.num_uniform_buffers = 1;
    SDL_GPUShader *vs = SDL_CreateGPUShader(p->device, &vs_info);
    SDL_GPUShader *fs = vs ? SDL_CreateGPUShader(p->device, &fs_info) : nullptr;

    SDL_GPUTextureCreateInfo target_info{};
    target_info.type = SDL_GPU_TEXTURETYPE_2D;
    target_info.format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    target_info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    target_info.width = mainWidth(p);
    target_info.height = mainHeight(p);
    target_info.layer_count_or_depth = 1;
    target_info.num_levels = 1;
    p->gamma_target = fs ? SDL_CreateGPUTexture(p->device, &target_info) : nullptr;
    if (p->gamma_target) {
        SDL_GPUColorTargetDescription color{};
        color.format = target_info.format;
        SDL_GPUGraphicsPipelineCreateInfo info{};
        info.vertex_shader = vs;
        info.fragment_shader = fs;
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.target_info.color_target_descriptions = &color;
        info.target_info.num_color_targets = 1;
        p->gamma_pipeline = SDL_CreateGPUGraphicsPipeline(p->device, &info);
    }
    if (!p->gamma_pipeline) {
        std::fprintf(stderr, "recomp d3d presenter: gamma pass unavailable: %s\n", SDL_GetError());
        if (p->gamma_target) SDL_ReleaseGPUTexture(p->device, p->gamma_target);
        p->gamma_target = nullptr;
    }
    if (vs) SDL_ReleaseGPUShader(p->device, vs);
    if (fs) SDL_ReleaseGPUShader(p->device, fs);
    return p->gamma_pipeline != nullptr;
}

SDL_GPUGraphicsPipeline *getOrCreatePipeline(RecompD3dPresenter *presenter,
                                             const RecompD3dPresenterDrawCommand &draw,
                                             const RecompD3dVertexLayout &layout,
                                             SDL_GPUTextureFormat color_fmt,
                                             SDL_GPUTextureFormat depth_fmt,
                                             SDL_GPUSampleCount sample_count)
{
    const SDL_GPUPrimitiveType primitive =
        draw.primitive_type == RECOMP_D3D_PT_TRIANGLESTRIP ? SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP
        : draw.primitive_type == RECOMP_D3D_PT_POINTLIST ? SDL_GPU_PRIMITIVETYPE_POINTLIST
        : draw.primitive_type == 2u ? SDL_GPU_PRIMITIVETYPE_LINELIST
        : SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    uint64_t prog_hash = draw.program_count
        ? (draw.program_hash_hint ? draw.program_hash_hint : programHash(draw.program, draw.program_count))
        : 0u;

    PipelineKey pkey{};
    pkey.fvf = draw.fvf;
    pkey.vertex_stride = draw.vertex_stride;
    pkey.program_count = draw.program_count;
    pkey.program_hash = prog_hash;
    pkey.has_program_attrs = draw.has_program_attrs;
    pkey.program_attrs_hash = draw.has_program_attrs
        ? (draw.program_attrs_hash_hint ? draw.program_attrs_hash_hint : recomp_d3d_program_attrs_hash(draw.program_attrs))
        : 0u;
    pkey.pixel_shader_hash = draw.pixel_shader.enabled
        ? (draw.pixel_shader_hash_hint ? draw.pixel_shader_hash_hint : recomp_d3d_pixel_shader_hash(draw.pixel_shader))
        : 0u;
    pkey.has_fixed_stages = draw.has_fixed_stages && !draw.pixel_shader.enabled;
    pkey.has_tex_transforms = draw.has_tex_transforms && !draw.program_count;
    pkey.primitive = primitive;
    pkey.cull_mode = (primitive == SDL_GPU_PRIMITIVETYPE_POINTLIST ||
                      primitive == SDL_GPU_PRIMITIVETYPE_LINELIST)
        ? RECOMP_D3D_CULL_NONE : draw.cull_mode;
    pkey.color_format = color_fmt;
    pkey.depth_format = depth_fmt;
    pkey.sample_count = sample_count;
    // Modern water's alpha is its opacity, already blended; coverage would thin it twice.
    pkey.alpha_to_coverage = sample_count != SDL_GPU_SAMPLECOUNT_1 && draw.depth.alpha_test_enable &&
        !draw.water.enabled;

    if (depth_fmt == SDL_GPU_TEXTUREFORMAT_INVALID) {
        pkey.depth_test_enable = false;
        pkey.depth_write_enable = false;
        pkey.depth_func = RECOMP_D3D_COMPARE_LESS_EQUAL;
        pkey.stencil_enable = false;
        pkey.stencil_read_mask = 0xff;
        pkey.stencil_write_mask = 0xff;
        pkey.stencil_func = RECOMP_D3D_COMPARE_ALWAYS;
        pkey.stencil_fail = RECOMP_D3D_STENCIL_KEEP;
        pkey.stencil_zfail = RECOMP_D3D_STENCIL_KEEP;
        pkey.stencil_pass = RECOMP_D3D_STENCIL_KEEP;
    } else {
        pkey.depth_test_enable = draw.depth.depth_test_enable;
        pkey.depth_write_enable = draw.depth.depth_write_enable;
        pkey.depth_func = (pkey.depth_test_enable || pkey.depth_write_enable)
            ? draw.depth.depth_func : RECOMP_D3D_COMPARE_LESS_EQUAL;

        pkey.stencil_enable = draw.depth.stencil_enable;
        if (pkey.stencil_enable) {
            pkey.stencil_read_mask = static_cast<uint8_t>(draw.depth.stencil_read_mask);
            pkey.stencil_write_mask = static_cast<uint8_t>(draw.depth.stencil_write_mask);
            pkey.stencil_func = draw.depth.stencil_func;
            pkey.stencil_fail = draw.depth.stencil_fail;
            pkey.stencil_zfail = draw.depth.stencil_zfail;
            pkey.stencil_pass = draw.depth.stencil_pass;
        } else {
            pkey.stencil_read_mask = 0xff;
            pkey.stencil_write_mask = 0xff;
            pkey.stencil_func = RECOMP_D3D_COMPARE_ALWAYS;
            pkey.stencil_fail = RECOMP_D3D_STENCIL_KEEP;
            pkey.stencil_zfail = RECOMP_D3D_STENCIL_KEEP;
            pkey.stencil_pass = RECOMP_D3D_STENCIL_KEEP;
        }
    }

    pkey.blend_enable = draw.blend.blend_enable;
    pkey.color_write_mask = draw.blend.color_write_mask;
    if (pkey.blend_enable) {
        pkey.src_factor = draw.blend.src_factor;
        pkey.dst_factor = draw.blend.dst_factor;
        pkey.blend_op = draw.blend.op;
    } else {
        pkey.src_factor = RECOMP_D3D_BLEND_ONE;
        pkey.dst_factor = RECOMP_D3D_BLEND_ZERO;
        pkey.blend_op = RECOMP_D3D_BLEND_OP_ADD;
    }

    if (presenter->last_pipeline != nullptr && presenter->last_pkey == pkey) {
        return presenter->last_pipeline;
    }

    // Lock-free 128-entry L1 direct-mapped pipeline cache on the guest thread:
    // eliminates pipeline_mutex locking + unordered_map lookups on 99%+ of draws.
    const size_t l1_idx = PipelineKeyHash{}(pkey) & 127u;
    auto &l1 = presenter->pipe_l1[l1_idx];
    if (l1.pipe != nullptr && l1.key == pkey) {
        presenter->last_pkey = pkey;
        presenter->last_pipeline = l1.pipe;
        return l1.pipe;
    }

    SDL_GPUGraphicsPipeline *pipe = createPipelineForKey(
        presenter, pkey, layout,
        draw.program_count ? draw.program : nullptr,
        draw.has_program_attrs ? draw.program_attrs : nullptr,
        draw.pixel_shader.enabled ? &draw.pixel_shader : nullptr,
        true);
    if (pipe) {
        l1.key = pkey;
        l1.pipe = pipe;
        presenter->last_pkey = pkey;
        presenter->last_pipeline = pipe;
    }
    return pipe;
}

void flushSegmentNow(RecompD3dPresenter *presenter, DrawSegment &seg,
                     std::vector<SDL_GPUTexture *> &retired
#ifdef __ANDROID__
                     , const AsyncRenderJob *merged_clear = nullptr
#endif
                     )
{
    if (seg.draws.empty()) {
        for (SDL_GPUTexture *tex : retired) {
            if (tex) SDL_ReleaseGPUTexture(presenter->device, tex);
        }
        retired.clear();
        return;
    }
    const auto flush_t0 = std::chrono::steady_clock::now();
    ++presenter->second_flushes;

    const uint32_t seg_v_bytes = static_cast<uint32_t>(seg.vertex_data.size());
    const uint32_t seg_i_bytes = static_cast<uint32_t>(seg.index_data.size());

    if (seg_v_bytes > presenter->draw_vertex_capacity ||
        seg_i_bytes > presenter->draw_index_capacity) {
        if (!ensureDynamicBuffers(presenter, seg_v_bytes, seg_i_bytes)) {
            seg.draws.clear();
            seg.vertex_data.clear();
            seg.index_data.clear();
            seg.uniform_data.clear();
            seg.water_depth_pending = false;
            for (SDL_GPUTexture *tex : retired) {
                if (tex) SDL_ReleaseGPUTexture(presenter->device, tex);
            }
            retired.clear();
            return;
        }
    }

    uint32_t seg_v_base = (presenter->draw_vertex_used + 255u) & ~255u;
    uint32_t seg_i_base = (presenter->draw_index_used + 255u) & ~255u;

    const bool wrap_v = (seg_v_base + seg_v_bytes > presenter->draw_vertex_capacity);
    const bool wrap_i = (seg_i_base + seg_i_bytes > presenter->draw_index_capacity);
    if (wrap_v) seg_v_base = 0u;
    if (wrap_i) seg_i_base = 0u;

    void *vmap = SDL_MapGPUTransferBuffer(presenter->device, presenter->draw_vertex_transfer, wrap_v);
    if (vmap) {
        std::memcpy(static_cast<uint8_t *>(vmap) + seg_v_base, seg.vertex_data.data(), seg_v_bytes);
        SDL_UnmapGPUTransferBuffer(presenter->device, presenter->draw_vertex_transfer);
    }
    void *imap = SDL_MapGPUTransferBuffer(presenter->device, presenter->draw_index_transfer, wrap_i);
    if (imap) {
        std::memcpy(static_cast<uint8_t *>(imap) + seg_i_base, seg.index_data.data(), seg_i_bytes);
        SDL_UnmapGPUTransferBuffer(presenter->device, presenter->draw_index_transfer);
    }

    SDL_GPUCommandBuffer *cmdbuf = getCommandBuffer(presenter);
    SDL_GPUCopyPass *cpass = SDL_BeginGPUCopyPass(cmdbuf);
    if (cpass) {
        SDL_GPUTransferBufferLocation vsrc{presenter->draw_vertex_transfer, seg_v_base};
        SDL_GPUBufferRegion vdst{presenter->draw_vertex_buffer, seg_v_base, seg_v_bytes};
        SDL_UploadToGPUBuffer(cpass, &vsrc, &vdst, wrap_v);

        SDL_GPUTransferBufferLocation isrc{presenter->draw_index_transfer, seg_i_base};
        SDL_GPUBufferRegion idst{presenter->draw_index_buffer, seg_i_base, seg_i_bytes};
        SDL_UploadToGPUBuffer(cpass, &isrc, &idst, wrap_i);
        SDL_EndGPUCopyPass(cpass);
    }

    const bool is_main = (seg.target_color == presenter->backbuffer_color);
    const bool use_depth = (seg.target_depth != nullptr);

    SDL_GPUColorTargetInfo color_info{};
    color_info.texture = seg.target_color;
    color_info.load_op = SDL_GPU_LOADOP_LOAD;
    color_info.store_op = SDL_GPU_STOREOP_STORE;
#ifdef __ANDROID__
    if (merged_clear && merged_clear->clear_color) {
        color_info.load_op = SDL_GPU_LOADOP_CLEAR;
        constexpr float b2f = 1.0f / 255.0f;
        color_info.clear_color.r = static_cast<float>((merged_clear->color >> 16u) & 0xffu) * b2f;
        color_info.clear_color.g = static_cast<float>((merged_clear->color >> 8u) & 0xffu) * b2f;
        color_info.clear_color.b = static_cast<float>(merged_clear->color & 0xffu) * b2f;
        color_info.clear_color.a = static_cast<float>((merged_clear->color >> 24u) & 0xffu) * b2f;
    }
#endif
    if (is_main) {
        presenter->backbuffer_resolved = false;
    }

    SDL_GPUDepthStencilTargetInfo depth_info{};
    if (use_depth) {
        depth_info.texture = seg.target_depth;
        depth_info.load_op = SDL_GPU_LOADOP_LOAD;
        depth_info.store_op = SDL_GPU_STOREOP_STORE;
        depth_info.stencil_load_op = SDL_GPU_LOADOP_LOAD;
        depth_info.stencil_store_op = SDL_GPU_STOREOP_STORE;
#ifdef __ANDROID__
        if (merged_clear && merged_clear->clear_depth) {
            depth_info.load_op = SDL_GPU_LOADOP_CLEAR;
            depth_info.clear_depth = merged_clear->z;
        }
        if (merged_clear && merged_clear->clear_stencil) {
            depth_info.stencil_load_op = SDL_GPU_LOADOP_CLEAR;
            depth_info.clear_stencil = static_cast<Uint8>(merged_clear->stencil);
        }
#endif
    }

    SDL_GPURenderPass *rpass = SDL_BeginGPURenderPass(cmdbuf, &color_info, 1, use_depth ? &depth_info : nullptr);
    if (rpass) {
        SDL_GPUViewport viewport{0.0f, 0.0f, seg.target_w, seg.target_h, 0.0f, 1.0f};
        SDL_SetGPUViewport(rpass, &viewport);
        SDL_Rect scissor{0, 0, static_cast<int>(seg.target_w), static_cast<int>(seg.target_h)};
        SDL_SetGPUScissor(rpass, &scissor);

        SDL_GPUGraphicsPipeline *last_pipe = nullptr;
        uint32_t last_v_offset = UINT32_MAX;
        uint32_t last_vs_offset = UINT32_MAX;
        uint32_t last_vs_size = 0;
        uint32_t last_fs_offset = UINT32_MAX;
        uint32_t last_program_offset = UINT32_MAX;
        uint32_t last_vs_extra_size = 0;
        uint32_t last_fs_extra_offset = UINT32_MAX;
        uint32_t last_fs_extra_size = 0;
        uint32_t last_fs_size = 0;
        SDL_GPUTexture *last_t0 = nullptr;
        SDL_GPUSampler *last_s0 = nullptr;
        SDL_GPUTexture *last_t1 = nullptr;
        SDL_GPUSampler *last_s1 = nullptr;
        SDL_GPUTexture *last_t2 = nullptr;
        SDL_GPUSampler *last_s2 = nullptr;
        SDL_GPUTexture *last_t3 = nullptr;
        SDL_GPUSampler *last_s3 = nullptr;
        int last_extra_stages = -1;
        int last_water = -1;
        // Wider than the values they track, so the first draw always sets them.
        uint64_t last_constant_color = UINT64_MAX;
        int last_stencil_ref = -1;
        SDL_GPUViewport last_viewport = viewport;

        // Bind the segment's index buffer ONCE and pass (q.index_offset >> 1) as first_index
        // to SDL_DrawGPUIndexedPrimitives — eliminates up to 1,800+ vkCmdBindIndexBuffer calls/frame.
        if (seg_i_bytes > 0u) {
            SDL_GPUBufferBinding ibinding{presenter->draw_index_buffer, seg_i_base};
            SDL_BindGPUIndexBuffer(rpass, &ibinding, SDL_GPU_INDEXELEMENTSIZE_16BIT);
        }

        for (const QueuedDraw &q : seg.draws) {
            if (!q.pipeline) continue;

            if (q.pipeline != last_pipe) {
                SDL_BindGPUGraphicsPipeline(rpass, q.pipeline);
                last_pipe = q.pipeline;
            }

            const uint32_t cur_v_offset = seg_v_base + q.vertex_offset;
            if (cur_v_offset != last_v_offset) {
                SDL_GPUBufferBinding vbinding{presenter->draw_vertex_buffer, cur_v_offset};
                SDL_BindGPUVertexBuffers(rpass, 0, &vbinding, 1);
                last_v_offset = cur_v_offset;
            }

            if (q.uniform_offset != last_vs_offset || q.vs_uniform_size != last_vs_size) {
                SDL_PushGPUVertexUniformData(cmdbuf, 0, &seg.uniform_data[q.uniform_offset], q.vs_uniform_size * sizeof(float));
                last_vs_offset = q.uniform_offset;
                last_vs_size = q.vs_uniform_size;
            }

            if (q.program_offset != kNoProgramConstants &&
                (q.program_offset != last_program_offset || q.vs_extra_size != last_vs_extra_size)) {
                SDL_PushGPUVertexUniformData(cmdbuf, 1, &seg.uniform_data[q.program_offset], q.vs_extra_size * sizeof(float));
                last_program_offset = q.program_offset;
                last_vs_extra_size = q.vs_extra_size;
            }

            // Fragment shader never reads wvp[4] (floats 0..63); skip pushing fragment
            // uniforms if floats 64..fs_uniform_size-1 are identical to the previous draw.
            const bool fs_changed = (last_fs_offset == UINT32_MAX || q.fs_uniform_size != last_fs_size) ||
                (q.uniform_offset != last_fs_offset &&
                 std::memcmp(&seg.uniform_data[q.uniform_offset + 64u],
                             &seg.uniform_data[last_fs_offset + 64u],
                             (q.fs_uniform_size - 64u) * sizeof(float)) != 0);
            if (fs_changed) {
                SDL_PushGPUFragmentUniformData(cmdbuf, 0, &seg.uniform_data[q.uniform_offset], q.fs_uniform_size * sizeof(float));
                last_fs_offset = q.uniform_offset;
                last_fs_size = q.fs_uniform_size;
            }

            if (q.fs_extra_offset != kNoProgramConstants &&
                (q.fs_extra_offset != last_fs_extra_offset || q.fs_extra_size != last_fs_extra_size)) {
                SDL_PushGPUFragmentUniformData(cmdbuf, 1, &seg.uniform_data[q.fs_extra_offset], q.fs_extra_size * sizeof(float));
                last_fs_extra_offset = q.fs_extra_offset;
                last_fs_extra_size = q.fs_extra_size;
            }

            SDL_GPUTexture *t0 = q.texture ? q.texture : presenter->dummy_texture;
            SDL_GPUTexture *t1 = q.mask_texture ? q.mask_texture : presenter->dummy_texture;
            SDL_GPUTexture *t2 = q.stage2_texture ? q.stage2_texture : presenter->dummy_texture;
            SDL_GPUTexture *t3 = q.stage3_texture ? q.stage3_texture : presenter->dummy_texture;
            SDL_GPUSampler *s2 = q.sampler2 ? q.sampler2 : presenter->filter_sampler;
            SDL_GPUSampler *s3 = q.sampler3 ? q.sampler3 : presenter->filter_sampler;
            if (t0 != last_t0 || q.sampler0 != last_s0 || t1 != last_t1 || q.sampler1 != last_s1 ||
                t2 != last_t2 || s2 != last_s2 || t3 != last_t3 || s3 != last_s3 ||
                static_cast<int>(q.use_extra_stages) != last_extra_stages ||
                static_cast<int>(q.water_scene) != last_water) {
                if (q.use_extra_stages) {
                    SDL_GPUTextureSamplerBinding samplers[4] = {
                        {t0, q.sampler0},
                        {t1, q.sampler1},
                        {t2, s2},
                        {t3, s3},
                    };
                    SDL_BindGPUFragmentSamplers(rpass, 0, samplers, 4);
                } else if (presenter->simple_water) {
                    SDL_GPUTextureSamplerBinding samplers[2] = {
                        {t0, q.sampler0},
                        {t1, q.sampler1},
                    };
                    SDL_BindGPUFragmentSamplers(rpass, 0, samplers, 2);
                } else {
                    SDL_GPUTextureSamplerBinding samplers[4] = {
                        {t0, q.sampler0},
                        {t1, q.sampler1},
                        {q.water_scene ? presenter->water_color : presenter->dummy_texture, presenter->filter_sampler},
                        {q.water_scene ? presenter->water_depth : presenter->dummy_texture, presenter->point_sampler}
                    };
                    SDL_BindGPUFragmentSamplers(rpass, 0, samplers, 4);
                }
                last_t0 = t0;
                last_s0 = q.sampler0;
                last_t1 = t1;
                last_s1 = q.sampler1;
                last_t2 = t2;
                last_s2 = s2;
                last_t3 = t3;
                last_s3 = s3;
                last_extra_stages = q.use_extra_stages;
                last_water = q.water_scene;
            }

            const uint64_t constant_key = q.constant_color | (uint64_t{q.constant_alpha} << 32);
            if (constant_key != last_constant_color) {
                const uint32_t color = q.constant_color;
                const float alpha = ((color >> 24u) & 255u) / 255.0f;
                SDL_FColor blend_factor = {
                    q.constant_alpha ? alpha : ((color >> 16u) & 255u) / 255.0f,
                    q.constant_alpha ? alpha : ((color >> 8u) & 255u) / 255.0f,
                    q.constant_alpha ? alpha : (color & 255u) / 255.0f,
                    alpha
                };
                SDL_SetGPUBlendConstants(rpass, blend_factor);
                last_constant_color = constant_key;
            }

            const SDL_GPUViewport &want = q.viewport.w > 0.0f ? q.viewport : viewport;
            if (std::memcmp(&want, &last_viewport, sizeof want) != 0) {
                SDL_SetGPUViewport(rpass, &want);
                last_viewport = want;
            }

            if (q.stencil_ref != last_stencil_ref) {
                SDL_SetGPUStencilReference(rpass, q.stencil_ref);
                last_stencil_ref = q.stencil_ref;
            }

            SDL_DrawGPUIndexedPrimitives(rpass, q.index_count, 1, q.index_offset >> 1u, q.base_vertex, 0);
        }
        SDL_EndGPURenderPass(rpass);
    }

    // Modern water's single-sample depth: the depth-writing draws again, without color.
    SDL_GPUDepthStencilTargetInfo water_info{};
    water_info.texture = presenter->water_depth;
    water_info.load_op = SDL_GPU_LOADOP_LOAD;
    water_info.store_op = SDL_GPU_STOREOP_STORE;
    water_info.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
    water_info.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
    SDL_GPURenderPass *water_pass = seg.water_depth_pending
        ? SDL_BeginGPURenderPass(cmdbuf, nullptr, 0, &water_info) : nullptr;
    if (water_pass) {
        const SDL_GPUViewport full{0.0f, 0.0f, seg.target_w, seg.target_h, 0.0f, 1.0f};
        const SDL_Rect scissor{0, 0, static_cast<int>(seg.target_w), static_cast<int>(seg.target_h)};
        SDL_SetGPUScissor(water_pass, &scissor);
        for (const QueuedDraw &q : seg.draws) {
            if (!q.water_depth_pipeline) continue;
            SDL_BindGPUGraphicsPipeline(water_pass, q.water_depth_pipeline);
            const SDL_GPUBufferBinding vbinding{presenter->draw_vertex_buffer, seg_v_base + q.vertex_offset};
            SDL_BindGPUVertexBuffers(water_pass, 0, &vbinding, 1);
            const SDL_GPUBufferBinding ibinding{presenter->draw_index_buffer, seg_i_base + q.index_offset};
            SDL_BindGPUIndexBuffer(water_pass, &ibinding, SDL_GPU_INDEXELEMENTSIZE_16BIT);
            SDL_PushGPUVertexUniformData(cmdbuf, 0, &seg.uniform_data[q.uniform_offset], q.vs_uniform_size * sizeof(float));
            if (q.program_offset != kNoProgramConstants) {
                SDL_PushGPUVertexUniformData(cmdbuf, 1, &seg.uniform_data[q.program_offset], q.vs_extra_size * sizeof(float));
            }
            SDL_PushGPUFragmentUniformData(cmdbuf, 0, &seg.uniform_data[q.uniform_offset], q.fs_uniform_size * sizeof(float));
            if (q.fs_extra_offset != kNoProgramConstants) {
                SDL_PushGPUFragmentUniformData(cmdbuf, 1, &seg.uniform_data[q.fs_extra_offset], q.fs_extra_size * sizeof(float));
            }
            // Alpha-tested draws still need their textures; the scene slots must not bind water_depth.
            const SDL_GPUTextureSamplerBinding samplers[4] = {
                {q.texture ? q.texture : presenter->dummy_texture, q.sampler0},
                {q.mask_texture ? q.mask_texture : presenter->dummy_texture, q.sampler1},
                {presenter->dummy_texture, presenter->filter_sampler},
                {presenter->dummy_texture, presenter->point_sampler}
            };
            SDL_BindGPUFragmentSamplers(water_pass, 0, samplers, 4);
            SDL_SetGPUViewport(water_pass, q.viewport.w > 0.0f ? &q.viewport : &full);
            SDL_DrawGPUIndexedPrimitives(water_pass, q.index_count, 1, 0, q.base_vertex, 0);
        }
        SDL_EndGPURenderPass(water_pass);
    }

    presenter->draw_vertex_used = seg_v_base + seg_v_bytes;
    presenter->draw_index_used = seg_i_base + seg_i_bytes;

    seg.draws.clear();
    seg.vertex_data.clear();
    seg.index_data.clear();
    seg.uniform_data.clear();
    std::memset(seg.vb_cache, 0, sizeof(seg.vb_cache));
    std::memset(seg.ib_cache, 0, sizeof(seg.ib_cache));
    seg.water_depth_pending = false;
    for (SDL_GPUTexture *tex : retired) {
        if (tex) SDL_ReleaseGPUTexture(presenter->device, tex);
    }
    retired.clear();
    presenter->second_flush_ms += std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - flush_t0).count();
}

void drainRenderThread(RecompD3dPresenter *presenter)
{
#ifdef __ANDROID__
    if (!presenter->render_thread.joinable()) return;
    const auto t0 = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lock(presenter->render_mutex);
    presenter->render_cv.wait(lock, [&]() {
        return presenter->render_queue.empty() && !presenter->render_busy;
    });
    presenter->second_drain_ms += std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
#else
    (void)presenter;
#endif
}

void flushSegment(RecompD3dPresenter *presenter)
{
#ifdef __ANDROID__
    if (presenter->render_thread.joinable()) {
        if (presenter->segment.draws.empty() && presenter->retired_textures.empty()) return;
        AsyncRenderJob job{};
        job.kind = AsyncRenderJob::Kind::Flush;
        job.segment = std::move(presenter->segment);
        job.retired = std::move(presenter->retired_textures);
        presenter->retired_textures.clear();
        {
            std::lock_guard<std::mutex> lock(presenter->render_mutex);
            if (!presenter->render_free_segments.empty()) {
                presenter->segment = std::move(presenter->render_free_segments.back());
                presenter->render_free_segments.pop_back();
            } else {
                presenter->segment = DrawSegment{};
            }
            presenter->render_queue.push_back(std::move(job));
        }
        presenter->render_cv.notify_one();
        return;
    }
#endif
    flushSegmentNow(presenter, presenter->segment, presenter->retired_textures);
}

#ifdef __ANDROID__
void executeClearNow(RecompD3dPresenter *presenter, const AsyncRenderJob &job)
{
    SDL_GPUCommandBuffer *cmdbuf = getCommandBuffer(presenter);
    SDL_GPUColorTargetInfo color_info{};
    color_info.texture = job.clear_color_tex;
    const bool is_main = (job.clear_color_tex == presenter->backbuffer_color);
    color_info.store_op = SDL_GPU_STOREOP_STORE;
    if (is_main) {
        presenter->backbuffer_resolved = false;
    }
    if (job.clear_color) {
        color_info.load_op = SDL_GPU_LOADOP_CLEAR;
        constexpr float b2f = 1.0f / 255.0f;
        color_info.clear_color.r = static_cast<float>((job.color >> 16u) & 0xffu) * b2f;
        color_info.clear_color.g = static_cast<float>((job.color >> 8u) & 0xffu) * b2f;
        color_info.clear_color.b = static_cast<float>(job.color & 0xffu) * b2f;
        color_info.clear_color.a = static_cast<float>((job.color >> 24u) & 0xffu) * b2f;
    } else {
        color_info.load_op = SDL_GPU_LOADOP_LOAD;
    }

    SDL_GPUDepthStencilTargetInfo depth_info{};
    const bool use_depth = (job.clear_depth_tex != nullptr) && (job.clear_depth || job.clear_stencil);
    if (use_depth) {
        depth_info.texture = job.clear_depth_tex;
        depth_info.load_op = job.clear_depth ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        depth_info.store_op = SDL_GPU_STOREOP_STORE;
        depth_info.clear_depth = job.z;
        depth_info.stencil_load_op = job.clear_stencil ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        depth_info.stencil_store_op = SDL_GPU_STOREOP_STORE;
        depth_info.clear_stencil = static_cast<Uint8>(job.stencil);
    }

    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmdbuf, &color_info, 1, use_depth ? &depth_info : nullptr);
    if (pass) SDL_EndGPURenderPass(pass);
}

void executePresentNow(RecompD3dPresenter *presenter, const RecompOverlayText &overlay)
{
    ensureBackbufferResolved(presenter);
    SDL_GPUCommandBuffer *cmdbuf = getCommandBuffer(presenter);
    SDL_GPUTexture *shown = presenter->backbuffer_resolve;
    if (presenter->gamma_enabled) {
        SDL_GPUColorTargetInfo gamma_target{};
        gamma_target.texture = presenter->gamma_target;
        gamma_target.load_op = SDL_GPU_LOADOP_DONT_CARE;
        gamma_target.store_op = SDL_GPU_STOREOP_STORE;
        if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmdbuf, &gamma_target, 1, nullptr)) {
            SDL_BindGPUGraphicsPipeline(pass, presenter->gamma_pipeline);
            const SDL_GPUTextureSamplerBinding pixels{presenter->backbuffer_resolve, presenter->point_sampler};
            SDL_BindGPUFragmentSamplers(pass, 0, &pixels, 1);
            SDL_PushGPUFragmentUniformData(cmdbuf, 0, presenter->gamma_ramp, sizeof presenter->gamma_ramp);
            SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
            SDL_EndGPURenderPass(pass);
            shown = presenter->gamma_target;
        }
    }
    SDL_GPUTexture *swapchain_tex = nullptr;
    Uint32 swap_w = 0, swap_h = 0;
    const auto swap_t0 = std::chrono::steady_clock::now();
    const bool got_swapchain = !presenter->app_backgrounded.load(std::memory_order_acquire) &&
        SDL_WaitAndAcquireGPUSwapchainTexture(
            cmdbuf, presenter->window, &swapchain_tex, &swap_w, &swap_h);
    presenter->second_swap_ms += std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - swap_t0).count();
    if (got_swapchain && swapchain_tex && swap_w > 0 && swap_h > 0) {
        SDL_GPUBlitInfo blit{};
        blit.destination.texture = swapchain_tex;
        const float src_aspect = static_cast<float>(
            presentClientWidth(presenter, mainHeight(presenter))) / mainHeight(presenter);
        const float dst_aspect = static_cast<float>(swap_w) / swap_h;
        int dst_x = 0, dst_y = 0, dst_w = swap_w, dst_h = swap_h;
        if (dst_aspect > src_aspect) {
            dst_w = static_cast<int>(swap_h * src_aspect + 0.5f);
            dst_x = (swap_w - dst_w) / 2;
        } else {
            dst_h = static_cast<int>(swap_w / src_aspect + 0.5f);
            dst_y = (swap_h - dst_h) / 2;
        }
        blit.source.texture = shown;
        blit.source.mip_level = 0u;
        blit.source.w = mainWidth(presenter);
        blit.source.h = mainHeight(presenter);
        blit.destination.x = dst_x;
        blit.destination.y = dst_y;
        blit.destination.w = dst_w;
        blit.destination.h = dst_h;
        blit.load_op = SDL_GPU_LOADOP_CLEAR;
        blit.clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
        blit.filter = SDL_GPU_FILTER_LINEAR;
        SDL_BlitGPUTexture(cmdbuf, &blit);
        recomp_overlay_sdl_gpu_draw(presenter->device, presenter->window, cmdbuf,
            swapchain_tex, swap_w, swap_h, &overlay);
    }

    if (presenter->frontbuffer_copy && presenter->frontbuffer_used) {
        SDL_GPUCopyPass *copypass = SDL_BeginGPUCopyPass(cmdbuf);
        if (copypass) {
            SDL_GPUTextureLocation src_loc{presenter->backbuffer_resolve, 0, 0, 0, 0};
            SDL_GPUTextureLocation dst_loc{presenter->frontbuffer_copy, 0, 0, 0, 0};
            SDL_CopyGPUTextureToTexture(copypass, &src_loc, &dst_loc, mainWidth(presenter), mainHeight(presenter), 1, false);
            SDL_EndGPUCopyPass(copypass);
        }
    }

    const auto sub_t0 = std::chrono::steady_clock::now();
    SDL_SubmitGPUCommandBuffer(cmdbuf);
    presenter->second_submit_ms += std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - sub_t0).count();
    presenter->current_command_buffer = nullptr;
}

void renderThreadMain(RecompD3dPresenter *p)
{
    projecttenshin::host::pin_render_thread_perf_cluster();
    ::setpriority(PRIO_PROCESS, 0, -8);
    const int32_t tid = static_cast<int32_t>(gettid());
    p->render_tid.store(tid, std::memory_order_release);
    __android_log_print(ANDROID_LOG_INFO, "ProjectTenshinPerf",
                        "Async Vulkan render thread started (tid=%d)", tid);
    bool has_pending_clear = false;
    AsyncRenderJob pending_clear{};
    const auto flush_pending_clear = [&]() {
        if (has_pending_clear) {
            executeClearNow(p, pending_clear);
            has_pending_clear = false;
        }
    };
    for (;;) {
        AsyncRenderJob job{};
        {
            std::unique_lock<std::mutex> lock(p->render_mutex);
            p->render_cv.wait(lock, [&]() {
                return p->render_stop || !p->render_queue.empty();
            });
            if (p->render_stop && p->render_queue.empty()) {
                flush_pending_clear();
                p->render_busy = false;
                p->render_cv.notify_all();
                return;
            }
            job = std::move(p->render_queue.front());
            p->render_queue.pop_front();
            p->render_busy = true;
        }

        if (job.kind == AsyncRenderJob::Kind::Clear) {
            if (has_pending_clear &&
                pending_clear.clear_color_tex == job.clear_color_tex &&
                pending_clear.clear_depth_tex == job.clear_depth_tex) {
                if (job.clear_color) {
                    pending_clear.clear_color = true;
                    pending_clear.color = job.color;
                }
                if (job.clear_depth) {
                    pending_clear.clear_depth = true;
                    pending_clear.z = job.z;
                }
                if (job.clear_stencil) {
                    pending_clear.clear_stencil = true;
                    pending_clear.stencil = job.stencil;
                }
            } else {
                flush_pending_clear();
                pending_clear = std::move(job);
                has_pending_clear = true;
            }
        } else if (job.kind == AsyncRenderJob::Kind::CopyBackbuffer) {
            flush_pending_clear();
            ensureBackbufferResolved(p);
            SDL_GPUCommandBuffer *cmdbuf = getCommandBuffer(p);
            SDL_GPUCopyPass *copypass = SDL_BeginGPUCopyPass(cmdbuf);
            if (copypass) {
                SDL_GPUTextureLocation src_loc{p->backbuffer_resolve, 0, 0, 0, 0};
                SDL_GPUTextureLocation dst_loc{job.copy_dst, 0, 0, 0, 0};
                SDL_CopyGPUTextureToTexture(copypass, &src_loc, &dst_loc, mainWidth(p), mainHeight(p), 1, false);
                SDL_EndGPUCopyPass(copypass);
                if (p->copy_mips) SDL_GenerateMipmapsForGPUTexture(cmdbuf, job.copy_dst);
            }
        } else if (job.kind == AsyncRenderJob::Kind::UploadTexture) {
            if (job.upload_dst && !job.upload_data.empty()) {
                SDL_GPUTransferBuffer *tbuf = acquireTexTransfer(
                    p, static_cast<uint32_t>(job.upload_data.size()));
                if (tbuf) {
                    void *map = SDL_MapGPUTransferBuffer(p->device, tbuf, true);
                    if (map) {
                        std::memcpy(map, job.upload_data.data(), job.upload_data.size());
                        SDL_UnmapGPUTransferBuffer(p->device, tbuf);
                        SDL_GPUCommandBuffer *cmdbuf = getCommandBuffer(p);
                        SDL_GPUCopyPass *cpass = SDL_BeginGPUCopyPass(cmdbuf);
                        if (cpass) {
                            if (job.upload_block_bytes > 0u) {
                                uint32_t cur_w = job.upload_w, cur_h = job.upload_h, cur_offset = 0u;
                                for (uint32_t lvl = 0u; lvl < job.upload_levels; ++lvl) {
                                    SDL_GPUTextureTransferInfo src_info{tbuf, cur_offset, 0, 0};
                                    SDL_GPUTextureRegion dst_reg{job.upload_dst, lvl, 0, 0, 0, 0, cur_w, cur_h, 1};
                                    SDL_UploadToGPUTexture(cpass, &src_info, &dst_reg, false);
                                    uint32_t row_pitch = ((cur_w + 3u) / 4u) * job.upload_block_bytes;
                                    cur_offset += row_pitch * ((cur_h + 3u) / 4u);
                                    cur_w = cur_w > 1u ? cur_w / 2u : 1u;
                                    cur_h = cur_h > 1u ? cur_h / 2u : 1u;
                                }
                            } else if (job.upload_decompress_dxt) {
                                uint32_t cur_w = job.upload_w, cur_h = job.upload_h, cur_offset = 0u;
                                for (uint32_t lvl = 0u; lvl < job.upload_levels; ++lvl) {
                                    SDL_GPUTextureTransferInfo src_info{tbuf, cur_offset, cur_w, cur_h};
                                    SDL_GPUTextureRegion dst_reg{job.upload_dst, lvl, 0, 0, 0, 0, cur_w, cur_h, 1};
                                    SDL_UploadToGPUTexture(cpass, &src_info, &dst_reg, false);
                                    cur_offset += cur_w * cur_h * static_cast<uint32_t>(job.upload_bpp);
                                    cur_w = cur_w > 1u ? cur_w / 2u : 1u;
                                    cur_h = cur_h > 1u ? cur_h / 2u : 1u;
                                }
                            } else {
                                SDL_GPUTextureTransferInfo src_info{tbuf, 0, job.upload_w, job.upload_h};
                                SDL_GPUTextureRegion dst_reg{job.upload_dst, 0, 0, 0, 0, 0, job.upload_w, job.upload_h, 1};
                                SDL_UploadToGPUTexture(cpass, &src_info, &dst_reg, false);
                            }
                            SDL_EndGPUCopyPass(cpass);
                            if (job.upload_gen_mips) {
                                SDL_GenerateMipmapsForGPUTexture(cmdbuf, job.upload_dst);
                            }
                        }
                    }
                }
            }
        } else if (job.kind == AsyncRenderJob::Kind::Gamma) {
            p->gamma_enabled = job.gamma_enabled;
            if (job.gamma_enabled && job.gamma_ramp.size() == 256u * 4u) {
                std::memcpy(p->gamma_ramp, job.gamma_ramp.data(), sizeof p->gamma_ramp);
            }
        } else if (job.kind == AsyncRenderJob::Kind::Flush) {
            const bool can_merge_clear = has_pending_clear && !job.segment.draws.empty() &&
                job.segment.target_color == pending_clear.clear_color_tex &&
                ((!pending_clear.clear_depth && !pending_clear.clear_stencil) ||
                 job.segment.target_depth == pending_clear.clear_depth_tex);
            if (can_merge_clear) {
                flushSegmentNow(p, job.segment, job.retired, &pending_clear);
                has_pending_clear = false;
            } else {
                flush_pending_clear();
                flushSegmentNow(p, job.segment, job.retired, nullptr);
            }
        } else if (job.kind == AsyncRenderJob::Kind::Present) {
            flush_pending_clear();
            executePresentNow(p, job.overlay);
        }

        {
            std::lock_guard<std::mutex> lock(p->render_mutex);
            if (job.kind == AsyncRenderJob::Kind::Flush && p->render_free_segments.size() < 4u) {
                job.segment.target_color = nullptr;
                job.segment.target_depth = nullptr;
                p->render_free_segments.push_back(std::move(job.segment));
            }
            if (job.kind == AsyncRenderJob::Kind::Present && p->render_pending_presents > 0u) {
                --p->render_pending_presents;
            }
            p->render_busy = false;
        }
        p->render_cv.notify_all();
    }
}

bool SDLCALL androidLifecycleEventWatch(void *userdata, SDL_Event *event)
{
    auto *p = static_cast<RecompD3dPresenter *>(userdata);
    if (!p || !event) return true;
    if (event->type == SDL_EVENT_WILL_ENTER_BACKGROUND ||
        event->type == SDL_EVENT_DID_ENTER_BACKGROUND) {
        p->app_backgrounded.store(true, std::memory_order_release);
        recomp_audio_output_set_paused(1);
        if (p->render_thread.joinable()) {
            std::unique_lock<std::mutex> lock(p->render_mutex);
            p->render_cv.wait_for(lock, std::chrono::milliseconds(500), [&]() {
                return p->render_queue.empty() && !p->render_busy;
            });
        }
    } else if (event->type == SDL_EVENT_DID_ENTER_FOREGROUND) {
        p->app_backgrounded.store(false, std::memory_order_release);
        recomp_audio_output_set_paused(0);
    }
    return true;
}
#endif

struct MainTextures {
    SDL_GPUTexture *color = nullptr, *depth = nullptr, *resolve = nullptr, *copy = nullptr, *front = nullptr;
    uint32_t copy_levels = 1u;
};

void releaseMainTextures(SDL_GPUDevice *device, MainTextures &t)
{
    if (t.color) SDL_ReleaseGPUTexture(device, t.color);
    if (t.depth) SDL_ReleaseGPUTexture(device, t.depth);
    if (t.resolve && t.resolve != t.color) SDL_ReleaseGPUTexture(device, t.resolve);
    if (t.copy) SDL_ReleaseGPUTexture(device, t.copy);
    if (t.front) SDL_ReleaseGPUTexture(device, t.front);
    t = {};
}

// The main picture's targets at one size; mips keep a guest downsample of an upscaled copy smooth.
bool createMainTextures(SDL_GPUDevice *device, uint32_t main_w, uint32_t main_h,
    SDL_GPUTextureFormat depth_format, SDL_GPUSampleCount sample_count, bool mips, MainTextures &out)
{
    SDL_GPUTextureCreateInfo color_info{};
    color_info.type = SDL_GPU_TEXTURETYPE_2D;
    color_info.format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    color_info.usage = (sample_count == SDL_GPU_SAMPLECOUNT_1)
        ? (SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER)
        : SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    color_info.width = main_w;
    color_info.height = main_h;
    color_info.layer_count_or_depth = 1;
    color_info.num_levels = 1;
    color_info.sample_count = sample_count;
    SDL_GPUTexture *backbuffer_color = SDL_CreateGPUTexture(device, &color_info);

    SDL_GPUTextureCreateInfo depth_info{};
    depth_info.type = SDL_GPU_TEXTURETYPE_2D;
    depth_info.format = depth_format;
    depth_info.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
    depth_info.width = main_w;
    depth_info.height = main_h;
    depth_info.layer_count_or_depth = 1;
    depth_info.num_levels = 1;
    depth_info.sample_count = sample_count;
    SDL_GPUTexture *backbuffer_depth = SDL_CreateGPUTexture(device, &depth_info);

    SDL_GPUTexture *backbuffer_resolve = nullptr;
    if (sample_count == SDL_GPU_SAMPLECOUNT_1) {
        backbuffer_resolve = backbuffer_color;
    } else {
        SDL_GPUTextureCreateInfo resolve_info{};
        resolve_info.type = SDL_GPU_TEXTURETYPE_2D;
        resolve_info.format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
        resolve_info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        resolve_info.width = main_w;
        resolve_info.height = main_h;
        resolve_info.layer_count_or_depth = 1;
        resolve_info.num_levels = 1;
        resolve_info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        backbuffer_resolve = SDL_CreateGPUTexture(device, &resolve_info);
    }

    SDL_GPUTextureCreateInfo copy_info{};
    copy_info.type = SDL_GPU_TEXTURETYPE_2D;
    copy_info.format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    /* An upscaled copy keeps mips on desktop so a guest downsample averages its
       footprint like the Xbox did. On Android TBDR (Adreno), skip the 11-level
       per-frame mipmap blit chain to save 11-22 full-screen render passes/frame. */
#ifdef __ANDROID__
    (void)mips;
    const uint32_t copy_levels = 1u;
#else
    const uint32_t copy_levels = mips ? mipLevels(main_w, main_h) : 1u;
#endif
    copy_info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER |
        (copy_levels > 1u ? SDL_GPU_TEXTUREUSAGE_COLOR_TARGET : 0u);
    copy_info.width = main_w;
    copy_info.height = main_h;
    copy_info.layer_count_or_depth = 1;
    copy_info.num_levels = copy_levels;
    SDL_GPUTexture *backbuffer_copy = SDL_CreateGPUTexture(device, &copy_info);
    SDL_GPUTexture *frontbuffer_copy = SDL_CreateGPUTexture(device, &copy_info);

    out = {backbuffer_color, backbuffer_depth, backbuffer_resolve, backbuffer_copy, frontbuffer_copy, copy_levels};
    if (backbuffer_color && backbuffer_depth && backbuffer_resolve && backbuffer_copy && frontbuffer_copy) return true;
    releaseMainTextures(device, out);
    return false;
}

/* A new shape rebuilds what is sized to the main picture on the same window and
   device. The guest's own targets go too; the reboot that changes the shape draws them anew. */
RecompD3dPresenterError submitShape(RecompD3dPresenter *p, const RecompD3dPresenterShapeCommand &shape)
{
    if (shape.widescreen && (shape.aspect_w == 0u || shape.aspect_h == 0u)) {
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }
    // A failed rebuild left no textures: rebuild even for the shape already stored.
    const bool built = p->backbuffer_color != nullptr;
    if (built && shape.widescreen == p->widescreen &&
        (!shape.widescreen || (shape.aspect_w == p->aspect_w && shape.aspect_h == p->aspect_h))) {
        return RECOMP_D3D_PRESENTER_OK;
    }
    const uint32_t old_w = mainWidth(p), old_h = mainHeight(p);
    p->widescreen = shape.widescreen;
    if (shape.widescreen) {
        p->aspect_w = shape.aspect_w;
        p->aspect_h = shape.aspect_h;
    }
    // Present and draws read the shape live; the textures only follow the main size (fixed at scale 1).
    if (built && mainWidth(p) == old_w && mainHeight(p) == old_h) return RECOMP_D3D_PRESENTER_OK;
    flushSegment(p);
#ifdef __ANDROID__
    SDL_RemoveEventWatch(androidLifecycleEventWatch, p);
    if (p->render_thread.joinable()) {
        drainRenderThread(p);
        {
            std::lock_guard<std::mutex> lock(p->render_mutex);
            p->render_stop = true;
        }
        p->render_cv.notify_all();
        p->render_thread.join();
    }
#endif
    if (p->current_command_buffer) {
        SDL_SubmitGPUCommandBuffer(p->current_command_buffer);
        p->current_command_buffer = nullptr;
    }
    MainTextures old{p->backbuffer_color, p->backbuffer_depth, p->backbuffer_resolve,
        p->backbuffer_copy, p->frontbuffer_copy};
    releaseMainTextures(p->device, old);
    p->backbuffer_color = p->backbuffer_depth = p->backbuffer_resolve = nullptr;
    p->backbuffer_copy = p->frontbuffer_copy = nullptr;
    p->segment.target_color = p->segment.target_depth = nullptr;
    for (SDL_GPUTexture **texture : {&p->present_texture, &p->water_color, &p->water_depth, &p->gamma_target}) {
        if (*texture) SDL_ReleaseGPUTexture(p->device, *texture);
        *texture = nullptr;
    }
    if (p->gamma_pipeline) SDL_ReleaseGPUGraphicsPipeline(p->device, p->gamma_pipeline);
    p->gamma_pipeline = nullptr;  // ensureGammaPass builds it again with its target
    for (auto &rt : p->render_targets) {
        if (rt.texture) SDL_ReleaseGPUTexture(p->device, rt.texture);
    }
    p->render_targets.clear();
    for (auto &dt : p->depth_targets) {
        if (dt.texture) SDL_ReleaseGPUTexture(p->device, dt.texture);
    }
    p->depth_targets.clear();
    p->target_bytes = 0u;
    p->present_texture_failed = false;
    p->water_present = p->water_copy_present = UINT32_MAX;
    p->water_depth_live = false;
    p->frontbuffer_used = false;
    p->backbuffer_resolved = false;

    MainTextures created;
    if (!createMainTextures(p->device, mainWidth(p), mainHeight(p), p->depth_format, p->msaa_samples, p->scale != 1.0f, created)) {
        std::fprintf(stderr, "[presenter] shape change failed: %s\n", SDL_GetError());
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    p->backbuffer_color = created.color;
    p->backbuffer_depth = created.depth;
    p->backbuffer_resolve = created.resolve;
    p->backbuffer_copy = created.copy;
    p->frontbuffer_copy = created.front;
    p->copy_mips = created.copy_levels > 1u;
    // PRESENT draws into gamma_target whenever a ramp is on; only GAMMA would rebuild it.
    if (p->gamma_enabled && !ensureGammaPass(p)) {
        p->gamma_enabled = false;  // PRESENT branches on it alone; show the picture without the ramp
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    std::fprintf(stderr, "[presenter] shape %s resolution=%ux%u\n",
        shape.widescreen ? "wide" : "4:3", mainWidth(p), mainHeight(p));
    return RECOMP_D3D_PRESENTER_OK;
}
} // namespace

// Saves the game's frame as shown (after gamma), without the overlay drawn on
// the window, and submits the command buffer. The download waits for the GPU,
// so only a requested screenshot pays for it.
static void saveScreenshot(RecompD3dPresenter *presenter, SDL_GPUCommandBuffer *cmdbuf, SDL_GPUTexture *frame) {
    const uint32_t w = mainWidth(presenter), h = mainHeight(presenter);
    SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, w * h * 4u, 0};
    SDL_GPUTransferBuffer *buffer = SDL_CreateGPUTransferBuffer(presenter->device, &info);
    if (buffer == nullptr) {
        std::fprintf(stderr, "recomp screenshot: %s\n", SDL_GetError());
        SDL_SubmitGPUCommandBuffer(cmdbuf);
        return;
    }
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(cmdbuf);
    SDL_GPUTextureRegion source{frame, 0, 0, 0, 0, 0, w, h, 1};
    SDL_GPUTextureTransferInfo destination{buffer, 0, w, h};
    SDL_DownloadFromGPUTexture(copy, &source, &destination);
    SDL_EndGPUCopyPass(copy);
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmdbuf);
    bool saved = false;
    if (fence != nullptr) {
        SDL_WaitForGPUFences(presenter->device, true, &fence, 1);
        SDL_ReleaseGPUFence(presenter->device, fence);
        if (void *pixels = SDL_MapGPUTransferBuffer(presenter->device, buffer, false)) {
            recomp_screenshot_save(static_cast<const uint8_t *>(pixels), w, h, w * 4u);
            saved = true;
            SDL_UnmapGPUTransferBuffer(presenter->device, buffer);
        }
    }
    if (!saved) std::fprintf(stderr, "recomp screenshot: %s\n", SDL_GetError());
    SDL_ReleaseGPUTransferBuffer(presenter->device, buffer);
}

extern "C" {

#ifdef __ANDROID__
static SDL_Window *g_android_precreated_window = nullptr;
extern "C" void recomp_d3d_presenter_set_android_window(SDL_Window *win)
{
    g_android_precreated_window = win;
}
#endif

RecompD3dPresenterError recomp_d3d_presenter_create(
    const RecompD3dPresenterConfig *config,
    RecompD3dPresenter **presenter)
{
    if (config == nullptr || presenter == nullptr) {
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }
    if (config->width == 0u || config->height == 0u ||
        config->color_format != RECOMP_D3D_PRESENTER_COLOR_FORMAT_BGRA8_UNORM ||
        config->depth_format != RECOMP_D3D_PRESENTER_DEPTH_FORMAT_D24S8) {
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }
    if (*presenter != nullptr || active_presenter != nullptr) {
        return RECOMP_D3D_PRESENTER_ALREADY_INITIALIZED;
    }

    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "[presenter] SDL init video failed: %s\n", SDL_GetError());
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }

#if defined(_WIN32) || defined(__ANDROID__)
    // SPIR-V alone selects Vulkan; Direct3D 12 would need DXIL and Android uses Vulkan.
    const SDL_GPUShaderFormat formats = SDL_GPU_SHADERFORMAT_SPIRV;
#else
    const SDL_GPUShaderFormat formats = SDL_GPU_SHADERFORMAT_MSL | SDL_GPU_SHADERFORMAT_SPIRV;
#endif
    SDL_GPUDevice *device = SDL_CreateGPUDevice(formats, false, nullptr);
    if (!device) {
        std::fprintf(stderr, "[presenter] SDL create GPU device failed: %s\n", SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }

    float scale = 1.0f;
    if (const char *scale_env = std::getenv("RECOMP_D3D_SCALE")) {
        const float val = static_cast<float>(std::atof(scale_env));
        if (std::isfinite(val) && val >= 1.0f) {
            scale = std::clamp(val, 1.0f, 8.0f);
        }
    }
    /* DOA3 renders 4:3 unless RECOMP_D3D_WIDESCREEN sets the Xbox widescreen flag. */
    unsigned aspect_w = 16u, aspect_h = 9u;
    const bool widescreen = recomp_widescreen(&aspect_w, &aspect_h);

    const uint32_t main_h = static_cast<uint32_t>(config->height * scale + 0.5f);
    // The window shows the display aspect; at scale 1 the main target keeps
    // the guest width, anamorphic when widescreen.
    const uint32_t display_w = widescreen
        ? (main_h * aspect_w + aspect_h - 1u) / aspect_h : (main_h * 4u + 1u) / 3u;
    const uint32_t main_w = scale == 1.0f ? config->width : display_w;

    uint32_t win_w = display_w;
    uint32_t win_h = main_h;
    SDL_DisplayID display = SDL_GetPrimaryDisplay();
    const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(display);
    if (mode && mode->w > 0 && mode->h > 0) {
        uint32_t max_w = static_cast<uint32_t>(mode->w);
        uint32_t max_h = static_cast<uint32_t>(mode->h > 80 ? mode->h - 80 : mode->h);
        if (win_w > max_w || win_h > max_h) {
            float aspect = static_cast<float>(display_w) / main_h;
            if (win_w > max_w) {
                win_w = max_w;
                win_h = static_cast<uint32_t>(win_w / aspect + 0.5f);
            }
            if (win_h > max_h) {
                win_h = max_h;
                win_w = static_cast<uint32_t>(win_h * aspect + 0.5f);
            }
        }
    }

    const bool headless = std::getenv("RECOMP_HEADLESS") != nullptr;
    // Steam sets these in Game Mode and on the Deck, where gamescope would
    // only letterbox a window.
    const auto steam_flag = [](const char *name) {
        const char *value = std::getenv(name);
        return value != nullptr && std::strcmp(value, "1") == 0;
    };
    bool fullscreen = steam_flag("SteamTenfoot") || steam_flag("SteamDeck") ||
                      projecttenshin::vulkan::fullscreen_requested();
#ifdef _WIN32
    // As with Direct3D 11, a scaled window covers the primary screen.
    fullscreen = fullscreen || scale != 1.0f;
#endif
#ifdef __ANDROID__
    SDL_WindowFlags win_flags = SDL_WINDOW_VULKAN | SDL_WINDOW_FULLSCREEN;
    SDL_Window *window = g_android_precreated_window;
    bool claimed = false;
    if (window != nullptr) {
        claimed = SDL_ClaimWindowForGPUDevice(device, window);
    }
    // Fallback if window was not pre-created on SDLThread.
    for (int attempt = 0; !claimed && attempt < 200; ++attempt) {
        SDL_PumpEvents();
        window = SDL_CreateWindow("ReplicantDragoon — Panzer Dragoon Orta", win_w, win_h, win_flags);
        if (window && SDL_ClaimWindowForGPUDevice(device, window)) {
            claimed = true;
            break;
        }
        if (window) {
            SDL_DestroyWindow(window);
            window = nullptr;
        }
        SDL_Delay(20);
    }
    if (!claimed) {
#else
    SDL_WindowFlags win_flags = SDL_WINDOW_RESIZABLE;
    if (headless) {
        win_flags |= SDL_WINDOW_HIDDEN;
    } else if (fullscreen) {
        win_flags |= SDL_WINDOW_FULLSCREEN;
    }

    SDL_Window *window = SDL_CreateWindow(
        "ReplicantDragoon — Panzer Dragoon Orta", win_w, win_h, win_flags);
    if (!window || !SDL_ClaimWindowForGPUDevice(device, window)) {
#endif
        std::fprintf(stderr, "[presenter] SDL create/claim window failed: %s\n", SDL_GetError());
        if (window) SDL_DestroyWindow(window);
        SDL_DestroyGPUDevice(device);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    // Take the focus from the launcher: an unfocused window gets no pad input.
    if (!headless) SDL_RaiseWindow(window);
#ifndef __ANDROID__
    SDL_StartTextInput(window); // netplay menu text
#endif

    SDL_GPUPresentMode present_mode = SDL_GPU_PRESENTMODE_VSYNC;
    const char *unpaced_env = std::getenv("RECOMP_UNPACED");
    if (unpaced_env && std::strcmp(unpaced_env, "1") == 0 &&
        SDL_WindowSupportsGPUPresentMode(device, window, SDL_GPU_PRESENTMODE_IMMEDIATE)) {
        present_mode = SDL_GPU_PRESENTMODE_IMMEDIATE;
    } else if (preferMailbox(immediate_present_setting) &&
               SDL_WindowSupportsGPUPresentMode(device, window, SDL_GPU_PRESENTMODE_MAILBOX)) {
        present_mode = SDL_GPU_PRESENTMODE_MAILBOX;
    }
    SDL_SetGPUSwapchainParameters(
        device, window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, present_mode);
#ifdef __ANDROID__
    SDL_SetGPUAllowedFramesInFlight(device, 3);
#endif

    // Select depth-stencil format. On Qualcomm Adreno (Freedreno/Turnip),
    // D24_UNORM_S8_UINT matches the Xbox NV2A natively and runs on Adreno's
    // UBWC/LRZ tiled fast-path; D32_FLOAT_S8_UINT remains the default elsewhere.
    const auto freedreno = projecttenshin::vulkan::probe_freedreno_environment();
    const auto depth_pref = projecttenshin::vulkan::parse_depth_preference(
        std::getenv("RECOMP_VK_DEPTH_FORMAT"));
    const bool has_d24s8 = SDL_GPUTextureSupportsFormat(
        device, SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT,
        SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET);
    const bool has_d32s8 = SDL_GPUTextureSupportsFormat(
        device, SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT,
        SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET);
    SDL_GPUTextureFormat depth_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT;
#ifdef __ANDROID__
    const bool prefer_mobile_d24 = true;
#else
    const bool prefer_mobile_d24 = freedreno.freedreno_icd_found || freedreno.is_snapdragon;
#endif
    if (depth_pref == projecttenshin::vulkan::DepthPreference::PreferD24S8 && has_d24s8) {
        depth_format = SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT;
    } else if (depth_pref == projecttenshin::vulkan::DepthPreference::Auto &&
               (prefer_mobile_d24 || !has_d32s8) && has_d24s8) {
        depth_format = SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT;
    } else if (!has_d32s8 && has_d24s8) {
        depth_format = SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT;
    }

    const bool a8_supported = SDL_GPUTextureSupportsFormat(
        device, SDL_GPU_TEXTUREFORMAT_A8_UNORM,
        SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    const bool force_sw_dxt = std::getenv("RECOMP_VK_FORCE_SW_DXT") != nullptr &&
                              std::strcmp(std::getenv("RECOMP_VK_FORCE_SW_DXT"), "1") == 0;
    const bool bc1_supported = !force_sw_dxt && SDL_GPUTextureSupportsFormat(
        device, SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM,
        SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    const bool bc2_supported = !force_sw_dxt && SDL_GPUTextureSupportsFormat(
        device, SDL_GPU_TEXTUREFORMAT_BC2_RGBA_UNORM,
        SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    const bool bc3_supported = !force_sw_dxt && SDL_GPUTextureSupportsFormat(
        device, SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM,
        SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    const bool bc7_supported = !force_sw_dxt && SDL_GPUTextureSupportsFormat(
        device, SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM,
        SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    const bool simple_water = projecttenshin::vulkan::simple_water_requested();

    uint32_t msaa_count = 1u;
    SDL_GPUSampleCount sample_count = SDL_GPU_SAMPLECOUNT_1;
    if (const char *msaa_env = std::getenv("RECOMP_D3D_MSAA")) {
        const int requested = std::atoi(msaa_env);
        if (requested >= 8 && SDL_GPUTextureSupportsSampleCount(device, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, SDL_GPU_SAMPLECOUNT_8) &&
                              SDL_GPUTextureSupportsSampleCount(device, depth_format, SDL_GPU_SAMPLECOUNT_8)) {
            msaa_count = 8u;
            sample_count = SDL_GPU_SAMPLECOUNT_8;
        } else if (requested >= 4 && SDL_GPUTextureSupportsSampleCount(device, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, SDL_GPU_SAMPLECOUNT_4) &&
                                     SDL_GPUTextureSupportsSampleCount(device, depth_format, SDL_GPU_SAMPLECOUNT_4)) {
            msaa_count = 4u;
            sample_count = SDL_GPU_SAMPLECOUNT_4;
        } else if (requested >= 2 && SDL_GPUTextureSupportsSampleCount(device, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, SDL_GPU_SAMPLECOUNT_2) &&
                                     SDL_GPUTextureSupportsSampleCount(device, depth_format, SDL_GPU_SAMPLECOUNT_2)) {
            msaa_count = 2u;
            sample_count = SDL_GPU_SAMPLECOUNT_2;
        }
    }

    MainTextures main_textures;
    if (!createMainTextures(device, main_w, main_h, depth_format, sample_count, scale != 1.0f, main_textures)) {
        SDL_ReleaseWindowFromGPUDevice(device, window);
        SDL_DestroyWindow(window);
        SDL_DestroyGPUDevice(device);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    SDL_GPUTexture *backbuffer_color = main_textures.color;
    SDL_GPUTexture *backbuffer_depth = main_textures.depth;
    SDL_GPUTexture *backbuffer_resolve = main_textures.resolve;
    SDL_GPUTexture *backbuffer_copy = main_textures.copy;
    SDL_GPUTexture *frontbuffer_copy = main_textures.front;
    const uint32_t copy_levels = main_textures.copy_levels;

    // Dummy texture (1x1 white)
    SDL_GPUTextureCreateInfo dummy_info{};
    dummy_info.type = SDL_GPU_TEXTURETYPE_2D;
    dummy_info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    dummy_info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    dummy_info.width = 1;
    dummy_info.height = 1;
    dummy_info.layer_count_or_depth = 1;
    dummy_info.num_levels = 1;
    SDL_GPUTexture *dummy_texture = SDL_CreateGPUTexture(device, &dummy_info);
    if (dummy_texture) {
        uint32_t white_pixel = 0xffffffffu;
        SDL_GPUTransferBufferCreateInfo tbuf_info{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, sizeof(white_pixel), 0};
        SDL_GPUTransferBuffer *tbuf = SDL_CreateGPUTransferBuffer(device, &tbuf_info);
        if (tbuf) {
            void *map = SDL_MapGPUTransferBuffer(device, tbuf, false);
            if (map) {
                std::memcpy(map, &white_pixel, sizeof(white_pixel));
                SDL_UnmapGPUTransferBuffer(device, tbuf);
                SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
                SDL_GPUCopyPass *cpass = SDL_BeginGPUCopyPass(cmd);
                if (cpass) {
                    SDL_GPUTextureTransferInfo src{tbuf, 0, 1, 1};
                    SDL_GPUTextureRegion dst{dummy_texture, 0, 0, 0, 0, 0, 1, 1, 1};
                    SDL_UploadToGPUTexture(cpass, &src, &dst, false);
                    SDL_EndGPUCopyPass(cpass);
                }
                SDL_SubmitGPUCommandBuffer(cmd);
            }
            SDL_ReleaseGPUTransferBuffer(device, tbuf);
        }
    }

    // Samplers
    SDL_GPUSamplerCreateInfo sampler_info{};
    sampler_info.min_filter = SDL_GPU_FILTER_LINEAR;
    sampler_info.mag_filter = SDL_GPU_FILTER_LINEAR;
    sampler_info.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    sampler_info.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    sampler_info.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    sampler_info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    sampler_info.max_lod = 1000.0f;  // the zero default would sample only the base mip level
    SDL_GPUSampler *filter_sampler = SDL_CreateGPUSampler(device, &sampler_info);

    sampler_info.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    sampler_info.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    sampler_info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    SDL_GPUSampler *program_mask_sampler = SDL_CreateGPUSampler(device, &sampler_info);

    sampler_info.min_filter = SDL_GPU_FILTER_NEAREST;
    sampler_info.mag_filter = SDL_GPU_FILTER_NEAREST;
    sampler_info.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    sampler_info.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    sampler_info.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    sampler_info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    SDL_GPUSampler *point_sampler = SDL_CreateGPUSampler(device, &sampler_info);

    // Initial dynamic ring buffers
    SDL_GPUBufferCreateInfo vb_info{SDL_GPU_BUFFERUSAGE_VERTEX, kInitialVertexCapacity, 0};
    SDL_GPUBuffer *vb = SDL_CreateGPUBuffer(device, &vb_info);
    SDL_GPUBufferCreateInfo ib_info{SDL_GPU_BUFFERUSAGE_INDEX, kInitialIndexCapacity, 0};
    SDL_GPUBuffer *ib = SDL_CreateGPUBuffer(device, &ib_info);

    SDL_GPUTransferBufferCreateInfo vtb_info{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, kInitialVertexCapacity, 0};
    SDL_GPUTransferBuffer *vtb = SDL_CreateGPUTransferBuffer(device, &vtb_info);
    SDL_GPUTransferBufferCreateInfo itb_info{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, kInitialIndexCapacity, 0};
    SDL_GPUTransferBuffer *itb = SDL_CreateGPUTransferBuffer(device, &itb_info);

    if (!vb || !ib || !vtb || !itb || !dummy_texture ||
        !filter_sampler || !program_mask_sampler || !point_sampler) {
        if (vb) SDL_ReleaseGPUBuffer(device, vb);
        if (ib) SDL_ReleaseGPUBuffer(device, ib);
        if (vtb) SDL_ReleaseGPUTransferBuffer(device, vtb);
        if (itb) SDL_ReleaseGPUTransferBuffer(device, itb);
        if (filter_sampler) SDL_ReleaseGPUSampler(device, filter_sampler);
        if (point_sampler) SDL_ReleaseGPUSampler(device, point_sampler);
        if (program_mask_sampler) SDL_ReleaseGPUSampler(device, program_mask_sampler);
        if (dummy_texture) SDL_ReleaseGPUTexture(device, dummy_texture);
        SDL_ReleaseGPUTexture(device, backbuffer_color);
        SDL_ReleaseGPUTexture(device, backbuffer_depth);
        if (backbuffer_resolve && backbuffer_resolve != backbuffer_color) SDL_ReleaseGPUTexture(device, backbuffer_resolve);
        SDL_ReleaseGPUTexture(device, backbuffer_copy);
        SDL_ReleaseGPUTexture(device, frontbuffer_copy);
        SDL_ReleaseWindowFromGPUDevice(device, window);
        SDL_DestroyWindow(window);
        SDL_DestroyGPUDevice(device);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }

    auto *p = new (std::nothrow) RecompD3dPresenter();
    if (!p) {
        SDL_ReleaseGPUBuffer(device, vb);
        SDL_ReleaseGPUBuffer(device, ib);
        SDL_ReleaseGPUTransferBuffer(device, vtb);
        SDL_ReleaseGPUTransferBuffer(device, itb);
        SDL_ReleaseGPUSampler(device, filter_sampler);
        SDL_ReleaseGPUSampler(device, point_sampler);
        SDL_ReleaseGPUSampler(device, program_mask_sampler);
        if (dummy_texture) SDL_ReleaseGPUTexture(device, dummy_texture);
        SDL_ReleaseGPUTexture(device, backbuffer_color);
        SDL_ReleaseGPUTexture(device, backbuffer_depth);
        if (backbuffer_resolve && backbuffer_resolve != backbuffer_color) SDL_ReleaseGPUTexture(device, backbuffer_resolve);
        SDL_ReleaseGPUTexture(device, backbuffer_copy);
        SDL_ReleaseGPUTexture(device, frontbuffer_copy);
        SDL_ReleaseWindowFromGPUDevice(device, window);
        SDL_DestroyWindow(window);
        SDL_DestroyGPUDevice(device);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
    }

    p->config = *config;
    p->scale = scale;
    p->widescreen = widescreen;
    p->aspect_w = aspect_w;
    p->aspect_h = aspect_h;
    p->use_spirv = (SDL_GetGPUShaderFormats(device) & SDL_GPU_SHADERFORMAT_SPIRV) != 0;
    p->depth_format = depth_format;
    p->a8_supported = a8_supported;
    p->bc1_supported = bc1_supported;
    p->bc2_supported = bc2_supported;
    p->bc3_supported = bc3_supported;
    p->bc7_supported = bc7_supported;
    p->simple_water = simple_water;
    recomp_custom_textures_init(scale);
    p->owner_thread = std::this_thread::get_id();
    const char *performance = std::getenv("RECOMP_PERF_COUNTER");
    p->performance_counter = performance != nullptr && std::strcmp(performance, "1") == 0;
    p->window = window;
    p->device = device;
    p->backbuffer_color = backbuffer_color;
    p->backbuffer_depth = backbuffer_depth;
    p->backbuffer_resolve = backbuffer_resolve;
    p->backbuffer_copy = backbuffer_copy;
    p->frontbuffer_copy = frontbuffer_copy;
    p->copy_mips = copy_levels > 1u;
    p->dummy_texture = dummy_texture;
    p->msaa_count = msaa_count;
    p->msaa_samples = sample_count;
    p->filter_sampler = filter_sampler;
    p->point_sampler = point_sampler;
    p->program_mask_sampler = program_mask_sampler;
    p->draw_vertex_buffer = vb;
    p->draw_index_buffer = ib;
    p->draw_vertex_transfer = vtb;
    p->draw_index_transfer = itb;

    std::fprintf(stderr,
        "[presenter] initialized driver=%s scale=%.2f resolution=%ux%u window=%ux%u widescreen=%d msaa=%ux depth=%s a8=%d bc=%d%d%d%d water=%s freedreno=%d custom_tex=%u(%s,aniso=%.0fx)\n",
        SDL_GetGPUDeviceDriver(device), scale, main_w, main_h, win_w, win_h, widescreen ? 1 : 0, msaa_count,
        depth_format == SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT ? "d24s8" : "d32s8",
        a8_supported ? 1 : 0, bc1_supported ? 1 : 0, bc2_supported ? 1 : 0, bc3_supported ? 1 : 0, bc7_supported ? 1 : 0,
        simple_water ? "simple" : "modern",
        freedreno.freedreno_icd_found ? 1 : 0,
        recomp_custom_textures_indexed_count(),
        recomp_custom_textures_active_tier(),
        recomp_custom_textures_anisotropy());

    // Precompile all missing shaders (skipping already cached SPIR-V) and warm
    // Vulkan pipelines in parallel BEFORE starting gameplay so 60 FPS is never
    // interrupted by mid-stage shader/pipeline compilation stalls.
    precompileAllBeforeBoot(p, headless);

#ifdef __ANDROID__
    SDL_AddEventWatch(androidLifecycleEventWatch, p);
    try {
        p->render_thread = std::thread(renderThreadMain, p);
        for (int i = 0; i < 50 && p->render_tid.load(std::memory_order_acquire) == 0; ++i) {
            SDL_Delay(1);
        }
    } catch (const std::system_error &) {
    }
    p->adpf.init(static_cast<int32_t>(gettid()), p->render_tid.load(std::memory_order_acquire));
#endif

    active_presenter = p;
    *presenter = p;
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError recomp_d3d_presenter_submit(
    RecompD3dPresenter *presenter,
    const RecompD3dPresenterCommand *command)
{
    if (presenter == nullptr || presenter != active_presenter) {
        return RECOMP_D3D_PRESENTER_NOT_INITIALIZED;
    }
    if (std::this_thread::get_id() != presenter->owner_thread) {
        return RECOMP_D3D_PRESENTER_WRONG_THREAD;
    }
    // Events are pumped once per present; pumping per draw costs a syscall
    // round trip on X11/Wayland for each of the game's ~1500 draws a frame.
    if (presenter->close_requested) {
        return RECOMP_D3D_PRESENTER_CLOSED;
    }
    if (command == nullptr) {
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }

    switch (command->type) {
    case RECOMP_D3D_PRESENTER_COMMAND_CLEAR: {
        const auto &clear = command->data.clear;
        if (clear.clear_depth && (!std::isfinite(clear.z) || clear.z < 0.0f || clear.z > 1.0f)) {
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }

        flushSegment(presenter);

        SDL_GPUTexture *target_color = presenter->backbuffer_color;
        uint32_t color_w = mainWidth(presenter);
        uint32_t color_h = mainHeight(presenter);

        if (clear.target.offscreen) {
            color_w = clear.target.color.width;
            color_h = clear.target.color.height;
            RenderTargetEntry *rt = nullptr;
            const RecompD3dPresenterError error = findOrCreateRenderTarget(presenter, clear.target.color, rt);
            if (error != RECOMP_D3D_PRESENTER_OK) return error;
            target_color = rt->texture;
        }
        SDL_GPUTexture *target_depth = lookupDepthTarget(presenter, clear.target);

#ifdef __ANDROID__
        if (presenter->render_thread.joinable()) {
            AsyncRenderJob job{};
            job.kind = AsyncRenderJob::Kind::Clear;
            job.clear_color_tex = target_color;
            job.clear_depth_tex = target_depth;
            job.clear_color = clear.clear_color;
            job.clear_depth = clear.clear_depth;
            job.clear_stencil = clear.clear_stencil;
            job.color = clear.color;
            job.z = clear.z;
            job.stencil = clear.stencil;
            {
                std::lock_guard<std::mutex> lock(presenter->render_mutex);
                presenter->render_queue.push_back(std::move(job));
            }
            presenter->render_cv.notify_one();
            return RECOMP_D3D_PRESENTER_OK;
        }
#endif

        SDL_GPUCommandBuffer *cmdbuf = getCommandBuffer(presenter);
        SDL_GPUColorTargetInfo color_info{};
        color_info.texture = target_color;
        const bool is_main = (target_color == presenter->backbuffer_color);
        color_info.store_op = SDL_GPU_STOREOP_STORE;
        if (is_main) {
            presenter->backbuffer_resolved = false;
        }
        if (clear.clear_color) {
            color_info.load_op = SDL_GPU_LOADOP_CLEAR;
            constexpr float b2f = 1.0f / 255.0f;
            color_info.clear_color.r = static_cast<float>((clear.color >> 16u) & 0xffu) * b2f;
            color_info.clear_color.g = static_cast<float>((clear.color >> 8u) & 0xffu) * b2f;
            color_info.clear_color.b = static_cast<float>(clear.color & 0xffu) * b2f;
            color_info.clear_color.a = static_cast<float>((clear.color >> 24u) & 0xffu) * b2f;
        } else {
            color_info.load_op = SDL_GPU_LOADOP_LOAD;
        }

        SDL_GPUDepthStencilTargetInfo depth_info{};
        const bool use_depth = (target_depth != nullptr) && (clear.clear_depth || clear.clear_stencil);
        if (use_depth) {
            depth_info.texture = target_depth;
            depth_info.load_op = clear.clear_depth ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
            depth_info.store_op = SDL_GPU_STOREOP_STORE;
            depth_info.clear_depth = clear.z;
            depth_info.stencil_load_op = clear.clear_stencil ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
            depth_info.stencil_store_op = SDL_GPU_STOREOP_STORE;
            depth_info.clear_stencil = static_cast<Uint8>(clear.stencil);
        }

        SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmdbuf, &color_info, 1, use_depth ? &depth_info : nullptr);
        if (pass) SDL_EndGPURenderPass(pass);
        // Modern water's single-sample depth follows the main depth's clears.
        if (is_main && target_depth == presenter->backbuffer_depth && clear.clear_depth) {
            presenter->water_depth_live = waterDepthWanted(presenter) && ensureWaterTargets(presenter);
            SDL_GPUDepthStencilTargetInfo water_info{};
            water_info.texture = presenter->water_depth;
            water_info.clear_depth = clear.z;
            water_info.load_op = SDL_GPU_LOADOP_CLEAR;
            water_info.store_op = SDL_GPU_STOREOP_STORE;
            water_info.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
            water_info.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
            SDL_GPURenderPass *water_pass = presenter->water_depth_live
                ? SDL_BeginGPURenderPass(cmdbuf, nullptr, 0, &water_info) : nullptr;
            if (water_pass) SDL_EndGPURenderPass(water_pass);
        }
        return RECOMP_D3D_PRESENTER_OK;
    }

    case RECOMP_D3D_PRESENTER_COMMAND_PRESENT: {
        const auto &present = command->data.present;
        if (present.effective_flags != 5u || present.swap_counter == 0u) {
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }

#ifdef __ANDROID__
        if (presenter->render_thread.joinable()) {
            pumpEvents(presenter);
            while (presenter->app_backgrounded.load(std::memory_order_acquire) &&
                   !presenter->close_requested) {
                drainRenderThread(presenter);
                SDL_Delay(16);
                pumpEvents(presenter);
            }
            if (presenter->close_requested) {
                return RECOMP_D3D_PRESENTER_CLOSED;
            }
            flushSegment(presenter);
            {
                // Allow up to 3 frames in flight (matching SDL_SetGPUAllowedFramesInFlight(3))
                // so multi-segment frames (Snow / DoF) do not stall the guest thread at Present.
                const auto wait_t0 = std::chrono::steady_clock::now();
                std::unique_lock<std::mutex> lock(presenter->render_mutex);
                presenter->render_cv.wait(lock, [&]() {
                    return presenter->render_pending_presents < 3u;
                });
                presenter->second_wait_ms += std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - wait_t0).count();
                AsyncRenderJob job{};
                job.kind = AsyncRenderJob::Kind::Present;
                recomp_overlay_take(&job.overlay);
                presenter->render_queue.push_back(std::move(job));
                ++presenter->render_pending_presents;
            }
            presenter->render_cv.notify_one();
            ++presenter->present_count;
            presenter->water_depth_live = false;
            presenter->adpf.onPresent();
            reportPerformance(presenter);
            return RECOMP_D3D_PRESENTER_OK;
        }
#endif

        flushSegment(presenter);
        ensureBackbufferResolved(presenter);

        pumpEvents(presenter);
        if (presenter->close_requested) {
            return RECOMP_D3D_PRESENTER_CLOSED;
        }

        SDL_GPUCommandBuffer *cmdbuf = getCommandBuffer(presenter);
        SDL_GPUTexture *shown = presenter->backbuffer_resolve;
        if (presenter->gamma_enabled) {
            SDL_GPUColorTargetInfo gamma_target{};
            gamma_target.texture = presenter->gamma_target;
            gamma_target.load_op = SDL_GPU_LOADOP_DONT_CARE;
            gamma_target.store_op = SDL_GPU_STOREOP_STORE;
            if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmdbuf, &gamma_target, 1, nullptr)) {
                SDL_BindGPUGraphicsPipeline(pass, presenter->gamma_pipeline);
                const SDL_GPUTextureSamplerBinding pixels{presenter->backbuffer_resolve, presenter->point_sampler};
                SDL_BindGPUFragmentSamplers(pass, 0, &pixels, 1);
                SDL_PushGPUFragmentUniformData(cmdbuf, 0, presenter->gamma_ramp, sizeof presenter->gamma_ramp);
                SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
                SDL_EndGPURenderPass(pass);
                shown = presenter->gamma_target;
            }
        }
        SDL_GPUTexture *swapchain_tex = nullptr;
        Uint32 swap_w = 0, swap_h = 0;
        const auto swap_t0 = std::chrono::steady_clock::now();
        const bool got_swapchain = SDL_WaitAndAcquireGPUSwapchainTexture(
                cmdbuf, presenter->window, &swapchain_tex, &swap_w, &swap_h);
        presenter->second_swap_ms += std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - swap_t0).count();
        if (got_swapchain) {
            if (swapchain_tex && swap_w > 0 && swap_h > 0) {
                SDL_GPUBlitInfo blit{};
                blit.destination.texture = swapchain_tex;

                const float src_aspect = static_cast<float>(
                    presentClientWidth(presenter, mainHeight(presenter))) / mainHeight(presenter);
                const float dst_aspect = static_cast<float>(swap_w) / swap_h;
                int dst_x = 0, dst_y = 0, dst_w = swap_w, dst_h = swap_h;
                if (dst_aspect > src_aspect) {
                    dst_w = static_cast<int>(swap_h * src_aspect + 0.5f);
                    dst_x = (swap_w - dst_w) / 2;
                } else {
                    dst_h = static_cast<int>(swap_w / src_aspect + 0.5f);
                    dst_y = (swap_h - dst_h) / 2;
                }

                /* A picture well above the window's size blits from the mip
                   that matches it, built from a copy of what is shown. */
                SDL_GPUTexture *source = shown;
                uint32_t source_w = mainWidth(presenter), source_h = mainHeight(presenter);
                uint32_t mip = presentMipLevel(source_w, source_h,
                    static_cast<uint32_t>(dst_w), static_cast<uint32_t>(dst_h));
                SDL_GPUCopyPass *mip_pass = mip != 0u && ensurePresentTexture(presenter)
                    ? SDL_BeginGPUCopyPass(cmdbuf) : nullptr;
                if (mip_pass != nullptr) {
                    const SDL_GPUTextureLocation from{shown, 0, 0, 0, 0, 0};
                    const SDL_GPUTextureLocation to{presenter->present_texture, 0, 0, 0, 0, 0};
                    SDL_CopyGPUTextureToTexture(mip_pass, &from, &to, source_w, source_h, 1, false);
                    SDL_EndGPUCopyPass(mip_pass);
                    SDL_GenerateMipmapsForGPUTexture(cmdbuf, presenter->present_texture);
                    source = presenter->present_texture;
                    source_w = (std::max)(source_w >> mip, 1u);
                    source_h = (std::max)(source_h >> mip, 1u);
                } else {
                    mip = 0u;
                }
                blit.source.texture = source;
                blit.source.mip_level = mip;
                blit.source.w = source_w;
                blit.source.h = source_h;
                blit.destination.x = dst_x;
                blit.destination.y = dst_y;
                blit.destination.w = dst_w;
                blit.destination.h = dst_h;
                blit.load_op = SDL_GPU_LOADOP_CLEAR;
                blit.clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
                blit.filter = SDL_GPU_FILTER_LINEAR;
                SDL_BlitGPUTexture(cmdbuf, &blit);
                // The runtime's overlay text goes on the window, not the
                // game's back buffer, which the game reads back as its front
                // buffer.
                RecompOverlayText overlay;
                recomp_overlay_take(&overlay);
                recomp_overlay_sdl_gpu_draw(presenter->device, presenter->window, cmdbuf,
                    swapchain_tex, swap_w, swap_h, &overlay);
            }
        }

        if (presenter->frontbuffer_copy && presenter->frontbuffer_used) {
            SDL_GPUCopyPass *copypass = SDL_BeginGPUCopyPass(cmdbuf);
            if (copypass) {
                SDL_GPUTextureLocation src_loc{presenter->backbuffer_resolve, 0, 0, 0, 0};
                SDL_GPUTextureLocation dst_loc{presenter->frontbuffer_copy, 0, 0, 0, 0};
                SDL_CopyGPUTextureToTexture(copypass, &src_loc, &dst_loc, mainWidth(presenter), mainHeight(presenter), 1, false);
                SDL_EndGPUCopyPass(copypass);
                if (presenter->copy_mips) SDL_GenerateMipmapsForGPUTexture(cmdbuf, presenter->frontbuffer_copy);
            }
        }

        char burst_path[1024];
        const char *dump_path = frameDumpPath(presenter, presenter->present_count + 1u, burst_path);
        SDL_GPUTransferBuffer *dump = nullptr;
        const uint32_t dump_w = mainWidth(presenter), dump_h = mainHeight(presenter);
        if (dump_path != nullptr) {
            SDL_GPUTransferBufferCreateInfo info{};
            info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
            info.size = dump_w * dump_h * 4u;
            dump = SDL_CreateGPUTransferBuffer(presenter->device, &info);
            SDL_GPUCopyPass *copypass = dump ? SDL_BeginGPUCopyPass(cmdbuf) : nullptr;
            if (copypass) {
                SDL_GPUTextureRegion region{};
                region.texture = presenter->backbuffer_resolve;
                region.w = dump_w;
                region.h = dump_h;
                region.d = 1;
                SDL_GPUTextureTransferInfo destination{};
                destination.transfer_buffer = dump;
                SDL_DownloadFromGPUTexture(copypass, &region, &destination);
                SDL_EndGPUCopyPass(copypass);
            }
        }
        if (dump != nullptr) {
            SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmdbuf);
            if (fence) {
                SDL_WaitForGPUFences(presenter->device, true, &fence, 1);
                SDL_ReleaseGPUFence(presenter->device, fence);
                if (const auto *pixels = static_cast<const uint8_t *>(
                        SDL_MapGPUTransferBuffer(presenter->device, dump, false))) {
                    writeBmp(dump_path, pixels, dump_w, dump_h);
                    SDL_UnmapGPUTransferBuffer(presenter->device, dump);
                    std::fprintf(stderr, "recomp d3d presenter: frame dump path=%s size=%ux%u present=%u\n",
                        dump_path, dump_w, dump_h, presenter->present_count + 1u);
                }
            }
            SDL_ReleaseGPUTransferBuffer(presenter->device, dump);
        } else if (recomp_screenshot_take_request()) {
            saveScreenshot(presenter, cmdbuf, shown);
        } else {
            const auto sub_t0 = std::chrono::steady_clock::now();
            SDL_SubmitGPUCommandBuffer(cmdbuf);
            presenter->second_submit_ms += std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - sub_t0).count();
        }
        presenter->current_command_buffer = nullptr;
        ++presenter->present_count;
        presenter->water_depth_live = false;

#ifdef __ANDROID__
        presenter->adpf.onPresent();
        reportPerformance(presenter);
#else
        if (presenter->performance_counter) reportPerformance(presenter);
#endif

        return RECOMP_D3D_PRESENTER_OK;
    }

    case RECOMP_D3D_PRESENTER_COMMAND_DRAW: {
        const auto draw_t0 = std::chrono::steady_clock::now();
        const auto &draw = command->data.draw;
        if (draw.vertex_bytes == nullptr || draw.index_bytes == nullptr ||
            draw.vertex_stride == 0u || draw.vertex_count == 0u ||
            draw.index_count == 0u ||
            static_cast<unsigned>(draw.cull_mode) > RECOMP_D3D_CULL_COUNTER_CLOCKWISE) {
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }

        RecompD3dVertexLayout layout{};
        if (draw.has_program_attrs) {
            layout.stride = draw.vertex_stride;
            layout.normal_offset = RECOMP_D3D_FVF_ABSENT;
            layout.diffuse_offset = RECOMP_D3D_FVF_ABSENT;
            layout.specular_offset = RECOMP_D3D_FVF_ABSENT;
            layout.texcoord_offset = RECOMP_D3D_FVF_ABSENT;
            if (!draw.program_count ||
                (draw.primitive_type == 2u && (draw.index_count < 2u || draw.index_count % 2u != 0u))) {
                return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
            }
        } else if (!recomp_d3d_fvf_layout(draw.fvf, &layout) ||
            layout.stride > draw.vertex_stride ||
            (!layout.pretransformed && !draw.has_transform && !draw.program_count) ||
            (draw.directional.enabled && !draw.program_count && draw.directional.count > 8u) ||
            (draw.primitive_type == 2u && (draw.index_count < 2u || draw.index_count % 2u != 0u))) {
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }

        // Determine destination target
        SDL_GPUTexture *target_color = presenter->backbuffer_color;
        uint32_t color_w = mainWidth(presenter);
        uint32_t color_h = mainHeight(presenter);

        if (draw.target.offscreen) {
            color_w = draw.target.color.width;
            color_h = draw.target.color.height;
            RenderTargetEntry *rt = nullptr;
            const RecompD3dPresenterError error = findOrCreateRenderTarget(presenter, draw.target.color, rt);
            if (error != RECOMP_D3D_PRESENTER_OK) return error;
            target_color = rt->texture;
        }

        SDL_GPUTexture *target_depth = lookupDepthTarget(presenter, draw.target);
        float target_w = static_cast<float>(color_w);
        float target_h = static_cast<float>(color_h);

        if (draw.has_texture && !draw.texture_is_backbuffer) {
            const RenderTargetEntry *sampled = findRenderTarget(presenter, draw.texture);
            if (sampled && sampled->texture == target_color) {
                std::fprintf(stderr, "recomp d3d presenter: cannot sample active render target data=0x%08X\n",
                    draw.texture.data);
                return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
            }
        }

        // A target switch or a frame-buffer read flushes the active segment.
        if (presenter->segment.target_color != target_color ||
            presenter->segment.target_depth != target_depth ||
            (draw.has_texture && draw.texture_is_backbuffer)) {
            flushSegment(presenter);
        }

        presenter->segment.target_color = target_color;
        presenter->segment.target_depth = target_depth;
        presenter->segment.target_w = target_w;
        presenter->segment.target_h = target_h;

        /* Modern water reads the scene drawn before it: the queued draws and
           their depth pass are recorded first, and the color is copied once
           per frame. */
        const bool water = !presenter->simple_water && draw.water.enabled && !layout.pretransformed && !draw.program_count;
        const bool water_scene = water && presenter->water_depth_live &&
            target_color == presenter->backbuffer_color && target_depth == presenter->backbuffer_depth;
        if (water) presenter->water_present = presenter->present_count;
        if (water_scene && (presenter->segment.water_depth_pending ||
                presenter->water_copy_present != presenter->present_count)) {
            flushSegment(presenter);
        }
        if (water_scene && presenter->water_copy_present != presenter->present_count) {
            presenter->water_copy_present = presenter->present_count;
            ensureBackbufferResolved(presenter);
            if (SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(getCommandBuffer(presenter))) {
                const SDL_GPUTextureLocation from{presenter->backbuffer_resolve, 0, 0, 0, 0};
                const SDL_GPUTextureLocation to{presenter->water_color, 0, 0, 0, 0};
                SDL_CopyGPUTextureToTexture(copy, &from, &to, mainWidth(presenter), mainHeight(presenter), 1, false);
                SDL_EndGPUCopyPass(copy);
            }
        }

        // Prepare textures
        const bool use_extra_stages = draw.pixel_shader.enabled || draw.has_fixed_stages;
        SDL_GPUTexture *texture = draw.has_texture ? prepareTexture(presenter, draw) : nullptr;
        SDL_GPUTexture *mask_texture = nullptr;
        SDL_GPUTexture *stage2_texture = nullptr;
        SDL_GPUTexture *stage3_texture = nullptr;

        if (draw.has_alpha_mask) {
            TextureView mask_view{};
            mask_view.desc = &draw.alpha_mask;
            mask_view.texture_bytes = draw.alpha_mask_bytes;
            mask_view.texture_byte_count = draw.alpha_mask_byte_count;
            mask_view.palette_bytes = draw.alpha_mask_palette;
            mask_view.palette_byte_count = draw.alpha_mask_palette_byte_count;
            mask_texture = prepareTextureView(presenter, mask_view);
        } else if (draw.has_reflection || draw.program_alpha_mask) {
            TextureView refl_view{};
            refl_view.desc = &draw.reflection_texture;
            refl_view.texture_bytes = draw.reflection_bytes;
            refl_view.texture_byte_count = draw.reflection_byte_count;
            mask_texture = prepareTextureView(presenter, refl_view);
        } else if (draw.stage1_alpha) {
            TextureView mask_view{};
            mask_view.desc = &draw.alpha_mask;
            mask_view.texture_bytes = draw.alpha_mask_bytes;
            mask_view.texture_byte_count = draw.alpha_mask_byte_count;
            mask_texture = prepareTextureView(presenter, mask_view);
        } else if (use_extra_stages) {
            const auto prep_stage = [&](uint32_t idx) -> SDL_GPUTexture * {
                const auto &st = draw.extra_textures[idx];
                if (!st.has_texture) return nullptr;
                TextureView st_view{};
                st_view.desc = &st.texture;
                st_view.texture_bytes = st.texture_bytes;
                st_view.texture_byte_count = st.texture_byte_count;
                st_view.palette_bytes = st.palette_bytes;
                st_view.palette_byte_count = st.palette_byte_count;
                SDL_GPUTexture *tex = prepareTextureView(presenter, st_view);
                return (tex == target_color || tex == target_depth) ? nullptr : tex;
            };
            mask_texture = prep_stage(0u);
            stage2_texture = prep_stage(1u);
            stage3_texture = prep_stage(2u);
        }

        // Append vertex data (deduplicating identical static meshes within this segment)
        auto &vdata = presenter->segment.vertex_data;
        const uint32_t v_size = draw.vertex_stride * draw.vertex_count;
        uint32_t v_offset = static_cast<uint32_t>(vdata.size());
        bool reused_vb = false;
        const uint32_t v_prev_size = static_cast<uint32_t>(vdata.size());
        if (v_size >= 512u) {
            const uint32_t vslot = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(draw.vertex_bytes) >> 4u) ^ (v_size >> 4u)) & 63u;
            const auto &ve = presenter->segment.vb_cache[vslot];
            if (ve.src == draw.vertex_bytes && ve.size == v_size &&
                ve.offset + v_size <= vdata.size() &&
                std::memcmp(vdata.data() + ve.offset, draw.vertex_bytes, v_size) == 0) {
                v_offset = ve.offset;
                reused_vb = true;
            }
        }
        if (!reused_vb) {
            if (v_offset % 16u != 0u) {
                v_offset = (v_offset + 15u) & ~15u;
            }
            vdata.resize(v_offset + v_size);
            std::memcpy(vdata.data() + v_offset, draw.vertex_bytes, v_size);
            if (v_size >= 512u) {
                const uint32_t vslot = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(draw.vertex_bytes) >> 4u) ^ (v_size >> 4u)) & 63u;
                presenter->segment.vb_cache[vslot] = {draw.vertex_bytes, v_size, v_offset};
            }
        }

        // Append index data (deduplicating identical index slices within this segment)
        auto &idata = presenter->segment.index_data;
        const uint32_t i_prev_size = static_cast<uint32_t>(idata.size());
        uint32_t i_offset = i_prev_size;
        uint32_t queued_index_count = draw.index_count;
        bool reused_ib = false;
        if (draw.primitive_type == RECOMP_D3D_PT_TRIANGLEFAN) {
            if (i_offset % 16u != 0u) {
                i_offset = (i_offset + 15u) & ~15u;
            }
            const auto *src_idx = static_cast<const uint16_t *>(draw.index_bytes);
            queued_index_count = draw.triangle_count * 3u;
            const uint32_t fan_bytes = queued_index_count * sizeof(uint16_t);
            idata.resize(i_offset + fan_bytes);
            auto *dst_idx = reinterpret_cast<uint16_t *>(idata.data() + i_offset);
            for (uint32_t t = 0u; t < draw.triangle_count; ++t) {
                dst_idx[t * 3u + 0u] = src_idx[0];
                dst_idx[t * 3u + 1u] = src_idx[t + 1u];
                dst_idx[t * 3u + 2u] = src_idx[t + 2u];
            }
        } else {
            const uint32_t raw_i_size = draw.index_count * sizeof(uint16_t);
            if (raw_i_size >= 256u) {
                const uint32_t islot = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(draw.index_bytes) >> 4u) ^ (raw_i_size >> 3u)) & 63u;
                const auto &ie = presenter->segment.ib_cache[islot];
                if (ie.src == draw.index_bytes && ie.size == raw_i_size &&
                    ie.offset + raw_i_size <= idata.size() &&
                    std::memcmp(idata.data() + ie.offset, draw.index_bytes, raw_i_size) == 0) {
                    i_offset = ie.offset;
                    reused_ib = true;
                }
            }
            if (!reused_ib) {
                if (i_offset % 16u != 0u) {
                    i_offset = (i_offset + 15u) & ~15u;
                }
                idata.resize(i_offset + raw_i_size);
                std::memcpy(idata.data() + i_offset, draw.index_bytes, raw_i_size);
                if (raw_i_size >= 256u) {
                    const uint32_t islot = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(draw.index_bytes) >> 4u) ^ (raw_i_size >> 3u)) & 63u;
                    presenter->segment.ib_cache[islot] = {draw.index_bytes, raw_i_size, i_offset};
                }
            }
        }
        const uint32_t i_size = queued_index_count * sizeof(uint16_t);

        const bool is_main = (target_color == presenter->backbuffer_color);
        const bool use_msaa = is_main && (presenter->msaa_samples != SDL_GPU_SAMPLECOUNT_1);
        const SDL_GPUSampleCount pass_samples = use_msaa ? presenter->msaa_samples : SDL_GPU_SAMPLECOUNT_1;
        const SDL_GPUTextureFormat color_fmt = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
        const bool use_depth = (target_depth != nullptr);
        const SDL_GPUTextureFormat depth_fmt = use_depth ? presenter->depth_format : SDL_GPU_TEXTUREFORMAT_INVALID;

        // As in the D3D11 presenter, a draw whose shader or pipeline failed is declined.
        SDL_GPUGraphicsPipeline *pipeline = getOrCreatePipeline(presenter, draw, layout, color_fmt, depth_fmt, pass_samples);
        if (!pipeline) {
            if (!reused_vb) vdata.resize(v_prev_size);
            if (!reused_ib) idata.resize(i_prev_size);
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
        SDL_GPUGraphicsPipeline *water_depth_pipeline = nullptr;
        /* As in the D3D11 copy, the depth stops at the frame's first water
           draw, so later creek tiles do not see the water as their bed. */
        if (presenter->water_depth_live && draw.depth.depth_write_enable &&
            presenter->water_copy_present != presenter->present_count &&
            target_color == presenter->backbuffer_color && target_depth == presenter->backbuffer_depth) {
            RecompD3dPresenterDrawCommand depth_only = draw;
            depth_only.depth.stencil_enable = false;
            depth_only.blend.blend_enable = false;
            water_depth_pipeline = getOrCreatePipeline(presenter, depth_only, layout,
                SDL_GPU_TEXTUREFORMAT_INVALID, SDL_GPU_TEXTUREFORMAT_D32_FLOAT, SDL_GPU_SAMPLECOUNT_1);
        }

        SDL_GPUSampler *s0 = (draw.has_texture && draw.texture.depth)
            ? presenter->point_sampler
            : ((draw.four_tap_filter || draw.has_alpha_mask ||
                (draw.program_count && !draw.has_program_attrs && (!draw.address_u || !draw.address_v)))
                ? presenter->filter_sampler
                : lookupDrawSampler(presenter, draw.address_u, draw.address_v,
                                    draw.mag_filter, draw.min_filter, draw.mip_filter));
        // Like D3D11, the reflection environment map uses the draw's own sampler. GLSL binds
        // one sampler per texture, so slot 1 carries it.
        SDL_GPUSampler *s1 = (draw.program_alpha_mask || draw.stage1_alpha) ? presenter->program_mask_sampler
            : (draw.has_reflection && !draw.has_alpha_mask) ? s0
            : (use_extra_stages && draw.extra_textures[0].has_texture)
                ? (draw.extra_textures[0].texture.depth ? presenter->point_sampler
                   : lookupDrawSampler(presenter, draw.extra_textures[0].address_u, draw.extra_textures[0].address_v,
                                       draw.extra_textures[0].mag_filter, draw.extra_textures[0].min_filter, draw.extra_textures[0].mip_filter))
            : presenter->filter_sampler;
        SDL_GPUSampler *s2 = (use_extra_stages && draw.extra_textures[1].has_texture)
            ? (draw.extra_textures[1].texture.depth ? presenter->point_sampler
               : lookupDrawSampler(presenter, draw.extra_textures[1].address_u, draw.extra_textures[1].address_v,
                                   draw.extra_textures[1].mag_filter, draw.extra_textures[1].min_filter, draw.extra_textures[1].mip_filter))
            : presenter->filter_sampler;
        SDL_GPUSampler *s3 = (use_extra_stages && draw.extra_textures[2].has_texture)
            ? (draw.extra_textures[2].texture.depth ? presenter->point_sampler
               : lookupDrawSampler(presenter, draw.extra_textures[2].address_u, draw.extra_textures[2].address_v,
                                   draw.extra_textures[2].mag_filter, draw.extra_textures[2].min_filter, draw.extra_textures[2].mip_filter))
            : presenter->filter_sampler;

        float constants[kTransformUniformFloats];
        const bool has_directional = draw.directional.enabled && !draw.program_count;
        std::memset(constants, 0, (has_directional ? kTransformUniformFloats : kHeaderUniformFloats) * sizeof(float));

        // Setup draw constants matching D3D11 layout
        std::memcpy(constants, draw.transform, sizeof(draw.transform));
        std::memcpy(constants + 16, draw.blend_transforms, sizeof(draw.blend_transforms));

        if (layout.pretransformed || draw.program_count) {
            std::memset(constants, 0, sizeof(draw.transform));
            const float guest_w = draw.target.offscreen ? target_w : static_cast<float>(presenter->config.width);
            const float guest_h = draw.target.offscreen ? target_h : static_cast<float>(presenter->config.height);
            constants[0] = 2.0f / guest_w;
            constants[5] = -2.0f / guest_h;
            constants[10] = 1.0f;
            // NV2A pixel centers are half integers, as the host's are.
            constants[12] = -1.0f;
            constants[13] = 1.0f;
            constants[14] = 0.0f;
            constants[15] = 1.0f;
            if (presenter->widescreen && !draw.program_count && !draw.target.offscreen) {
                float left = INFINITY, right = -INFINITY, top = INFINITY, bottom = -INFINITY;
                for (uint32_t i = 0u; i < draw.vertex_count; ++i) {
                    float xy[2];
                    std::memcpy(xy, static_cast<const uint8_t *>(draw.vertex_bytes) +
                        i * draw.vertex_stride, sizeof xy);
                    if (!std::isfinite(xy[0]) || !std::isfinite(xy[1])) continue;
                    left = std::min(left, xy[0]);
                    right = std::max(right, xy[0]);
                    top = std::min(top, xy[1]);
                    bottom = std::max(bottom, xy[1]);
                }
                const auto scale = widescreen2dScale(presenter, left, right, top, bottom);
                constants[12] += constants[0] * 0.5f * (1.0f - scale.x) * presenter->config.width;
                constants[0] *= scale.x;
                constants[13] += constants[5] * 0.5f * (1.0f - scale.y) * presenter->config.height;
                constants[5] *= scale.y;
            }
            float snap_scale[2], snap_offset[2];
            if (!draw.program_count && draw.primitive_type >= 5u &&
                recomp_d3d_quad_native_edges(draw.vertex_bytes, draw.vertex_stride,
                    draw.vertex_count, snap_scale, snap_offset)) {
                for (unsigned axis = 0; axis < 2; ++axis) {
                    constants[12 + axis] += constants[axis * 5] * snap_offset[axis];
                    constants[axis * 5] *= snap_scale[axis];
                }
            }
        }
        /* The portrait sits in a 2D frame that widescreen narrows to 4:3, so its
           viewport narrows the same way about the screen center. The game already
           narrowed its projection for the stretched screen; undo that, or the
           portrait is squeezed twice. */
        const bool sub_viewport = draw.has_transform && !draw.program_count && draw.viewport[2] > 0.0f;
        float squeeze = 1.0f;
        if (sub_viewport && presenter->widescreen && !draw.target.offscreen) {
            squeeze = widescreen2dScale(presenter, draw.viewport[0], draw.viewport[0] + draw.viewport[2],
                draw.viewport[1], draw.viewport[1] + draw.viewport[3]).x;
            for (unsigned row = 0; row < 16; ++row) constants[row * 4] /= squeeze;
        }

        if (draw.program_count) {
            for (unsigned axis = 0; axis < 2; ++axis) {
                const float scale = draw.program_constants[58][axis];
                if (std::isfinite(scale) && scale != 0.0f) {
                    constants[axis * 5] = 1.0f / scale;
                    constants[12 + axis] = -draw.program_constants[59][axis] / scale;
                }
            }
            const float depth_scale = draw.program_constants[58][2];
            if (std::isfinite(depth_scale) && depth_scale > 0.0f) {
                constants[10] = 1.0f / depth_scale;
                constants[14] = -draw.program_constants[59][2] / depth_scale;
            }
            constants[138] = draw.program_alpha_mask ? 1.0f : 0.0f;
            constants[139] = draw.program_mask_lod_bias;
        }

        if (draw.directional.enabled && !draw.program_count) {
            const auto &light = draw.directional;
            float *dir_constants = constants + kLightingUniformFloats;
            std::memcpy(dir_constants, light.normal_transforms, sizeof(light.normal_transforms));
            std::memcpy(dir_constants + 64, light.ambient_emissive, sizeof(light.ambient_emissive));
            dir_constants[67] = static_cast<float>((light.diffuse_from_vertex ? 1u : 0u) |
                                                   ((light.specular_source & 3u) << 1u));
            std::memcpy(dir_constants + 68, light.material_diffuse, sizeof(light.material_diffuse));
            std::memcpy(dir_constants + 72, light.directions, sizeof(light.directions));
            std::memcpy(dir_constants + 104, light.colors, sizeof(light.colors));
            std::memcpy(dir_constants + 136, light.world_transforms, sizeof(light.world_transforms));
            std::memcpy(dir_constants + 200, light.positions, sizeof(light.positions));
            std::memcpy(dir_constants + 232, light.attenuation, sizeof(light.attenuation));
            std::memcpy(dir_constants + 264, light.ambient, sizeof(light.ambient));
            std::memcpy(dir_constants + 296, light.specular, sizeof(light.specular));
            std::memcpy(dir_constants + 328, light.view, sizeof(light.view));
            constants[140] = 1.0f;
            constants[141] = light.normalize ? 1.0f : 0.0f;
            constants[142] = static_cast<float>(light.count);
            constants[143] = light.stage_mode ? 1.0f : 0.0f;
            std::memcpy(constants + 144, light.stage, sizeof(light.stage));
        }
        if (draw.fog.mode != 0u || draw.pixel_shader.enabled) {
            float *fog = constants + kHeaderUniformFloats - 12u;  // fog_params, fog_color
            fog[0] = static_cast<float>(draw.fog.mode);
            fog[1] = draw.fog.mode == 1u ? draw.fog.end : draw.fog.density;
            fog[2] = draw.fog.mode == 1u ? 1.0f / (draw.fog.end - draw.fog.start) : 0.0f;
            std::memcpy(fog + 4, draw.fog.color, sizeof draw.fog.color);
        }
        recomp_d3d_quad_texcoord_clamp(draw.vertex_bytes, draw.vertex_stride,
            layout.pretransformed ? draw.vertex_count : 0u, layout.texcoord_offset,
            constants + kHeaderUniformFloats - 4u);

        constants[64] = (texture != nullptr) ? 1.0f : 0.0f;
        constants[65] = draw.depth.alpha_test_enable ? 1.0f : 0.0f;
        constants[66] = static_cast<float>(draw.depth.alpha_func);
        constants[67] = static_cast<float>(draw.depth.alpha_ref);
        constants[68] = (draw.blend_weight_count != 0u) ? 1.0f : 0.0f;
        constants[69] = draw.use_texture_factor ? 1.0f : (draw.modulate_texture_factor ? 2.0f : 0.0f);
        constants[70] = (draw.material_alpha_mode == RECOMP_D3D_MATERIAL_ALPHA_NONE) ? 1.0f : draw.material_alpha;
        constants[71] = (draw.material_alpha_mode == RECOMP_D3D_MATERIAL_ALPHA_SELECT_DIFFUSE) ? 1.0f : 0.0f;

        constants[72] = ((draw.texture_factor >> 16u) & 0xffu) / 255.0f;
        constants[73] = ((draw.texture_factor >> 8u) & 0xffu) / 255.0f;
        constants[74] = (draw.texture_factor & 0xffu) / 255.0f;
        constants[75] = ((draw.texture_factor >> 24u) & 0xffu) / 255.0f;

        constants[76] = draw.zero_diffuse_rgb ? 1.0f : 0.0f;
        constants[77] = (draw.texture.format_byte == RECOMP_D3D_TEXTURE_FORMAT_A8) ? 1.0f : 0.0f;
        constants[78] = (draw.alpha_mask.linear && draw.alpha_mask.width) ? 1.0f / draw.alpha_mask.width : 1.0f;
        constants[79] = (draw.alpha_mask.linear && draw.alpha_mask.height) ? 1.0f / draw.alpha_mask.height : 1.0f;
        constants[80] = (draw.texture.linear && draw.texture.width) ? 1.0f / draw.texture.width : 1.0f;
        constants[81] = (draw.texture.linear && draw.texture.height) ? 1.0f / draw.texture.height : 1.0f;
        constants[82] = draw.four_tap_filter ? 1.0f : 0.0f;
        constants[83] = draw.has_alpha_mask ? 1.0f : 0.0f;

        if (draw.has_reflection || draw.reflection_texgen) {
            std::memcpy(constants + 84, draw.reflection_world_view, 64u);
            std::memcpy(constants + 100, draw.reflection_normal, 64u);
            std::memcpy(constants + 116, draw.reflection_transform, 64u);
            std::memcpy(constants + 132, draw.reflection_diffuse, 16u);
            constants[136] = draw.reflection_texgen ? 3.0f : draw.reflection_mesh_uv ? 2.0f : 1.0f;
            constants[137] = draw.reflection_normalize ? 1.0f : 0.0f;
            constants[138] = draw.stage1_alpha ? 2.0f : 0.0f;
            constants[139] = 0.0f;
        }
        bool water_traced = false;
        if (water) {
            float *block = constants + kHeaderUniformFloats - 12u - 88u;  // water_world ... water_sun_color
            water_traced = recomp_d3d_water_constants(&draw, block) && water_scene;
            block[78] = 1.0f / mainWidth(presenter);
            block[79] = 1.0f / mainHeight(presenter);
            block[80] = water_traced ? 1.0f : 0.0f;
        }

        // Only lit draws push the directional block; vertex programs push
        // their constants to the second vertex uniform slot.
        const uint32_t vs_uniform_size = (draw.directional.enabled && !draw.program_count)
            ? kTransformUniformFloats : kHeaderUniformFloats;
        const uint32_t fs_uniform_size = kHeaderUniformFloats;

        auto &udata = presenter->segment.uniform_data;
        uint32_t uniform_offset = 0;
        bool reused_uniforms = false;
        if (!presenter->segment.draws.empty()) {
            const auto &prev = presenter->segment.draws.back();
            if (prev.vs_uniform_size == vs_uniform_size &&
                prev.fs_uniform_size == fs_uniform_size &&
                prev.uniform_offset + vs_uniform_size <= udata.size() &&
                std::memcmp(constants, &udata[prev.uniform_offset], vs_uniform_size * sizeof(float)) == 0) {
                uniform_offset = prev.uniform_offset;
                reused_uniforms = true;
            }
        }

        if (!reused_uniforms) {
            uniform_offset = static_cast<uint32_t>(udata.size());
            udata.resize(uniform_offset + vs_uniform_size);
            std::memcpy(&udata[uniform_offset], constants, vs_uniform_size * sizeof(float));
        }
        uint32_t program_offset = kNoProgramConstants;
        uint32_t vs_extra_size = 0u;
        if (draw.program_count) {
            const float *program_constants = &draw.program_constants[0][0];
            vs_extra_size = kProgramConstantFloats;
            bool reused_prog = false;
            if (!presenter->segment.draws.empty()) {
                const auto &prev = presenter->segment.draws.back();
                if (prev.program_offset != kNoProgramConstants &&
                    prev.vs_extra_size == kProgramConstantFloats &&
                    prev.program_offset + kProgramConstantFloats <= udata.size() &&
                    std::memcmp(program_constants, &udata[prev.program_offset],
                                kProgramConstantFloats * sizeof(float)) == 0) {
                    program_offset = prev.program_offset;
                    reused_prog = true;
                }
            }
            if (!reused_prog) {
                program_offset = static_cast<uint32_t>(udata.size());
                udata.resize(program_offset + kProgramConstantFloats);
                std::memcpy(&udata[program_offset], program_constants,
                            kProgramConstantFloats * sizeof(float));
            }
        } else if (draw.has_tex_transforms) {
            float tt_buf[kTexTransformFloats]{};
            std::memcpy(tt_buf, draw.tex_transforms, 64u * sizeof(float));
            for (uint32_t st = 0u; st < 4u; ++st) {
                tt_buf[64u + st] = static_cast<float>(draw.tex_transform_flags[st]);
                tt_buf[68u + st] = static_cast<float>(draw.texcoord_index[st]);
            }
            std::memcpy(tt_buf + 72u, draw.texgen_world_view, 16u * sizeof(float));
            std::memcpy(tt_buf + 88u, draw.texgen_normal_view, 16u * sizeof(float));
            vs_extra_size = kTexTransformFloats;
            bool reused_tt = false;
            if (!presenter->segment.draws.empty()) {
                const auto &prev = presenter->segment.draws.back();
                if (prev.program_offset != kNoProgramConstants &&
                    prev.vs_extra_size == kTexTransformFloats &&
                    prev.program_offset + kTexTransformFloats <= udata.size() &&
                    std::memcmp(tt_buf, &udata[prev.program_offset], sizeof tt_buf) == 0) {
                    program_offset = prev.program_offset;
                    reused_tt = true;
                }
            }
            if (!reused_tt) {
                program_offset = static_cast<uint32_t>(udata.size());
                udata.resize(program_offset + kTexTransformFloats);
                std::memcpy(&udata[program_offset], tt_buf, sizeof tt_buf);
            }
        }

        uint32_t fs_extra_offset = kNoProgramConstants;
        uint32_t fs_extra_size = 0u;
        if (use_extra_stages) {
            float ef_buf[kExtraFragmentFloats]{};
            const auto unpack_argb = [](uint32_t c, float out[4]) {
                out[0] = ((c >> 16u) & 0xffu) / 255.0f;
                out[1] = ((c >> 8u) & 0xffu) / 255.0f;
                out[2] = (c & 0xffu) / 255.0f;
                out[3] = ((c >> 24u) & 0xffu) / 255.0f;
            };
            if (draw.pixel_shader.enabled) {
                for (uint32_t i = 0u; i < 8u; ++i) {
                    unpack_argb(draw.pixel_shader.constant0[i], &ef_buf[i * 4u]);
                    unpack_argb(draw.pixel_shader.constant1[i], &ef_buf[32u + i * 4u]);
                }
                unpack_argb(draw.pixel_shader.final_constant0, &ef_buf[64u]);
                unpack_argb(draw.pixel_shader.final_constant1, &ef_buf[68u]);
                for (uint32_t st = 0u; st < 4u; ++st) {
                    std::memcpy(&ef_buf[84u + st * 4u], draw.pixel_shader.bump_env_mat[st], 16u);
                    ef_buf[100u + st * 4u + 0u] = draw.pixel_shader.bump_env_scale[st];
                    ef_buf[100u + st * 4u + 1u] = draw.pixel_shader.bump_env_offset[st];
                }
            }
            // tex_scale_01 (72..75), tex_scale_23 (76..79), tex_bound (80..83)
            ef_buf[72] = (draw.texture.linear && draw.texture.width) ? (1.0f / draw.texture.width) : 1.0f;
            ef_buf[73] = (draw.texture.linear && draw.texture.height) ? (1.0f / draw.texture.height) : 1.0f;
            ef_buf[74] = (draw.extra_textures[0].texture.linear && draw.extra_textures[0].texture.width) ? (1.0f / draw.extra_textures[0].texture.width) : 1.0f;
            ef_buf[75] = (draw.extra_textures[0].texture.linear && draw.extra_textures[0].texture.height) ? (1.0f / draw.extra_textures[0].texture.height) : 1.0f;
            ef_buf[76] = (draw.extra_textures[1].texture.linear && draw.extra_textures[1].texture.width) ? (1.0f / draw.extra_textures[1].texture.width) : 1.0f;
            ef_buf[77] = (draw.extra_textures[1].texture.linear && draw.extra_textures[1].texture.height) ? (1.0f / draw.extra_textures[1].texture.height) : 1.0f;
            ef_buf[78] = (draw.extra_textures[2].texture.linear && draw.extra_textures[2].texture.width) ? (1.0f / draw.extra_textures[2].texture.width) : 1.0f;
            ef_buf[79] = (draw.extra_textures[2].texture.linear && draw.extra_textures[2].texture.height) ? (1.0f / draw.extra_textures[2].texture.height) : 1.0f;
            const auto encode_tex_bound = [](SDL_GPUTexture *tex, const RecompD3dTextureDesc &td) -> float {
                if (!tex) return 0.0f;
                if (!td.depth) return 1.0f;
                if (td.format_byte == RECOMP_D3D_TEXTURE_FORMAT_D16 ||
                    td.format_byte == RECOMP_D3D_TEXTURE_FORMAT_LIN_D16) {
                    return 3.0f;
                }
                return 2.0f;
            };
            ef_buf[80] = encode_tex_bound(texture, draw.texture);
            ef_buf[81] = encode_tex_bound(mask_texture, draw.extra_textures[0].texture);
            ef_buf[82] = encode_tex_bound(stage2_texture, draw.extra_textures[1].texture);
            ef_buf[83] = encode_tex_bound(stage3_texture, draw.extra_textures[2].texture);

            const bool has_vcol = draw.program_count > 0u ||
                                  layout.diffuse_offset != RECOMP_D3D_FVF_ABSENT ||
                                  draw.directional.enabled;
            for (uint32_t st = 0u; st < 4u; ++st) {
                ef_buf[116u + st * 4u + 0u] = static_cast<float>(draw.fixed_stages[st].color_op);
                ef_buf[116u + st * 4u + 1u] = static_cast<float>(draw.fixed_stages[st].color_arg1);
                ef_buf[116u + st * 4u + 2u] = static_cast<float>(draw.fixed_stages[st].color_arg2);
                ef_buf[116u + st * 4u + 3u] = has_vcol ? 1.0f : 0.0f;
                ef_buf[132u + st * 4u + 0u] = static_cast<float>(draw.fixed_stages[st].alpha_op);
                ef_buf[132u + st * 4u + 1u] = static_cast<float>(draw.fixed_stages[st].alpha_arg1);
                ef_buf[132u + st * 4u + 2u] = static_cast<float>(draw.fixed_stages[st].alpha_arg2);
                ef_buf[132u + st * 4u + 3u] = ((draw.tex_alpha_kill_mask >> st) & 1u) ? 1.0f : 0.0f;
                ef_buf[148u + st * 4u + 0u] = static_cast<float>(draw.fixed_stages[st].color_arg0);
                ef_buf[148u + st * 4u + 1u] = static_cast<float>(draw.fixed_stages[st].alpha_arg0);
                ef_buf[148u + st * 4u + 2u] = static_cast<float>(draw.fixed_stages[st].result_arg);
                ef_buf[148u + st * 4u + 3u] = 0.0f;
            }
            fs_extra_size = kExtraFragmentFloats;
            bool reused_fs = false;
            if (!presenter->segment.draws.empty()) {
                const auto &prev = presenter->segment.draws.back();
                if (prev.fs_extra_offset != kNoProgramConstants &&
                    prev.fs_extra_size == kExtraFragmentFloats &&
                    prev.fs_extra_offset + kExtraFragmentFloats <= udata.size() &&
                    std::memcmp(ef_buf, &udata[prev.fs_extra_offset], sizeof ef_buf) == 0) {
                    fs_extra_offset = prev.fs_extra_offset;
                    reused_fs = true;
                }
            }
            if (!reused_fs) {
                fs_extra_offset = static_cast<uint32_t>(udata.size());
                udata.resize(fs_extra_offset + kExtraFragmentFloats);
                std::memcpy(&udata[fs_extra_offset], ef_buf, sizeof ef_buf);
            }
        }

        QueuedDraw q{};
        q.pipeline = pipeline;
        q.vertex_offset = v_offset;
        q.vertex_size = v_size;
        q.index_offset = i_offset;
        q.index_size = i_size;
        q.index_count = queued_index_count;
        q.base_vertex = -static_cast<int32_t>(draw.first_vertex);
        q.texture = texture;
        q.mask_texture = mask_texture;
        q.stage2_texture = stage2_texture;
        q.stage3_texture = stage3_texture;
        q.sampler0 = s0;
        q.sampler1 = s1;
        q.sampler2 = s2;
        q.sampler3 = s3;
        q.use_extra_stages = use_extra_stages;
        q.constant_color = draw.blend.constant_color;
        {
            /* shortcut: mixing constant color and constant alpha in one draw is
               unsupported, as in the D3D11 presenter. */
            const auto alpha_factor = [](RecompD3dBlendFactor factor) {
                return factor == RECOMP_D3D_BLEND_CONSTANT_ALPHA ||
                    factor == RECOMP_D3D_BLEND_INV_CONSTANT_ALPHA;
            };
            q.constant_alpha = alpha_factor(draw.blend.src_factor) || alpha_factor(draw.blend.dst_factor);
        }
        /* D3D8 maps clip space onto the viewport and clips there, so a sub-rect
           viewport (the select-screen portrait) must not reach the full target. */
        if (sub_viewport) {
            const float guest_w = draw.target.color.width ? static_cast<float>(draw.target.color.width)
                : static_cast<float>(presenter->config.width);
            const float guest_h = draw.target.color.height ? static_cast<float>(draw.target.color.height)
                : static_cast<float>(presenter->config.height);
            const float scale_x = draw.target.offscreen ? 1.0f : target_w / guest_w;
            const float scale_y = draw.target.offscreen ? 1.0f : target_h / guest_h;
            q.viewport = {draw.viewport[0] * scale_x, draw.viewport[1] * scale_y,
                draw.viewport[2] * scale_x, draw.viewport[3] * scale_y,
                draw.viewport[4], draw.viewport[5]};
            const float width = static_cast<float>(presenter->config.width);
            q.viewport.x = (squeeze * draw.viewport[0] + 0.5f * (1.0f - squeeze) * width) * scale_x;
            q.viewport.w *= squeeze;
        }
        q.stencil_ref = static_cast<uint8_t>(draw.depth.stencil_ref);
        q.uniform_offset = uniform_offset;
        q.vs_uniform_size = vs_uniform_size;
        q.program_offset = program_offset;
        q.vs_extra_size = vs_extra_size;
        q.fs_uniform_size = fs_uniform_size;
        q.fs_extra_offset = fs_extra_offset;
        q.fs_extra_size = fs_extra_size;
        q.water_scene = water_traced;
        q.water_depth_pipeline = water_depth_pipeline;
        if (water_depth_pipeline) presenter->segment.water_depth_pending = true;

        presenter->segment.draws.push_back(q);
        ++presenter->draw_count;
        presenter->second_draw_ms += std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - draw_t0).count();
        return RECOMP_D3D_PRESENTER_OK;
    }

    case RECOMP_D3D_PRESENTER_COMMAND_SHAPE:
        drainRenderThread(presenter);
        return submitShape(presenter, command->data.shape);
    case RECOMP_D3D_PRESENTER_COMMAND_GAMMA: {
        const auto &ramp = command->data.gamma;
        bool enabled = false;
        float staged[256][4]{};
        for (unsigned i = 0u; i < 256u; ++i) {
            for (unsigned channel = 0u; channel < 3u; ++channel) {
                staged[i][channel] = ramp[channel][i] / 255.0f;
                enabled |= ramp[channel][i] != i;
            }
        }
        if (enabled && !ensureGammaPass(presenter)) return RECOMP_D3D_PRESENTER_HOST_FAILURE;
#ifdef __ANDROID__
        if (presenter->render_thread.joinable()) {
            AsyncRenderJob job{};
            job.kind = AsyncRenderJob::Kind::Gamma;
            job.gamma_enabled = enabled;
            if (enabled) {
                job.gamma_ramp.assign(&staged[0][0], &staged[0][0] + 256u * 4u);
            }
            {
                std::lock_guard<std::mutex> lock(presenter->render_mutex);
                presenter->render_queue.push_back(std::move(job));
            }
            presenter->render_cv.notify_one();
            return RECOMP_D3D_PRESENTER_OK;
        }
#endif
        drainRenderThread(presenter);
        if (enabled) {
            std::memcpy(presenter->gamma_ramp, staged, sizeof presenter->gamma_ramp);
        }
        presenter->gamma_enabled = enabled;
        return RECOMP_D3D_PRESENTER_OK;
    }

    default:
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
}

RecompD3dPresenterError recomp_d3d_presenter_release_memory(
    RecompD3dPresenter *presenter, uint32_t base, uint32_t size)
{
    if (presenter == nullptr || presenter != active_presenter) {
        return RECOMP_D3D_PRESENTER_NOT_INITIALIZED;
    }
    if (std::this_thread::get_id() != presenter->owner_thread) {
        return RECOMP_D3D_PRESENTER_WRONG_THREAD;
    }
    flushSegment(presenter);
    drainRenderThread(presenter);

    if (base >= 0x80000000u && base < 0x84000000u) base -= 0x80000000u;
    if (size == 0u || static_cast<uint64_t>(base) + size > UINT64_C(0x100000000)) {
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }

    const auto released = [&](uint32_t data) {
        if (data >= 0x80000000u && data < 0x84000000u) data -= 0x80000000u;
        return static_cast<uint64_t>(data) >= static_cast<uint64_t>(base) &&
               static_cast<uint64_t>(data) < static_cast<uint64_t>(base) + static_cast<uint64_t>(size);
    };

    // Freed targets return their bytes to the budget, as in the D3D11 presenter.
    for (size_t i = 0u; i < presenter->render_targets.size();) {
        RenderTargetEntry &entry = presenter->render_targets[i];
        if (!released(entry.desc.data)) { ++i; continue; }
        if (entry.texture) SDL_ReleaseGPUTexture(presenter->device, entry.texture);
        presenter->target_bytes -= static_cast<uint64_t>(entry.width) * entry.height * 4u;
        entry = presenter->render_targets.back();
        presenter->render_targets.pop_back();
    }
    for (size_t i = 0u; i < presenter->depth_targets.size();) {
        DepthTargetEntry &entry = presenter->depth_targets[i];
        if (!released(entry.desc.data)) { ++i; continue; }
        if (entry.texture) SDL_ReleaseGPUTexture(presenter->device, entry.texture);
        presenter->target_bytes -= entry.bytes;
        entry = presenter->depth_targets.back();
        presenter->depth_targets.pop_back();
    }

    for (uint32_t i = 0u; i < presenter->texture_count; ++i) {
        TextureEntry &entry = presenter->textures[i];
        if (entry.used && released(entry.data)) {
            unindexTexture(presenter, i);
            if (entry.texture) SDL_ReleaseGPUTexture(presenter->device, entry.texture);
            entry.used = false;
        }
    }
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError recomp_d3d_presenter_destroy(
    RecompD3dPresenter **presenter)
{
    if (presenter == nullptr) {
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }
    if (*presenter == nullptr || *presenter != active_presenter) {
        return RECOMP_D3D_PRESENTER_NOT_INITIALIZED;
    }
    if (std::this_thread::get_id() != (*presenter)->owner_thread) {
        return RECOMP_D3D_PRESENTER_WRONG_THREAD;
    }

    auto *p = *presenter;
    p->precompile_stop = true;
    recomp_custom_textures_shutdown();
    flushSegment(p);
#ifdef __ANDROID__
    SDL_RemoveEventWatch(androidLifecycleEventWatch, p);
    if (p->render_thread.joinable()) {
        drainRenderThread(p);
        {
            std::lock_guard<std::mutex> lock(p->render_mutex);
            p->render_stop = true;
        }
        p->render_cv.notify_all();
        p->render_thread.join();
    }
#endif

    if (p->current_command_buffer) {
        SDL_SubmitGPUCommandBuffer(p->current_command_buffer);
        p->current_command_buffer = nullptr;
    }

    // Release cached textures
    for (uint32_t i = 0u; i < p->texture_count; ++i) {
        if (p->textures[i].used && p->textures[i].texture) {
            SDL_ReleaseGPUTexture(p->device, p->textures[i].texture);
        }
    }
    p->textures.clear();
    p->texture_index.clear();

    // Release render targets
    for (auto &rt : p->render_targets) {
        if (rt.texture) SDL_ReleaseGPUTexture(p->device, rt.texture);
    }
    p->render_targets.clear();

    // Release depth targets
    for (auto &dt : p->depth_targets) {
        if (dt.texture) SDL_ReleaseGPUTexture(p->device, dt.texture);
    }
    p->depth_targets.clear();

    // Release pipelines
    for (auto &pair : p->pipelines) {
        if (pair.second) SDL_ReleaseGPUGraphicsPipeline(p->device, pair.second);
    }
    p->pipelines.clear();
    if (p->gamma_pipeline) SDL_ReleaseGPUGraphicsPipeline(p->device, p->gamma_pipeline);
    if (p->gamma_target) SDL_ReleaseGPUTexture(p->device, p->gamma_target);

    // Release compiled shaders
    for (auto &pair : p->shader_cache) {
        if (pair.second.vertex_shader) SDL_ReleaseGPUShader(p->device, pair.second.vertex_shader);
        if (pair.second.fragment_shader) SDL_ReleaseGPUShader(p->device, pair.second.fragment_shader);
    }
    p->shader_cache.clear();
    for (auto &pair : p->vs_cache) {
        if (pair.second) SDL_ReleaseGPUShader(p->device, pair.second);
    }
    p->vs_cache.clear();
    for (auto &pair : p->fs_cache) {
        if (pair.second) SDL_ReleaseGPUShader(p->device, pair.second);
    }
    p->fs_cache.clear();

    // Release dynamic ring buffers
    if (p->draw_vertex_buffer) SDL_ReleaseGPUBuffer(p->device, p->draw_vertex_buffer);
    if (p->draw_index_buffer) SDL_ReleaseGPUBuffer(p->device, p->draw_index_buffer);
    if (p->draw_vertex_transfer) SDL_ReleaseGPUTransferBuffer(p->device, p->draw_vertex_transfer);
    if (p->draw_index_transfer) SDL_ReleaseGPUTransferBuffer(p->device, p->draw_index_transfer);
    if (p->tex_upload_transfer) SDL_ReleaseGPUTransferBuffer(p->device, p->tex_upload_transfer);
    p->draw_vertex_used = 0u;
    p->draw_index_used = 0u;

    // Release samplers
    for (auto &row : p->address_samplers) {
        for (auto &col : row) {
            for (auto &s : col) {
                if (s) {
                    SDL_ReleaseGPUSampler(p->device, s);
                    s = nullptr;
                }
            }
        }
    }
#ifdef __ANDROID__
    p->adpf.shutdown();
#endif
    recomp_overlay_sdl_gpu_shutdown();
    if (p->filter_sampler) SDL_ReleaseGPUSampler(p->device, p->filter_sampler);
    if (p->point_sampler) SDL_ReleaseGPUSampler(p->device, p->point_sampler);
    if (p->program_mask_sampler) SDL_ReleaseGPUSampler(p->device, p->program_mask_sampler);
    if (p->dummy_texture) SDL_ReleaseGPUTexture(p->device, p->dummy_texture);
    if (p->water_color) SDL_ReleaseGPUTexture(p->device, p->water_color);
    if (p->water_depth) SDL_ReleaseGPUTexture(p->device, p->water_depth);
    if (p->backbuffer_color) SDL_ReleaseGPUTexture(p->device, p->backbuffer_color);
    if (p->backbuffer_depth) SDL_ReleaseGPUTexture(p->device, p->backbuffer_depth);
    if (p->backbuffer_resolve && p->backbuffer_resolve != p->backbuffer_color) SDL_ReleaseGPUTexture(p->device, p->backbuffer_resolve);
    if (p->backbuffer_copy) SDL_ReleaseGPUTexture(p->device, p->backbuffer_copy);
    if (p->frontbuffer_copy) SDL_ReleaseGPUTexture(p->device, p->frontbuffer_copy);
    if (p->present_texture) SDL_ReleaseGPUTexture(p->device, p->present_texture);

    if (p->window) {
        SDL_ReleaseWindowFromGPUDevice(p->device, p->window);
        SDL_DestroyWindow(p->window);
    }
    if (p->device) {
        SDL_DestroyGPUDevice(p->device);
    }
    SDL_QuitSubSystem(SDL_INIT_VIDEO);

    delete p;
    active_presenter = nullptr;
    *presenter = nullptr;
    return RECOMP_D3D_PRESENTER_OK;
}

void recomp_d3d_presenter_set_immediate_present(bool enabled)
{
    immediate_present_setting = enabled;
    if (active_presenter && active_presenter->window && active_presenter->device) {
        const auto mode = preferMailbox(enabled) &&
            SDL_WindowSupportsGPUPresentMode(
                active_presenter->device, active_presenter->window, SDL_GPU_PRESENTMODE_MAILBOX)
            ? SDL_GPU_PRESENTMODE_MAILBOX : SDL_GPU_PRESENTMODE_VSYNC;
        SDL_SetGPUSwapchainParameters(
            active_presenter->device, active_presenter->window,
            SDL_GPU_SWAPCHAINCOMPOSITION_SDR, mode);
    }
}

bool recomp_d3d_presenter_split_enabled(void)
{
    return false;
}

void recomp_d3d_presenter_report_draw_textures(void)
{
}

} // extern "C"
