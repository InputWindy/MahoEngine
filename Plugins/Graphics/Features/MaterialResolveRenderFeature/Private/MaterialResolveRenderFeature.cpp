// Copyright (c) 2026 Maho Engine contributors.
#include <MaterialResolveRenderFeature/MaterialResolveRenderFeature.h>
#include <MaterialResolveRenderFeature/VisibilityBuffer.h>

namespace Maho::GPUDriven
{
bool FMaterialResolveBackend::Initialize(const FRenderContext& Ctx, bool Visibility)
{
    if (!Visibility) return true;
    auto Next = std::make_shared<FVisibilityPasses>();
    std::string Error;
    if (!Ctx.ShaderCompiler || !Ctx.Caps || !Next->Initialize(Ctx, Error)) return false;
    Resolve = std::move(Next);
    return true;
}

bool FMaterialResolveBackend::Record(const FRenderFrameContext& Ctx, const FSelectedViews& Selected,
                                     FResolvedViews& Result) const
{
    auto& Board = *Ctx.Blackboard;
    const auto* Requests = Board.Find<FSelectionInputs>();
    const auto* Raster = Board.Find<FRasterSource>();
    auto* Main = Board.Find<FOutput>();
    auto* Views = Board.Find<FRenderViews>();
    auto* Captures = Board.Find<FCaptureOutputs>();
    auto* HZ = Board.Find<HZB::FRequests>();
    const auto N = Selected.Views.size();
    if (!Raster || !Raster->Draw || Raster->GraphId != Ctx.Builder.GetGraphId() || !Requests || !Main || !Views || !Selected.Backend || N == 0
        || Views->Captures.size() + 1 != N || (Captures ? Captures->Views.size() : 0) + 1 != N
        || Requests->Views.size() != N || (HZ && HZ->Views.size() != N)) return false;
    const auto Draw = [&](std::size_t Index)
    {
        const auto& Request = Requests->Views[Index];
        auto& Output = Index ? Captures->Views[Index-1] : *Main;
        if (HZ && Output.Pyramid.IsValid())
        {
            const auto& Images = Index ? Views->Captures[Index-1] : Views->Main;
            if (!Request.View || !Request.View->Occlusion) return false;
            HZ->Views[Index] = {Images.SceneDepth.Texture, Output.Pyramid, Request.View->Occlusion};
        }
        return Raster->Draw(Ctx, Resolve.get(), Request, Selected.Views[Index], Index, Output, false);
    };
    // A depth atlas is an ordered set of tiles. Declare those writes first.
    for (std::size_t I = 1; I < N; ++I)
        if (Views->Captures[I-1].bDepthOnly && !Draw(I)) return false;
    if (!Draw(0)) return false;
    for (std::size_t I = 1; I < N; ++I)
        if (!Views->Captures[I-1].bDepthOnly && !Draw(I)) return false;
    Result = {Resolve.get(), Ctx.Builder.GetGraphId()};
    return true;
}

bool FRetestTraits::FBackend::Record(const FRenderFrameContext& Ctx, const FInput& HZ, FOutput& Result) const
{
    auto& Board = *Ctx.Blackboard;
    const auto* Requests = Board.Find<FSelectionInputs>();
    const auto* Selected = Board.Find<FSelectedViews>();
    const auto* Raster = Board.Find<FRasterSource>();
    const auto* Early = Board.Find<FResolvedViews>();
    auto* Main = Board.Find<GPUDriven::FOutput>();
    auto* Captures = Board.Find<FCaptureOutputs>();
    if (!Requests || !Selected || !Raster || !Raster->Draw || Raster->GraphId != Ctx.Builder.GetGraphId() || !Early || !Main || !Selected->Backend
        || Early->GraphId != Ctx.Builder.GetGraphId() || HZ.Views.size() != Requests->Views.size()
        || (Captures ? Captures->Views.size() : 0) + 1 != HZ.Views.size()) return false;
    for (std::size_t I = 0; I < HZ.Views.size(); ++I)
    {
        const auto& Input = Requests->Views[I];
        auto& Output = I ? Captures->Views[I-1] : *Main;
        if (HZ.Views[I] != Output.Pyramid) return false;
        if (!Input.Previous.IsValid() || !Output.BatchCount) continue;
        FSelection Late{};
        if (!Selected->Backend->Retest(Ctx, *Requests, I, HZ.Views[I], Output, Late)
            || !Raster->Draw(Ctx, Early->Resolve, Input, Late, I, Output, true)) return false;
        ++Result.Count;
    }
    return true;
}
} // namespace Maho::GPUDriven
