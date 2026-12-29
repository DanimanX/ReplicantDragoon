#ifndef DOAXBV_D3D_VERTEX_PROGRAM_H
#define DOAXBV_D3D_VERTEX_PROGRAM_H

#include "d3d_presenter.h"

#include <cstdint>
#include <string>

/* Translate straight-line Xbox vertex instructions to native HLSL.
   Unsupported instructions fail closed; no guest execution occurs here. */
bool recomp_d3d_vertex_program_source(
    const uint32_t (*tokens)[4], uint32_t count, std::string &body);

/* Translate straight-line Xbox vertex instructions to native MSL. */
bool recomp_d3d_vertex_program_msl_source(
    const uint32_t (*tokens)[4], uint32_t count, std::string &body);

/* Translate straight-line Xbox vertex instructions to native GLSL (Vulkan). */
bool recomp_d3d_vertex_program_glsl_source(
    const uint32_t (*tokens)[4], uint32_t count, std::string &body);

/* Extended Xbox NV2A vertex program translators supporting arbitrary stream-0
   attribute declarations (v0..v15), relative constant indexing (ARL/a0),
   full MAC/ILU opcode set, and 4x vec4 texture coordinate outputs.
   Passing attrs == nullptr preserves the legacy DOA3 water layout. */
bool recomp_d3d_vertex_program_source_ex(
    const uint32_t (*tokens)[4], uint32_t count,
    const RecompD3dProgramAttr *attrs, bool emit_point_size, std::string &body);

bool recomp_d3d_vertex_program_msl_source_ex(
    const uint32_t (*tokens)[4], uint32_t count,
    const RecompD3dProgramAttr *attrs, bool emit_point_size, std::string &body);

bool recomp_d3d_vertex_program_glsl_source_ex(
    const uint32_t (*tokens)[4], uint32_t count,
    const RecompD3dProgramAttr *attrs, bool emit_point_size, std::string &body);

bool recomp_d3d_vertex_program_uses_back_color(
    const uint32_t (*tokens)[4], uint32_t count);

bool recomp_d3d_vertex_program_writes_point_size(
    const uint32_t (*tokens)[4], uint32_t count);

/* Structural hashes for shader/pipeline caching (excluding dynamic constants). */
uint64_t recomp_d3d_program_attrs_hash(const RecompD3dProgramAttr attrs[16]);
uint64_t recomp_d3d_pixel_shader_hash(const RecompD3dPixelShader &ps);

/* Translate Xbox NV2A register-combiner pixel shader (D3DPIXELSHADERDEF) into
   a native fragment shader body that writes `shaded`. */
bool recomp_d3d_pixel_program_glsl_source(
    const RecompD3dPixelShader &ps, std::string &body, bool two_sided = false);

bool recomp_d3d_pixel_program_msl_source(
    const RecompD3dPixelShader &ps, std::string &body, bool two_sided = false);

bool recomp_d3d_pixel_program_hlsl_source(
    const RecompD3dPixelShader &ps, std::string &body, bool two_sided = false);

#endif
