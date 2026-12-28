// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{
namespace MaterialExpressionDetail
{
    // Reject common non-portable expressions before building permutations.
    // This checks the author contract, not a sandbox for untrusted programs.
    [[nodiscard]] static constexpr bool Check(std::string_view Code, bool Unlit, unsigned Textures, bool Geometry) noexcept
    {
        unsigned Depth = 0;
        while (!Code.empty())
        {
            if (Code.starts_with("//"))
            {
                const auto End = Code.find('\n');
                Code.remove_prefix(End == Code.npos ? Code.size() : End);
                continue;
            }
            if (Code.starts_with("/*"))
            {
                const auto End = Code.find("*/", 2);
                if (End == Code.npos) return false;
                Code.remove_prefix(End + 2);
                continue;
            }
            const char C = Code.front();
            if (C == '#' || C == '\\' || C == 0) return false;
            if (C == '{') ++Depth;
            if (C == '}')
            {
                if (!Depth) return false;
                --Depth;
            }
            const auto Word = [](char X)
            {
                return X == '_' || (X >= '0' && X <= '9') || (X >= 'a' && X <= 'z') || (X >= 'A' && X <= 'Z');
            };
            if (!Word(C)) { Code.remove_prefix(1); continue; }
            std::size_t N = 1;
            while (N < Code.size() && Word(Code[N])) ++N;
            const auto Token = Code.substr(0,N);
            Code.remove_prefix(N);
            if (Token.starts_with("SampleMaterial"))
            {
                if (Token == "SampleMaterial0" && Textures >= 1) continue;
                if (Token == "SampleMaterial1" && Textures >= 2) continue;
                return false;
            }
            if (Token == "Params" || Token == "VisibleRows" || Token == "RasterData" || Token == "main"
                || Token.starts_with("materialPosition") || Token.starts_with("materialOpacity")
                || (Geometry && (Token == "return" || Token == "mp" || Token == "surf" || Token == "custom0"
                    || Token == "custom1" || Token == "program" || Token.starts_with("Page")))) return false;
            if (Unlit && (Token == "Normal" || Token == "Metallic" || Token == "Roughness"
                || Token == "FMaterialSurfaceOut" || Token == "MahoDefaultSurface")) return false;
            if (Token == "Opacity" || Token == "layout" || Token == "discard" || Token == "demote"
                || Token == "terminateInvocation" || Token == "InstanceId" || Token.starts_with("gl_")
                || Token.starts_with("PARAM_") || Token.starts_with("STATIC_") || Token.starts_with("uMaho")
                || Token.starts_with("SurfaceTexture") || Token == "SurfaceBase" || Token.starts_with("MahoGet")
                || Token.starts_with("image") || Token.starts_with("atomic") || Token.starts_with("texelFetch")
                || Token.starts_with("texture") || Token.starts_with("dFdx") || Token.starts_with("dFdy")
                || Token.starts_with("fwidth") || Token.starts_with("MahoSample")) return false;
        }
        return Depth == 0;
    }
}

// Trusted snippets. No view-dependent input is available to a silhouette.
// WPO writes offset in relative-world axes, after factory deformation.
// Coverage edits alpha after base texture sampling. Time is explicitly supplied
// by the caller, never read from a clock or advanced by recording a graph.
struct FMaterialSilhouette
{
    std::string WorldPositionOffset{};
    std::string Coverage{};
    float MaxDisplacement = 0; // Conservative per-axis bound used for culling.
    [[nodiscard]] bool Empty() const noexcept { return WorldPositionOffset.empty() && Coverage.empty(); }
    [[nodiscard]] bool IsValid() const noexcept
    {
        return std::isfinite(MaxDisplacement)
            && (WorldPositionOffset.empty() ? MaxDisplacement == 0 : MaxDisplacement > 0)
            && MaterialExpressionDetail::Check(WorldPositionOffset, false, 0, true)
            && MaterialExpressionDetail::Check(Coverage, false, 0, true);
    }
    bool operator==(const FMaterialSilhouette&) const = default;
};

// Canonical, one-based indices. Zero is the identity for unprogrammed rows.
// Each selected pipeline compiles its own immutable table before recording.
struct FMaterialSilhouettes
{
    std::vector<FMaterialSilhouette> Programs;
    bool operator==(const FMaterialSilhouettes&) const = default;

    [[nodiscard]] std::uint32_t Find(const FMaterialSilhouette& Value) const noexcept
    {
        if (Value.Empty()) return Value.IsValid() ? 0 : UINT32_MAX;
        const auto It = std::ranges::find(Programs, Value);
        return It == Programs.end() ? UINT32_MAX : static_cast<std::uint32_t>(It - Programs.begin()) + 1;
    }

    std::uint32_t Add(const FMaterialSilhouette& Value)
    {
        if (!Value.IsValid()) return UINT32_MAX;
        const auto Id = Find(Value);
        if (Id != UINT32_MAX) return Id;
        if (Programs.size() >= INT32_MAX) return UINT32_MAX;
        Programs.push_back(Value);
        return static_cast<std::uint32_t>(Programs.size());
    }

    [[nodiscard]] bool IsValid() const noexcept
    {
        if (Programs.size() > INT32_MAX) return false;
        for (const auto& Entry : Programs)
            if (Entry.Empty() || !Entry.IsValid()) return false;
        return true;
    }

    // Names and signatures are identical for camera, velocity and shadow
    // shaders. Keep UV0 raw. The sampled alpha already includes its transform.
    [[nodiscard]] std::string Glsl() const
    {
        if (!IsValid()) return {};
        std::string Vertex = "\nvec3 materialPosition(uint program, const vec3 world, const vec2 uv0, const float time) {\n"
            "    switch(program) {\n";
        std::string Mask = "\nfloat materialOpacity(uint program, float alpha, const vec2 uv0, const float time) {\n"
            "    switch(program) {\n";
        std::uint32_t Id = 0;
        for (const auto& P : Programs)
        {
            const auto Label = "    case " + std::to_string(++Id) + "u: {\n";
            if (!P.WorldPositionOffset.empty())
            {
                Vertex += Label + "        vec3 offset=vec3(0.0);\n        {\n" + P.WorldPositionOffset
                    + "\n        }\n        float limit=uintBitsToFloat("
                    + std::to_string(std::bit_cast<std::uint32_t>(P.MaxDisplacement))
                    + "u);\n        return world+clamp(offset,vec3(-limit),vec3(limit));\n    }\n";
            }
            if (!P.Coverage.empty())
                Mask += Label + P.Coverage + "\n        return clamp(alpha,0.0,1.0);\n    }\n";
        }
        return Vertex + "    default: return world;\n    }\n}\n" + Mask
            + "    default: return alpha;\n    }\n}\n";
    }
};

// Surface expressions use SampleMaterial0/1 with explicit (uv, dx, dy).
// The declared channels are owned by the row, not the shader permutation.
struct FMaterialSurfaceProgram
{
    std::string Body{};
    FMaterialSilhouette Silhouette{};
    std::uint32_t TextureCount = 0;
    [[nodiscard]] static constexpr bool IsPortable(std::string_view Code, bool Unlit = false) noexcept
    {
        return MaterialExpressionDetail::Check(Code, Unlit, 0, false);
    }
    [[nodiscard]] bool IsValid(bool Unlit = false) const noexcept
    {
        return TextureCount <= 2 && (!TextureCount || !Body.empty()) && Silhouette.IsValid()
            && MaterialExpressionDetail::Check(Body, Unlit, TextureCount, false);
    }

};

// Alpha is straight coverage, independent of the lighting model. The same
// predicate is included by color, depth, CSM and VSM. Equality is covered.
inline constexpr std::string_view MaterialCoverage = R"glsl(
vec2 materialUV(vec2 uv, vec4 scaleOffset) {
    return uv * scaleOffset.xy + scaleOffset.zw;
}
bool materialCovered(float opacity, float cutoff) {
    return opacity >= cutoff;
}
)glsl";

inline constexpr std::string_view MaterialSurfaceABI = R"glsl(
struct FMaterialPixelParams {
    vec3 WorldPos;
    vec3 WorldNormal;
    vec2 UV0;
    vec4 VertexColor;
    uint InstanceId;
    vec2 UV1;
    vec2 UV1Dx;
    vec2 UV1Dy;
    float Time;
};
struct FMaterialSurfaceOut {
    vec3  BaseColor;
    vec3  Emissive;
    vec3  Normal;
    float Roughness;
    float Metallic;
    float Opacity;
};
FMaterialSurfaceOut MahoDefaultSurface() {
    FMaterialSurfaceOut s;
    s.BaseColor = vec3(1.0);
    s.Emissive  = vec3(0.0);
    s.Normal    = vec3(0.0, 0.0, 1.0);
    s.Roughness = 0.5;
    s.Metallic  = 0.0;
    s.Opacity   = 1.0;
    return s;
}
)glsl";

// Both the fixed sampler and bindless paths sample at the caller-provided
// gradients. Map channels are linear. The host selects sRGB formats on upload.
inline constexpr std::string_view MaterialSurfaceMaps = R"glsl(
void materialMaps(inout FMaterialSurfaceOut surf, inout float ao, vec4 tangent, vec4 baseMap,
                  vec3 ormMap, vec3 normalMap, vec3 emissionMap, bool hasORM, bool hasNormal) {
    surf.BaseColor *= baseMap.rgb;
    surf.Opacity *= baseMap.a;
    surf.Emissive *= emissionMap;
    if (hasORM) {
        vec3 orm = clamp(ormMap, 0.0, 1.0);
        ao *= orm.r;
        surf.Roughness = max(surf.Roughness * orm.g, 0.04);
        surf.Metallic *= orm.b;
    }
    vec3 n = normalize(surf.Normal);
    if (hasNormal) {
        vec3 t = tangent.xyz - n * dot(n,tangent.xyz);
        vec3 local = normalMap * 2.0 - 1.0;
        if (dot(t,t) > 1e-16 && dot(local,local) > 1e-16 && tangent.w != 0.) {
            t = normalize(t);
            n = normalize(mat3(t,cross(n,t)*sign(tangent.w),n) * local);
        }
    }
    surf.Normal = n;
}
)glsl";

inline constexpr std::string_view MaterialSurfaceSignature = R"glsl(
(in FMaterialPixelParams mp, vec2 uv, vec2 dx, vec2 dy,
 vec4 custom0, vec4 custom1, inout FMaterialSurfaceOut surf, inout float ao) {
)glsl";

inline void AppendMaterialVariant(std::string& Out, std::string_view Name, std::string_view Body)
{
    Out += "void ";
    Out += Name;
    Out += MaterialSurfaceSignature;
    Out += Body;
    Out += "\n}\n";
}

// Use a typed switch. The input order is chosen by the host (fixed profile
// indices in Forward, canonical body order for GPU-driven material rows).
inline void AppendMaterialCase(std::string& Out, const std::string& Index, std::string_view Name)
{
    Out += "    case " + Index + ": { float originalCoverage = surf.Opacity; ";
    Out += Name;
    Out += "(mp, uv, dx, dy, custom0, custom1, surf, ao); surf.Opacity = originalCoverage; break; }\n";
}
inline constexpr std::string_view MaterialFinishSurface = R"glsl(
    float n2 = dot(surf.Normal, surf.Normal);
    surf.Normal = n2 > 1e-16 ? surf.Normal * inversesqrt(n2) : normalize(mp.WorldNormal);
    surf.Roughness = clamp(surf.Roughness, 0.0, 1.0);
    surf.Metallic = clamp(surf.Metallic, 0.0, 1.0);
    ao = clamp(ao, 0.0, 1.0);
)glsl";
} // namespace Maho
