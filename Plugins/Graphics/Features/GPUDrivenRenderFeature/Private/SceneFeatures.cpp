// Copyright (c) 2026 Maho Engine contributors.
#include <GPUDriven/SceneFeatures.h>
#include <GPUDriven/ShadowCasters.h>
#include "ViewResources.h"
#include "Lighting.h"
#include <algorithm>

namespace Maho::GPUDriven
{
void FShadowRenderFeature::OnRecord(const FRenderFrameContext& Context)
{
    const auto Record = [&](const FView& View, FOutput& Output, const FRenderViewResources& Images, std::size_t)
    {
        const auto* Live = View.LiveShadows;
        if (!Live) return true;
        if (!Live->Provider || !Live->Casters || !View.Lighting || View.Lighting->Shadows || View.Lighting->Cascades
            || !(View.Sun[3] > 0)
            || !Images.SceneDepth.ReverseZ || Output.LiveShadow.Counters.IsValid()) return false;
        FMat4 VP, Inverse;
        std::ranges::copy(View.ViewProjection, VP.M);
        if (!VP.TryInverse(Inverse)) return false;
        VirtualShadow::FLiveRequest Request;
        Request.Camera = View.Lighting->Camera;
        Request.Direction = {-View.Sun[0],-View.Sun[1],-View.Sun[2]};
        Request.Resolution = Live->Resolution;
        Request.Filter = Live->Filter;
        Request.Depth = Images.SceneDepth.Texture;
        std::ranges::copy(Inverse.M, Request.ClipToWorld.begin());
        Request.Revision = Live->Revision;
        Request.Invalidate = Live->Invalidate;
        if (!Live->Casters->Import(Context.Builder, Request.Geometry)
            || !Live->Provider->Record(Context, Request, Output.LiveShadow)) return false;
        if (auto* Imports = Context.Blackboard->Find<Private::FShadowImports>())
        {
            auto& Entry = Live->Casters->Registration;
            if (!Entry) Entry = std::make_shared<Private::FShadowObserver>(Live->Casters);
            const auto Graph = Context.Builder.GetGraphId();
            if (Entry->Graph != Graph)
            {
                Imports->Observers.emplace_back(Entry);
                Entry->Graph = Graph;
            }
        }
        return true;
    };
    if (!Private::VisitColorViews(Context, Record)) Context.RequestAbort();
}

FDeferredLightingRenderFeature::FDeferredLightingRenderFeature() = default;
FDeferredLightingRenderFeature::~FDeferredLightingRenderFeature() = default;

bool FDeferredLightingRenderFeature::OnAttach(const FRenderContext& Context)
{
    if (Passes || !Context.ShaderCompiler || !Context.Caps) return false;
    auto Programs = std::make_unique<FLightingPasses>();
    std::string Error;
    if (!Programs->Initialize(Context,Error)) return false;
    Passes = std::move(Programs);
    return true;
}

void FDeferredLightingRenderFeature::OnRecord(const FRenderFrameContext& Context)
{
    const auto Record = [&](const FView& View, FOutput& Output, FRenderViewResources& Images, std::size_t)
    {
        if (!View.Lighting) return !View.LiveShadows && Images.SceneColor.Texture.IsValid();
        if (Images.SceneColor.Texture.IsValid() || !Images.SceneDepth.ReverseZ
            || Images.DisplayColor.Texture.IsValid() || Images.OutputColor.Texture.IsValid()) return false;
        auto Lit = View;
        auto Settings = *View.Lighting;
        if (View.LiveShadows)
        {
            if (!Output.LiveShadow.Shadows.GraphPageTable.IsValid() || Settings.Shadows || Settings.Cascades)
                return false;
            Settings.Shadows = &Output.LiveShadow.Shadows;
        }
        Lit.Lighting = &Settings;
        using T = ERHITextureUsage;
        const auto Target = Context.Builder.CreateTransientTexture({Context.TargetExtent.Width, Context.TargetExtent.Height,
            1, ERHIFormat::R16G16B16A16_SFloat, T::ColorAttachment | T::Sampled | T::TransferSrc, "Deferred.SceneColor"});
        if (!Passes->Record(Context, Lit, Images, Target, Output.Lighting)) return false;
        Images.SceneColor = {Target, ERenderAlpha::Opaque};
        return true;
    };
    if (!Passes || !Private::VisitColorViews(Context, Record)) Context.RequestAbort();
}

void FDeferredLightingRenderFeature::OnDetach(const FRenderContext&) noexcept { Passes.reset(); }
void FDeferredLightingRenderFeature::OnDeviceFault() noexcept { Passes.reset(); }
} // namespace Maho::GPUDriven
