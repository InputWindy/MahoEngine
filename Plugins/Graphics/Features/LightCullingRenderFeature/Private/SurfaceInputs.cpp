// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <LightCullingRenderFeature/LightParameters.h>
#include <algorithm>
#include <cmath>

namespace Maho::GPUDriven::LightingShaders
{
bool FSurfaceLayout::Initialize(MaterialLighting::FModels Models)
{
    AttributeCount = MaterialLighting::PayloadCount(Models);
    if (AttributeCount > FGBuffer::MaxAttributes || !MaterialLighting::Validate(Models)) return false;
    Signature = MaterialLighting::Signature(Models);
    return true;
}

bool FSurfaceInputs::Matches(const FRenderViewResources& Images) const noexcept
{
    const auto& G = Images.GBuffer;
    return Textures.BaseMetal == G.BaseColorMetallic && Textures.NormalRoughness == G.NormalRoughness
        && Textures.ReverseDepth == Images.SceneDepth.Texture && Textures.SurfaceData == G.SurfaceData
        && Attributes == G.Attributes;
}

bool FSurfaceLayout::Bind(const FRenderFrameContext& Ctx, const FView& View,
    const FRenderViewResources& From, FSurfaceInputs& Out) const
{
    auto& Graph = Ctx.Builder;
    const auto& G = From.GBuffer;
    const auto IsInput = [&](FRDGTextureHandle Handle, ERHIFormat Format)
    {
        const auto Desc = Graph.GetTextureDesc(Handle);
        return Desc && Desc->Format == Format && Desc->Width == Ctx.TargetExtent.Width
            && Desc->Height == Ctx.TargetExtent.Height && Desc->Dimension == ERHITextureDimension::Texture2D
            && Desc->ArrayLayers == 1 && Desc->Depth == 1 && Desc->SampleCount == ERHISampleCount::Count1
            && Desc->HasValidUsage() && HasFlag(Desc->Usage, ERHITextureUsage::Sampled);
    };
    if (From.bDepthOnly || !From.SceneDepth.ReverseZ || !IsInput(From.SceneDepth.Texture, ERHIFormat::D32_SFloat)
        || G.BaseColorMetallic == G.NormalRoughness || !IsInput(G.BaseColorMetallic, ERHIFormat::R16G16B16A16_SFloat)
        || !IsInput(G.NormalRoughness, ERHIFormat::R16G16B16A16_SFloat)
        || !IsInput(G.SurfaceData, ERHIFormat::R32G32_UInt)
        || G.ShadingSignature != std::array{Signature.High, Signature.Low}) return false;
    for (std::size_t I = 0; I < G.Attributes.size(); ++I)
    {
        const auto A = G.Attributes[I];
        if (I >= AttributeCount)
        {
            if (A != FRDGTextureHandle{}) return false;
            continue;
        }
        if (A == G.BaseColorMetallic || A == G.NormalRoughness || A == From.Velocity.Texture
            || !IsInput(A,ERHIFormat::R16G16B16A16_SFloat)
            || std::ranges::count(G.Attributes,A) != 1) return false;
    }
    const auto& Camera = View.Lighting->Camera;
    if (!std::ranges::all_of(Camera, [](float V) { return std::isfinite(V); })) return false;
    FMat4 Projection, Inverse;
    std::ranges::copy(View.ViewProjection, Projection.M);
    if (!Projection.TryInverse(Inverse)) return false;
    std::ranges::copy(Inverse.M, Out.Inverse.begin());
    Out.Eye = {Camera[0], Camera[1], Camera[2], 0};
    Out.Attributes = G.Attributes;
    Out.Textures = {G.BaseColorMetallic, G.NormalRoughness, From.SceneDepth.Texture, G.SurfaceData};
    return true;
}
} // namespace Maho::GPUDriven::LightingShaders
