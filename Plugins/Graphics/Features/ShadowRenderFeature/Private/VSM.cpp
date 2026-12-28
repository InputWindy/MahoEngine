// Copyright (c) 2026 Maho Engine contributors.
#include <ShadowRenderFeature/VSM.h>
#include <Math/IMath.h>

#include <algorithm>

namespace Maho::Shadow
{
template<bool WithTextures>
auto TVirtualShadowBackend<WithTextures>::PlanViews(const FRenderFeatureBudget& Budget, const FVSMRequest* Main,
    std::span<const FVSMRequest* const> Captures) noexcept -> FPageShares
{
    if (Budget.WorkItems == UINT64_MAX) return {};
    const auto Live = [](const FVSMRequest* R) { return R && R->Live; };
    const auto Count = static_cast<std::uint64_t>(std::ranges::count_if(Captures, Live)) + Live(Main);
    if (!Count || Budget.WorkItems / Count >= UINT32_MAX) return {};
    return {static_cast<std::uint32_t>(Budget.WorkItems / Count), Budget.WorkItems % Count};
}

template<bool WithTextures>
bool TVirtualShadowBackend<WithTextures>::Record(const FRenderFrameContext& Context, const FVSMRequest& Input,
    const FRenderViewResources* View, std::size_t Index, FVSMSampling& Out, FPageShares& Plan) const
{
    if (!Input.Matches(Context.Builder)) return false;
    const auto* Live = Input.Live;
    if (Input.Prebuilt) return !Live && BindSampling(Context, *Input.Prebuilt, Out);
    if (!Live || !Live->Provider || !Live->Casters || !Context.Blackboard || Out.IsEnabled()
        || !View || !View->SceneDepth.ReverseZ || !View->SceneDepth.Texture.IsValid()) return false;

    FMat4 VP, Inverse;
    std::ranges::copy(Live->ViewProjection, VP.M);
    if (!VP.TryInverse(Inverse)) return false;
    auto* Feedback = Context.Blackboard->Find<FVSMFeedback>();
    if (!Feedback) Feedback = &Context.Blackboard->Emplace<FVSMFeedback>();
    if (Index > Feedback->Captures.size()) Feedback->Captures.resize(Index);
    const VirtualShadow::FPageGeometry* Shared = nullptr;
    const auto Conflict = [&](const FVSMFeedback::FView& V)
    {
        if (V.Source == Live->Casters) Shared = &V.Geometry;
        return V.Writer == Live->Provider;
    };
    if (Conflict(Feedback->Main) || std::ranges::any_of(Feedback->Captures, Conflict)) return false;
    auto& Slot = Index ? Feedback->Captures[Index-1] : Feedback->Main;
    if (Slot.Writer) return false;

    VirtualShadow::FLiveRequest Request;
    Request.Camera = Live->Camera;
    Request.Direction = Live->Direction;
    Request.Resolution = Live->Resolution;
    Request.Filter = Live->Filter;
    Request.Depth = View->SceneDepth.Texture;
    std::ranges::copy(Inverse.M, Request.ClipToWorld.begin());
    Request.PageTarget = Plan.PerView;
    if (Plan.Extra) { --Plan.Extra; ++Request.PageTarget; }
    Request.Revision = Live->Revision;
    Request.Invalidate = Live->Invalidate;
    Request.CameraCut = Live->CameraCut;
    Request.MaterialTime = Live->MaterialTime;
    VirtualShadow::FLiveResult Result;
    if (Shared) Request.Geometry = *Shared;
    else if (!Live->Casters->Import(Context.Builder, Request.Geometry)) return false;
    // A project may enable bindless for other passes. The untextured
    // shadow policy still forbids inputs that would select that variant.
    if constexpr (!WithTextures)
    {
        if (!Request.Geometry.Textures.empty()) return false;
    }
    if (!Live->Provider->Record(Context, Request, Result) || !Result.Counters.IsValid()
        || !Result.Shadows.GraphPageTable.IsValid()) return false;
    // Only the consumer varies its rays. The producer and its page cache
    // must not depend on the camera's temporal sampling phase.
    Result.Shadows.JitterPixels = {};
    if (const auto* Views = Context.Blackboard->Find<FTemporalViews>(); Views && !Live->CameraCut)
    {
        const auto* Projection = Index == 0 ? &Views->Main :
            Index <= Views->Captures.size() ? &Views->Captures[Index-1] : nullptr;
        if (Projection && Projection->HasHistory)
        {
            if (Projection->GraphId != Context.Builder.GetGraphId()
                || Projection->RasterViewProjection != Live->ViewProjection) return false;
            const auto Depth = Context.Builder.GetTextureDesc(Request.Depth);
            if (!Depth) return false;
            Result.Shadows.JitterPixels = {Projection->JitterUV[0] * float(Depth->Width),
                                           Projection->JitterUV[1] * float(Depth->Height)};
        }
    }
    if (!BindSampling(Context, Result.Shadows, Out)) return false;
    Slot.Counters = Result.Counters;
    Slot.PageTable = Result.Shadows.GraphPageTable;
    Slot.Writer = Live->Provider;
    Slot.Source = Live->Casters;
    Slot.Geometry = Request.Geometry;
    return true;
}

template class TVirtualShadowBackend<false>;
template class TVirtualShadowBackend<true>;
} // namespace Maho::Shadow
