// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include "VisibilityShaders.h"
#include <GPUDriven/Detail/SurfaceModels.h>

namespace Maho::GPUDriven::VisibilityDetail
{
MAHO_BEGIN_SHADER_PARAMETERS(FResolveParameters)
    MAHO_SAMPLED_UINT_TEXTURE_2D(Identifiers, NearestClamp)
    MAHO_READ_BUFFER(TileBins)
    MAHO_SHADER_VALUE(FShaderMatrix4, ViewProjection)
    MAHO_SHADER_VALUE(FShaderFloat4, Sun)
    MAHO_SHADER_VALUE(FShaderFloat2, Extent)
    MAHO_SHADER_VALUE(std::uint32_t, Deferred)
    MAHO_SHADER_VALUE(std::uint32_t, Compact)
    MAHO_SHADER_VALUE(FShaderFloat2, MaterialTimes)
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FVelocityResolveParameters)
    MAHO_INCLUDE_SHADER_PARAMETERS(FResolveParameters, Base)
    MAHO_UNIFORM_BUFFER(MotionView, 8)
MAHO_END_SHADER_PARAMETERS()

// Classification emits one quad per occupied tile, or per binned pixel.
// Tile edges are shared and clipped by the attachment viewport.
inline constexpr auto ResolveVertex = R"glsl(
void main() {
    uint tile = TileBins[gl_InstanceIndex];
    uint stepSize = Params.Compact != 0u ? 1u : 8u;
    uint width = (uint(Params.Extent.x) + stepSize - 1u) / stepSize;
    vec2 origin = vec2(tile % width, tile / width);
    vec2 corner = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
    gl_Position = vec4((origin + corner) * (2.0 * float(stepSize)) / Params.Extent - 1.0, 0.0, 1.0);
}
)glsl";

inline constexpr auto ResolveFragment = R"glsl(
layout(location=0) out vec4 Color;
layout(location=1) out vec4 NormalRoughness;
void main() {
    uvec2 key = texelFetch(Identifiers, ivec2(gl_FragCoord.xy), 0).xy;
    if (key.x == 0u) discard;
    uvec4 row = drawAt(key.x - 1u);
    uint object = row.x * 36u;
    uint i0 = vertexAt(row, key.y * 3u);
    uint i1 = vertexAt(row, key.y * 3u + 1u);
    uint i2 = vertexAt(row, key.y * 3u + 2u);
    vec3 q0 = VFQuantizedPosition(i0);
    FVertexFactoryOutput v0 = VFQuantizedSample(i0,q0,q0,object,row.w);
    v0.WorldPosition = surfacePosition(row.w,v0.WorldPosition,v0.UV0,Params.MaterialTimes.x);
#ifdef MAHO_VELOCITY
    v0.PreviousWorldPosition = surfacePosition(row.w,v0.PreviousWorldPosition,v0.UV0,Params.MaterialTimes.y);
#endif
    vec4 p0 = Params.ViewProjection * vec4(v0.WorldPosition, 1.0);
    vec3 q1 = VFQuantizedPosition(i1);
    FVertexFactoryOutput v1 = VFQuantizedSample(i1,q1,q1,object,row.w);
    v1.WorldPosition = surfacePosition(row.w,v1.WorldPosition,v1.UV0,Params.MaterialTimes.x);
#ifdef MAHO_VELOCITY
    v1.PreviousWorldPosition = surfacePosition(row.w,v1.PreviousWorldPosition,v1.UV0,Params.MaterialTimes.y);
#endif
    vec4 p1 = Params.ViewProjection * vec4(v1.WorldPosition, 1.0);
    vec3 q2 = VFQuantizedPosition(i2);
    FVertexFactoryOutput v2 = VFQuantizedSample(i2,q2,q2,object,row.w);
    v2.WorldPosition = surfacePosition(row.w,v2.WorldPosition,v2.UV0,Params.MaterialTimes.x);
#ifdef MAHO_VELOCITY
    v2.PreviousWorldPosition = surfacePosition(row.w,v2.PreviousWorldPosition,v2.UV0,Params.MaterialTimes.y);
#endif
    vec4 p2 = Params.ViewProjection * vec4(v2.WorldPosition, 1.0);

    // Perspective-correct barycentrics without dividing by a vertex's clip W:
    // solve sum(weight_i * (clip.xy_i - ndc * clip.w_i)) == 0. This also
    // works for clipped hardware triangles crossing the eye plane. Derive
    // texture gradients analytically, not across unrelated pixel quads.
    vec2 ndc = gl_FragCoord.xy * (2.0 / Params.Extent) - 1.0;
    vec3 w = vec3(p0.w, p1.w, p2.w);
    vec3 x = vec3(p0.x, p1.x, p2.x) - w * ndc.x;
    vec3 y = vec3(p0.y, p1.y, p2.y) - w * ndc.y;
    vec3 area = cross(x, y);
    float sum = dot(area, vec3(1));
    if (sum == 0.0) discard;
    vec3 t = area / sum;
    mat3x2 tex = mat3x2(v0.UV0,v1.UV0,v2.UV0);
    vec2 uv = tex * t;
    vec3 gx = cross(y, w) * (2.0 / Params.Extent.x);
    vec3 gy = cross(w, x) * (2.0 / Params.Extent.y);
    vec2 dx = (tex * gx - uv * dot(gx, vec3(1))) / sum;
    vec2 dy = (tex * gy - uv * dot(gy, vec3(1))) / sum;
    mat3x2 tex1 = mat3x2(v0.UV1,v1.UV1,v2.UV1);
    vec2 uv1 = tex1 * t;
    vec2 dx1 = (tex1 * gx - uv1 * dot(gx, vec3(1))) / sum;
    vec2 dy1 = (tex1 * gy - uv1 * dot(gy, vec3(1))) / sum;
    vec4 color = mat3x4(v0.Color,v1.Color,v2.Color) * t;

    vec3 n = mat3(v0.WorldNormal,v1.WorldNormal,v2.WorldNormal) * t;
    vec4 tangent = mat3x4(v0.WorldTangent,v1.WorldTangent,v2.WorldTangent) * t;
    vec3 world = mat3(v0.WorldPosition,v1.WorldPosition,v2.WorldPosition) * t;
#ifdef MAHO_VELOCITY
    vec3 previous = mat3(v0.PreviousWorldPosition,v1.PreviousWorldPosition,v2.PreviousWorldPosition) * t;
    SceneMotion = surfaceMotion(world,previous);
#endif
    FMaterialPixelParams mp = FMaterialPixelParams(world, n, uv, color, row.w, uv1, dx1, dy1, Params.MaterialTimes.x);
    FMaterialSurfaceOut surf = MahoDefaultSurface();
    float ao;
    Surface(mp, tangent, dx, dy, surf, ao);
    vec4 e = vec4(surf.Emissive, PARAM_FOR_EmissionModel(row.w).w);
    vec3 tint = PARAM_FOR_TintClip(row.w).xyz;
    EncodedSurface = packSurface(e,tint,ao);
    Color = Params.Deferred != 0u ? vec4(surf.BaseColor, surf.Metallic)
        : vec4(forwardSurface(surf.BaseColor,surf.Normal,e,tint,Params.Sun.xyz,Params.Sun.w,ao),1.0);
    NormalRoughness = vec4(surf.Normal,surf.Roughness);
}
)glsl";

class FResolveTemplate final : public IMaterialPassTemplate
{
public:
    std::string_view GetName() const noexcept override { return "GPUDriven.VisResolve"; }
    bool ShouldCompile(const FMaterialAsset& Asset, const FMaterialStaticAnalysisResult&,
                       const IMaterialVertexFactory& VF) const noexcept override
    {
        return VF.GetName() == FQuantizedGPUSceneFactory::Name && Asset.HasUsageTag(VF.GetUsageTag())
            && Asset.Domain == "GPUDriven" && Asset.ShadingModel == "Unlit"
            && Asset.BlendMode == EMaterialBlendModeType::Opaque;
    }

    std::vector<EShaderStageType> GetRequiredStages(const FMaterialAsset&,
        const FMaterialStaticAnalysisResult&) const override try
    {
        return {EShaderStageType::Vertex, EShaderStageType::Fragment};
    }
    catch (...) { return {}; }

    FMaterialPassBindingLayout GetBindingLayout(const FMaterialAsset& Asset, const IMaterialVertexFactory& VF,
                                                bool Bindless) const noexcept override
    {
        if (!Asset.FindCodeBlock("Velocity").empty())
            return FMaterialPassBindingLayout::FromParameters<FVelocityResolveParameters>(VF, Bindless);
        return FMaterialPassBindingLayout::FromParameters<FResolveParameters>(VF, Bindless);
    }

    bool EmitStageGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx,
                       std::string& Out, std::string& Error) const override try
    {
        if (!Ctx.bBindless || !Ctx.VertexFactory || Ctx.VertexFactory->GetName() != FQuantizedGPUSceneFactory::Name)
        {
            Error = "Visibility resolve requires QuantizedGPUScene and bindless textures";
            return false;
        }
        Out = Ctx.VersionHeaderGlsl + Ctx.StaticSwitchDefinesGlsl + Ctx.ParameterAbiGlsl;
        if (Stage == EShaderStageType::Vertex)
        {
            Out += ResolveVertex;
            return true;
        }
        if (Stage != EShaderStageType::Fragment) return false;
        if (!Ctx.FindWrappedCodeBlock("Velocity").empty())
        {
            Out += "\n#define MAHO_VELOCITY\n";
            Out += MotionSource;
        }
        Out += Ctx.ShadingModelLibraryGlsl;
        AppendSurfaceProgram(Ctx, Out);
        AppendSilhouette(Ctx, Out);
        Out += GeometrySource;
        if (Ctx.VertexFactoryGlsl.empty())
        {
            Error = "Visibility resolve requires a fragment-capable vertex factory";
            return false;
        }
        Out += Ctx.VertexFactoryGlsl;
        Out += SurfaceEncoding;
        Out += ResolveFragment;
        return true;
    }
    catch (...) { return false; }

    FMaterialHash128 GetCodeHash() const noexcept override
    {
        static const auto Hash = []() noexcept
        {
            FMaterialHasher H;
            H.AppendText("GPUDriven.VisResolve.2");
            HashSurfaceProgram(H);
            H.AppendText(ResolveVertex);
            H.AppendText(GeometrySource);
            // The material permutation includes the selected vertex factory hash.
            H.AppendText(SurfaceEncoding);
            H.AppendText(ResolveFragment);
            return H.Finalize128();
        }();
        return Hash;
    }
};
} // namespace Maho::GPUDriven::VisibilityDetail
