// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <Material/VertexFactories/Usage.h>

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
    MAHO_SHADER_VALUE(FShaderFloat4, MaterialEye)
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FVelocityResolveParameters)
    MAHO_INCLUDE_SHADER_PARAMETERS(FResolveParameters, Base)
    MAHO_UNIFORM_BUFFER(MotionView, 9)
MAHO_END_SHADER_PARAMETERS()

// In compact mode the index buffer already contains the exact visible
// pixel addresses. A point at its center owns one sample with no helper
// triangles. The single-program tiled path retains its original quad.
inline constexpr auto ResolveVertex = R"glsl(
void main() {
    gl_PointSize = 1.0;
    if (Params.Compact != 0u) {
        uint address = uint(gl_VertexIndex), width = uint(Params.Extent.x);
        vec2 pixel = vec2(address % width, address / width) + 0.5;
        gl_Position = vec4(pixel * 2.0 / Params.Extent - 1.0, 0.0, 1.0);
        return;
    }
    uint tile = TileBins[gl_InstanceIndex];
    uint stepSize = 8u;
    uint width = (uint(Params.Extent.x) + stepSize - 1u) / stepSize;
    vec2 origin = vec2(tile % width, tile / width);
    vec2 corner = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
    gl_Position = vec4((origin + corner) * (2.0 * float(stepSize)) / Params.Extent - 1.0, 0.0, 1.0);
}
)glsl";

inline constexpr auto ResolveFragment = R"glsl(
layout(location=0) out vec4 Color;
layout(location=1) out vec4 NormalRoughness;
void resolveUV(mat3x2 channel, vec3 t, vec3 gx, vec3 gy, float sum,
               out vec2 uv, out vec2 dx, out vec2 dy) {
    uv = channel*t;
    dx = (channel*gx - uv*dot(gx,vec3(1))) / sum;
    dy = (channel*gy - uv*dot(gy,vec3(1))) / sum;
}
void main() {
    uvec2 key = texelFetch(Identifiers, ivec2(gl_FragCoord.xy), 0).xy;
    if (key.x == 0u) discard;
    uvec4 row = drawAt(key.x - 1u);
    uint drawRow = row.w;
    row.w &= 0x3fffffffu;
    bool displace = (drawRow & 0x40000000u) == 0u;
    uint object = row.x * 36u;
#ifdef MAHO_VELOCITY
    bool history = hasSurfaceHistory(uvec2(VFObjects[object+34u], VFObjects[object+35u]));
#endif
    uint i0 = vertexAt(row, key.y * 3u);
    uint i1 = vertexAt(row, key.y * 3u + 1u);
    uint i2 = vertexAt(row, key.y * 3u + 2u);
    // Share each sparse row across current/previous WPO and interpolation.
#if MAHO_VERTEX_UV_COUNT || MAHO_VERTEX_COLOR_COUNT || MAHO_VERTEX_DATA_COUNT
    uvec2 r0 = VFChannelRow(i0), r1 = VFChannelRow(i1), r2 = VFChannelRow(i2);
#else
    uvec2 r0 = uvec2(0), r1 = uvec2(0), r2 = uvec2(0);
#endif
    vec3 q0 = VFQuantizedPosition(i0);
    FVertexFactoryOutput v0 = VFQuantizedSample(i0,q0,q0,object,row.w);
    loadMaterialInputs(row.w);
    mahoPositionRow(r0,v0.UV0);
    if (displace) v0.WorldPosition = surfacePosition(row.w,v0.WorldPosition,v0.UV0,Params.MaterialTimes.x);
#ifdef MAHO_VARYING_PACKS
    vec4 a0[MAHO_VARYING_PACKS];
    mahoEvaluateVertex(0u,v0.WorldPosition,v0.WorldNormal,v0.UV0,Params.MaterialTimes.x,a0);
#endif
#ifdef MAHO_VELOCITY
    if (history && displace) v0.PreviousWorldPosition = surfacePosition(row.w,v0.PreviousWorldPosition,v0.UV0,Params.MaterialTimes.y);
#endif
    vec4 p0 = Params.ViewProjection * vec4(v0.WorldPosition, 1.0);
    vec3 q1 = VFQuantizedPosition(i1);
    FVertexFactoryOutput v1 = VFQuantizedSample(i1,q1,q1,object,row.w);
    mahoPositionRow(r1,v1.UV0);
    if (displace) v1.WorldPosition = surfacePosition(row.w,v1.WorldPosition,v1.UV0,Params.MaterialTimes.x);
#ifdef MAHO_VARYING_PACKS
    vec4 a1[MAHO_VARYING_PACKS];
    mahoEvaluateVertex(0u,v1.WorldPosition,v1.WorldNormal,v1.UV0,Params.MaterialTimes.x,a1);
#endif
#ifdef MAHO_VELOCITY
    if (history && displace) v1.PreviousWorldPosition = surfacePosition(row.w,v1.PreviousWorldPosition,v1.UV0,Params.MaterialTimes.y);
#endif
    vec4 p1 = Params.ViewProjection * vec4(v1.WorldPosition, 1.0);
    vec3 q2 = VFQuantizedPosition(i2);
    FVertexFactoryOutput v2 = VFQuantizedSample(i2,q2,q2,object,row.w);
    mahoPositionRow(r2,v2.UV0);
    if (displace) v2.WorldPosition = surfacePosition(row.w,v2.WorldPosition,v2.UV0,Params.MaterialTimes.x);
#ifdef MAHO_VARYING_PACKS
    vec4 a2[MAHO_VARYING_PACKS];
    mahoEvaluateVertex(0u,v2.WorldPosition,v2.WorldNormal,v2.UV0,Params.MaterialTimes.x,a2);
#endif
#ifdef MAHO_VELOCITY
    if (history && displace) v2.PreviousWorldPosition = surfacePosition(row.w,v2.PreviousWorldPosition,v2.UV0,Params.MaterialTimes.y);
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
#ifdef MAHO_VARYING_PACKS
    // The interpolated quantity is the vertex result, not the expression
    // re-evaluated at a pixel. Differentiate the same perspective quotient.
    for (int i=0; i<MAHO_VARYING_PACKS; ++i) {
        mat3x4 attributeValues = mat3x4(a0[i],a1[i],a2[i]);
        vec4 value = attributeValues*t;
        mahoVarying[i] = value;
        mahoVaryingDx[i] = (attributeValues*gx - value*dot(gx,vec3(1))) / sum;
        mahoVaryingDy[i] = (attributeValues*gy - value*dot(gy,vec3(1))) / sum;
    }
#endif
#if MAHO_PIXEL_UV0
    mahoUV[0]=uv; mahoDx[0]=dx; mahoDy[0]=dy;
#endif
#define MAHO_READ_UV(s,k,i,p) resolveUV(mat3x2(VFReadUV(r0,k,v0.UV0), VFReadUV(r1,k,v1.UV0), VFReadUV(r2,k,v2.UV0)),t,gx,gy,sum,mahoUV[s],mahoDx[s],mahoDy[s]);
#define MAHO_READ_COLOR(s,k,i) mahoColor[s] = mat3x4(VFReadColor(r0,k),VFReadColor(r1,k),VFReadColor(r2,k))*t;
#define MAHO_READ_DATA(s,k,i) mahoData[s] = mat3x4(VFReadData(r0,k),VFReadData(r1,k),VFReadData(r2,k))*t;
    MAHO_PIXEL_UV(MAHO_READ_UV)
    MAHO_PIXEL_COLOR(MAHO_READ_COLOR)
    MAHO_PIXEL_DATA(MAHO_READ_DATA)
#undef MAHO_READ_UV
#undef MAHO_READ_COLOR
#undef MAHO_READ_DATA

    vec3 n = mat3(v0.WorldNormal,v1.WorldNormal,v2.WorldNormal) * t;
    vec4 tangent = mat3x4(v0.WorldTangent,v1.WorldTangent,v2.WorldTangent) * t;
    vec3 world = mat3(v0.WorldPosition,v1.WorldPosition,v2.WorldPosition) * t;
#ifdef MAHO_VELOCITY
    vec3 previous = mat3(v0.PreviousWorldPosition,v1.PreviousWorldPosition,v2.PreviousWorldPosition) * t;
    SceneMotion = history ? surfaceMotion(world,previous) : vec4(0,0,0,-1);
#endif
    FMaterialPixelParams mp = FMaterialPixelParams(world, n, uv, row.w, Params.MaterialTimes.x,
        tangent,Params.MaterialEye.xyz,gl_FragCoord.xy/Params.Extent);
    FMaterialSurfaceOut surf = MahoDefaultSurface();
    float ao;
    Surface(mp, tangent, dx, dy, surf, ao);
    vec4 e = surfaceEmission(surf,row.w);
    vec3 tint = PARAM_FOR_TintClip(row.w).xyz;
    EncodedSurface = packSurface(e,tint,ao);
    Color = Params.Deferred != 0u ? vec4(surf.BaseColor, surf.Metallic)
        : vec4(forwardSurface(surf,world,e,tint,Params.Sun.xyz,Params.Sun.w,ao),1.0);
    NormalRoughness = vec4(surf.Normal,encodeRoughness(surf.Roughness,drawRow));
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
            && Asset.Domain == "GPUDriven" && Asset.ShadingModel == "GPUDriven.Surface"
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
            return FMaterialPassBindingLayout::FromParameters<FVelocityResolveParameters>(VF, Bindless, {}, &Asset);
        return FMaterialPassBindingLayout::FromParameters<FResolveParameters>(VF, Bindless, {}, &Asset);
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
            Out += MotionEligibility;
            Out += MotionSource;
        }
        Out += Ctx.ShadingModelLibraryGlsl;
        Out += "\n#define MAHO_VARYING_RESOLVE\n#define MAHO_EVALUATE_VERTEX\n";
        AppendSilhouette(Ctx, Out);
        Out += Ctx.FindWrappedCodeBlock("Varyings");
        AppendSurfaceProgram(Ctx, Out);
        Out += GeometrySource;
        if (Ctx.VertexFactoryGlsl.empty())
        {
            Error = "Visibility resolve requires a fragment-capable vertex factory";
            return false;
        }
        Out += Ctx.VertexFactoryGlsl;
        Out += VertexChannels::Position;
        if (!Ctx.ShadingModel) return false;
        std::string Evaluate;
        Ctx.ShadingModel->EmitEvaluateGlsl(Ctx, Evaluate);
        Out += Evaluate;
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
            H.AppendText(VertexChannels::Position);
            H.AppendText(ResolveFragment);
            return H.Finalize128();
        }();
        return Hash;
    }
};
} // namespace Maho::GPUDriven::VisibilityDetail
