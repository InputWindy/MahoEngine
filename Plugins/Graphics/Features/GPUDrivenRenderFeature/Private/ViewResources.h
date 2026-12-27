// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/GPUDrivenRenderFeature.h>

namespace Maho::GPUDriven::Private
{
// One registration per provider. The provider owns it, and the geometry
// feature borrows a weak reference only if the shadow feature imports it.
struct FShadowObserver
{
    const IShadowCasters* Producer;
    std::uint64_t Graph = 0;
};

struct FShadowImports
{
    std::vector<std::weak_ptr<FShadowObserver>>& Observers;
};

// Capture indices are the identities in this graph, irrespective of the order
// in which the geometry producer declared depth and colour passes.
template<class Fn>
bool VisitColorViews(const FRenderFrameContext& Ctx, Fn&& Visit)
{
    auto* Board = Ctx.Blackboard;
    if (!Board || !Ctx.Caps) return false;
    auto* Images = Board->Find<FRenderViews>();
    auto* Main = Board->Find<FOutput>();
    const auto* Input = Board->Find<FView>();
    if (!Main || !Input || !Images) return false;
    const auto* Cameras = Board->Find<FCaptures>();
    auto* Outputs = Board->Find<FCaptureOutputs>();
    if (bool(Cameras) != bool(Outputs) || Images->Captures.size() != (Cameras ? Cameras->Views.size() : 0)
        || (Outputs && Outputs->Views.size() != Images->Captures.size())) return false;
    const auto One = [&](const FView& View, FOutput& Out, FRenderViewResources& Resources, std::size_t Index)
    {
        if (bool(View.DepthOnly) != Resources.bDepthOnly || !Resources.SceneDepth.Texture.IsValid()) return false;
        if (Resources.bDepthOnly) return true;
        const auto Depth = Ctx.Builder.GetTextureDesc(Resources.SceneDepth.Texture);
        if (!Depth || !Resources.SceneDepth.ReverseZ || Depth->Format != ERHIFormat::D32_SFloat
            || Depth->Width != Ctx.TargetExtent.Width || Depth->Height != Ctx.TargetExtent.Height
            || Depth->SampleCount != ERHISampleCount::Count1 || Depth->Dimension != ERHITextureDimension::Texture2D
            || Depth->ArrayLayers != 1 || Depth->Depth != 1 || !Depth->HasValidUsage()
            || !HasFlag(Depth->Usage, ERHITextureUsage::Sampled)
            || !HasFlag(Depth->Usage, ERHITextureUsage::DepthStencilAttachment)) return false;
        return Visit(View, Out, Resources, Index);
    };
    if (!One(*Input, *Main, Images->Main, 0)) return false;
    for (std::size_t I = 0; I < Images->Captures.size(); ++I)
        if (!One(Cameras->Views[I], Outputs->Views[I], Images->Captures[I], I+1)) return false;
    return true;
}
} // namespace Maho::GPUDriven::Private
