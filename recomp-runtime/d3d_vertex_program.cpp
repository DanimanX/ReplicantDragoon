#include "d3d_vertex_program.h"

#include <cstdio>

namespace {

enum class ShaderLang {
    HLSL,
    MSL,
    GLSL,
};

std::string vec4Type(ShaderLang lang)
{
    return lang == ShaderLang::GLSL ? "vec4" : "float4";
}

std::string vec3Type(ShaderLang lang)
{
    return lang == ShaderLang::GLSL ? "vec3" : "float3";
}

std::string vec2Type(ShaderLang lang)
{
    return lang == ShaderLang::GLSL ? "vec2" : "float2";
}

std::string splat4(ShaderLang lang, const std::string &x)
{
    if (lang == ShaderLang::HLSL) return "((float)(" + x + ")).xxxx";
    return vec4Type(lang) + "(" + x + ")";
}

std::string splat3(ShaderLang lang, const std::string &x)
{
    if (lang == ShaderLang::HLSL) return "((float)(" + x + ")).xxx";
    return vec3Type(lang) + "(" + x + ")";
}

std::string splat2(ShaderLang lang, const std::string &x)
{
    if (lang == ShaderLang::HLSL) return "((float)(" + x + ")).xx";
    return vec2Type(lang) + "(" + x + ")";
}

std::string clamp01(ShaderLang lang, const std::string &expr)
{
    if (lang == ShaderLang::GLSL) return "clamp(" + expr + ", 0.0, 1.0)";
    return "saturate(" + expr + ")";
}

std::string mask(uint32_t bits)
{
    std::string s;
    for (unsigned i = 0; i < 4; ++i) if (bits & (8u >> i)) s += "xyzw"[i];
    return s;
}

std::string vpSource(ShaderLang lang, uint32_t mux, uint32_t reg, uint32_t swizzle,
                     bool negate, uint32_t attribute, uint32_t constant,
                     bool relative, bool extended)
{
    std::string s;
    if (mux == 1u && reg <= 12u) {
        s = "r" + std::to_string(reg);
    } else if (mux == 2u) {
        if (!extended && attribute != 0u && attribute != 2u && attribute != 9u) {
            return {};
        }
        if (attribute >= 16u) return {};
        s = "v" + std::to_string(attribute);
    } else if (mux == 3u) {
        const std::string prefix = (lang == ShaderLang::HLSL) ? "vc[" : "pc.vc[";
        if (relative) {
            if (!extended) return {};
            s = prefix + "clamp(" + std::to_string(static_cast<int>(constant)) + " + a0, 0, 191)]";
        } else {
            if (constant >= 192u) return {};
            s = prefix + std::to_string(constant) + "]";
        }
    } else {
        return {};
    }
    s += ".";
    for (unsigned i = 0; i < 4; ++i) s += "xyzw"[(swizzle >> (6u - 2u * i)) & 3u];
    return negate ? "(-" + s + ")" : s;
}

bool vpWrite(std::string &s, const std::string &dest, uint32_t bits, const char *value)
{
    if (!bits) return true;
    if (dest.empty()) return false;
    const auto m = mask(bits);
    s += "        " + dest + "." + m + " = " + value + "." + m + ";\n";
    return true;
}

std::string vpAttrInit(ShaderLang lang, uint32_t index, uint8_t type)
{
    const std::string v4 = vec4Type(lang);
    const std::string v2 = vec2Type(lang);
    const std::string in = (lang == ShaderLang::GLSL)
        ? ("in_v" + std::to_string(index))
        : (lang == ShaderLang::MSL)
            ? ("in.v" + std::to_string(index))
            : ("input.v" + std::to_string(index));

    switch (type) {
    case 0x12u: // FLOAT1
        return v4 + "(" + in + ", 0.0, 0.0, 1.0)";
    case 0x22u: // FLOAT2
    case 0x25u: // SHORT2N
        return v4 + "(" + in + ", 0.0, 1.0)";
    case 0x21u: // SHORT2
        return (lang == ShaderLang::HLSL)
            ? ("float4((float2)(" + in + "), 0.0, 1.0)")
            : (v4 + "(" + v2 + "(" + in + "), 0.0, 1.0)");
    case 0x32u: // FLOAT3
        return v4 + "(" + in + ", 1.0)";
    case 0x42u: // FLOAT4
    case 0x44u: // UBYTE4 (Xbox NV2A TYPE_UB_OGL: normalized [0..1] RGBA)
    case 0x45u: // SHORT4N
        return in;
    case 0x40u: // D3DCOLOR (BGRA byte order on Xbox)
        return in + ".zyxw";
    case 0x41u: // SHORT4
        return (lang == ShaderLang::HLSL)
            ? ("(float4)(" + in + ")")
            : (v4 + "(" + in + ")");
    default:
        return v4 + "(0.0, 0.0, 0.0, 1.0)";
    }
}

bool translateVertexProgram(ShaderLang lang,
                            const uint32_t (*tokens)[4],
                            uint32_t count,
                            const RecompD3dProgramAttr *attrs,
                            bool emit_point_size,
                            std::string &body)
{
    body.clear();
    if (!tokens || !count || count > 136u) return false;

    const bool extended = (attrs != nullptr);
    const std::string v4 = vec4Type(lang);
    std::string s;
    s.reserve(count * 160u + 1024u);

    if (extended) {
        for (uint32_t i = 0; i < 16u; ++i) {
            const uint8_t t = attrs[i].type;
            const std::string init = (t != 0u && t != 2u)
                ? vpAttrInit(lang, i, t)
                : (v4 + "(0.0, 0.0, 0.0, 1.0)");
            s += "    " + v4 + " v" + std::to_string(i) + " = " + init + ";\n";
        }
        s += "    int a0 = 0;\n";
    } else {
        if (lang == ShaderLang::HLSL) {
            s += "    float4 v0 = float4(input.position, 1.0), v2 = float4(input.normal, 1.0), v9 = float4(input.texcoord, 0.0, 1.0);\n";
        } else if (lang == ShaderLang::MSL) {
            s += "    float4 v0 = float4(in.position, 1.0), v2 = float4(in.normal, 1.0), v9 = float4(in.texcoord, 0.0, 1.0);\n";
        } else {
            s += "    vec4 v0 = vec4(in_position.xyz, 1.0), v2 = vec4(in_normal, 1.0), v9 = vec4(in_texcoord, 0.0, 1.0);\n";
        }
    }

    const std::string z4 = splat4(lang, "0.0");
    const std::string o4 = splat4(lang, "1.0");
    for (unsigned i = 0; i < 13u; ++i) {
        s += "    " + v4 + " r" + std::to_string(i) + " = " + z4 + ";\n";
    }
    if (extended) {
        s += "    " + v4 + " o3 = " + o4 + ";\n";
        s += "    " + v4 + " o4 = " + v4 + "(0.0, 0.0, 0.0, 1.0);\n";
        s += "    " + v4 + " o5 = " + o4 + ";\n";
        s += "    " + v4 + " o6 = " + o4 + ";\n";
        s += "    " + v4 + " o7 = " + o4 + ";\n";
        s += "    " + v4 + " o8 = " + v4 + "(0.0, 0.0, 0.0, 1.0);\n";
        s += "    " + v4 + " o9 = " + v4 + "(0.0, 0.0, 0.0, 1.0);\n";
        s += "    " + v4 + " o10 = " + v4 + "(0.0, 0.0, 0.0, 1.0);\n";
        s += "    " + v4 + " o11 = " + v4 + "(0.0, 0.0, 0.0, 1.0);\n";
        s += "    " + v4 + " o12 = " + v4 + "(0.0, 0.0, 0.0, 1.0);\n";
    } else {
        s += "    " + v4 + " o3 = " + z4 + ", o5 = " + z4 + ", o9 = " + z4 + ", o10 = " + z4 + ";\n";
    }

    const auto scalarVec4 = [&](const std::string &expr) -> std::string {
        return splat4(lang, expr);
    };

    bool wrote_o5 = false;
    bool wrote_back = false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t a = tokens[i][1];
        const uint32_t b = tokens[i][2];
        const uint32_t c = tokens[i][3];
        const uint32_t mac = (a >> 21u) & 15u;
        const uint32_t ilu = (a >> 25u) & 7u;
        const uint32_t attr = (a >> 9u) & 15u;
        const uint32_t constant = (a >> 13u) & 255u;
        const bool rel = (c & 2u) != 0u;
        if ((!extended && rel) || bool(c & 1u) != (i + 1u == count)) return false;

        const std::string x = vpSource(lang, (b >> 26u) & 3u, (b >> 28u) & 15u,
                                       a & 255u, (a & 256u) != 0u, attr, constant, rel, extended);
        const std::string y = vpSource(lang, (b >> 11u) & 3u, (b >> 13u) & 15u,
                                       (b >> 17u) & 255u, (b & (1u << 25u)) != 0u, attr, constant, rel, extended);
        const std::string z = vpSource(lang, (c >> 28u) & 3u, ((b & 3u) << 2u) | (c >> 30u),
                                       (b >> 2u) & 255u, (b & 1024u) != 0u, attr, constant, rel, extended);

        std::string m = z4;
        std::string l = z4;
        std::string pre_l;
        bool is_arl = false;

        if (mac) {
            if (x.empty()) return false;
            if ((mac == 2u || mac == 4u || mac == 5u || mac == 6u || mac == 7u ||
                 mac == 8u || mac == 9u || mac == 10u || mac == 11u || mac == 12u) && y.empty()) {
                return false;
            }
            if ((mac == 3u || mac == 4u) && z.empty()) return false;
            switch (mac) {
            case 1u: m = x; break;
            case 2u: m = "(" + x + " * " + y + ")"; break;
            case 3u: m = "(" + x + " + " + z + ")"; break;
            case 4u: m = "(" + x + " * " + y + " + " + z + ")"; break;
            case 5u: m = scalarVec4("dot(" + x + ".xyz, " + y + ".xyz)"); break;
            case 6u:
                if (!extended) return false;
                m = scalarVec4("dot(" + v4 + "(" + x + ".xyz, 1.0), " + y + ")");
                break;
            case 7u: m = scalarVec4("dot(" + x + ", " + y + ")"); break;
            case 8u:
                if (!extended) return false;
                m = v4 + "(1.0, (" + x + ").y * (" + y + ").y, (" + x + ").z, (" + y + ").w)";
                break;
            case 9u:
                if (!extended) return false;
                m = "min(" + x + ", " + y + ")";
                break;
            case 10u:
                if (!extended) return false;
                m = "max(" + x + ", " + y + ")";
                break;
            case 11u:
                if (!extended) return false;
                m = (lang == ShaderLang::GLSL)
                    ? ("vec4(lessThan(" + x + ", " + y + "))")
                    : (lang == ShaderLang::HLSL)
                        ? ("((" + x + " < " + y + ") ? " + o4 + " : " + z4 + ")")
                        : ("float4(" + x + " < " + y + ")");
                break;
            case 12u:
                if (!extended) return false;
                m = (lang == ShaderLang::GLSL)
                    ? ("vec4(greaterThanEqual(" + x + ", " + y + "))")
                    : (lang == ShaderLang::HLSL)
                        ? ("((" + x + " >= " + y + ") ? " + o4 + " : " + z4 + ")")
                        : ("float4(" + x + " >= " + y + ")");
                break;
            case 13u:
                if (!extended) return false;
                is_arl = true;
                break;
            default:
                return false;
            }
        }

        if (ilu) {
            if (z.empty()) return false;
            switch (ilu) {
            case 1u: l = z; break;
            case 2u: l = scalarVec4("1.0 / (" + z + ").x"); break;
            case 3u:
                l = scalarVec4("(((" + z + ").x < 0.0 ? -1.0 : 1.0) * clamp(abs(1.0 / (" + z + ").x), 5.42101e-20, 1.884467e19))");
                break;
            case 4u:
                if (lang == ShaderLang::GLSL) {
                    l = scalarVec4("inversesqrt(max(abs((" + z + ").x), 1e-30))");
                } else {
                    l = scalarVec4("rsqrt(max(abs((" + z + ").x), 1e-30))");
                }
                break;
            case 5u:
                if (!extended) return false;
                pre_l = "        float _ex = (" + z + ").x; float _ef = floor(_ex);\n";
                l = v4 + "(exp2(_ef), _ex - _ef, exp2(_ex), 1.0)";
                break;
            case 6u:
                if (!extended) return false;
                pre_l = "        float _la = max(abs((" + z + ").x), 1e-30); float _le = floor(log2(_la));\n";
                l = v4 + "(_le, _la * exp2(-_le), log2(_la), 1.0)";
                break;
            case 7u:
                if (!extended) return false;
                pre_l = "        " + v4 + " _lv = " + z + ";\n"
                        "        float _lx = max(_lv.x, 0.0);\n"
                        "        float _ly = (_lv.x > 0.0 && _lv.y > 0.0) ? pow(_lv.y, clamp(_lv.w, -127.996, 127.996)) : 0.0;\n";
                l = v4 + "(1.0, _lx, _ly, 1.0)";
                break;
            default:
                return false;
            }
        }

        // Both units read old register values before either writes.
        s += "    {\n";
        if (!pre_l.empty()) s += pre_l;
        s += "        " + v4 + " m = " + m + ", l = " + l + ";\n";
        if (is_arl) {
            s += (lang == ShaderLang::HLSL)
                ? ("        a0 = (int)floor((" + x + ").x);\n")
                : ("        a0 = int(floor((" + x + ").x));\n");
        }

        const uint32_t reg = (c >> 20u) & 15u;
        const uint32_t raw_mm = (c >> 24u) & 15u;
        const uint32_t raw_im = (c >> 16u) & 15u;
        if (!extended) {
            if ((!mac && raw_mm) || (!ilu && raw_im)) return false;
            if (reg > 12u && (raw_mm || raw_im)) return false;
        }
        const uint32_t mm = (mac && !is_arl) ? raw_mm : 0u;
        const uint32_t im = ilu ? raw_im : 0u;
        if (mm && reg > 12u) return false;
        const uint32_t ilu_reg = mac ? 1u : reg;
        if (im && ilu_reg > 12u) return false;

        // Paired ILU owns r1; suppress the MAC temporary write regardless of masks.
        if (!vpWrite(s, "r" + std::to_string(reg), (ilu && reg == 1u) ? 0u : mm, "m") ||
            !vpWrite(s, "r" + std::to_string(ilu_reg), im, "l")) {
            return false;
        }

        const uint32_t om = (c >> 12u) & 15u;
        const uint32_t out = (c >> 3u) & 255u;
        const bool out_from_ilu = (c & 4u) != 0u;
        const bool out_active = om && (out_from_ilu ? (ilu != 0u) : (mac != 0u && !is_arl));
        if (out_active) {
            if (!(c & 2048u)) return false; // Constant writes unsupported.
            std::string dest;
            if (out == 0u) {
                dest = "r12";
            } else if (out == 3u || out == 5u || out == 9u || out == 10u ||
                       (extended && (out == 4u || out == 6u || out == 7u || out == 8u || out == 11u || out == 12u))) {
                dest = "o" + std::to_string(out);
            }
            if (out == 5u) wrote_o5 = true;
            if (out == 7u || out == 8u) wrote_back = true;
            if (!vpWrite(s, dest, om, out_from_ilu ? "l" : "m")) return false;
        }
        s += "    }\n";
    }

    if (lang == ShaderLang::HLSL) {
        s += "    output.position = mul(float4(r12.xyz, 1.0), wvp[0]) * r12.w;\n";
        if (extended) {
            s += "    output.color = saturate(o3);\n";
            s += "    output.lit_specular = saturate(o4.rgb);\n";
            if (wrote_back) {
                s += "    output.back_color = saturate(o7);\n";
                s += "    output.back_specular = saturate(o8.rgb);\n";
            }
            s += "    if (fog_params.x > 3.5) { output.fog = saturate(o5.x); }\n";
            s += "    else if (fog_params.x > 0.5) {\n";
            s += std::string("        float _fd = ") + (wrote_o5 ? "abs(o5.x)" : "max(output.position.w, 0.0)") + ";\n";
            s += "        float _ff = fog_params.x < 1.5 ? (fog_params.y - _fd) * fog_params.z : fog_params.x < 2.5 ? exp(-_fd * fog_params.y) : exp(-_fd * _fd * fog_params.y * fog_params.y);\n";
            s += "        output.fog = saturate(_ff);\n";
            s += "    } else { output.fog = 1.0; }\n";
            s += "    output.texcoord = o9.xy;\n";
            s += "    output.reflection_coord = o10.xy;\n";
            s += "    output.tc0 = o9;\n";
            s += "    output.tc1 = o10;\n";
            s += "    output.tc2 = o11;\n";
            s += "    output.tc3 = o12;\n";
            s += "    output.program_q = float2(o9.w, o10.w);\n";
        } else {
            s += "    output.color = o3; output.texcoord = o9.xy; output.reflection_coord = o10.xy; output.program_q = float2(o9.w, o10.w);\n";
        }
    } else if (lang == ShaderLang::MSL) {
        s += "    out.position = (u.wvp[0] * float4(r12.xyz, 1.0)) * r12.w;\n";
        s += "    out.color = saturate(o3);\n";
        s += "    out.texcoord = o9.xy;\n";
        s += "    out.reflection_coord = o10.xy;\n";
        s += "    out.program_q = float2(o9.w, o10.w);\n";
        if (extended) {
            s += "    out.lit_specular = saturate(o4.rgb);\n";
            if (wrote_back) {
                s += "    out.back_color = saturate(o7);\n";
                s += "    out.back_specular = saturate(o8.rgb);\n";
            }
            s += "    if (u.fog_params.x > 3.5) { out.fog = saturate(o5.x); }\n";
            s += "    else if (u.fog_params.x > 0.5) {\n";
            s += std::string("        float _fd = ") + (wrote_o5 ? "abs(o5.x)" : "max(out.position.w, 0.0)") + ";\n";
            s += "        float _ff = u.fog_params.x < 1.5 ? (u.fog_params.y - _fd) * u.fog_params.z : u.fog_params.x < 2.5 ? exp(-_fd * u.fog_params.y) : exp(-_fd * _fd * u.fog_params.y * u.fog_params.y);\n";
            s += "        out.fog = saturate(_ff);\n";
            s += "    } else { out.fog = 1.0; }\n";
            s += "    out.tc0 = o9;\n";
            s += "    out.tc1 = o10;\n";
            s += "    out.tc2 = o11;\n";
            s += "    out.tc3 = o12;\n";
            if (emit_point_size) {
                s += "    out.point_size = clamp(o6.x, 1.0, 64.0);\n";
            }
        }
    } else {
        s += "    gl_Position = (u.wvp[0] * vec4(r12.xyz, 1.0)) * r12.w;\n";
        s += "    v_color = clamp(o3, 0.0, 1.0);\n";
        s += "    v_texcoord = o9.xy;\n";
        s += "    v_reflection_coord = o10.xy;\n";
        s += "    v_program_q = vec2(o9.w, o10.w);\n";
        if (extended) {
            s += "    v_lit_specular = clamp(o4.rgb, 0.0, 1.0);\n";
            if (wrote_back) {
                s += "    v_back_color = clamp(o7, 0.0, 1.0);\n";
                s += "    v_back_specular = clamp(o8.rgb, 0.0, 1.0);\n";
            }
            s += "    if (u.fog_params.x > 3.5) { v_fog = clamp(o5.x, 0.0, 1.0); }\n";
            s += "    else if (u.fog_params.x > 0.5) {\n";
            s += std::string("        float _fd = ") + (wrote_o5 ? "abs(o5.x)" : "max(gl_Position.w, 0.0)") + ";\n";
            s += "        float _ff = u.fog_params.x < 1.5 ? (u.fog_params.y - _fd) * u.fog_params.z : u.fog_params.x < 2.5 ? exp(-_fd * u.fog_params.y) : exp(-_fd * _fd * u.fog_params.y * u.fog_params.y);\n";
            s += "        v_fog = clamp(_ff, 0.0, 1.0);\n";
            s += "    } else { v_fog = 1.0; }\n";
            s += "    v_tc0 = o9;\n";
            s += "    v_tc1 = o10;\n";
            s += "    v_tc2 = o11;\n";
            s += "    v_tc3 = o12;\n";
            if (emit_point_size) {
                s += "    gl_PointSize = clamp(o6.x, 1.0, 64.0);\n";
            }
        }
    }

    body = std::move(s);
    return true;
}

std::string sampleStageExpr(ShaderLang lang, uint32_t stage, const std::string &uv_expr)
{
    static const char *const kGlslTex[4] = {"guest_texture", "stage1_tex", "stage2_tex", "stage3_tex"};
    static const char *const kMslTex[4] = {"guest_texture", "alpha_mask", "stage2_tex", "stage3_tex"};
    static const char *const kMslSamp[4] = {"guest_sampler", "mask_sampler", "stage2_sampler", "stage3_sampler"};
    static const char *const kHlslTex[4] = {"guest_texture", "alpha_mask", "stage2_tex", "stage3_tex"};
    static const char *const kHlslSamp[4] = {"guest_sampler", "mask_sampler", "stage2_sampler", "stage3_sampler"};
    static const char *const kScaleComp[4] = {"ef.tex_scale_01.xy", "ef.tex_scale_01.zw",
                                              "ef.tex_scale_23.xy", "ef.tex_scale_23.zw"};
    static const char *const kBoundComp[4] = {"ef.tex_bound.x", "ef.tex_bound.y",
                                              "ef.tex_bound.z", "ef.tex_bound.w"};
    const std::string scaled_uv = "(" + uv_expr + ") * " + kScaleComp[stage];
    std::string raw;
    if (lang == ShaderLang::GLSL) {
        raw = "texture(" + std::string(kGlslTex[stage]) + ", " + scaled_uv + ")";
    } else if (lang == ShaderLang::MSL) {
        raw = std::string(kMslTex[stage]) + ".sample(" + kMslSamp[stage] + ", " + scaled_uv + ")";
    } else {
        raw = std::string(kHlslTex[stage]) + ".Sample(" + kHlslSamp[stage] + ", " + scaled_uv + ")";
    }
    return "(" + std::string(kBoundComp[stage]) + " > 0.5 ? " + raw + " : " + splat4(lang, "1.0") + ")";
}

std::string psRegName(uint32_t reg, int stage_idx, bool unique_c0, bool unique_c1, bool is_final)
{
    switch (reg) {
    case 0x0u: return "ps_zero";
    case 0x1u: return is_final ? "ef.ps_fc0" : ("ef.ps_c0[" + std::to_string(unique_c0 ? stage_idx : 0) + "]");
    case 0x2u: return is_final ? "ef.ps_fc1" : ("ef.ps_c1[" + std::to_string(unique_c1 ? stage_idx : 0) + "]");
    case 0x3u: return "ps_fog";
    case 0x4u: return "ps_v0";
    case 0x5u: return "ps_v1";
    case 0x8u: return "t0";
    case 0x9u: return "t1";
    case 0xAu: return "t2";
    case 0xBu: return "t3";
    case 0xCu: return "r0";
    case 0xDu: return "r1";
    case 0xEu: return is_final ? "fc_sum" : "ps_zero";
    case 0xFu: return is_final ? "fc_prod" : "ps_zero";
    default: return "ps_zero";
    }
}

std::string psDstName(uint32_t reg)
{
    switch (reg) {
    case 0x4u: return "ps_v0";
    case 0x5u: return "ps_v1";
    case 0x8u: return "t0";
    case 0x9u: return "t1";
    case 0xAu: return "t2";
    case 0xBu: return "t3";
    case 0xCu: return "r0";
    case 0xDu: return "r1";
    default: return {};
    }
}

std::string psApplyInputMapping(ShaderLang lang, uint32_t mapping, const std::string &x, bool is_vec3)
{
    const std::string z0 = is_vec3 ? splat3(lang, "0.0") : "0.0";
    const std::string o1 = is_vec3 ? splat3(lang, "1.0") : "1.0";
    const std::string h5 = is_vec3 ? splat3(lang, "0.5") : "0.5";
    switch (mapping & 7u) {
    case 0u: // UNSIGNED_IDENTITY
        return "max(" + x + ", " + z0 + ")";
    case 1u: // UNSIGNED_INVERT
        return "(" + o1 + " - " + clamp01(lang, x) + ")";
    case 2u: // EXPAND_NORMAL
        return "(2.0 * max(" + x + ", " + z0 + ") - " + o1 + ")";
    case 3u: // EXPAND_NEGATE
        return "(-2.0 * max(" + x + ", " + z0 + ") + " + o1 + ")";
    case 4u: // HALF_BIAS_NORMAL
        return "(max(" + x + ", " + z0 + ") - " + h5 + ")";
    case 5u: // HALF_BIAS_NEGATE
        return "(" + h5 + " - max(" + x + ", " + z0 + "))";
    case 6u: // SIGNED_IDENTITY
        return x;
    case 7u: // SIGNED_NEGATE
        return "(-(" + x + "))";
    default:
        return x;
    }
}

std::string psRgbInput(ShaderLang lang, uint32_t byte_val, int stage_idx,
                       bool unique_c0, bool unique_c1, bool is_final)
{
    const uint32_t reg = byte_val & 0x0fu;
    const bool alpha_chan = (byte_val & 0x10u) != 0u;
    const uint32_t mapping = (byte_val >> 5u) & 7u;
    const std::string r = psRegName(reg, stage_idx, unique_c0, unique_c1, is_final);
    const std::string swiz = alpha_chan ? (r + ".aaa") : (r + ".rgb");
    if (is_final) {
        // Final combiner inputs support UNSIGNED_IDENTITY (0) and UNSIGNED_INVERT (1).
        // Preserve unclamped fc_sum (0x0E) when the final combiner's clamp_sum flag is clear.
        if (mapping == 1u) return "(" + splat3(lang, "1.0") + " - " + clamp01(lang, swiz) + ")";
        if (reg == 0x0Eu) return "max(" + swiz + ", " + splat3(lang, "0.0") + ")";
        return clamp01(lang, swiz);
    }
    return psApplyInputMapping(lang, mapping, swiz, true);
}

std::string psAlphaInput(ShaderLang lang, uint32_t byte_val, int stage_idx,
                         bool unique_c0, bool unique_c1, bool is_final)
{
    const uint32_t reg = byte_val & 0x0fu;
    const bool alpha_chan = (byte_val & 0x10u) != 0u;
    const uint32_t mapping = (byte_val >> 5u) & 7u;
    const std::string r = psRegName(reg, stage_idx, unique_c0, unique_c1, is_final);
    const std::string swiz = alpha_chan ? (r + ".a") : (r + ".b");
    if (is_final) {
        if (mapping == 1u) return "(1.0 - " + clamp01(lang, swiz) + ")";
        return clamp01(lang, swiz);
    }
    return psApplyInputMapping(lang, mapping, swiz, false);
}

std::string psScaleBias(ShaderLang lang, const std::string &val, bool bias, uint32_t scale, bool is_vec3)
{
    std::string e = val;
    if (bias) {
        e = "(" + e + " - " + (is_vec3 ? splat3(lang, "0.5") : "0.5") + ")";
    }
    switch (scale & 3u) {
    case 1u: e = "(" + e + " * 2.0)"; break;
    case 2u: e = "(" + e + " * 4.0)"; break;
    case 3u: e = "(" + e + " * 0.5)"; break;
    default: break;
    }
    const std::string lo = is_vec3 ? splat3(lang, "-1.0") : "-1.0";
    const std::string hi = is_vec3 ? splat3(lang, "1.0") : "1.0";
    return "clamp(" + e + ", " + lo + ", " + hi + ")";
}

std::string psDotMapVec3(ShaderLang lang, const std::string &rgb, uint32_t map)
{
    switch (map & 7u) {
    case 0u: // ZERO_TO_ONE
        return clamp01(lang, rgb);
    case 1u: // MINUS1_TO_1_D3D
    case 2u: // MINUS1_TO_1_GL
    case 3u: // MINUS1_TO_1
        return "(2.0 * " + rgb + " - " + splat3(lang, "1.0") + ")";
    default:
        return "(2.0 * " + rgb + " - " + splat3(lang, "1.0") + ")";
    }
}

bool translatePixelProgram(ShaderLang lang, const RecompD3dPixelShader &ps, std::string &body, bool two_sided)
{
    body.clear();
    if (!ps.enabled) return false;

    const std::string v4 = vec4Type(lang);
    const std::string v3 = vec3Type(lang);
    const std::string v2 = vec2Type(lang);
    const std::string discard_stmt = (lang == ShaderLang::MSL) ? "discard_fragment();" : "discard;";
    const std::string tc_prefix = (lang == ShaderLang::GLSL) ? "v_tc" : (lang == ShaderLang::MSL) ? "in.tc" : "input.tc";
    const std::string col_in = (lang == ShaderLang::GLSL) ? "v_color" : (lang == ShaderLang::MSL) ? "in.color" : "input.color";
    const std::string spec_in = (lang == ShaderLang::GLSL) ? "v_lit_specular" : (lang == ShaderLang::MSL) ? "in.lit_specular" : "input.lit_specular";
    const std::string back_col_in = (lang == ShaderLang::GLSL) ? "v_back_color" : (lang == ShaderLang::MSL) ? "in.back_color" : "input.back_color";
    const std::string back_spec_in = (lang == ShaderLang::GLSL) ? "v_back_specular" : (lang == ShaderLang::MSL) ? "in.back_specular" : "input.back_specular";
    const std::string front_expr = (lang == ShaderLang::GLSL) ? "gl_FrontFacing" : "front_facing";
    const std::string fog_in = (lang == ShaderLang::GLSL) ? "v_fog" : (lang == ShaderLang::MSL) ? "in.fog" : "input.fog";
    const std::string fog_col = (lang == ShaderLang::HLSL) ? "fog_color.rgb" : "u.fog_color.rgb";

    const std::string z4 = splat4(lang, "0.0");
    std::string s;
    s.reserve(4096);
    s += "    " + v4 + " ps_zero = " + z4 + ";\n";
    if (two_sided) {
        s += "    " + v4 + " ps_v0 = (" + front_expr + ") ? " + col_in + " : " + back_col_in + ";\n";
        s += "    " + v4 + " ps_v1 = " + v4 + "((" + front_expr + ") ? " + spec_in + " : " + back_spec_in + ", 1.0);\n";
    } else {
        s += "    " + v4 + " ps_v0 = " + col_in + ";\n";
        s += "    " + v4 + " ps_v1 = " + v4 + "(" + spec_in + ", 1.0);\n";
    }
    s += "    " + v4 + " ps_fog = " + v4 + "(" + fog_col + ", " + fog_in + ");\n";
    s += "    " + v4 + " t0 = " + z4 + ", t1 = " + z4 + ", t2 = " + z4 + ", t3 = " + z4 + ";\n";
    s += "    float dot_s0 = 0.0, dot_s1 = 0.0, dot_s2 = 0.0, dot_s3 = 0.0;\n";

    // Stage 0..3 texture addressing
    const uint32_t in_stage[4] = {
        0u,
        0u,
        (ps.input_texture >> 16u) & 1u,
        (ps.input_texture >> 20u) & 3u,
    };
    const uint32_t dot_map[4] = {
        0u,
        (ps.dot_mapping >> 0u) & 7u,
        (ps.dot_mapping >> 4u) & 7u,
        (ps.dot_mapping >> 8u) & 7u,
    };

    for (uint32_t st = 0u; st < 4u; ++st) {
        const uint32_t mode = (ps.texture_modes >> (st * 5u)) & 0x1fu;
        const std::string tc = tc_prefix + std::to_string(st);
        const std::string tdst = "t" + std::to_string(st);
        const std::string tprev = "t" + std::to_string(in_stage[st] < st ? in_stage[st] : 0u);
        const std::string inv_w = "(abs(" + tc + ".w) > 1e-6 ? (1.0 / " + tc + ".w) : 1.0)";

        switch (mode) {
        case 0x00u: // NONE
            break;
        case 0x01u: // PROJECT2D
        case 0x02u: // PROJECT3D (2D fallback)
        {
            static const char *const kBoundComp[4] = {"ef.tex_bound.x", "ef.tex_bound.y", "ef.tex_bound.z", "ef.tex_bound.w"};
            static const char *const kScaleComp[4] = {"ef.tex_scale_01.xy", "ef.tex_scale_01.zw", "ef.tex_scale_23.xy", "ef.tex_scale_23.zw"};
            s += "    {\n";
            s += "        " + v4 + " _ts = " + sampleStageExpr(lang, st, tc + ".xy * " + inv_w) + ";\n";
            s += "        if (" + std::string(kBoundComp[st]) + " > 1.5) {\n";
            s += "            " + v2 + " _suv = (" + tc + ".xy * " + inv_w + ") * " + std::string(kScaleComp[st]) + ";\n";
            s += "            float _sz = " + tc + ".z * " + inv_w + ";\n";
            s += "            float _dmax = (" + std::string(kBoundComp[st]) + " > 2.5) ? 65535.0 : 16777215.0;\n";
            s += "            float _dbias = (" + std::string(kBoundComp[st]) + " > 2.5) ? 0.004 : 0.002;\n";
            s += "            float _pz = (_sz > 1.5) ? (_sz / _dmax) : _sz;\n";
            s += "            bool _in_map = (" + tc + ".w > 0.0 && _suv.x >= 0.0 && _suv.x <= 1.0 && _suv.y >= 0.0 && _suv.y <= 1.0 && _pz > 0.0 && _pz <= 1.0);\n";
            s += "            float _lit = _in_map ? ((_pz - _dbias <= _ts.r) ? 1.0 : 0.0) : 1.0;\n";
            s += "            " + tdst + " = " + splat4(lang, "_lit") + ";\n";
            s += "        } else {\n";
            s += "            " + tdst + " = _ts;\n";
            s += "        }\n";
            s += "    }\n";
            break;
        }
        case 0x03u: // CUBEMAP (2D spherical/hemisphere projection fallback for 2D textures)
            s += "    {\n";
            s += "        " + v3 + " _d = normalize(" + tc + ".xyz + " + v3 + "(0.0, 0.0, 1e-6));\n";
            s += "        " + v2 + " _cuv = _d.xy * 0.5 + " + splat2(lang, "0.5") + ";\n";
            s += "        " + tdst + " = " + sampleStageExpr(lang, st, "_cuv") + ";\n";
            s += "    }\n";
            break;
        case 0x04u: // PASSTHRU
            s += "    " + tdst + " = " + clamp01(lang, tc) + ";\n";
            break;
        case 0x05u: { // CLIPPLANE
            const uint32_t cmp = (ps.compare_mode >> (st * 4u)) & 0xfu;
            for (unsigned ch = 0u; ch < 4u; ++ch) {
                const char cch = "xyzw"[ch];
                const bool gt = (cmp & (1u << ch)) != 0u;
                s += "    if (" + tc + "." + cch + (gt ? " >= 0.0) " : " < 0.0) ") + discard_stmt + "\n";
            }
            break;
        }
        case 0x06u: // BUMPENVMAP
        case 0x07u: // BUMPENVMAPLUM
            s += "    {\n";
            s += "        " + v2 + " _b = clamp((" + tprev + ".rg * 255.0 - " + splat2(lang, "128.0") + ") / 127.0, " + splat2(lang, "-1.0") + ", " + splat2(lang, "1.0") + ");\n";
            s += "        " + v4 + " _bm = ef.bump_mat[" + std::to_string(st) + "];\n";
            s += "        " + v2 + " _buv = " + tc + ".xy * " + inv_w + " + " + v2 + "(dot(_b, _bm.xy), dot(_b, _bm.zw));\n";
            s += "        " + tdst + " = " + sampleStageExpr(lang, st, "_buv") + ";\n";
            if (mode == 0x07u) {
                s += "        float _lum = " + clamp01(lang, tprev + ".b * ef.bump_lum[" + std::to_string(st) + "].x + ef.bump_lum[" + std::to_string(st) + "].y") + ";\n";
                s += "        " + tdst + ".rgb *= _lum;\n";
            }
            s += "    }\n";
            break;
        case 0x09u: // DOT_ST
            s += "    dot_s" + std::to_string(st) + " = dot(" + tc + ".xyz, " + psDotMapVec3(lang, tprev + ".rgb", dot_map[st]) + ");\n";
            if (st >= 1u) {
                s += "    " + tdst + " = " + sampleStageExpr(lang, st, v2 + "(dot_s" + std::to_string(st - 1u) + ", dot_s" + std::to_string(st) + ")") + ";\n";
            }
            break;
        case 0x0Au: // DOT_ZW
        case 0x0Bu: // DOT_RFLCT_DIFF
        case 0x11u: // DOTPRODUCT
            s += "    dot_s" + std::to_string(st) + " = dot(" + tc + ".xyz, " + psDotMapVec3(lang, tprev + ".rgb", dot_map[st]) + ");\n";
            break;
        case 0x0Cu: // DOT_RFLCT_SPEC
        case 0x0Eu: // DOT_STR_CUBE
        case 0x12u: // DOT_RFLCT_SPEC_CONST
            s += "    dot_s" + std::to_string(st) + " = dot(" + tc + ".xyz, " + psDotMapVec3(lang, tprev + ".rgb", dot_map[st]) + ");\n";
            if (st >= 2u) {
                s += "    {\n";
                s += "        " + v3 + " _dn = normalize(" + v3 + "(dot_s" + std::to_string(st - 2u) + ", dot_s" + std::to_string(st - 1u) + ", dot_s" + std::to_string(st) + ") + " + v3 + "(0.0, 0.0, 1e-6));\n";
                s += "        " + tdst + " = " + sampleStageExpr(lang, st, "_dn.xy * 0.5 + " + splat2(lang, "0.5")) + ";\n";
                s += "    }\n";
            }
            break;
        case 0x0Du: // DOT_STR_3D
            s += "    dot_s" + std::to_string(st) + " = dot(" + tc + ".xyz, " + psDotMapVec3(lang, tprev + ".rgb", dot_map[st]) + ");\n";
            if (st >= 2u) {
                s += "    " + tdst + " = " + sampleStageExpr(lang, st, v2 + "(dot_s" + std::to_string(st - 2u) + ", dot_s" + std::to_string(st - 1u) + ")") + ";\n";
            }
            break;
        case 0x0Fu: // DPNDNT_AR
            s += "    " + tdst + " = " + sampleStageExpr(lang, st, v2 + "(" + tprev + ".a, " + tprev + ".r)") + ";\n";
            break;
        case 0x10u: // DPNDNT_GB
            s += "    " + tdst + " = " + sampleStageExpr(lang, st, v2 + "(" + tprev + ".g, " + tprev + ".b)") + ";\n";
            break;
        default:
            // Graceful fallback to 2D sample for any rare mode.
            s += "    " + tdst + " = " + sampleStageExpr(lang, st, tc + ".xy * " + inv_w) + ";\n";
            break;
        }
        if (mode != 0x00u && mode != 0x04u && mode != 0x05u) {
            static const char *const kBoundComp[4] = {"ef.tex_bound.x", "ef.tex_bound.y", "ef.tex_bound.z", "ef.tex_bound.w"};
            s += "    if (ef.ff_alpha[" + std::to_string(st) + "].w > 0.5 && " + std::string(kBoundComp[st]) + " > 0.5 && " + tdst + ".a < (0.5 / 255.0)) " + discard_stmt + "\n";
        }
    }

    // NV2A aliases r0 = t0 on entry to combiner stage 0.
    s += "    " + v4 + " r0 = t0;\n";
    s += "    " + v4 + " r1 = " + z4 + ";\n";

    uint32_t stage_count = ps.combiner_count & 0x0fu;
    if (stage_count > 8u) stage_count = 8u;
    // Xbox D3D8 PS_COMBINERCOUNT: bit 8 = MUX_MSB, bit 12 = UNIQUE_C0, bit 16 = UNIQUE_C1.
    const bool mux_msb = (ps.combiner_count & 0x00000100u) != 0u;
    const bool unique_c0 = (ps.combiner_count & 0x00001000u) != 0u;
    const bool unique_c1 = (ps.combiner_count & 0x00010000u) != 0u;

    for (uint32_t i = 0u; i < stage_count; ++i) {
        const uint32_t rgb_in = ps.rgb_inputs[i];
        const uint32_t alpha_in = ps.alpha_inputs[i];
        const uint32_t rgb_out = ps.rgb_outputs[i];
        const uint32_t alpha_out = ps.alpha_outputs[i];

        const uint32_t rgb_cd_dst = rgb_out & 0x0fu;
        const uint32_t rgb_ab_dst = (rgb_out >> 4u) & 0x0fu;
        const uint32_t rgb_sum_dst = (rgb_out >> 8u) & 0x0fu;
        const bool rgb_ab_dot = (rgb_out & 0x1000u) != 0u;
        const bool rgb_cd_dot = (rgb_out & 0x2000u) != 0u;
        const bool rgb_mux = (rgb_out & 0x4000u) != 0u;
        const bool rgb_bias = (rgb_out & 0x8000u) != 0u;
        const uint32_t rgb_scale = (rgb_out >> 16u) & 3u;
        const bool ab_blue_to_alpha = (rgb_out & 0x40000u) != 0u;
        const bool cd_blue_to_alpha = (rgb_out & 0x80000u) != 0u;

        const uint32_t a_cd_dst = alpha_out & 0x0fu;
        const uint32_t a_ab_dst = (alpha_out >> 4u) & 0x0fu;
        const uint32_t a_sum_dst = (alpha_out >> 8u) & 0x0fu;
        const bool a_mux = (alpha_out & 0x4000u) != 0u;
        const bool a_bias = (alpha_out & 0x8000u) != 0u;
        const uint32_t a_scale = (alpha_out >> 16u) & 3u;

        s += "    {\n";
        if (mux_msb) {
            s += "        bool _mux = (r0.a >= 0.5);\n";
        } else if (lang == ShaderLang::HLSL) {
            s += "        bool _mux = (fmod(floor(saturate(r0.a) * 255.0 + 0.5), 2.0) >= 0.5);\n";
        } else if (lang == ShaderLang::MSL) {
            s += "        bool _mux = (fmod(floor(saturate(r0.a) * 255.0 + 0.5), 2.0) >= 0.5);\n";
        } else {
            s += "        bool _mux = (mod(floor(clamp(r0.a, 0.0, 1.0) * 255.0 + 0.5), 2.0) >= 0.5);\n";
        }
        // RGB portion
        if (rgb_ab_dst || rgb_cd_dst || rgb_sum_dst) {
            const std::string ra = psRgbInput(lang, (rgb_in >> 24u) & 0xffu, static_cast<int>(i), unique_c0, unique_c1, false);
            const std::string rb = psRgbInput(lang, (rgb_in >> 16u) & 0xffu, static_cast<int>(i), unique_c0, unique_c1, false);
            const std::string rc = psRgbInput(lang, (rgb_in >> 8u) & 0xffu, static_cast<int>(i), unique_c0, unique_c1, false);
            const std::string rd = psRgbInput(lang, rgb_in & 0xffu, static_cast<int>(i), unique_c0, unique_c1, false);
            s += "        " + v3 + " _ra = " + ra + ", _rb = " + rb + ", _rc = " + rc + ", _rd = " + rd + ";\n";
            if (rgb_ab_dot) {
                s += "        " + v3 + " _rab = " + splat3(lang, "dot(_ra, _rb)") + ";\n";
            } else {
                s += "        " + v3 + " _rab = _ra * _rb;\n";
            }
            if (rgb_cd_dot) {
                s += "        " + v3 + " _rcd = " + splat3(lang, "dot(_rc, _rd)") + ";\n";
            } else {
                s += "        " + v3 + " _rcd = _rc * _rd;\n";
            }
            if (rgb_sum_dst) {
                const std::string raw_sum = rgb_mux ? "(_mux ? _rcd : _rab)" : "(_rab + _rcd)";
                s += "        " + v3 + " _rsum = " + psScaleBias(lang, raw_sum, rgb_bias, rgb_scale, true) + ";\n";
            }
            if (rgb_ab_dst) {
                s += "        " + v3 + " _rab_o = " + psScaleBias(lang, "_rab", rgb_bias, rgb_scale, true) + ";\n";
            }
            if (rgb_cd_dst) {
                s += "        " + v3 + " _rcd_o = " + psScaleBias(lang, "_rcd", rgb_bias, rgb_scale, true) + ";\n";
            }
        }
        // Alpha portion
        if (a_ab_dst || a_cd_dst || a_sum_dst) {
            const std::string aa = psAlphaInput(lang, (alpha_in >> 24u) & 0xffu, static_cast<int>(i), unique_c0, unique_c1, false);
            const std::string ab = psAlphaInput(lang, (alpha_in >> 16u) & 0xffu, static_cast<int>(i), unique_c0, unique_c1, false);
            const std::string ac = psAlphaInput(lang, (alpha_in >> 8u) & 0xffu, static_cast<int>(i), unique_c0, unique_c1, false);
            const std::string ad = psAlphaInput(lang, alpha_in & 0xffu, static_cast<int>(i), unique_c0, unique_c1, false);
            s += "        float _aab = (" + aa + ") * (" + ab + ");\n";
            s += "        float _acd = (" + ac + ") * (" + ad + ");\n";
            if (a_sum_dst) {
                const std::string raw_sum = a_mux ? "(_mux ? _acd : _aab)" : "(_aab + _acd)";
                s += "        float _asum = " + psScaleBias(lang, raw_sum, a_bias, a_scale, false) + ";\n";
            }
            if (a_ab_dst) {
                s += "        float _aab_o = " + psScaleBias(lang, "_aab", a_bias, a_scale, false) + ";\n";
            }
            if (a_cd_dst) {
                s += "        float _acd_o = " + psScaleBias(lang, "_acd", a_bias, a_scale, false) + ";\n";
            }
        }
        // Commit stage outputs after all inputs have been read.
        if (rgb_ab_dst) {
            const std::string dst = psDstName(rgb_ab_dst);
            if (!dst.empty()) {
                s += "        " + dst + ".rgb = _rab_o;\n";
                if (ab_blue_to_alpha) s += "        " + dst + ".a = _rab_o.b;\n";
            }
        }
        if (rgb_cd_dst) {
            const std::string dst = psDstName(rgb_cd_dst);
            if (!dst.empty()) {
                s += "        " + dst + ".rgb = _rcd_o;\n";
                if (cd_blue_to_alpha) s += "        " + dst + ".a = _rcd_o.b;\n";
            }
        }
        if (rgb_sum_dst) {
            const std::string dst = psDstName(rgb_sum_dst);
            if (!dst.empty()) s += "        " + dst + ".rgb = _rsum;\n";
        }
        if (a_ab_dst) {
            const std::string dst = psDstName(a_ab_dst);
            if (!dst.empty()) s += "        " + dst + ".a = _aab_o;\n";
        }
        if (a_cd_dst) {
            const std::string dst = psDstName(a_cd_dst);
            if (!dst.empty()) s += "        " + dst + ".a = _acd_o;\n";
        }
        if (a_sum_dst) {
            const std::string dst = psDstName(a_sum_dst);
            if (!dst.empty()) s += "        " + dst + ".a = _asum;\n";
        }
        s += "    }\n";
    }

    // Final combiner. In Xbox D3D8, PSFinalCombinerInputsABCD == 0 and
    // PSFinalCombinerInputsEFG == 0 selects the default final combiner:
    // RGB = fog ? mix(fog_color, r0.rgb, fog.a) : r0.rgb, A = r0.a.
    if (ps.final_abcd == 0u && ps.final_efg == 0u) {
        const std::string fog_en = (lang == ShaderLang::HLSL) ? "fog_params.x" : "u.fog_params.x";
        const std::string mix_fn = (lang == ShaderLang::HLSL) ? "lerp" : "mix";
        s += "    {\n";
        s += "        " + v3 + " _fc_rgb = " + clamp01(lang, "r0.rgb") + ";\n";
        s += "        if (" + fog_en + " > 0.5) _fc_rgb = " + mix_fn + "(" + fog_col + ", _fc_rgb, " + fog_in + ");\n";
        s += "        shaded = " + v4 + "(_fc_rgb, " + clamp01(lang, "r0.a") + ");\n";
        s += "    }\n";
    } else {
        const uint32_t fc_flags = ps.final_efg & 0xffu;
        const bool clamp_sum = (fc_flags & 0x80u) != 0u;
        const bool comp_v1 = (fc_flags & 0x40u) != 0u;
        const bool comp_r0 = (fc_flags & 0x20u) != 0u;
        const std::string o3 = splat3(lang, "1.0");
        const std::string fc_v1 = comp_v1 ? ("(" + o3 + " - " + clamp01(lang, "ps_v1.rgb") + ")") : clamp01(lang, "ps_v1.rgb");
        const std::string fc_r0 = comp_r0 ? ("(" + o3 + " - " + clamp01(lang, "r0.rgb") + ")") : clamp01(lang, "r0.rgb");

        s += "    {\n";
        s += "        " + v4 + " fc_sum = " + v4 + "(" + (clamp_sum ? clamp01(lang, fc_r0 + " + " + fc_v1) : ("(" + fc_r0 + " + " + fc_v1 + ")")) + ", 0.0);\n";
        const std::string fe = psRgbInput(lang, (ps.final_efg >> 24u) & 0xffu, 0, false, false, true);
        const std::string ff = psRgbInput(lang, (ps.final_efg >> 16u) & 0xffu, 0, false, false, true);
        s += "        " + v4 + " fc_prod = " + v4 + "((" + fe + ") * (" + ff + "), 0.0);\n";
        const std::string fa = psRgbInput(lang, (ps.final_abcd >> 24u) & 0xffu, 0, false, false, true);
        const std::string fb = psRgbInput(lang, (ps.final_abcd >> 16u) & 0xffu, 0, false, false, true);
        const std::string fc = psRgbInput(lang, (ps.final_abcd >> 8u) & 0xffu, 0, false, false, true);
        const std::string fd = psRgbInput(lang, ps.final_abcd & 0xffu, 0, false, false, true);
        const std::string fg = psAlphaInput(lang, (ps.final_efg >> 8u) & 0xffu, 0, false, false, true);
        s += "        " + v3 + " _fa = " + fa + ";\n";
        s += "        " + v3 + " _fc_rgb = " + clamp01(lang, "_fa * (" + fb + ") + (" + o3 + " - _fa) * (" + fc + ") + (" + fd + ")") + ";\n";
        s += "        float _fc_a = " + clamp01(lang, fg) + ";\n";
        s += "        shaded = " + v4 + "(_fc_rgb, _fc_a);\n";
        s += "    }\n";
    }

    body = std::move(s);
    return true;
}

inline void fnvMix32(uint64_t &h, uint32_t v)
{
    h = (h ^ v) * 0x100000001b3ull;
}

} // namespace

bool recomp_d3d_vertex_program_source(
    const uint32_t (*tokens)[4], uint32_t count, std::string &body)
{
    return translateVertexProgram(ShaderLang::HLSL, tokens, count, nullptr, false, body);
}

bool recomp_d3d_vertex_program_msl_source(
    const uint32_t (*tokens)[4], uint32_t count, std::string &body)
{
    return translateVertexProgram(ShaderLang::MSL, tokens, count, nullptr, false, body);
}

bool recomp_d3d_vertex_program_glsl_source(
    const uint32_t (*tokens)[4], uint32_t count, std::string &body)
{
    return translateVertexProgram(ShaderLang::GLSL, tokens, count, nullptr, false, body);
}

bool recomp_d3d_vertex_program_source_ex(
    const uint32_t (*tokens)[4], uint32_t count,
    const RecompD3dProgramAttr *attrs, bool emit_point_size, std::string &body)
{
    return translateVertexProgram(ShaderLang::HLSL, tokens, count, attrs, emit_point_size, body);
}

bool recomp_d3d_vertex_program_msl_source_ex(
    const uint32_t (*tokens)[4], uint32_t count,
    const RecompD3dProgramAttr *attrs, bool emit_point_size, std::string &body)
{
    return translateVertexProgram(ShaderLang::MSL, tokens, count, attrs, emit_point_size, body);
}

bool recomp_d3d_vertex_program_glsl_source_ex(
    const uint32_t (*tokens)[4], uint32_t count,
    const RecompD3dProgramAttr *attrs, bool emit_point_size, std::string &body)
{
    return translateVertexProgram(ShaderLang::GLSL, tokens, count, attrs, emit_point_size, body);
}

bool recomp_d3d_vertex_program_uses_back_color(
    const uint32_t (*tokens)[4], uint32_t count)
{
    if (!tokens || !count || count > 136u) return false;
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t a = tokens[i][1];
        const uint32_t c = tokens[i][3];
        const uint32_t mac = (a >> 21u) & 15u;
        const uint32_t ilu = (a >> 25u) & 7u;
        const uint32_t om = (c >> 12u) & 15u;
        const uint32_t out = (c >> 3u) & 255u;
        const bool out_from_ilu = (c & 4u) != 0u;
        const bool out_active = om && (out_from_ilu ? (ilu != 0u) : (mac != 0u && mac != 13u));
        if (out_active && (out == 7u || out == 8u)) return true;
    }
    return false;
}

bool recomp_d3d_vertex_program_writes_point_size(
    const uint32_t (*tokens)[4], uint32_t count)
{
    if (!tokens || !count || count > 136u) return false;
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t a = tokens[i][1];
        const uint32_t c = tokens[i][3];
        const uint32_t mac = (a >> 21u) & 15u;
        const uint32_t ilu = (a >> 25u) & 7u;
        const uint32_t om = (c >> 12u) & 15u;
        const uint32_t out = (c >> 3u) & 255u;
        const bool out_from_ilu = (c & 4u) != 0u;
        const bool out_active = om && (out_from_ilu ? (ilu != 0u) : (mac != 0u && mac != 13u));
        if (out_active && out == 6u) return true;
    }
    return false;
}

uint64_t recomp_d3d_program_attrs_hash(const RecompD3dProgramAttr attrs[16])
{
    uint64_t h = 0xcbf29ce484222325ull;
    if (!attrs) return 0u;
    for (uint32_t i = 0u; i < 16u; ++i) {
        const uint32_t packed = static_cast<uint32_t>(attrs[i].type) |
                                (static_cast<uint32_t>(attrs[i].stream) << 8u) |
                                (static_cast<uint32_t>(attrs[i].offset) << 16u);
        fnvMix32(h, packed);
    }
    return h;
}

uint64_t recomp_d3d_pixel_shader_hash(const RecompD3dPixelShader &ps)
{
    if (!ps.enabled) return 0u;
    uint64_t h = 0xcbf29ce484222325ull;
    const uint32_t stages = (ps.combiner_count & 0x0fu) <= 8u ? (ps.combiner_count & 0x0fu) : 8u;
    fnvMix32(h, ps.combiner_count);
    fnvMix32(h, ps.texture_modes);
    fnvMix32(h, ps.dot_mapping);
    fnvMix32(h, ps.input_texture);
    fnvMix32(h, ps.compare_mode);
    fnvMix32(h, ps.final_abcd);
    fnvMix32(h, ps.final_efg);
    for (uint32_t i = 0u; i < stages; ++i) {
        fnvMix32(h, ps.alpha_inputs[i]);
        fnvMix32(h, ps.rgb_inputs[i]);
        fnvMix32(h, ps.alpha_outputs[i]);
        fnvMix32(h, ps.rgb_outputs[i]);
    }
    return h ? h : 1u;
}

bool recomp_d3d_pixel_program_glsl_source(
    const RecompD3dPixelShader &ps, std::string &body, bool two_sided)
{
    return translatePixelProgram(ShaderLang::GLSL, ps, body, two_sided);
}

bool recomp_d3d_pixel_program_msl_source(
    const RecompD3dPixelShader &ps, std::string &body, bool two_sided)
{
    return translatePixelProgram(ShaderLang::MSL, ps, body, two_sided);
}

bool recomp_d3d_pixel_program_hlsl_source(
    const RecompD3dPixelShader &ps, std::string &body, bool two_sided)
{
    return translatePixelProgram(ShaderLang::HLSL, ps, body, two_sided);
}
