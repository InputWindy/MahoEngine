// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <VisibilityRenderFeature/VisibilityRenderFeature.h>
#include <HZBRenderFeature/HZBRenderFeature.h>

namespace Maho::GPUDriven
{
namespace VisibilityDetail
{
inline constexpr std::uint32_t BinStorageWords = 4u * (256u + 1u) + 5u;
inline constexpr std::uint32_t PrepareThreads = 2048u;
}
class FVisibilityPasses;
// The geometry producer owns vertex streams and materials. No draw closure
// may retain this borrowed adapter or dereference its inputs after declaration.
struct FRasterSource
{
    static constexpr bool bDeclarationOnly = true;
    std::uint64_t GraphId{};
    bool (*Draw)(const FRenderFrameContext&, const FVisibilityPasses*, const FSelectionInput&,
                 const FSelection&, std::size_t, FOutput&, bool Late){};
};

struct FRetestedViews;
struct FResolvedViews
{
    static constexpr bool bDeclarationOnly = true;
    const FVisibilityPasses* Resolve{};
    std::uint64_t GraphId = 0;
};

class FMaterialResolveBackend
{
public:
    bool Initialize(const FRenderContext&, bool Visibility);
    bool Record(const FRenderFrameContext&, const FSelectedViews&, FResolvedViews&) const;
private:
    std::shared_ptr<const FVisibilityPasses> Resolve;
};

namespace VisibilityDetail
{
template<bool Visibility, bool HZBEnabled>
struct TMaterialResolveTraits
{
    using FInput = FSelectedViews;
    using FOutput = FResolvedViews;
    using FConsumes = std::tuple<FInput, FRasterSource, TResolveMode<Visibility>, THistoryMode<HZBEnabled>>;
    using FCompletion = std::conditional_t<HZBEnabled, std::tuple<FRetestedViews>, std::tuple<>>;
    // Own the color and depth slots. Deferred views fill the color slot
    // during lighting, while direct views do so during rasterization.
    using FProduces = std::conditional_t<HZBEnabled, std::tuple<FOutput, FSceneDepth, FSceneColor, HZB::FRequests>,
        std::tuple<FOutput, FSceneDepth, FSceneColor>>;
    struct FBackend : FMaterialResolveBackend
    {
        bool Initialize(const FRenderContext& Ctx) { return FMaterialResolveBackend::Initialize(Ctx, Visibility); }
        bool Record(const FRenderFrameContext& Ctx, const FInput& In, FOutput& Out) const;
    };
    static constexpr std::string_view Name = Visibility ? "Raster.VisibilityResolve" : "Raster.Direct";
    static constexpr int Order = 2;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements = []
    {
        FRenderRequirements R{};
        R.Material = R.ShaderCompiler = R.Bindless = R.MultiDrawIndirect = true;
        R.DrawIndirectCount = R.DrawIndirectFirstInstance = true;
        R.ReverseZ = true;
        R.DepthFormat = ERHIFormat::D32_SFloat;
        R.SampleCount = ERHISampleCount::Count1;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinPushConstantBytes = Visibility ? 128 : 112;
        if constexpr (Visibility)
        {
            R.MinComputeWorkGroupSize = {64, 8, 1};
            R.MinComputeWorkGroupInvocations = 64;
            R.MinComputeWorkGroupCount = {VisibilityDetail::PrepareThreads / 64, 1, 1};
            R.MinStorageBufferRange = VisibilityDetail::BinStorageWords * sizeof(std::uint32_t);
        }
        R.MinColorAttachments = 3;
        R.MinIndirectDrawCount = R.MinBindlessTextures = 1;
        return R;
    }();
};

template<bool V, bool H>
bool TMaterialResolveTraits<V, H>::FBackend::Record(const FRenderFrameContext& Ctx,
    const FInput& In, FOutput& Out) const
{
    const auto* Requests = Ctx.Blackboard->Find<FSelectionInputs>();
    if (!Requests || Requests->EnableResolve != V || Ctx.Blackboard->Contains<HZB::FRequests>()) return false;
    if constexpr (H)
    {
        Ctx.Blackboard->RequireResult<FRetestedViews>();
        Ctx.Blackboard->Emplace<HZB::FRequests>().Views.resize(In.Views.size());
    }
    else for (const auto& Request : Requests->Views)
        if (!Request.View || Request.View->Occlusion) return false;
    return FMaterialResolveBackend::Record(Ctx, In, Out);
}
} // namespace VisibilityDetail

// Only the two producer modes affect rasterization. Geometry with different
// transparency, motion or shading choices can share one raster specialization.
template<class TGeometry, class TSelection>
using TMaterialResolveRenderFeature = TGraphRenderFeature<VisibilityDetail::TMaterialResolveTraits<
    TGeometry::FFeatureTraits::bResolve, TSelection::FFeatureTraits::bHistory>>;

// The retest is a consumer of a finished pyramid, so the second geometry
// phase can never accidentally contribute to the history it tests against.
struct FRetestedViews { std::size_t Count = 0; };
struct FRetestTraits
{
    using FInput = HZB::FPyramids;
    using FOutput = FRetestedViews;
    using FConsumes = std::tuple<FInput, FResolvedViews, FSelectedViews, FSelectionInputs>;
    using FProduces = std::tuple<FOutput>;
    struct FBackend
    {
        bool Initialize(const FRenderContext&) { return true; }
        bool Record(const FRenderFrameContext&, const FInput&, FOutput&) const;
    };
    static constexpr std::string_view Name = "Visibility.DepthRetest";
    static constexpr int Order = 4;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements{};
};
} // namespace Maho::GPUDriven
