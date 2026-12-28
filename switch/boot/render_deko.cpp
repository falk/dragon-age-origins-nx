// The ring's draws on deko3d (phase 5): a RenderSink that hands every draw, resolve and swap to
// rexglue-sdk-nx's RenderDk (switch/renderdk), with the shaders from the offline library
// (<root>/shaders/dao_shaders.lib, switch/shaders/dao_pack.cpp). Each shader the game loads is
// looked up by its key (dao_microcode.h); a draw whose vertex shader isn't in the library is
// skipped (D3D's own shaders, for now). Like a game's ring reader in the SDK, it keeps the
// generations RenderDk compares (constants, fetch constants, framing, the shaders), creates the
// renderer on the ring thread at its first use, and presents each Swap into the window's
// swapchain (switch/renderdk/dao/glue.cpp). DAO_RENDER=deko.
#include "stdafx.h"
#include "kernel/memory.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>

#include <switch.h>

#include <rex/system/xmemory.h>
#include <rex/x360/decoder.h>
#include <rex/x360/deko/render.h>
#include <rex/x360/request.h>
#include <rex/x360/shader_entry.h>

#include "dao_render.h"
#include "gpu/command_processor.h"
#include "../shaders/dao_microcode.h"

void DaoLog(const char* text);   // switch/boot/main.cpp

namespace
{
    namespace fs = std::filesystem;

    // One library entry: what RenderDk reads, and the SPIR-V its span points into.
    struct LibraryShader
    {
        rex::x360::ShaderEntry entry;
        std::vector<uint32_t> spirv;
        std::string name;
    };

    struct Reader
    {
        const uint8_t* at;
        const uint8_t* end;

        bool Has(size_t size) const { return size_t(end - at) >= size; }
        template<typename T> T Get()
        {
            T value{};
            if (Has(sizeof(T)))
                std::memcpy(&value, at, sizeof(T));
            at += sizeof(T);
            return value;
        }
        std::span<const uint8_t> Block()
        {
            const uint32_t size = Get<uint32_t>();
            if (!Has(size))
            {
                at = end;
                return {};
            }
            std::span<const uint8_t> block(at, size);
            at += size;
            return block;
        }
    };

    size_t FindMatchingParen(std::string_view s, size_t openParen)
    {
        int depth = 1;
        for (size_t i = openParen + 1; i < s.size(); ++i)
        {
            if (s[i] == '(')
                ++depth;
            else if (s[i] == ')')
            {
                if (--depth == 0)
                    return i + 1;
            }
        }
        return std::string::npos;
    }

    // The game's 8-tap shadow PCF is two 4-tap dot(vec4(greaterThanEqual(vec4(texture(...), ...)), vec4(1.0))
    // calls summed (either as two statements or with one/both inline inside an expression). Reusing the first
    // halves shadow texture fetches across all 51 8-tap shaders (static1_s1/s2, prop1_*, terrain*, spt_*).
    uint32_t HalveShadowTaps(std::string& glsl)
    {
        static constexpr std::string_view kPat = "dot(vec4(greaterThanEqual(vec4(texture(";
        uint32_t halved = 0;
        uint32_t tmpId = 0;
        for (;;)
        {
            struct Occ { size_t start, end; std::string sampler; };
            std::vector<Occ> occs;
            for (size_t p = 0;;)
            {
                const size_t idx = glsl.find(kPat, p);
                if (idx == std::string::npos)
                    break;
                const size_t end = FindMatchingParen(glsl, idx + 3);
                if (end == std::string::npos)
                    break;
                const size_t s0 = idx + kPat.size();
                const size_t comma = glsl.find(',', s0);
                if (comma == std::string::npos || comma >= end)
                    break;
                occs.push_back({idx, end, glsl.substr(s0, comma - s0)});
                p = end;
            }
            bool changed = false;
            for (size_t k = 0; k + 1 < occs.size(); ++k)
            {
                const auto& a = occs[k];
                const auto& b = occs[k + 1];
                if (a.sampler != b.sampler)
                    continue;
                if (glsl.find_first_of("{}", a.end) < b.start)
                    continue;
                const size_t lineStart = glsl.rfind('\n', a.start) + 1;
                std::string prefix = glsl.substr(lineStart, a.start - lineStart);
                while (!prefix.empty() && prefix.front() == ' ')
                    prefix.erase(0, 1);
                // Case 1: first call is the RHS of `float _var = dot(...);` or `_var = dot(...);`
                if (prefix.ends_with(" = ") && a.end < glsl.size() && glsl[a.end] == ';')
                {
                    std::string var = prefix.substr(0, prefix.size() - 3);
                    if (var.starts_with("float "))
                        var.erase(0, 6);
                    if (var.find_first_of(" ()") == std::string::npos)
                    {
                        const std::string baseVar = var.substr(0, var.find('.'));
                        const std::string written = " " + baseVar;
                        bool kept = true;
                        for (size_t w = glsl.find(written, a.end); kept && w + written.size() <= b.start;
                             w = glsl.find(written, w + 1))
                        {
                            size_t after = w + written.size();
                            if (after < glsl.size() && (isalnum(uint8_t(glsl[after])) || glsl[after] == '_'))
                                continue;
                            while (after < glsl.size() && (glsl[after] == '.' || isalpha(uint8_t(glsl[after]))))
                                ++after;
                            kept = glsl.compare(after, 3, " = ") != 0;
                        }
                        if (kept)
                        {
                            glsl.replace(b.start, b.end - b.start, var);
                            ++halved;
                            changed = true;
                            break;
                        }
                    }
                }
                // Case 2: inline expression — hoist first 4-tap call into a local and reuse it for the second.
                size_t indEnd = lineStart;
                while (indEnd < glsl.size() && glsl[indEnd] == ' ')
                    ++indEnd;
                const std::string indent = glsl.substr(lineStart, indEnd - lineStart);
                const std::string tmp = fmt::format("_daoSh{}", ++tmpId);
                const std::string expr1 = glsl.substr(a.start, a.end - a.start);
                glsl.replace(b.start, b.end - b.start, tmp);
                glsl.replace(a.start, a.end - a.start, tmp);
                glsl.insert(lineStart, fmt::format("{}float {} = {};\n", indent, tmp, expr1));
                ++halved;
                changed = true;
                break;
            }
            if (!changed)
                break;
        }
        return halved;
    }

    // XenosRecomp wraps rcp/rsq/log2 in clamp(x, -FLT_MAX, FLT_MAX), adding 2 FMNMX ops and GPR pressure
    // per site. Replace with NaN-safe equivalents (log2(clamp(x, 1e-20, 1.0)), inversesqrt(max(x, 1e-20)),
    // plain reciprocal), cutting 32-96 Maxwell instructions and 2-9 GPRs on hot pixel shaders.
    uint32_t SimplifyFltMaxClamps(std::string& glsl)
    {
        static constexpr std::string_view kTail =
            ", -3.4028234663852885981170418348452e+38, 3.4028234663852885981170418348452e+38)";
        uint32_t count = 0;
        for (;;)
        {
            const size_t idx = glsl.find(kTail);
            if (idx == std::string::npos)
                break;
            int depth = 0;
            size_t open = std::string::npos;
            for (size_t j = idx; j > 0; --j)
            {
                const char c = glsl[j - 1];
                if (c == ')')
                    ++depth;
                else if (c == '(')
                {
                    if (depth == 0)
                    {
                        open = j - 1;
                        break;
                    }
                    --depth;
                }
            }
            if (open == std::string::npos || open < 5 || glsl.compare(open - 5, 5, "clamp") != 0)
                break;
            const std::string_view inner(glsl.data() + open + 1, idx - (open + 1));
            std::string repl;
            if (inner.starts_with("log2(clamp(") && inner.ends_with(", 0.0, 1.0))"))
                repl = std::string(inner.substr(0, inner.size() - 12)) + ", 1e-20, 1.0))";
            else if (inner.starts_with("log2(") && inner.ends_with(")"))
                repl = "log2(max(" + std::string(inner.substr(5, inner.size() - 6)) + ", 1e-20))";
            else if (inner.starts_with("inversesqrt(abs(") && inner.ends_with("))"))
                repl = "inversesqrt(max(" + std::string(inner.substr(16, inner.size() - 18)) + ", 1e-20))";
            else
                repl = "(" + std::string(inner) + ")";
            glsl.replace(open - 5, (idx + kTail.size()) - (open - 5), repl);
            ++count;
        }
        return count;
    }

    // True iff the pixel shader has a discard; outside XenosRecomp's spec-constant-guarded alpha-test
    // block (`g_SpecConstants & 2u`). dao_pack marked all 332 PS as discards=1 because of the alpha-test
    // block, preventing RenderDk from dropping PS on opaque shadow/depth draws and enabling early-Z!
    bool HasNonAlphaTestDiscard(std::string_view glsl)
    {
        const size_t first = glsl.find("discard;");
        if (first == std::string_view::npos)
            return false;
        // More than one discard; means at least one is a real shader kill.
        if (glsl.find("discard;", first + 8) != std::string_view::npos)
            return true;
        // Single discard;: check whether it is the standard alpha-test switch gated by g_SpecConstants & 2u.
        if (glsl.find("g_SpecConstants & 2u") == std::string_view::npos)
            return true;
        const size_t headStart = first > 1000 ? first - 1000 : 0;
        const std::string_view head = glsl.substr(headStart, first - headStart);
        const std::string_view tail = glsl.substr(first);
        return !(head.find("case 6u:") != std::string_view::npos && tail.find("oC0 =") != std::string_view::npos);
    }

    // Helper returning the shadow PCF block for rewritten Eclipse shaders:
    // 1 (default): single-fetch hardware 2x2 bilinear PCF via sampler2DShadow (DkCompareOp_Lequal).
    // 2 / 4 / 8: explicit point-sampled shadow taps via sampler2D.
    const char* FastShadowTapBlock(int shadowTaps)
    {
        if (shadowTaps <= 1)
        {
            return R"(        float shSum = texture(SPIRV_Cross_CombinedsmpShadowPartition1_TexsmpShadowPartition1_Smp, vec3(shUV, shRef));)";
        }
        if (shadowTaps >= 8)
        {
            return R"(        float s0 = dot(vec4(greaterThanEqual(vec4(
            texture(SPIRV_Cross_CombinedsmpShadowPartition1_TexsmpShadowPartition1_Smp, shUV + vec2(-0.00028242363, 0.00043050919)).x,
            texture(SPIRV_Cross_CombinedsmpShadowPartition1_TexsmpShadowPartition1_Smp, shUV + vec2(-0.00096654723, 0.00031705591)).x,
            texture(SPIRV_Cross_CombinedsmpShadowPartition1_TexsmpShadowPartition1_Smp, shUV + vec2(-0.00045307222, -0.00028145712)).x,
            texture(SPIRV_Cross_CombinedsmpShadowPartition1_TexsmpShadowPartition1_Smp, shUV + vec2(-0.00116686663, -0.00005103278)).x
        ), vec4(shRef))), vec4(1.0));
        float s1 = dot(vec4(greaterThanEqual(vec4(
            texture(SPIRV_Cross_CombinedsmpShadowPartition1_TexsmpShadowPartition1_Smp, shUV + vec2(0.00025758473, -0.00061944284)).x,
            texture(SPIRV_Cross_CombinedsmpShadowPartition1_TexsmpShadowPartition1_Smp, shUV + vec2(0.00072146673, 0.00053198246)).x,
            texture(SPIRV_Cross_CombinedsmpShadowPartition1_TexsmpShadowPartition1_Smp, shUV + vec2(0.00065754727, -0.00033293103)).x,
            texture(SPIRV_Cross_CombinedsmpShadowPartition1_TexsmpShadowPartition1_Smp, shUV + vec2(0.00133658340, -0.00013523412)).x
        ), vec4(shRef))), vec4(1.0));
        float shSum = (s0 + s1) * 0.125;)";
        }
        if (shadowTaps <= 2)
        {
            return R"(        float t0 = float(texture(SPIRV_Cross_CombinedsmpShadowPartition1_TexsmpShadowPartition1_Smp, shUV + vec2(-0.00028242363, 0.00043050919)).x >= shRef);
        float t2 = float(texture(SPIRV_Cross_CombinedsmpShadowPartition1_TexsmpShadowPartition1_Smp, shUV + vec2(-0.00045307222, -0.00028145712)).x >= shRef);
        float shSum = (t0 + t2) * 0.5;)";
        }
        return R"(        float t0 = float(texture(SPIRV_Cross_CombinedsmpShadowPartition1_TexsmpShadowPartition1_Smp, shUV + vec2(-0.00028242363, 0.00043050919)).x >= shRef);
        float t1 = float(texture(SPIRV_Cross_CombinedsmpShadowPartition1_TexsmpShadowPartition1_Smp, shUV + vec2(-0.00096654723, 0.00031705591)).x >= shRef);
        float t2 = float(texture(SPIRV_Cross_CombinedsmpShadowPartition1_TexsmpShadowPartition1_Smp, shUV + vec2(-0.00045307222, -0.00028145712)).x >= shRef);
        float t3 = float(texture(SPIRV_Cross_CombinedsmpShadowPartition1_TexsmpShadowPartition1_Smp, shUV + vec2(-0.00116686663, -0.00005103278)).x >= shRef);
        float shSum = (t0 + t1 + t2 + t3) * 0.25;)";
    }

    // Numerically verified (0/10000 mismatches, max_err < 1e-5) sequential-light rewrite of
    // static1_s2 (numLights=3), static1_s1 (2), and static1_nolit (1). Drops Maxwell GPRs from
    // 41-47 -> 27-28 (2x warp occupancy), skips out-of-radius lights, skips shadows when
    // back-facing or beyond fade distance, and skips cubemap fetches when intensity == 0.
    std::string BuildFastStatic1(int numLights, int shadowTaps)
    {
        const int s = (3 - numLights) * 2;
        const char* shSamplerType = (shadowTaps <= 1) ? "sampler2DShadow" : "sampler2D";
        std::string lightCalls =
            "    accumLight(g_UboPixel_1.v[1], g_UboPixel_1.v[2].xyz, N, V, ndotv, specPow, diffSum, specSum);\n";
        if (numLights >= 2)
            lightCalls += "    accumLight(g_UboPixel_1.v[6], g_UboPixel_1.v[7].xyz, N, V, ndotv, specPow, diffSum, specSum);\n";
        if (numLights >= 3)
            lightCalls += "    accumLight(g_UboPixel_1.v[8], g_UboPixel_1.v[9].xyz, N, V, ndotv, specPow, diffSum, specSum);\n";
        return fmt::format(R"(#version 460
#ifndef SPIRV_CROSS_CONSTANT_ID_0
#define SPIRV_CROSS_CONSTANT_ID_0 0u
#endif
const uint g_SpecConstants = SPIRV_CROSS_CONSTANT_ID_0;
layout(binding = 2, std140) uniform g_UboShared {{ vec4 v[31]; }} g_UboShared_1;
layout(binding = 1, std140) uniform g_UboPixel {{ vec4 v[256]; }} g_UboPixel_1;
layout(binding = 7) uniform {shSamplerType} SPIRV_Cross_CombinedsmpShadowPartition1_TexsmpShadowPartition1_Smp;
layout(binding = 2) uniform sampler2D SPIRV_Cross_CombinedsmpNormalMap_TexsmpNormalMap_Smp;
layout(binding = 0) uniform sampler2D SPIRV_Cross_CombinedsmpDecal_TexsmpDecal_Smp;
layout(binding = 1) uniform sampler2D SPIRV_Cross_CombinedsmpLightmap_TexsmpLightmap_Smp;
layout(binding = 3) uniform sampler2D SPIRV_Cross_CombinedsmpSpecularMask_TexsmpSpecularMask_Smp;
layout(binding = 10) uniform samplerCube SPIRV_Cross_CombinedsmpCubemap0_TexsmpCubemap0_Smp;
layout(location = 0) in vec4 iTexCoord0;
layout(location = 1) in vec4 iTexCoord1;
layout(location = 2) in vec4 iTexCoord2;
layout(location = 3) in vec4 iTexCoord3;
layout(location = 4) in vec4 iTexCoord4;
layout(location = 5) in vec4 iTexCoord5;
layout(location = 7) in vec4 iTexCoord7;
layout(location = 0) out vec4 oC0;

void accumLight(vec4 lp, vec3 lc, vec3 N, vec3 V, float ndotv, float specPow, inout vec3 diffSum, inout vec3 specSum) {{
    vec3 lv = lp.xyz - iTexCoord5.xyz;
    float d2 = dot(lv, lv);
    float r2 = lp.w * lp.w;
    if (d2 < r2 && (lc.x + lc.y + lc.z) > 0.0) {{
        float nlv = dot(N, lv);
        if (nlv > 0.0) {{
            float invD = inversesqrt(max(d2, 1e-6));
            float ndotl = nlv * invD;
            float u = d2 / r2;
            float att2 = (1.0 - u) * (1.0 + u * (-1.466874742 + u * (0.555545927 - 0.089174750 * u)));
            vec3 col = att2 * lc;
            diffSum += col * ndotl;
            float nh = ndotv + ndotl;
            if (nh > 0.0) {{
                float ndh = nh * inversesqrt(max(2.0 + 2.0 * (dot(V, lv) * invD), 1e-12));
                specSum += col * exp2(log2(min(ndh, 1.0)) * specPow);
            }}
        }}
    }}
}}

void main() {{
    vec2 nm = texture(SPIRV_Cross_CombinedsmpNormalMap_TexsmpNormalMap_Smp, iTexCoord0.xy).xy * 2.0 - 1.0;
    float nz = sqrt(max(1.0 - dot(nm, nm), 0.0));
    vec3 N = normalize(nm.x * iTexCoord3.xyz + nm.y * iTexCoord2.xyz + nz * iTexCoord1.xyz);
    vec3 V = normalize(iTexCoord4.xyz);

    vec4 pos = vec4(iTexCoord5.xyz, 1.0);
    float shZRaw = dot(g_UboPixel_1.v[{rShZ}], pos);
    float shFade = clamp((g_UboPixel_1.v[{rShP1W}].w - shZRaw) * (4.0 / g_UboPixel_1.v[{rShP1W}].w), 0.0, 1.0);
    float ndlSun = clamp(10.0 * dot(N, -g_UboPixel_1.v[3].xyz), 0.0, 1.0);
    float shVal = 1.0;
    if (shFade > 0.0 && ndlSun > 0.0) {{
        vec2 shUV;
        float shRef;
        if (shZRaw > 0.0) {{
            vec4 sh = vec4(dot(g_UboPixel_1.v[{rP0X}], pos), dot(g_UboPixel_1.v[{rP0Y}], pos),
                           dot(g_UboPixel_1.v[{rP0Z}], pos), dot(g_UboPixel_1.v[{rP0W}], pos));
            vec3 shP = sh.xyz / sh.w;
            shUV = vec2(shP.x, clamp(shP.z, 0.0, 1.0) * 0.5);
            shRef = clamp(0.008200000040233135 + shP.y, 0.0, 1.0);
        }} else {{
            vec4 sh = vec4(dot(g_UboPixel_1.v[{rP1X}], pos), dot(g_UboPixel_1.v[{rP1Y}], pos),
                           dot(g_UboPixel_1.v[{rP1Z}], pos), 1.0 + dot(iTexCoord5.xyz, g_UboPixel_1.v[{rShP1W}].xyz));
            vec3 shP = sh.xyz / sh.w;
            float shOff = (shP.z < 0.0) ? 0.50031524896621704 : 0.50063049793243408;
            shUV = vec2(shP.x, clamp(shP.z, 0.0, 1.0) * 0.5 + shOff);
            shRef = clamp(0.009300000034272671 + shP.y, 0.0, 1.0);
        }}
{shadowBlock}
        shVal = max((shSum - 1.0) * shFade + 1.0, 1.0 - ndlSun);
    }}

    vec3 diffSum = vec3(0.0);
    vec3 specSum = vec3(0.0);
    float specPow = g_UboPixel_1.v[{rSpec}].x;
    float ndotv = dot(N, V);
{lightCalls}
    vec4 decal = texture(SPIRV_Cross_CombinedsmpDecal_TexsmpDecal_Smp, iTexCoord0.xy);
    vec4 lm = texture(SPIRV_Cross_CombinedsmpLightmap_TexsmpLightmap_Smp, iTexCoord0.zw * g_UboPixel_1.v[{rLmUV}].zw + g_UboPixel_1.v[{rLmUV}].xy);
    vec3 spMask = texture(SPIRV_Cross_CombinedsmpSpecularMask_TexsmpSpecularMask_Smp, iTexCoord0.xy).xyz * iTexCoord4.w;
    vec3 env = vec3(0.0);
    if (g_UboPixel_1.v[{rEnv}].x != 0.0) {{
        vec3 refl = N * (2.0 * dot(V, N)) - V;
        env = texture(SPIRV_Cross_CombinedsmpCubemap0_TexsmpCubemap0_Smp, refl).xyz * g_UboPixel_1.v[{rEnv}].x;
    }}
    vec3 spec = (specSum * (shVal * max(lm.w, 0.2) * 3.0) + env) * spMask;

    float lmSh = (shVal - 1.0) * (clamp(g_UboPixel_1.v[0].w, 0.0, 1.0) * 0.34999999403953552 + 0.15000000596046448) + 1.0;
    vec3 diff = diffSum * (shVal * lm.w) + g_UboPixel_1.v[5].xyz + lmSh * lm.xyz;
    vec3 raw = diff * decal.xyz + spec;
    if ((g_UboPixel_1.v[{rRange}].x + g_UboPixel_1.v[{rRange}].y + g_UboPixel_1.v[{rRange}].z) != 0.0) {{
        raw /= (1.0 - g_UboPixel_1.v[{rRange}].xyz);
    }}
    vec3 col = clamp(raw, 0.0, 1.0);
    float fog = max(iTexCoord7.x, g_UboPixel_1.v[{rFogMin}].x);
    col = (col * (1.0 - g_UboPixel_1.v[{rRange}].w) - g_UboPixel_1.v[{rFogCol}].xyz) * fog + g_UboPixel_1.v[{rFogCol}].xyz;
    if ((g_SpecConstants & 2u) != 0u) {{
        float a = g_UboPixel_1.v[{rAlpha}].x;
        float ref = g_UboShared_1.v[17].x;
        uint fn = (g_SpecConstants & 458752u) >> 16u;
        bool pass = (fn == 0u) ? false : (fn == 1u) ? (a < ref) : (fn == 2u) ? (a == ref) :
                    (fn == 3u) ? (a <= ref) : (fn == 4u) ? (a > ref) : (fn == 5u) ? (a != ref) :
                    (fn == 6u) ? (a >= ref) : true;
        if (!pass) discard;
    }}
    oC0 = vec4(col, g_UboPixel_1.v[{rAlpha}].x);
}}
)",
            fmt::arg("rP0X", 10 - s), fmt::arg("rP0Z", 11 - s), fmt::arg("rP0Y", 12 - s), fmt::arg("rP0W", 13 - s),
            fmt::arg("rP1X", 14 - s), fmt::arg("rP1Z", 15 - s), fmt::arg("rP1Y", 16 - s), fmt::arg("rShP1W", 17 - s),
            fmt::arg("rShZ", 18 - s), fmt::arg("rAlpha", 19 - s), fmt::arg("rSpec", 20 - s), fmt::arg("rEnv", 21 - s),
            fmt::arg("rRange", 22 - s), fmt::arg("rLmUV", 23 - s), fmt::arg("rFogCol", 24 - s), fmt::arg("rFogMin", 25 - s),
            fmt::arg("shSamplerType", shSamplerType),
            fmt::arg("shadowBlock", FastShadowTapBlock(shadowTaps)), fmt::arg("lightCalls", lightCalls));
    }

    // Numerically verified (0/10000 mismatches, max_err < 4.1e-6) sequential-light rewrite of
    // prop1_s2 (numLights=3, 54->26 GPRs = 4x warps/SM) and prop1_s1 (numLights=2, 43->26 GPRs = 2x).
    std::string BuildFastProp1(int numLights, int shadowTaps)
    {
        const int s = (3 - numLights) * 2;
        const char* shSamplerType = (shadowTaps <= 1) ? "sampler2DShadow" : "sampler2D";
        std::string lightCalls =
            "    accumLight(g_UboPixel_1.v[0], g_UboPixel_1.v[1].xyz, N, V, ndotv, specPow, diffSum, specSum);\n";
        if (numLights >= 2)
            lightCalls += "    accumLight(g_UboPixel_1.v[5], g_UboPixel_1.v[6].xyz, N, V, ndotv, specPow, diffSum, specSum);\n";
        if (numLights >= 3)
            lightCalls += "    accumLight(g_UboPixel_1.v[7], g_UboPixel_1.v[8].xyz, N, V, ndotv, specPow, diffSum, specSum);\n";
        return fmt::format(R"(#version 460
#ifndef SPIRV_CROSS_CONSTANT_ID_0
#define SPIRV_CROSS_CONSTANT_ID_0 0u
#endif
const uint g_SpecConstants = SPIRV_CROSS_CONSTANT_ID_0;
layout(binding = 2, std140) uniform g_UboShared {{ vec4 v[31]; }} g_UboShared_1;
layout(binding = 1, std140) uniform g_UboPixel {{ vec4 v[256]; }} g_UboPixel_1;
layout(binding = 7) uniform {shSamplerType} SPIRV_Cross_CombinedsmpShadowPartition1_TexsmpShadowPartition1_Smp;
layout(binding = 2) uniform sampler2D SPIRV_Cross_CombinedsmpNormalMap_TexsmpNormalMap_Smp;
layout(binding = 0) uniform sampler2D SPIRV_Cross_CombinedsmpDecal_TexsmpDecal_Smp;
layout(binding = 4) uniform sampler2D SPIRV_Cross_CombinedsmpEmissiveMask_TexsmpEmissiveMask_Smp;
layout(binding = 3) uniform sampler2D SPIRV_Cross_CombinedsmpSpecularMask_TexsmpSpecularMask_Smp;
layout(binding = 10) uniform samplerCube SPIRV_Cross_CombinedsmpCubemap0_TexsmpCubemap0_Smp;
layout(location = 0) in vec4 iTexCoord0;
layout(location = 1) in vec4 iTexCoord1;
layout(location = 2) in vec4 iTexCoord2;
layout(location = 3) in vec4 iTexCoord3;
layout(location = 4) in vec4 iTexCoord4;
layout(location = 5) in vec4 iTexCoord5;
layout(location = 7) in vec4 iTexCoord7;
layout(location = 17) in vec4 iColor1;
layout(location = 0) out vec4 oC0;

void accumLight(vec4 lp, vec3 lc, vec3 N, vec3 V, float ndotv, float specPow, inout vec3 diffSum, inout vec3 specSum) {{
    vec3 lv = lp.xyz - iTexCoord5.xyz;
    float d2 = dot(lv, lv);
    float r2 = lp.w * lp.w;
    if (d2 < r2 && (lc.x + lc.y + lc.z) > 0.0) {{
        float nlv = dot(N, lv);
        if (nlv > 0.0) {{
            float invD = inversesqrt(max(d2, 1e-6));
            float ndotl = nlv * invD;
            float u = d2 / r2;
            float att2 = (1.0 - u) * (1.0 + u * (-1.466874742 + u * (0.555545927 - 0.089174750 * u)));
            vec3 col = att2 * lc;
            diffSum += col * ndotl;
            float nh = ndotv + ndotl;
            if (nh > 0.0) {{
                float ndh = nh * inversesqrt(max(2.0 + 2.0 * (dot(V, lv) * invD), 1e-12));
                specSum += col * exp2(log2(min(ndh, 1.0)) * specPow);
            }}
        }}
    }}
}}

void main() {{
    vec2 nm = texture(SPIRV_Cross_CombinedsmpNormalMap_TexsmpNormalMap_Smp, iTexCoord0.xy).xy * 2.0 - 1.0;
    float nz = sqrt(max(1.0 - dot(nm, nm), 0.0));
    vec3 N = normalize(nm.x * iTexCoord3.xyz + nm.y * iTexCoord2.xyz + nz * iTexCoord1.xyz);
    vec3 V = normalize(iTexCoord4.xyz);

    vec4 pos = vec4(iTexCoord5.xyz, 1.0);
    float shZRaw = dot(g_UboPixel_1.v[{rShZ}], pos);
    float shFade = clamp((g_UboPixel_1.v[{rShP1W}].w - shZRaw) * (4.0 / g_UboPixel_1.v[{rShP1W}].w), 0.0, 1.0);
    float ndlSun = clamp(10.0 * dot(N, -g_UboPixel_1.v[2].xyz), 0.0, 1.0);
    float shVal = 1.0;
    if (shFade > 0.0 && ndlSun > 0.0) {{
        vec2 shUV;
        float shRef;
        if (shZRaw > 0.0) {{
            vec4 sh = vec4(dot(g_UboPixel_1.v[{rP0X}], pos), dot(g_UboPixel_1.v[{rP0Y}], pos),
                           dot(g_UboPixel_1.v[{rP0Z}], pos), dot(g_UboPixel_1.v[{rP0W}], pos));
            vec3 shP = sh.xyz / sh.w;
            shUV = vec2(shP.x, clamp(shP.z, 0.0, 1.0) * 0.5);
            shRef = clamp(0.008200000040233135 + shP.y, 0.0, 1.0);
        }} else {{
            vec4 sh = vec4(dot(g_UboPixel_1.v[{rP1X}], pos), dot(g_UboPixel_1.v[{rP1Y}], pos),
                           dot(g_UboPixel_1.v[{rP1Z}], pos), 1.0 + dot(iTexCoord5.xyz, g_UboPixel_1.v[{rShP1W}].xyz));
            vec3 shP = sh.xyz / sh.w;
            float shOff = (shP.z < 0.0) ? 0.50031524896621704 : 0.50063049793243408;
            shUV = vec2(shP.x, clamp(shP.z, 0.0, 1.0) * 0.5 + shOff);
            shRef = clamp(0.009300000034272671 + shP.y, 0.0, 1.0);
        }}
{shadowBlock}
        shVal = max((shSum - 1.0) * shFade + 1.0, 1.0 - ndlSun);
    }}

    vec3 diffSum = vec3(0.0);
    vec3 specSum = vec3(0.0);
    float specPow = g_UboPixel_1.v[{rSpec}].x;
    float ndotv = dot(N, V);
{lightCalls}
    vec3 decal = texture(SPIRV_Cross_CombinedsmpDecal_TexsmpDecal_Smp, iTexCoord0.xy).xyz;
    vec3 emissive = texture(SPIRV_Cross_CombinedsmpEmissiveMask_TexsmpEmissiveMask_Smp, iTexCoord0.xy).xyz;
    vec3 spMask = texture(SPIRV_Cross_CombinedsmpSpecularMask_TexsmpSpecularMask_Smp, iTexCoord0.xy).xyz * iTexCoord4.w;
    vec3 env = vec3(0.0);
    if (g_UboPixel_1.v[{rEnv}].x != 0.0) {{
        vec3 refl = N * (2.0 * dot(V, N)) - V;
        env = texture(SPIRV_Cross_CombinedsmpCubemap0_TexsmpCubemap0_Smp, refl).xyz * g_UboPixel_1.v[{rEnv}].x;
    }}
    vec3 spec = (specSum * (shVal * 3.0) + env) * spMask;

    vec3 diff = diffSum * shVal + iColor1.xyz;
    vec3 raw = diff * decal + emissive + spec;
    if ((g_UboPixel_1.v[{rRange}].x + g_UboPixel_1.v[{rRange}].y + g_UboPixel_1.v[{rRange}].z) != 0.0) {{
        raw /= (1.0 - g_UboPixel_1.v[{rRange}].xyz);
    }}
    vec3 col = clamp(raw, 0.0, 1.0);
    float fog = max(iTexCoord7.x, g_UboPixel_1.v[{rFogMin}].x);
    col = (col * (1.0 - g_UboPixel_1.v[{rRange}].w) - g_UboPixel_1.v[{rFogCol}].xyz) * fog + g_UboPixel_1.v[{rFogCol}].xyz;
    if ((g_SpecConstants & 2u) != 0u) {{
        float a = g_UboPixel_1.v[{rAlpha}].x;
        float ref = g_UboShared_1.v[17].x;
        uint fn = (g_SpecConstants & 458752u) >> 16u;
        bool pass = (fn == 0u) ? false : (fn == 1u) ? (a < ref) : (fn == 2u) ? (a == ref) :
                    (fn == 3u) ? (a <= ref) : (fn == 4u) ? (a > ref) : (fn == 5u) ? (a != ref) :
                    (fn == 6u) ? (a >= ref) : true;
        if (!pass) discard;
    }}
    oC0 = vec4(col, g_UboPixel_1.v[{rAlpha}].x);
}}
)",
            fmt::arg("rP0X", 9 - s), fmt::arg("rP0Z", 10 - s), fmt::arg("rP0Y", 11 - s), fmt::arg("rP0W", 12 - s),
            fmt::arg("rP1X", 13 - s), fmt::arg("rP1Z", 14 - s), fmt::arg("rP1Y", 15 - s), fmt::arg("rShP1W", 16 - s),
            fmt::arg("rShZ", 17 - s), fmt::arg("rAlpha", 18 - s), fmt::arg("rSpec", 19 - s), fmt::arg("rEnv", 20 - s),
            fmt::arg("rRange", 21 - s), fmt::arg("rFogCol", 22 - s), fmt::arg("rFogMin", 23 - s),
            fmt::arg("shSamplerType", shSamplerType),
            fmt::arg("shadowBlock", FastShadowTapBlock(shadowTaps)), fmt::arg("lightCalls", lightCalls));
    }

    // Numerically verified (0/10000 mismatches, max_err < 2.1e-5) sequential-light rewrite of
    // ch1armtnt_s2.psh.fxo: drops Maxwell GPRs from 61 -> 30 (4x warp occupancy!), skips 3D gore
    // texture when gore==0, skips remote decal when intensity==0, skips cubemap when intensity==0.
    std::string BuildFastCh1ArmTntS2()
    {
        return R"(#version 460
#ifndef SPIRV_CROSS_CONSTANT_ID_0
#define SPIRV_CROSS_CONSTANT_ID_0 0u
#endif
const uint g_SpecConstants = SPIRV_CROSS_CONSTANT_ID_0;
layout(binding = 2, std140) uniform g_UboShared { vec4 v[31]; } g_UboShared_1;
layout(binding = 1, std140) uniform g_UboPixel { vec4 v[256]; } g_UboPixel_1;
layout(binding = 0) uniform sampler2D SPIRV_Cross_CombinedsmpDecal_TexsmpDecal_Smp;
layout(binding = 1) uniform sampler2D SPIRV_Cross_CombinedsmpTintMask_TexsmpTintMask_Smp;
layout(binding = 2) uniform sampler2D SPIRV_Cross_CombinedsmpNormalMap_TexsmpNormalMap_Smp;
layout(binding = 3) uniform sampler2D SPIRV_Cross_CombinedsmpSpecularMask_TexsmpSpecularMask_Smp;
layout(binding = 11) uniform sampler2D SPIRV_Cross_CombinedsmpRemoteMaterialDecal_TexsmpRemoteMaterialDecal_Smp;
layout(binding = 8) uniform sampler3D SPIRV_Cross_CombinedsmpGore_TexsmpGore_Smp;
layout(binding = 10) uniform samplerCube SPIRV_Cross_CombinedsmpCubemap0_TexsmpCubemap0_Smp;
layout(location = 0) in vec4 iTexCoord0;
layout(location = 1) in vec4 iTexCoord1;
layout(location = 2) in vec4 iTexCoord2;
layout(location = 3) in vec4 iTexCoord3;
layout(location = 4) in vec4 iTexCoord4;
layout(location = 5) in vec4 iTexCoord5;
layout(location = 7) in vec4 iTexCoord7;
layout(location = 17) in vec4 iColor1;
layout(location = 0) out vec4 oC0;

void accumLight(vec4 lp, vec3 lc, vec3 N, vec3 V, float specPow, inout vec3 diffSum, inout vec3 specSum) {
    vec3 lv = lp.xyz - iTexCoord5.xyz;
    float d2 = dot(lv, lv);
    float r2 = lp.w * lp.w;
    if (d2 < r2 && (lc.x + lc.y + lc.z) > 0.0) {
        float u = d2 / r2;
        float att2 = (1.0 - u) * (1.0 + u * (-1.466874742 + u * (0.555545927 - 0.089174750 * u)));
        vec3 col = att2 * lc;
        vec3 L = lv * inversesqrt(max(d2, 1e-6));
        float ndl = dot(N, L);
        if (ndl > 0.0) diffSum += col * ndl;
        vec3 H = V + L;
        float ndhRaw = dot(N, H);
        if (ndhRaw > 0.0) {
            float ndh = min(ndhRaw * inversesqrt(dot(H, H)), 1.0);
            specSum += col * exp2(log2(ndh) * specPow);
        }
    }
}

void main() {
    vec2 uv = iTexCoord0.xy;
    vec2 nm = texture(SPIRV_Cross_CombinedsmpNormalMap_TexsmpNormalMap_Smp, uv).xy * 2.0 - 1.0;
    float nz = sqrt(abs(1.0 - dot(nm, nm)));
    vec3 N = normalize(nm.x * iTexCoord3.xyz + nm.y * iTexCoord2.xyz + nz * iTexCoord1.xyz);
    vec3 V = normalize(iTexCoord4.xyz);

    vec4 spTex = texture(SPIRV_Cross_CombinedsmpSpecularMask_TexsmpSpecularMask_Smp, uv);
    float specPow = spTex.w * 255.0 + 1.0;

    vec3 diffSum = vec3(0.0);
    vec3 specSum = vec3(0.0);
    accumLight(g_UboPixel_1.v[1], g_UboPixel_1.v[2].xyz, N, V, specPow, diffSum, specSum);
    accumLight(g_UboPixel_1.v[6], g_UboPixel_1.v[7].xyz, N, V, specPow, diffSum, specSum);
    accumLight(g_UboPixel_1.v[8], g_UboPixel_1.v[9].xyz, N, V, specPow, diffSum, specSum);

    vec3 env = vec3(0.0);
    if (g_UboPixel_1.v[11].x != 0.0) {
        vec3 refl = N * (2.0 * dot(V, N)) - V;
        env = texture(SPIRV_Cross_CombinedsmpCubemap0_TexsmpCubemap0_Smp, refl).xyz * g_UboPixel_1.v[11].x;
    }

    vec4 tm = texture(SPIRV_Cross_CombinedsmpTintMask_TexsmpTintMask_Smp, uv);
    vec3 decal = texture(SPIRV_Cross_CombinedsmpDecal_TexsmpDecal_Smp, uv).xyz;

    vec4 tmD = tm * g_UboPixel_1.v[12];
    vec3 baseCol = (tmD.w * (g_UboPixel_1.v[20].xyz - 1.0) + 1.0) * decal;
    vec3 tintCol = tmD.x * g_UboPixel_1.v[14].xyz + tmD.y * g_UboPixel_1.v[16].xyz + tmD.z * g_UboPixel_1.v[18].xyz;
    float tintW = dot(tm.xyz, g_UboPixel_1.v[12].xyz);
    vec3 albedo = mix(baseCol, tintCol, tintW);

    vec3 tmS = tm.xyz * g_UboPixel_1.v[13].xyz;
    float specTintW = dot(tm.xyz, g_UboPixel_1.v[13].xyz);
    vec3 specTint = tmS.x * g_UboPixel_1.v[15].xyz + tmS.y * g_UboPixel_1.v[17].xyz + tmS.z * g_UboPixel_1.v[19].xyz;
    vec3 spMask = mix(spTex.xyz, specTint, specTintW) * iTexCoord4.w;

    vec3 lit = (diffSum + iColor1.xyz) * albedo + (specSum * 3.0 + env) * spMask;

    float goreAmt = clamp(g_UboPixel_1.v[22].x, 0.0, 0.30000001192092896);
    if (goreAmt != 0.0) {
        float camDist = length(iTexCoord5.xyz - g_UboPixel_1.v[0].xyz);
        float t = clamp((camDist - 3.0) * 0.2222222238779068, 0.0, 1.0);
        float smoothT = t * t * (3.0 - 2.0 * t);
        vec2 flip = vec2(greaterThanEqual(-iTexCoord7.yz, vec2(0.0)));
        vec2 guv = mix(uv, 1.0 - uv, flip) * 2.0;
        float gz = min(0.33329999446868896 * (1.0 - goreAmt) + goreAmt, 1.0);
        float g = texture(SPIRV_Cross_CombinedsmpGore_TexsmpGore_Smp, vec3(guv, gz)).x;
        vec3 goreBase = vec3(g * 0.4399999976158142 + 0.5600000023841858,
                             g * 0.9100000262260437 + 0.09000000357627869,
                             g);
        lit *= mix(goreBase, vec3(1.0), smoothT);
    }

    if (g_UboPixel_1.v[24].x != 0.0) {
        vec4 rmd = texture(SPIRV_Cross_CombinedsmpRemoteMaterialDecal_TexsmpRemoteMaterialDecal_Smp, uv);
        float ndv = dot(N, V);
        float rim = abs((1.0 - g_UboPixel_1.v[24].z) - clamp(abs(ndv / g_UboPixel_1.v[24].y) - g_UboPixel_1.v[24].z, 0.0, 1.0));
        float rmdW = g_UboPixel_1.v[23].w * (g_UboPixel_1.v[24].x * rmd.w * rim);
        lit = lit * (1.0 - rmdW) + (g_UboPixel_1.v[23].xyz * rmd.xyz) * rmdW;
    }

    vec3 invRange = 1.0 / (1.0 - g_UboPixel_1.v[21].xyz);
    vec3 col = clamp(lit * invRange, 0.0, 1.0);
    float fog = max(iTexCoord7.x, g_UboPixel_1.v[26].x);
    col = (col * (1.0 - g_UboPixel_1.v[21].w) - g_UboPixel_1.v[25].xyz) * fog + g_UboPixel_1.v[25].xyz;
    if ((g_SpecConstants & 2u) != 0u) {
        float a = g_UboPixel_1.v[10].x;
        float ref = g_UboShared_1.v[17].x;
        uint fn = (g_SpecConstants & 458752u) >> 16u;
        bool pass = (fn == 0u) ? false : (fn == 1u) ? (a < ref) : (fn == 2u) ? (a == ref) :
                    (fn == 3u) ? (a <= ref) : (fn == 4u) ? (a > ref) : (fn == 5u) ? (a != ref) :
                    (fn == 6u) ? (a >= ref) : true;
        if (!pass) discard;
    }
    oC0 = vec4(col, g_UboPixel_1.v[10].x);
}
)";
    }

    // Fast distortion.psh.fxo: skips the 2nd distortion-map texture fetch on neutral pixels (~95% of screen).
    std::string BuildFastDistortion()
    {
        return R"(#version 460
#ifndef SPIRV_CROSS_CONSTANT_ID_0
#define SPIRV_CROSS_CONSTANT_ID_0 0u
#endif
const uint g_SpecConstants = SPIRV_CROSS_CONSTANT_ID_0;
layout(binding = 2, std140) uniform g_UboShared { vec4 v[31]; } g_UboShared_1;
layout(binding = 1, std140) uniform g_UboPixel { vec4 v[256]; } g_UboPixel_1;
layout(binding = 1) uniform sampler2D SPIRV_Cross_Combineds1_Texs1_Smp;
layout(binding = 0) uniform sampler2D SPIRV_Cross_Combineds0_Texs0_Smp;
layout(location = 0) in vec4 iTexCoord0;
layout(location = 0) out vec4 oC0;
void main() {
    vec2 uv = iTexCoord0.xy;
    vec2 d = texture(SPIRV_Cross_Combineds1_Texs1_Smp, uv).xy;
    vec2 sampleUV = uv;
    if (abs(d.x - 0.4980392158) >= 0.001 || abs(d.y - 0.4980392158) >= 0.001) {
        vec2 off = d * 0.19999998807907104 - 0.10000000149011612;
        vec2 uv2 = uv + vec2((g_UboPixel_1.v[1].x / g_UboPixel_1.v[0].x) * off.x, off.y);
        vec2 d2 = texture(SPIRV_Cross_Combineds1_Texs1_Smp, uv2).xy;
        if (abs(d2.x - 0.4980392158) >= 0.001 || abs(d2.y - 0.4980392158) >= 0.001) {
            sampleUV = uv2;
        }
    }
    vec4 c = texture(SPIRV_Cross_Combineds0_Texs0_Smp, sampleUV);
    if ((g_SpecConstants & 2u) != 0u) {
        float a = c.w;
        float ref = g_UboShared_1.v[17].x;
        uint fn = (g_SpecConstants & 458752u) >> 16u;
        bool pass = (fn == 0u) ? false : (fn == 1u) ? (a < ref) : (fn == 2u) ? (a == ref) :
                    (fn == 3u) ? (a <= ref) : (fn == 4u) ? (a > ref) : (fn == 5u) ? (a != ref) :
                    (fn == 6u) ? (a >= ref) : true;
        if (!pass) discard;
    }
    oC0 = c;
}
)";
    }

    // Fast twopassblurbloom7.psh.fxo: collapses adjacent bilinear pairs (+1/+2 and -1/-2) -> 5 fetches vs 7.
    std::string BuildFastBlurBloom7()
    {
        return R"(#version 460
#ifndef SPIRV_CROSS_CONSTANT_ID_0
#define SPIRV_CROSS_CONSTANT_ID_0 0u
#endif
const uint g_SpecConstants = SPIRV_CROSS_CONSTANT_ID_0;
layout(binding = 2, std140) uniform g_UboShared { vec4 v[31]; } g_UboShared_1;
layout(binding = 0) uniform sampler2D SPIRV_Cross_Combineds0_Texs0_Smp;
layout(location = 0) in vec4 iTexCoord0;
layout(location = 1) in vec4 iTexCoord1;
layout(location = 2) in vec4 iTexCoord2;
layout(location = 3) in vec4 iTexCoord3;
layout(location = 4) in vec4 iTexCoord4;
layout(location = 5) in vec4 iTexCoord5;
layout(location = 6) in vec4 iTexCoord6;
layout(location = 0) out vec4 oC0;
void main() {
    vec4 t0 = texture(SPIRV_Cross_Combineds0_Texs0_Smp, iTexCoord0.xy);
    vec4 p13 = texture(SPIRV_Cross_Combineds0_Texs0_Smp, (iTexCoord1.xy + iTexCoord3.xy) * 0.5);
    vec4 p24 = texture(SPIRV_Cross_Combineds0_Texs0_Smp, (iTexCoord2.xy + iTexCoord4.xy) * 0.5);
    vec4 t5 = texture(SPIRV_Cross_Combineds0_Texs0_Smp, iTexCoord5.xy);
    vec4 t6 = texture(SPIRV_Cross_Combineds0_Texs0_Smp, iTexCoord6.xy);
    vec4 avg = (t0 + 2.0 * (p13 + p24) + t5 + t6) * 0.1428571492433548;
    vec4 c = (avg.w > t0.w) ? avg : t0;
    if ((g_SpecConstants & 2u) != 0u) {
        float a = c.w;
        float ref = g_UboShared_1.v[17].x;
        uint fn = (g_SpecConstants & 458752u) >> 16u;
        bool pass = (fn == 0u) ? false : (fn == 1u) ? (a < ref) : (fn == 2u) ? (a == ref) :
                    (fn == 3u) ? (a <= ref) : (fn == 4u) ? (a > ref) : (fn == 5u) ? (a != ref) :
                    (fn == 6u) ? (a >= ref) : true;
        if (!pass) discard;
    }
    oC0 = c;
}
)";
    }

    // Fast vfx0_volumetexture.psh.fxo: adds configurable LOD bias (default +1.0 -> 64x64x4 = 64 KB
    // vs 128x128x4 = 256 KB) on soft wispy 3D smoke billboards so the volume fits in Maxwell cache.
    std::string BuildFastVfxVolume(float lodBias)
    {
        return fmt::format(R"(#version 460
#ifndef SPIRV_CROSS_CONSTANT_ID_0
#define SPIRV_CROSS_CONSTANT_ID_0 0u
#endif
const uint g_SpecConstants = SPIRV_CROSS_CONSTANT_ID_0;
layout(binding = 2, std140) uniform g_UboShared {{ vec4 v[31]; }} g_UboShared_1;
layout(binding = 1, std140) uniform g_UboPixel {{ vec4 v[256]; }} g_UboPixel_1;
layout(binding = 0) uniform sampler3D SPIRV_Cross_CombinedsmpDecalVolume_TexsmpDecalVolume_Smp;
layout(location = 0) in vec4 iTexCoord0;
layout(location = 2) in vec4 iTexCoord2;
layout(location = 16) in vec4 iColor0;
layout(location = 0) out vec4 oC0;
void main() {{
    vec4 t = texture(SPIRV_Cross_CombinedsmpDecalVolume_TexsmpDecalVolume_Smp, iTexCoord0.xyz, {bias:.4f});
    vec4 m = t * g_UboPixel_1.v[0];
    float a = m.w * iColor0.w;
    if ((g_SpecConstants & 2u) != 0u) {{
        float ref = g_UboShared_1.v[17].x;
        uint fn = (g_SpecConstants & 458752u) >> 16u;
        bool pass = (fn == 0u) ? false : (fn == 1u) ? (a < ref) : (fn == 2u) ? (a == ref) :
                    (fn == 3u) ? (a <= ref) : (fn == 4u) ? (a > ref) : (fn == 5u) ? (a != ref) :
                    (fn == 6u) ? (a >= ref) : true;
        if (!pass) discard;
    }}
    float fog = max(iTexCoord2.x, g_UboPixel_1.v[2].x);
    vec3 col = (m.xyz * iColor0.xyz - g_UboPixel_1.v[1].xyz) * fog + g_UboPixel_1.v[1].xyz;
    oC0 = vec4(col, a);
}}
)", fmt::arg("bias", lodBias));
    }

    // dao_pack's format: see switch/shaders/dao_pack.cpp.
    std::unordered_map<uint64_t, std::unique_ptr<LibraryShader>> LoadLibrary(const fs::path& path)
    {
        std::unordered_map<uint64_t, std::unique_ptr<LibraryShader>> library;
        std::ifstream file(path, std::ios::binary);
        const std::vector<uint8_t> bytes(std::istreambuf_iterator<char>(file), {});
        if (bytes.size() < 12 || std::memcmp(bytes.data(), "DAOSHLB1", 8) != 0)
        {
            DaoLog(fmt::format("deko render: no shader library at {}", path.string()).c_str());
            return library;
        }
        Reader reader{bytes.data() + 8, bytes.data() + bytes.size()};
        const uint32_t count = reader.Get<uint32_t>();
        // DAO_SHADOW_TAPS: 1 (default) = hardware 2x2 bilinear PCF via sampler2DShadow; 2/4/8 = point taps.
        const char* taps = getenv("DAO_SHADOW_TAPS");
        const int shadowTaps = taps ? atoi(taps) : 1;
        const bool shadowTaps4 = shadowTaps != 8;
        // DAO_FAST_STATIC1=0: disable the 26-GPR sequential-light rewrite of static1_s2.psh.fxo.
        const char* fastStaticEnv = getenv("DAO_FAST_STATIC1");
        const bool fastStatic1 = !fastStaticEnv || fastStaticEnv[0] != '0';
        // DAO_FAST_SHADER_MATH=0: keep XenosRecomp's clamp(..., -FLT_MAX, FLT_MAX) wrappers.
        const char* fastMathEnv = getenv("DAO_FAST_SHADER_MATH");
        const bool fastShaderMath = !fastMathEnv || fastMathEnv[0] != '0';
        const char* fixDiscEnv = getenv("DAO_FIX_DISCARDS");
        const bool fixDiscards = !fixDiscEnv || fixDiscEnv[0] != '0';
        uint32_t halvedShaders = 0;
        uint32_t clampedShaders = 0;
        uint32_t clearedDiscards = 0;
        uint32_t rewrittenShaders = 0;
        const uint64_t tapSalt = (shadowTaps >= 8) ? 0x38544153ull : (shadowTaps >= 4) ? 0x34544153ull :
                                 (shadowTaps == 2) ? 0x32544153ull : 0x31485751ull;  // HW 2x2 PCF + fast lighting
        for (uint32_t i = 0; i < count && reader.at < reader.end; i++)
        {
            auto shader = std::make_unique<LibraryShader>();
            rex::x360::ShaderEntry& e = shader->entry;
            const uint64_t key = reader.Get<uint64_t>();
            e.hash = key;
            e.container_hash = reader.Get<uint64_t>();
            e.vertices = reader.Get<uint8_t>() == 0;
            e.discards = reader.Get<uint8_t>() != 0;
            reader.Get<uint16_t>();
            e.outputs = reader.Get<uint32_t>();
            e.number = i + 1;
            const uint32_t elements = reader.Get<uint32_t>();
            for (uint32_t j = 0; j < elements; j++)
            {
                rex::x360::VertexFetchElement element;
                element.instruction = reader.Get<uint16_t>();
                element.usage = reader.Get<uint8_t>();
                element.usage_index = reader.Get<uint8_t>();
                e.elements.push_back(element);
            }
            const uint32_t samplers = reader.Get<uint32_t>();
            for (uint32_t j = 0; j < samplers; j++)
            {
                rex::x360::ShaderSampler sampler;
                sampler.reg = reader.Get<uint16_t>();
                sampler.type = reader.Get<uint16_t>();
                e.samplers.push_back(sampler);
            }
            const auto code = reader.Block();
            const auto spirv = reader.Block();
            const auto glsl = reader.Block();
            const auto name = reader.Block();
            e.microcode.resize(code.size() / 4);
            std::memcpy(e.microcode.data(), code.data(), e.microcode.size() * 4);
            shader->spirv.resize(spirv.size() / 4);
            std::memcpy(shader->spirv.data(), spirv.data(), shader->spirv.size() * 4);
            e.spirv = shader->spirv;
            e.glsl.assign(glsl.begin(), glsl.end());
            shader->name.assign(name.begin(), name.end());
            bool rewrote = false;
            if (fastStatic1 && !e.vertices)
            {
                if (shader->name == "static1_s2.psh.fxo")
                {
                    e.glsl = BuildFastStatic1(3, shadowTaps);
                    e.glsl_salt ^= 0x5354315332000009ull ^ tapSalt;
                    rewrote = true;
                }
                else if (shader->name == "static1_s1.psh.fxo")
                {
                    e.glsl = BuildFastStatic1(2, shadowTaps);
                    e.glsl_salt ^= 0x5354315331000009ull ^ tapSalt;
                    rewrote = true;
                }
                else if (shader->name == "static1_nolit.psh.fxo")
                {
                    e.glsl = BuildFastStatic1(1, shadowTaps);
                    e.glsl_salt ^= 0x5354314E4C000009ull ^ tapSalt;
                    rewrote = true;
                }
                else if (shader->name == "prop1_s2.psh.fxo")
                {
                    e.glsl = BuildFastProp1(3, shadowTaps);
                    e.glsl_salt ^= 0x5052315332000009ull ^ tapSalt;
                    rewrote = true;
                }
                else if (shader->name == "prop1_s1.psh.fxo")
                {
                    e.glsl = BuildFastProp1(2, shadowTaps);
                    e.glsl_salt ^= 0x5052315331000009ull ^ tapSalt;
                    rewrote = true;
                }
                else if (shader->name == "ch1armtnt_s2.psh.fxo")
                {
                    e.glsl = BuildFastCh1ArmTntS2();
                    e.glsl_salt ^= 0x43483141524D0002ull;
                    rewrote = true;
                }
                else if (shader->name == "distortion.psh.fxo")
                {
                    e.glsl = BuildFastDistortion();
                    e.glsl_salt ^= 0x444953544F520001ull;
                    rewrote = true;
                }
                else if (shader->name == "twopassblurbloom7.psh.fxo")
                {
                    e.glsl = BuildFastBlurBloom7();
                    e.glsl_salt ^= 0x424C555237350001ull;
                    rewrote = true;
                }
                else if (shader->name == "vfx0_volumetexture.psh.fxo")
                {
                    static const float vfx3dBias = [] {
                        const char* env = std::getenv("DAO_VFX3D_BIAS");
                        return env ? std::clamp(float(std::atof(env)), 0.0f, 3.0f) : 1.0f;
                    }();
                    if (vfx3dBias > 0.0f)
                    {
                        e.glsl = BuildFastVfxVolume(vfx3dBias);
                        e.glsl_salt ^= 0x5646583344000001ull ^ uint64_t(int(vfx3dBias * 100.0f));
                        rewrote = true;
                    }
                }
            }
            if (rewrote)
            {
                e.discards = false;
                ++rewrittenShaders;
            }
            else
            {
                if (fixDiscards && !e.vertices && e.discards && !HasNonAlphaTestDiscard(e.glsl))
                {
                    e.discards = false;
                    ++clearedDiscards;
                }
                if (shadowTaps4 && !e.vertices && HalveShadowTaps(e.glsl))
                {
                    e.glsl_salt ^= 0x5348414457345442ull;  // "SHADW4TB" (all-51 4-tap)
                    ++halvedShaders;
                }
                if (fastShaderMath && SimplifyFltMaxClamps(e.glsl))
                {
                    e.glsl_salt ^= 0x46415354434C4D50ull;  // "FASTCLMP"
                    ++clampedShaders;
                }
            }
            e.reload = shader->name == "xenonreload.psh.fxo";
            e.fullscreen_clear_vs = e.vertices && shader->name == "screencolorclear.vsh.fxo";
            e.fullscreen_overwrite = !e.vertices && (
                shader->name == "bloomblend.psh.fxo" ||
                shader->name == "distortion.psh.fxo" ||
                shader->name == "illuminationmask.psh.fxo" ||
                shader->name == "illuminationmaskmult.psh.fxo" ||
                shader->name == "screencolorclear.psh.fxo" ||
                shader->name == "twopassblurbloom5.psh.fxo" ||
                shader->name == "twopassblurbloom7.psh.fxo" ||
                shader->name == "xenonreload.psh.fxo");
            e.game = shader.get();
            library.emplace(key, std::move(shader));
        }

        // Built-in Xbox 360 D3D9 runtime helper shaders (blits, clears, resolves) so a
        // dao_shaders.lib built solely from shaders.erf works without dumped D3D microcode.
        struct BuiltinFetch { uint16_t instr; uint8_t reg; uint16_t swz; };
        auto addBuiltin = [&](uint64_t key, bool pixel, uint32_t outputs, uint32_t microWords,
                              std::initializer_list<rex::x360::VertexFetchElement> elems,
                              std::initializer_list<BuiltinFetch> fetchMeta,
                              std::initializer_list<rex::x360::ShaderSampler> smps,
                              const char* name, uint32_t spirvId, std::string glsl) {
            if (library.count(key))
                return;
            auto shader = std::make_unique<LibraryShader>();
            rex::x360::ShaderEntry& e = shader->entry;
            e.hash = key;
            e.container_hash = key;
            e.vertices = !pixel;
            e.discards = false;
            e.outputs = outputs;
            e.number = uint32_t(library.size()) + 1;
            e.elements.assign(elems);
            e.samplers.assign(smps);
            e.microcode.assign(microWords, 0u);
            for (const BuiltinFetch& f : fetchMeta)
            {
                const size_t idx = size_t(f.instr) * 3;
                if (idx + 1 < e.microcode.size())
                {
                    e.microcode[idx] = uint32_t(f.reg & 0x3Fu) << 12;
                    e.microcode[idx + 1] = uint32_t(f.swz & 0xFFFu);
                }
            }
            shader->spirv = { 0x07230203u, 0x00010000u, 0x44414F00u, 1u, spirvId };
            e.spirv = shader->spirv;
            e.glsl = std::move(glsl);
            e.glsl_salt = 0x44334442494C5400ull ^ spirvId;
            shader->name = name;
            e.game = shader.get();
            library.emplace(key, std::move(shader));
        };

        static constexpr const char* kSwizzleHelper = R"(
vec4 dao_swz(vec4 v, uint mask) {
    if (mask == 4095u) return v;
    vec4 r = v;
    for (uint i = 0u; i < 4u; ++i) {
        uint s = (mask >> (i * 3u)) & 7u;
        if (s < 4u) r[i] = v[s];
        else if (s == 4u) r[i] = 0.0;
        else if (s == 5u) r[i] = 1.0;
    }
    return r;
}
)";
        static constexpr const char* kVsOutDecls = R"(
layout(location = 0) out vec4 oTexCoord0;
layout(location = 1) out vec4 oTexCoord1;
layout(location = 2) out vec4 oTexCoord2;
layout(location = 3) out vec4 oTexCoord3;
layout(location = 4) out vec4 oTexCoord4;
layout(location = 5) out vec4 oTexCoord5;
layout(location = 6) out vec4 oTexCoord6;
layout(location = 7) out vec4 oTexCoord7;
layout(location = 8) out vec4 oTexCoord8;
layout(location = 9) out vec4 oTexCoord9;
layout(location = 10) out vec4 oTexCoord10;
layout(location = 11) out vec4 oTexCoord11;
layout(location = 12) out vec4 oTexCoord12;
layout(location = 13) out vec4 oTexCoord13;
layout(location = 14) out vec4 oTexCoord14;
layout(location = 15) out vec4 oTexCoord15;
layout(location = 16) out vec4 oColor0;
layout(location = 17) out vec4 oColor1;
layout(location = 18) out vec4 oColor2;
layout(location = 19) out vec4 oColor3;
layout(location = 20) out vec4 oColor4;
layout(location = 21) out vec4 oColor5;
)";
        static constexpr const char* kZeroRestOuts = R"(
    oTexCoord1 = vec4(0.0); oTexCoord2 = vec4(0.0); oTexCoord3 = vec4(0.0);
    oTexCoord4 = vec4(0.0); oTexCoord5 = vec4(0.0); oTexCoord6 = vec4(0.0);
    oTexCoord7 = vec4(0.0); oTexCoord8 = vec4(0.0); oTexCoord9 = vec4(0.0);
    oTexCoord10 = vec4(0.0); oTexCoord11 = vec4(0.0); oTexCoord12 = vec4(0.0);
    oTexCoord13 = vec4(0.0); oTexCoord14 = vec4(0.0); oTexCoord15 = vec4(0.0);
    oColor1 = vec4(0.0); oColor2 = vec4(0.0); oColor3 = vec4(0.0);
    oColor4 = vec4(0.0); oColor5 = vec4(0.0);
)";

        addBuiltin(0x7B61D76C985EEB55ull, true, 0x1u, 27u, {}, {}, { { 0, 12 } },
            "d3d_7b61d76c985eeb55.psh.fxo", 1u,
            R"(#version 460
layout(binding = 1, std140) uniform g_UboPixel { vec4 v[256]; } g_UboPixel_1;
layout(binding = 0) uniform sampler2D SPIRV_Cross_Combineds0_Texs0_Smp;
layout(location = 0) in vec4 iTexCoord0;
layout(location = 0) out vec4 oC0;
void main() {
    vec4 s = texture(SPIRV_Cross_Combineds0_Texs0_Smp, iTexCoord0.xy);
    vec4 t = s.yxzw;
    if ((s.x - s.y) > g_UboPixel_1.v[255].x)
        t.y = g_UboPixel_1.v[0].x * s.x;
    oC0 = t.yxzw;
}
)");

        addBuiltin(0x2029F18A344F1325ull, false, 0u, 24u, {}, {}, {},
            "d3d_2029f18a344f1325.vsh.fxo", 2u,
            std::string("#version 460\nlayout(binding = 2, std140) uniform g_UboShared { vec4 v[31]; } g_UboShared_1;\n")
            + kVsOutDecls + R"(void main() {
    gl_Position = vec4(g_UboShared_1.v[18].xy + g_UboShared_1.v[16].zw, 0.0, 1.0);
    oTexCoord0 = vec4(0.0); oColor0 = vec4(0.0);
)" + kZeroRestOuts + "}\n");

        addBuiltin(0x6008F6EB753FFF39ull, false, 0u, 15u,
            { { 2, 0, 0 } }, { { 2, 0, 0xB48 } }, {},
            "d3d_6008f6eb753fff39.vsh.fxo", 3u,
            std::string("#version 460\nlayout(binding = 2, std140) uniform g_UboShared { vec4 v[31]; } g_UboShared_1;\n"
                        "layout(location = 0) in vec4 iPosition0;\n")
            + kVsOutDecls + kSwizzleHelper + R"(void main() {
    vec4 p = dao_swz(iPosition0, floatBitsToUint(g_UboShared_1.v[18].z));
    vec2 xy = p.xy * g_UboShared_1.v[17].zw + g_UboShared_1.v[18].xy + g_UboShared_1.v[16].zw;
    gl_Position = vec4(xy, 1.0, 1.0);
    oTexCoord0 = vec4(0.0); oColor0 = vec4(0.0);
)" + kZeroRestOuts + "}\n");

        addBuiltin(0x7DBBAE712AC60F46ull, false, 0u, 27u,
            { { 3, 0, 0 }, { 4, 5, 0 } }, { { 3, 1, 0xA88 }, { 4, 0, 0x688 } }, {},
            "d3d_7dbbae712ac60f46.vsh.fxo", 4u,
            std::string("#version 460\nlayout(binding = 2, std140) uniform g_UboShared { vec4 v[31]; } g_UboShared_1;\n"
                        "layout(location = 0) in vec4 iPosition0;\nlayout(location = 4) in vec4 iTexCoord0;\n")
            + kVsOutDecls + kSwizzleHelper + R"(void main() {
    vec4 p = dao_swz(iPosition0, floatBitsToUint(g_UboShared_1.v[18].z));
    vec4 t0 = mix(iTexCoord0, iTexCoord0.yxwz, bvec4((floatBitsToUint(g_UboShared_1.v[16].y) & 1u) != 0u));
    vec4 t = dao_swz(t0, floatBitsToUint(g_UboShared_1.v[19].z));
    vec2 xy = p.xy * g_UboShared_1.v[17].zw + g_UboShared_1.v[18].xy + g_UboShared_1.v[16].zw;
    gl_Position = vec4(xy, p.z, 1.0);
    oTexCoord0 = t; oColor0 = t;
)" + kZeroRestOuts + "}\n");

        addBuiltin(0xAEBD6232E6C5858Eull, false, 0u, 24u,
            { { 3, 0, 0 }, { 4, 5, 0 } }, { { 3, 1, 0xA88 }, { 4, 0, 0xFC8 } }, {},
            "d3d_aebd6232e6c5858e.vsh.fxo", 5u,
            std::string("#version 460\nlayout(binding = 2, std140) uniform g_UboShared { vec4 v[31]; } g_UboShared_1;\n"
                        "layout(location = 0) in vec4 iPosition0;\nlayout(location = 4) in vec4 iTexCoord0;\n")
            + kVsOutDecls + kSwizzleHelper + R"(void main() {
    vec4 p = dao_swz(iPosition0, floatBitsToUint(g_UboShared_1.v[18].z));
    vec4 t0 = mix(iTexCoord0, iTexCoord0.yxwz, bvec4((floatBitsToUint(g_UboShared_1.v[16].y) & 1u) != 0u));
    vec4 t = dao_swz(t0, floatBitsToUint(g_UboShared_1.v[19].z));
    vec2 xy = p.xy * g_UboShared_1.v[17].zw + g_UboShared_1.v[18].xy + g_UboShared_1.v[16].zw;
    gl_Position = vec4(xy, p.z, 1.0);
    vec4 uv = vec4(t.xy, 0.0, 0.0);
    oTexCoord0 = uv; oColor0 = uv;
)" + kZeroRestOuts + "}\n");

        DaoLog(fmt::format("deko render: {} shaders in {} ({} rewritten <=30 GPR, {} with 4 shadow taps, {} with fast clamp math, {} opaque PS cleared of false discard)",
            library.size(), path.string(), rewrittenShaders, halvedShaders, clampedShaders, clearedDiscards).c_str());
        return library;
    }

    bool Overlaps(uint32_t first, uint32_t count, uint32_t begin, uint32_t end)
    {
        return first < end && first + count > begin;
    }

    class DekoRenderer final : public dao::gpu::RenderSink
    {
    public:
        explicit DekoRenderer(const fs::path& root) : m_root(root)
        {
            const char* queries = getenv("DAO_OCCLUSION_QUERIES");
            m_queries = queries && *queries != '0';
            const fs::path libPath = fs::exists(root / "shaders" / "dao_shaders.lib")
                ? (root / "shaders" / "dao_shaders.lib")
                : (root / "dao_shaders.lib");
            m_library = LoadLibrary(libPath);
            if (const char* dump = getenv("DAO_RENDER_DUMP"))
                m_dumpFrame = strtoull(dump, nullptr, 10);
            // DAO_RENDER_SKIP=<hash>,<hash>...: leave out the draws with these vertex or pixel shaders (to find
            // which draws make an artefact).
            if (const char* skip = getenv("DAO_RENDER_SKIP"))
                for (const char* p = skip; *p;)
                {
                    char* end = nullptr;
                    const uint64_t hash = strtoull(p, &end, 16);
                    if (end == p)
                        break;
                    m_skip.push_back(hash);
                    p = *end ? end + 1 : end;
                }
        }

        static inline uint64_t HashMicrocode(const uint32_t* code, uint32_t dwords, bool pixel) noexcept
        {
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
            uint32_t h0 = pixel ? 0x9E3779B9u : 0x85EBCA6Bu;
            uint32_t h1 = dwords * 0xC2B2AE35u;
            const uint8_t* p = reinterpret_cast<const uint8_t*>(code);
            size_t n = size_t(dwords) * 4;
            while (n >= 16)
            {
                uint64_t a, b;
                std::memcpy(&a, p, 8);
                std::memcpy(&b, p + 8, 8);
                h0 = __crc32cd(h0, a);
                h1 = __crc32cd(h1, b);
                p += 16;
                n -= 16;
            }
            if (n >= 8)
            {
                uint64_t a;
                std::memcpy(&a, p, 8);
                h0 = __crc32cd(h0, a);
                p += 8;
                n -= 8;
            }
            if (n >= 4)
            {
                uint32_t a;
                std::memcpy(&a, p, 4);
                h1 = __crc32cw(h1, a);
            }
            return ((uint64_t(h1) << 32) | uint64_t(h0)) ^ (uint64_t(dwords) << 48) ^ uint64_t(pixel);
#else
            return XXH3_64bits_withSeed(code, size_t(dwords) * 4, pixel ? 1 : 0) ^ (uint64_t(dwords) << 48);
#endif
        }

        void LoadShader(bool pixel, uint32_t, const uint32_t* code, uint32_t dwords) override
        {
            // The game loads a shader before nearly every draw, from a few hundred. The library key
            // (byte swap, a copy, the vertex shaders' masking, a hash) is computed once per distinct
            // microcode: the cache is keyed by a fast hardware hash of the guest's words as they are.
            const uint64_t raw = HashMicrocode(code, dwords, pixel);
            FastSlot& slot = m_fastLoaded[size_t(raw ^ (raw >> 16)) & (kFastSlots - 1)];
            const Loaded* loadedPtr = (slot.loaded && slot.raw == raw) ? slot.loaded : nullptr;
            if (!loadedPtr)
            {
                // Bounded, in case D3D's patching made the variants endless (it does not in DAO: a few hundred).
                // The current vertex shader's node survives the clear: m_vsCode points into it.
                if (m_loaded.size() >= 8192 && !m_loaded.contains(raw))
                {
                    auto current = m_loaded.extract(m_vsRaw);
                    m_loaded.clear();
                    m_fastLoaded.fill({});
                    if (current)
                        m_loaded.insert(std::move(current));
                }
                auto [cached, fresh] = m_loaded.try_emplace(raw);
                Loaded& loaded = cached->second;
                if (fresh)
                {
                    loaded.code.resize(dwords);
                    for (uint32_t i = 0; i < dwords; i++)
                        loaded.code[i] = __builtin_bswap32(code[i]);
                    loaded.key = dao::shaders::ShaderKey(loaded.code, pixel);
                    const auto it = m_library.find(loaded.key);
                    loaded.entry = it != m_library.end() ? &it->second->entry : nullptr;
                    if (pixel)
                        loaded.code = {};  // only the vertex shader's words go to RenderDk
                }
                loadedPtr = &loaded;
                slot.raw = raw;
                slot.loaded = loadedPtr;
            }
            const uint64_t key = loadedPtr->key;
            const rex::x360::ShaderEntry* entry = loadedPtr->entry;
            if (pixel)
            {
                if (m_ps != entry)
                {
                    m_ps = entry;
                    m_psGeneration++;
                }
            }
            else
            {
                if (m_vsRaw != raw || m_vs != entry)
                {
                    m_vsCode = loadedPtr->code;
                    m_vsRaw = raw;
                    m_vs = entry;
                    m_vsGeneration++;
                }
            }
            if (!entry && m_missing.insert(key).second && m_missing.size() <= 64)
                DaoLog(fmt::format("deko render: {} shader {:016x} ({} dwords) not in the library",
                    pixel ? "pixel" : "vertex", key, dwords).c_str());
        }

        void Draw(const dao::gpu::DrawPacket&) override
        {
            if (!Ready())
                return;
            const uint32_t* registers = dao::gpu::RegisterMirror();
            if (rex::x360::IsCopy(registers))
            {
                m_copies++;
                m_renderer->Copy(rex::x360::ReadCopyRegs(registers));
                return;
            }
            m_draws++;
            if (!m_vs)
            {
                m_withoutShader++;
                return;
            }
            for (const uint64_t hash : m_skip)
                if (m_vs->hash == hash || (m_ps && m_ps->hash == hash) ||
                    (hash >> 32 == 0 && (registers[0x4800 + 1] & 0xFFFFF000) == hash))  // or t0's address
                    return;
            rex::x360::DrawRequest request;
            request.regs = registers;
            request.vs = m_vs;
            request.ps = m_ps;
            request.vs_microcode = m_vsCode;
            request.vs_generation = m_vsGeneration;
            request.vs_constants_generation = m_vsConstants;
            request.ps_constants_generation = m_psConstants;
            request.fetch_generation = m_fetch;
            request.framing_generation = m_framing;
            if (m_renderer->Draw(request))
                m_drawn++;
        }

        void RegistersWritten(uint32_t first, uint32_t count) override
        {
            // The generations only have to go up when the registers may have changed: more
            // often costs RenderDk work, never a wrong draw.
            if (Overlaps(first, count, 0x4000, 0x4400))
                m_vsConstants++;
            if (Overlaps(first, count, 0x4400, 0x4800))
                m_psConstants++;
            if (Overlaps(first, count, 0x4800, 0x48C0))
                m_fetch++;
            // PA_SC_WINDOW_OFFSET..SCISSOR_BR, the viewport (PA_CL_VPORT_*), PA_CL_CLIP_CNTL,
            // PA_ITS_SC_MODE_CNTL, PA_CL_VTE_CNTL and PA_ITS_VTX_CNTL.
            if (Overlaps(first, count, 0x2080, 0x2083) || Overlaps(first, count, 0x210F, 0x2115) ||
                Overlaps(first, count, 0x2204, 0x2207) || Overlaps(first, count, 0x2302, 0x2303))
                m_framing++;
        }

        void Wait() override
        {
            rex::x360::g_ring_syncs.fetch_add(1, std::memory_order_relaxed);
        }

        void Swap(uint32_t frontBuffer, uint32_t width, uint32_t height, uint64_t frame) override
        {
            if (!Ready())
                return;
            // DAO_RENDER_DUMP=<frame>: RenderDk writes every texture resolved in the next frame to
            // <root>/userdata/ as BMPs.
            if (frame == m_dumpFrame)
                m_renderer->RequestDump();
            NoteFrameTime();
            const uint32_t* registers = dao::gpu::RegisterMirror();
            rex::x360::SwapTexture swap = rex::x360::ReadSwapTexture(registers);
            // VdSwap's packet carries the front buffer's virtual address; the fetch constant is stale.
            if (frontBuffer)
                swap.dword[1] = (swap.dword[1] & 0xFFF) |
                    (((frontBuffer & 0x1FFFFFFF) + (frontBuffer >= 0xE0000000 ? 0x1000 : 0)) & 0xFFFFF000);
            const bool shown = m_renderer->Present(m_presenter.get(), swap, width ? width : 1280, height ? height : 720);
            m_shown += shown;
            if (frame % 600 == 0 || frame == 60)
            {
                DaoLog(fmt::format("deko render: frame {}: {} draws ({} drawn, {} without a vertex shader in the "
                    "library), {} copies, {} of {} frames shown", frame, m_draws, m_drawn, m_withoutShader, m_copies,
                    m_shown, frame - m_lastFrame).c_str());
                m_draws = m_drawn = m_withoutShader = m_copies = m_shown = 0;
                m_lastFrame = frame;
            }
        }

        bool QueriesSupported() const override { return m_queries; }
        void QueryBegin(uint32_t record) override
        {
            if (Ready())
                m_renderer->BeginOcclusion(record);
        }
        uint64_t QueryEnd(uint32_t record) override { return Ready() ? m_renderer->FinishOcclusionAsync(record) : 0; }
        bool QueryResult(uint64_t ticket, uint64_t& samples) override
        {
            return Ready() && m_renderer->OcclusionResult(ticket, samples);
        }
        void InvalidateTextures(uint32_t base, uint32_t size) override
        {
            if (m_renderer)
                m_renderer->InvalidateTextureRange(base, size);
        }
        void QueryFlush() override
        {
            if (Ready())
                m_renderer->SendOcclusions();
        }

    private:
        // Frame times between swaps, logged every 10 s as percentiles (stutter the averages hide).
        void NoteFrameTime()
        {
            const uint64_t now = armTicksToNs(armGetSystemTick());
            if (m_lastSwapNs)
                m_frameUs.push_back(uint32_t(std::min<uint64_t>((now - m_lastSwapNs) / 1000, 0xFFFFFFFF)));
            m_lastSwapNs = now;
            if (!m_frameUs.empty() && now - m_frameWindowNs >= 10'000'000'000ull)
            {
                std::sort(m_frameUs.begin(), m_frameUs.end());
                const auto at = [&](double q) { return m_frameUs[std::min(m_frameUs.size() - 1, size_t(q * m_frameUs.size()))] / 1000.0; };
                const size_t over50 = m_frameUs.end() - std::upper_bound(m_frameUs.begin(), m_frameUs.end(), 50'000u);
                DaoLog(fmt::format("frame times, last 10 s: {} frames, median {:.1f} ms, p95 {:.1f}, p99 {:.1f}, "
                    "max {:.1f}; {} over 50 ms", m_frameUs.size(), at(0.5), at(0.95), at(0.99),
                    m_frameUs.back() / 1000.0, over50).c_str());
                m_frameUs.clear();
                m_frameWindowNs = now;
            }
        }

        // The renderer is made on the ring thread, at its first draw or swap.
        bool Ready()
        {
            if (m_renderer)
                return true;
            if (m_failed)
                return false;
            dao::render::SetDataFolder(m_root / "userdata");
            m_provider = rex::deko3d::Deko3dProvider::Create();
            m_presenter = dao::render::CreatePresenter(*m_provider);
            // The 512 MB of physical memory, as the guest sees it at 0xA0000000.
            m_memory = std::make_unique<rex::memory::Memory>(dao::kernel::g_memory.Translate<uint8_t>(0xA0000000));
            m_renderer = rex::x360::CreateDeko3dTargets(m_provider.get(), m_memory.get(), rex::x360::DefaultHooks());
            m_failed = !m_renderer;
            DaoLog(m_renderer ? "deko render: RenderDk ready" : "deko render: RenderDk could not be created");
            return !m_failed;
        }

        fs::path m_root;
        std::unordered_map<uint64_t, std::unique_ptr<LibraryShader>> m_library;
        std::unordered_set<uint64_t> m_missing;
        // LoadShader's cache: hash of the guest microcode -> library key and entry.
        struct Loaded
        {
            uint64_t key = 0;
            const rex::x360::ShaderEntry* entry = nullptr;
            std::vector<uint32_t> code;  // vertex shaders: the words in host order
        };
        std::unordered_map<uint64_t, Loaded> m_loaded;
        struct FastSlot
        {
            uint64_t raw = 0;
            const Loaded* loaded = nullptr;
        };
        static constexpr size_t kFastSlots = 1024;
        std::array<FastSlot, kFastSlots> m_fastLoaded{};

        std::unique_ptr<rex::deko3d::Deko3dProvider> m_provider;
        std::unique_ptr<rex::ui::Presenter> m_presenter;
        std::unique_ptr<rex::memory::Memory> m_memory;
        std::unique_ptr<rex::x360::NativeTargets> m_renderer;
        bool m_failed = false;
        bool m_queries = false;  // DAO_OCCLUSION_QUERIES: the game's occlusion culling, counted by RenderDk
        uint64_t m_dumpFrame = 0;
        std::vector<uint64_t> m_skip;

        std::span<const uint32_t> m_vsCode;   // the last vertex shader, host order (in m_loaded)
        uint64_t m_vsRaw = 0;                 // its m_loaded key
        const rex::x360::ShaderEntry* m_vs = nullptr;
        const rex::x360::ShaderEntry* m_ps = nullptr;
        uint64_t m_vsGeneration = 1, m_psGeneration = 1;
        uint64_t m_vsConstants = 1, m_psConstants = 1, m_fetch = 1, m_framing = 1;

        std::vector<uint32_t> m_frameUs;
        uint64_t m_lastSwapNs = 0, m_frameWindowNs = 0;
        uint64_t m_draws = 0, m_drawn = 0, m_withoutShader = 0, m_copies = 0, m_shown = 0, m_lastFrame = 0;
    };
}

void DaoStartDekoRenderer(const fs::path& root)
{
    static DekoRenderer renderer(root);
    dao::gpu::SetRenderSink(&renderer);
}
