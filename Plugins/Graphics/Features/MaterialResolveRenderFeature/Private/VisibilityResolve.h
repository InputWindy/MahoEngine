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
    MAHO_READ_BUFFER(RasterData)
    MAHO_SHADER_VALUE(FShaderMatrix4, ViewProjection)
    MAHO_SHADER_VALUE(FShaderFloat4, Sun)
    MAHO_SHADER_VALUE(FShaderFloat2, Extent)
    MAHO_SHADER_VALUE(std::uint32_t, Deferred)
    MAHO_SHADER_VALUE(std::uint32_t, Compact)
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
vec3 sampleGrad(uint ref, vec2 uv, vec2 dx, vec2 dy) {
    return textureGrad(uMahoBindlessTextures[nonuniformEXT(ref & TextureSlotMask)], uv, dx, dy).rgb;
}

void main() {
    uvec2 key = texelFetch(Identifiers, ivec2(gl_FragCoord.xy), 0).xy;
    if (key.x == 0u) discard;
    uvec4 row = drawAt(key.x - 1u);
    uint j = rasterProgram(row.w);
    mat4 model = modelAt(row.x);
    uint i0 = vertexAt(row, key.y * 3u);
    uint i1 = vertexAt(row, key.y * 3u + 1u);
    uint i2 = vertexAt(row, key.y * 3u + 2u);
    vec4 p0 = Params.ViewProjection * (model * vec4(displace(VFQuantizedPosition(i0), j), 1.0));
    vec4 p1 = Params.ViewProjection * (model * vec4(displace(VFQuantizedPosition(i1), j), 1.0));
    vec4 p2 = Params.ViewProjection * (model * vec4(displace(VFQuantizedPosition(i2), j), 1.0));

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
    mat3x2 tex = mat3x2(VFQuantizedUV(i0),VFQuantizedUV(i1),VFQuantizedUV(i2));
    vec2 uv = tex * t;
    vec3 gx = cross(y, w) * (2.0 / Params.Extent.x);
    vec3 gy = cross(w, x) * (2.0 / Params.Extent.y);
    vec2 dx = (tex * gx - uv * dot(gx, vec3(1))) / sum;
    vec2 dy = (tex * gy - uv * dot(gy, vec3(1))) / sum;

    vec4 transform = PARAM_FOR_UVScaleOffset(row.w);
    uv = uv * transform.xy + transform.zw;
    dx *= transform.xy;
    dy *= transform.xy;
    vec3 orm = vec3(1.0, PARAM_FOR_Roughness(row.w), PARAM_FOR_Metallic(row.w));
    if (PARAM_FOR_HasORM(row.w)) {
        orm *= clamp(sampleGrad(PARAM_FOR_ORM(row.w),uv,dx,dy), 0.0, 1.0);
        orm.g = max(orm.g, 0.04);
    }
    vec4 e = PARAM_FOR_EmissionModel(row.w);
    if (PARAM_FOR_HasEmission(row.w)) e.rgb *= sampleGrad(PARAM_FOR_EmissionMap(row.w),uv,dx,dy);
    vec3 tint = PARAM_FOR_TintClip(row.w).xyz;
    vec3 albedo = PARAM_FOR_BaseColor(row.w).rgb;
    if (PARAM_FOR_Textured(row.w)) albedo *= sampleGrad(PARAM_FOR_Albedo(row.w), uv, dx, dy);
    mat3 m = mat3(model);
    mat3 cofactors = mat3(cross(m[1],m[2]), cross(m[2],m[0]), cross(m[0],m[1]));
    float orientation = sign(dot(m[0], cofactors[0]));
    vec3 local0 = VFQuantizedNormal(i0), local1 = VFQuantizedNormal(i1), local2 = VFQuantizedNormal(i2);
    vec3 n0 = normalize(cofactors * local0) * orientation;
    vec3 n1 = normalize(cofactors * local1) * orientation;
    vec3 n2 = normalize(cofactors * local2) * orientation;
    vec3 n = normalize(mat3(n0,n1,n2) * t);
    if (PARAM_FOR_HasNormal(row.w)) {
        vec4 t0 = VFQuantizedTangent(i0, local0), t1 = VFQuantizedTangent(i1, local1), t2 = VFQuantizedTangent(i2, local2);
        vec3 a0 = m * t0.xyz, a1 = m * t1.xyz, a2 = m * t2.xyz;
        vec3 a = mat3(normalize(a0 - n0 * dot(a0,n0)), normalize(a1 - n1 * dot(a1,n1)),
                      normalize(a2 - n2 * dot(a2,n2))) * t;
        a = normalize(a - n * dot(a, n));
        float hand = sign(dot(t, vec3(t0.w,t1.w,t2.w))) * orientation;
        vec3 b = cross(n, a) * hand;
        vec3 local = sampleGrad(PARAM_FOR_NormalMap(row.w), uv, dx, dy) * 2.0 - 1.0;
        n = normalize(mat3(a,b,n) * local);
    }
    EncodedSurface = packSurface(e,tint,orm.r);
    Color = Params.Deferred != 0u ? vec4(albedo, orm.b)
        : vec4(forwardSurface(albedo,n,e,tint,Params.Sun.xyz,Params.Sun.w,orm.r),1.0);
    NormalRoughness = vec4(n,orm.g);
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

    FMaterialPassBindingLayout GetBindingLayout(const FMaterialAsset&, const IMaterialVertexFactory& VF,
                                                bool Bindless) const noexcept override
    {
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
        Out += "\nconst uint TextureSlotMask = " + std::to_string(FMaterialTextureRef::KSlotMask) + "u;\n";
        Out += ProgramSource;
        Out += GeometrySource;
        Out += QuantizedVertex::Position;
        Out += QuantizedVertex::UV;
        Out += QuantizedVertex::Basis;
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
            H.AppendText("GPUDriven.VisResolve.1");
            H.AppendText(ResolveVertex);
            H.AppendText(ProgramSource);
            H.AppendText(GeometrySource);
            H.AppendText(QuantizedVertex::Position);
            H.AppendText(QuantizedVertex::UV);
            H.AppendText(QuantizedVertex::Basis);
            H.AppendText(SurfaceEncoding);
            H.AppendText(ResolveFragment);
            return H.Finalize128();
        }();
        return Hash;
    }
};
} // namespace Maho::GPUDriven::VisibilityDetail
