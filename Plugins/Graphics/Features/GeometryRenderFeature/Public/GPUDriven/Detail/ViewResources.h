// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/View.h>

namespace Maho::GPUDriven::Private
{
// Some producers only need the frozen camera list. Preserve the same indices
// as VisitColorViews without reading any raster outputs or depth attachments.
template<class T, class Fn>
bool PrepareColorViews(const FRenderFrameContext& Ctx, const FView& Main, std::vector<T>& Out, Fn&& Prepare)
{
    if (!Ctx.Blackboard || !Ctx.Caps) return false;
    const auto* Captures = Ctx.Blackboard->Find<FCaptures>();
    const auto Extra = Captures ? Captures->Views : std::span<const FView>{};
    Out.resize(1 + Extra.size());
    const auto One = [&](const FView& View, std::size_t Index)
    {
        return View.DepthOnly || !View.Lighting || Prepare(View, Index, Out[Index]);
    };
    if (!One(Main, 0)) return false;
    for (std::size_t I = 0; I < Extra.size(); ++I)
        if (!One(Extra[I], I + 1)) return false;
    return true;
}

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
