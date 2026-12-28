// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once
#include <string>
#include <string_view>

namespace Maho
{
// A trusted GLSL function body, compiled with the pass. Pure shading only.
// Reads mp, uv, explicit uv gradients dx/dy, custom0/custom1. Writes the
// surface and occlusion. Silhouette and coverage are separate inputs.
// One program may be reused by arbitrarily many different instances.
struct FMaterialSurfaceProgram
{
    std::string Body{};

    // Reject common non-portable expressions before building permutations.
    // This checks the author contract, not a sandbox for untrusted programs.
    [[nodiscard]] static constexpr bool IsPortable(std::string_view Code, bool Unlit = false) noexcept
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
            if (Unlit && (Token == "Normal" || Token == "Metallic" || Token == "Roughness"
                || Token == "FMaterialSurfaceOut" || Token == "MahoDefaultSurface")) return false;
            if (Token == "Opacity" || Token == "layout" || Token == "discard" || Token == "demote"
                || Token == "terminateInvocation" || Token == "InstanceId" || Token.starts_with("gl_")
                || Token.starts_with("PARAM_") || Token.starts_with("STATIC_") || Token.starts_with("uMaho")
                || Token.starts_with("SurfaceTexture") || Token == "SurfaceBase" || Token.starts_with("MahoGet")
                || Token.starts_with("image") || Token.starts_with("atomic") || Token.starts_with("texelFetch")
                || Token.starts_with("texture") || Token.starts_with("dFdx") || Token.starts_with("dFdy")
                || Token.starts_with("fwidth") || Token.starts_with("MahoSample")) return false;
            Code.remove_prefix(N);
        }
        return Depth == 0;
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
