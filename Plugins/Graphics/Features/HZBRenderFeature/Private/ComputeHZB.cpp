// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <HZBRenderFeature/HZBRenderFeature.h>
#include <RenderFramework/DispatchLimits.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <string>

namespace Maho::HZB
{

struct FCompute::FDepthMin
{
    static constexpr FShaderGroupSize GroupSize{8, 8, 1};
    static constexpr auto Source = R"(#version 450
#include <Maho/Parameters.glsl>
void main() {
    ivec2 dst = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(dst, imageSize(Output)))) return;
    ivec2 src = dst * 2;
    // A block crossing the edge, or any padding tile, has no full occluder.
    float z = 0.0;
    if (all(lessThan(src + 1, textureSize(Depth, 0)))) {
        float a = texelFetch(Depth, src, 0).r;
        float b = texelFetch(Depth, src + ivec2(1, 0), 0).r;
        float c = texelFetch(Depth, src + ivec2(0, 1), 0).r;
        float d = texelFetch(Depth, src + ivec2(1, 1), 0).r;
        z = min(min(a, b), min(c, d));
    }
    imageStore(Output, dst, vec4(z));
})";

    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Depth, NearestClamp)
        MAHO_WRITE_TEXTURE_2D(Output, R32_SFloat)
    MAHO_END_SHADER_PARAMETERS()
};

struct FCompute::FReduce
{
    static constexpr FShaderGroupSize GroupSize{8, 8, 1};
    static constexpr auto Source = R"(#version 450
#include <Maho/Parameters.glsl>
void main() {
    ivec2 dst = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(dst, imageSize(Output)))) return;
    ivec2 p = dst * 2;
    // A rectangular pyramid can reach one texel on one axis first.
    ivec2 q = min(p + 1, imageSize(Input) - 1);
    float a = imageLoad(Input, p).r;
    float b = imageLoad(Input, ivec2(q.x, p.y)).r;
    float c = imageLoad(Input, ivec2(p.x, q.y)).r;
    float d = imageLoad(Input, q).r;
    imageStore(Output, dst, vec4(min(min(a, b), min(c, d))));
})";

    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_TEXTURE_2D(Input, R32_SFloat)
        MAHO_WRITE_TEXTURE_2D(Output, R32_SFloat)
    MAHO_END_SHADER_PARAMETERS()
};

FRHITextureDesc FHistory::Describe(FRHIExtent2D Extent) noexcept
{
    // bit_ceil of half the extent is representable even for UINT32_MAX.
    const auto Half = [](std::uint32_t N) { return N ? std::bit_ceil(N / 2u + N % 2u) : 0u; };
    const auto Width = Half(Extent.Width);
    const auto Height = Half(Extent.Height);
    return {Width, Height, static_cast<std::uint32_t>(std::bit_width((std::max)(Width, Height))),
        ERHIFormat::R32_SFloat, ERHITextureUsage::Sampled | ERHITextureUsage::Storage, "GPUDriven.HZB"};
}

std::uint64_t FHistory::RequiredBytes(FRHIExtent2D Extent) noexcept
{
    if (!Extent.Width || !Extent.Height) return 0;
    const auto Desc = Describe(Extent);
    std::uint64_t Bytes = 0;
    for (std::uint32_t Mip = 0; Mip < Desc.MipLevels; ++Mip)
    {
        const auto Width = (std::max)(1u, Desc.Width >> Mip);
        const auto Height = (std::max)(1u, Desc.Height >> Mip);
        const auto Texels = std::uint64_t{Width} * Height;
        if (Texels > (UINT64_MAX - Bytes) / 4) return 0;
        Bytes += Texels * 4;
    }
    return Bytes;
}

bool FCompute::Initialize(const FRenderContext& Context)
{
    if (!Context.ShaderCompiler) return false;
    std::string Error;
    Base = Context.ShaderCompiler->Compile<FDepthMin>(Error);
    if (!Base) return false;
    Reduce = Context.ShaderCompiler->Compile<FReduce>(Error);
    return static_cast<bool>(Reduce);
}

bool FCompute::Record(const FRenderFrameContext& Context,
    FRDGTextureHandle Depth, FRDGTextureHandle Pyramid) const
{
    auto& Graph = Context.Builder;
    const auto Source = Graph.GetTextureDesc(Depth);
    const auto Target = Graph.GetTextureDesc(Pyramid);
    if (!Source || !Target || !Source->Width || !Source->Height || Source->Format != ERHIFormat::D32_SFloat)
        return false;
    const auto Expected = FHistory::Describe({Source->Width, Source->Height});
    if (Source->Dimension != ERHITextureDimension::Texture2D || Target->Dimension != ERHITextureDimension::Texture2D
        || Source->ArrayLayers != 1 || Target->ArrayLayers != 1 || Source->SampleCount != ERHISampleCount::Count1
        || Target->SampleCount != ERHISampleCount::Count1 || !HasFlag(Source->Usage, ERHITextureUsage::Sampled)
        || !HasFlag(Target->Usage, ERHITextureUsage::Storage) || Target->Width != Expected.Width || Target->Height != Expected.Height
        || Target->MipLevels != Expected.MipLevels || Target->Format != Expected.Format
        || !HasFlag(Target->Usage, ERHITextureUsage::Sampled)) return false;

    // All following mips are smaller and use the same group shape.
    static_assert(FDepthMin::GroupSize.X == FReduce::GroupSize.X && FDepthMin::GroupSize.Y == FReduce::GroupSize.Y
        && FDepthMin::GroupSize.Z == FReduce::GroupSize.Z);
    if (!Context.Caps || !FitsDispatch2D<FDepthMin>(*Context.Caps, {Target->Width, Target->Height})) return false;
    // This feature writes the entire current pyramid, even on soft overruns.
    // Never leave stale coarse levels for the late visibility pass. Neither
    // the producer's depth nor a consumer's previous image is charged here.
    const auto Bytes = FHistory::RequiredBytes({Source->Width, Source->Height});
    if (!Bytes || !Context.Budget.ReserveBytes(Bytes)) return false;
    Context.Budget.Charge(Bytes / 4);
    const auto Seed = Context.Pipelines.GetOrCreateComputePipeline(Base);
    if (!Graph.AddPass("GPUDriven.HZB.Seed", Seed, FDepthMin::FParameters{Depth, {Pyramid, 0}},
        Dispatch2D({Target->Width, Target->Height}), ERDGPassFlags::NeverCull)) return false;
    if (Target->MipLevels == 1) return true;

    // The read of mip L-1 keeps its producer alive. Both views use the storage
    // state so RDG can order the passes without manual barriers in callbacks.
    const auto Downsample = Context.Pipelines.GetOrCreateComputePipeline(Reduce);
    for (std::uint32_t Mip = 1; Mip < Target->MipLevels; ++Mip)
    {
        const FRHIExtent2D Extent{(std::max)(1u, Target->Width >> Mip), (std::max)(1u, Target->Height >> Mip)};
        if (!Graph.AddPass("GPUDriven.HZB.Reduce", Downsample,
            FReduce::FParameters{{Pyramid, Mip - 1}, {Pyramid, Mip}}, Dispatch2D(Extent), ERDGPassFlags::NeverCull)) return false;
    }
    return true;
}

} // namespace Maho::HZB
