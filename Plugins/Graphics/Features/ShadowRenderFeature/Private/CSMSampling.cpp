// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <ShadowRenderFeature/CSMSampling.h>
#include "CascadeProjection.h"
#include <RenderFramework/IRenderFeature.h>

#include <array>
#include <cmath>

namespace Maho::Shadow
{
bool FCSMSampling::IsValidFor(const FRDGGraphView& Graph) const noexcept
{
    return IsEnabled() && Graph.GetGraphId() == GraphId;
}

// Directional cascades from Maho2 GPUDriven. Keep the PCF taps inside
// the selected quadrant and compare each nearest depth sample separately.
const char* FCSMSampling::Source()
{
    return R"glsl(
const vec2 KGDShadowPoisson[9] = vec2[9](
  vec2( 0.0000,  0.0000), vec2(-0.9420, -0.3990), vec2( 0.9456, -0.7682),
  vec2( 0.3449,  0.2939), vec2(-0.9150,  0.4571), vec2( 0.5148, -0.1299),
  vec2(-0.1906, -0.9100), vec2(-0.5316,  0.8539), vec2( 0.7552,  0.6977));
vec4 cascadeRow(int i) { return uintBitsToFloat(CascadeData[i]); }
float SampleDirectionalShadow(vec3 world, vec3 normal, vec2 pixel) {
    vec4 settings=cascadeRow(16);
    vec4 bias=cascadeRow(17);
    vec2 texel=1.0/vec2(textureSize(CascadeDepth,0));
    for (int level=0; level<int(settings.x); ++level) {
        int i=4*level;
        mat4 light=mat4(cascadeRow(i),cascadeRow(i+1),cascadeRow(i+2),cascadeRow(i+3));
        vec3 axis=normalize(vec3(light[0].z,light[1].z,light[2].z));
        float cosine=clamp(abs(dot(normal,axis)),0.0,1.0);
        float offset=(bias.y+bias.z*float(level))*(1.0+1.5*(1.0-cosine));
        vec4 clip=light*vec4(world+normal*offset,1.0);
        if (clip.w<=0.0) continue;
        vec3 ndc=clip.xyz/clip.w;
        if (!(all(lessThanEqual(abs(ndc.xy),vec2(.97))) && ndc.z>=0.0 && ndc.z<=1.0)) continue;
        vec2 tile=vec2(settings.z,bias.w);
        vec2 origin=tile*vec2(level&1,level>>1);
        vec2 base=origin+(ndc.xy+1.0)*(.5*tile);
        float lit=0;
        for (int tap=0;tap<9;++tap) {
            vec2 uv=clamp(base+KGDShadowPoisson[tap]*texel,origin+.5*texel,origin+tile-.5*texel);
            lit+=ndc.z<=textureLod(CascadeDepth,uv,0).r+bias.x ? 1.0 : 0.0;
        }
        float slope=clamp(cosine*1.25+.25,0.0,1.0);
        return mix(1.0,max(lit/9.0,settings.w),slope*settings.y);
    }
    return 1.0;
}
float SampleLocalShadow(uint projection, vec3 world, vec2 pixel) { return 1.0; }
)glsl";
}

bool BindSampling(const FRenderFrameContext& Ctx, const FCascades& Source, FCSMSampling& Out,
                  ECascadePacking Packing)
{
    struct FData
    {
        std::array<FShaderMatrix4, 4> Projections{};
        FShaderFloat4 Settings{}, Bias{};
    } U;
    static_assert(sizeof(FData) == CascadeSamplingRows * sizeof(FShaderFloat4));

    auto& Graph = Ctx.Builder;
    const auto Count = Source.WorldToClip.size();
    const auto& Atlas = Source.Atlas;
    if (Out.IsEnabled() || !Graph || !Ctx.Caps || !Count || Count > U.Projections.size()
        || sizeof(U) > Ctx.Caps->Raw.MaxUniformBufferRange
        || Atlas.Texture.IsValid() == Atlas.GraphTexture.IsValid()
        || !(Source.Strength >= 0 && Source.Strength <= 1
            && Source.MinimumVisibility >= 0 && Source.MinimumVisibility <= 1
            && Source.NormalOffset >= 0 && Source.OffsetPerLevel >= 0)
        || !std::isfinite(Source.DepthBias) || !std::isfinite(Source.OffsetPerLevel)
        || !std::isfinite((Source.NormalOffset + Source.OffsetPerLevel * float(Count-1)) * 2.5f)) return false;
    if (Packing != ECascadePacking::Quadrants && Packing != ECascadePacking::Compact) return false;
    const auto Grid = Packing == ECascadePacking::Compact ? FCascadeGrid::Compact(Count) : FCascadeGrid{2,2};
    U.Settings = {float(Count), Source.Strength, 1.f / float(Grid.Columns), Source.MinimumVisibility};
    U.Bias = {Source.DepthBias, Source.NormalOffset, Source.OffsetPerLevel, 1.f / float(Grid.Rows)};
    for (std::size_t I = 0; I < Count; ++I)
    {
        if (!IsValidCascadeProjection(Source.WorldToClip[I])) return false;
        U.Projections[I] = Source.WorldToClip[I];
    }

    FCSMSampling::FParameters Inputs{};
    Inputs.CascadeDepth = Atlas.GraphTexture.IsValid() ? Atlas.GraphTexture
        : Graph.ImportExternalTexture("Shadow.CascadeDepth", Atlas.Texture, Atlas.Desc);
    const auto D = Graph.GetTextureDesc(Inputs.CascadeDepth);
    if (!D || !D->Width || !D->Height || D->Width % Grid.Columns || D->Height % Grid.Rows
        || D->Width / Grid.Columns != D->Height / Grid.Rows || !D->MipLevels || D->Depth != 1 || D->ArrayLayers != 1
        || D->Dimension != ERHITextureDimension::Texture2D || D->SampleCount != ERHISampleCount::Count1
        || !(D->Format == ERHIFormat::D32_SFloat || D->Format == ERHIFormat::R32_SFloat)
        || !D->HasValidUsage() || !HasFlag(D->Usage, ERHITextureUsage::Sampled)) return false;
    Inputs.CascadeData = Graph.CreateTransientBuffer(
        {sizeof(U), ERHIBufferUsage::Uniform, ERHIMemoryUsage::CpuToGpu, "Shadow.CascadeData"},
        std::as_bytes(std::span(&U, 1)));
    if (!Inputs.CascadeData.IsValid()) return false;
    Out.Inputs = Inputs;
    Out.GraphId = Graph.GetGraphId();
    return true;
}
} // namespace Maho::Shadow
