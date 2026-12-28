// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include "SelectionPasses.h"

namespace Maho::GPUDriven
{
namespace
{
using U = ERHIBufferUsage;
constexpr auto OpaqueMask = 1u << static_cast<unsigned>(ESurfaceBlend::Opaque);
constexpr auto MaskedMask = 1u << static_cast<unsigned>(ESurfaceBlend::Masked);
FRDGBufferHandle Storage(FRDGGraphView& Graph, std::string_view Name, std::uint64_t Size, U Usage)
{
    return Graph.CreateTransientBuffer({Size, U::Storage | Usage, ERHIMemoryUsage::GpuOnly, Name});
}


bool Select(const FSelectionBackend::FState& State, const FRenderFrameContext& Context, const FSelectionInputs& In,
            std::size_t ViewIndex, const FSelectionInput& Input, const FOutput& Output, FSelection& Passes, FRDGTextureHandle Retest)
{
    auto& Graph = Context.Builder;
    const auto& View = *Input.View;
    const auto& S = *View.Scene;
    const auto Flags = Context.Caps->bAsyncComputeActive ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::None;
    const auto BatchCount = static_cast<std::uint32_t>(S.Batches.size());
    const auto N = static_cast<std::uint32_t>(S.Candidates.size());
    if (In.ExtraCommands>N || In.ExtraCounters>In.ExtraCommands || bool(In.ExtraCommands)!=bool(In.ExtraCounters)
        || BatchCount>UINT32_MAX-In.ExtraCounters || N>UINT32_MAX-In.ExtraCommands) return false;
    const std::uint64_t Starts = BatchCount + In.ExtraCounters;
    const auto Words = Starts + (In.ExtraCounters ? N : 0u);
    if (Words > UINT32_MAX || Graph.GetBufferSize(In.Windows) < Words * sizeof(std::uint32_t)) return false;
    const auto Extent = Input.Extent;
    const auto CullBucket = [&](FOutput& Pass, std::uint32_t BlendMask,
                                FRDGTextureHandle Prior, FRDGTextureHandle Retest)
    {
        // Resolve consumes the original rigid stream. There are no direct
        // commands to prepare for a fully rigid opaque bucket.
        const bool Direct=In.ExtraCounters && (!Input.Resolve || BlendMask!=OpaqueMask || (In.DeformedBlends & OpaqueMask));
        const auto Counters=BatchCount+(Direct ? In.ExtraCounters : 0u);
        Pass.Counts = Storage(Graph, "GPUDriven.Counts", sizeof(std::uint32_t) * Counters,
            U::Indirect | U::TransferSrc);
        Pass.Commands = Storage(Graph, "GPUDriven.Commands", (S.Candidates.size()+(Direct ? In.ExtraCommands : 0u)) * sizeof(FRHIDrawIndexedIndirectCommand),
            U::Indirect | U::TransferSrc);
        Pass.Visible = Storage(Graph, "GPUDriven.Visible", S.Candidates.size() * sizeof(FPulledDraw), U::TransferSrc);
        if (!Graph.AddPass("GPUDriven.ResetCounts", Context.Pipelines.GetOrCreateComputePipeline(State.Clear),
                FClearCounts::FParameters{Pass.Counts, Counters}, Dispatch2D({Counters,1}), Flags))
            return false;
        const FCullData Data{In.Candidates, In.Windows, In.Rows, Pass.Counts, Pass.Visible, Pass.Commands,
            View.ViewProjection, View.VisibilityMask, N, {float(Extent.Width),float(Extent.Height)}, BlendMask, View.LodScale, Direct ? Counters : 0u,
            static_cast<std::uint32_t>(View.Purpose(ViewIndex))};
        return State.Cull.Record(Context, Data, Output, Prior, Retest, Flags);
    };
    Passes.Solid.BatchCount = BatchCount;
    const bool Split = Input.Resolve || View.DepthOnly;
    if (!CullBucket(Passes.Solid, Split ? OpaqueMask : OpaqueMask | MaskedMask, Input.Previous, Retest)) return false;
    return !Split || !(In.Blends & MaskedMask)
        || CullBucket(Passes.Masked, MaskedMask, Input.Previous, Retest);
}
} // namespace

bool FSelectionBackend::Initialize(const FRenderContext& Ctx, bool BVH, bool Nano, bool History)
{
    if (!Ctx.ShaderCompiler || State) return false;
    auto Next = std::make_shared<FState>();
    std::string Error;
    Next->BVH = BVH;
    Next->Nano = Nano;
    Next->History = History;
    Next->Clear = Ctx.ShaderCompiler->Compile<FClearCounts>(Error);
    if (!Next->Clear || !Next->Cull.Initialize(*Ctx.ShaderCompiler, Error, BVH, Nano, History)) return false;
    if (BVH && !(Next->Hierarchy = Ctx.ShaderCompiler->Compile<FBvhCull>(Error))) return false;
    if (Nano && !Next->VirtualGeometry.Initialize(Ctx)) return false;
    State = std::move(Next);
    return true;
}

bool FSelectionBackend::Record(const FRenderFrameContext& Context, const FSelectionInputs& In,
                               FSelectedViews& Result) const
{
    if (!Context.Caps || !State || In.Views.empty()) return false;
    Result.Backend = this;
    Result.Views.resize(In.Views.size());
    const auto Flags = Context.Caps->bAsyncComputeActive ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::None;
    for (std::size_t I = 0; I < In.Views.size(); ++I)
    {
        const auto& Request = In.Views[I];
        if (!Request.View || !Request.View->Scene || !Request.Extent.Width || !Request.Extent.Height) return false;
        const auto& View = *Request.View;
        if ((!State->History && View.Occlusion) || (!State->BVH && View.Hierarchy)
            || (!State->Nano && View.VirtualGeometry) || (View.Visibility && !In.EnableResolve)) return false;
        const auto& S = *View.Scene;
        if (S.Batches.empty())
        {
            if (View.Hierarchy || View.VirtualGeometry || !S.Candidates.empty()) return false;
            continue;
        }
        if (S.Candidates.empty() || S.Batches.size() > UINT32_MAX || S.Candidates.size() > UINT32_MAX
            || !In.Candidates.IsValid() || !In.Windows.IsValid() || !In.Rows.IsValid()) return false;
        auto& Out = Result.Views[I];
        if (!RecordHierarchy(Context, View, Out.Solid, In.Nodes, In.Roots, State->Hierarchy, State->Clear, Flags)
            || (View.VirtualGeometry && !State->VirtualGeometry.Record(Context, View,
                {In.Instances, In.NanoNodes, In.Clusters, In.Ownership, static_cast<std::uint32_t>(View.Purpose(I))}, Out.Solid.VirtualGeometry))
            || !Select(*State, Context, In, I, Request, Out.Solid, Out, {})) return false;
    }
    return true;
}

bool FSelectionBackend::Retest(const FRenderFrameContext& Ctx, const FSelectionInputs& In, std::size_t Index,
                               FRDGTextureHandle Pyramid, const FOutput& Early, FSelection& Late) const
{
    if (!State || !State->History || !Pyramid.IsValid() || Index >= In.Views.size()
        || !In.Views[Index].Previous.IsValid() || !Ctx.Caps) return false;
    const auto& Request = In.Views[Index];
    if (!Request.View || !Request.View->Scene || !Request.Extent.Width || !Request.Extent.Height) return false;
    const auto& Scene = *Request.View->Scene;
    if (Scene.Batches.empty() || Scene.Candidates.empty() || Scene.Batches.size() > UINT32_MAX
        || Scene.Candidates.size() > UINT32_MAX || !In.Candidates.IsValid() || !In.Windows.IsValid()
        || !In.Rows.IsValid()) return false;
    Late.Solid.HierarchyMask = Early.HierarchyMask;
    Late.Solid.VirtualGeometry = Early.VirtualGeometry;
    return Select(*State, Ctx, In, Index, Request, Early, Late, Pyramid);
}

bool FSelectionBackend::Compact(const FRenderFrameContext& Context, const FView& View, std::size_t ViewIndex,
    FRDGBufferHandle Candidates, FRDGBufferHandle Rows, FRDGBufferHandle Indices, std::uint32_t Count,
    FOutput& Geometry, FOutput& Work) const
{
    if (!State || !Context.Caps || !Count || !Candidates.IsValid() || !Rows.IsValid()
        || !Indices.IsValid() || !View.Scene || Count > View.Scene->Candidates.size()) return false;
    constexpr auto TranslucentMask = 1u << static_cast<unsigned>(ESurfaceBlend::Translucent);
    auto& Graph = Context.Builder;
    const auto VisibleCount = Storage(Graph, "Translucency.VisibleCount", sizeof(std::uint32_t), U::TransferSrc);
    if (!Graph.AddPass("Translucency.ResetCount", Context.Pipelines.GetOrCreateComputePipeline(State->Clear),
        FClearCounts::FParameters{VisibleCount, 1u}, Dispatch2D({1,1}))) return false;
    Geometry.TranslucentCount = VisibleCount;
    Work.Commands = Storage(Graph, "Translucency.Commands", std::uint64_t{Count}*sizeof(FRHIDrawIndexedIndirectCommand), U::Indirect);
    Work.Visible = Storage(Graph, "Translucency.Visible", std::uint64_t{Count}*sizeof(FPulledDraw), U::None);
    const auto Extent = Context.TargetExtent;
    const auto Flags = Context.Caps->bAsyncComputeActive ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::None;
    const FCullData Data{Candidates, Indices, Rows, VisibleCount, Work.Visible, Work.Commands,
        View.ViewProjection, View.VisibilityMask, Count, {float(Extent.Width),float(Extent.Height)},
        TranslucentMask, View.LodScale, 0u, static_cast<std::uint32_t>(View.Purpose(ViewIndex))};
    if (!State->Cull.Record(Context, Data, Geometry, Geometry.Pyramid, {}, Flags)) return false;
    return true;
}
} // namespace Maho::GPUDriven
