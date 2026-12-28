// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <GPUDriven/Detail/ViewResources.h>
#include <LightCullingRenderFeature/LightParameters.h>
#include <tuple>
#include <type_traits>

namespace Maho::GPUDriven
{
struct FResolvedViews;

namespace LightingShaders
{
template<bool Clustered, class TMegaShading>
struct TLightLists
{
    static constexpr bool bClustered = Clustered, bMega = !std::is_void_v<TMegaShading>;
    using FMegaShading = TMegaShading;
    using FInput = FView;
    struct FOutput
    {
        std::uint64_t GraphId{};
        std::vector<std::conditional_t<bMega, FMegaLightList, FLightList>> Views;
    };
    using FConsumes = std::conditional_t<bMega, std::tuple<FResolvedViews, TShadingMode<TMegaShading>>, std::tuple<>>;
    using FProduces = std::tuple<FOutput>;
    static constexpr std::string_view Name = "LightCulling";
    static constexpr int Order = 180;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements = []
    {
        FRenderRequirements R{};
        if constexpr (bMega || Clustered)
        {
            R.ShaderCompiler = true;
            R.ShaderFormat = ERHIShaderFormat::SpirV;
            R.MinUniformBufferRange = (bMega ? ReservoirRows : GridRows) * sizeof(FShaderFloat4);
            R.MinComputeWorkGroupSize = {64, bMega ? 8u : 1u, 1};
            R.MinComputeWorkGroupInvocations = 64;
            R.MinComputeWorkGroupCount = {Clustered ? (GridWords + 63u) / 64u : 1u, 1, 1};
            R.MinPushConstantBytes = 4;
            R.MinStorageBufferRange = Clustered ? GridWords * sizeof(std::uint32_t) : 64u;
        }
        if constexpr (bMega)
        {
            R.ReverseZ = true;
            R.DepthFormat = ERHIFormat::D32_SFloat;
            R.SampleCount = ERHISampleCount::Count1;
        }
        return R;
    }();

    struct FBackend
    {
        FLightPasses Passes;
        std::conditional_t<bMega, FMegaPasses, FUnused> Reservoirs;

        bool Initialize(const FRenderContext& Ctx)
        {
            if (!Passes.Initialize(Ctx, Clustered, bMega)) return false;
            if constexpr (bMega) return Reservoirs.Initialize(Ctx, TMegaShading::Models);
            return true;
        }

        bool Record(const FRenderFrameContext& Ctx, const FInput& Main, FOutput& Out)
        {
            Out.GraphId = Ctx.Builder.GetGraphId();
            std::uint64_t CaptureFloor = 0;
            if constexpr (bMega)
            {
                if (Ctx.Budget.WorkItems != UINT64_MAX)
                {
                    const auto* Inputs = Ctx.Blackboard->Find<FCaptures>();
                    if (Inputs && !Passes.SceneLights.CaptureCandidateFloor(Inputs->Views, CaptureFloor)) return false;
                }
            }
            return Private::PrepareColorViews(Ctx, Main, Out.Views, [&](const FView& View, std::size_t Index, auto& List)
            {
                if (!Passes.Prepare(Ctx, View, Index, List)) return false;
                if constexpr (bMega)
                    if (List.Count && View.Lighting->Path == ELightPath::MegaLights)
                        return Reservoirs.Record(Ctx, View, Index, CaptureFloor, List);
                return true;
            });
        }
    };
};
} // namespace LightingShaders

// The shading policy only participates in reservoir selection. With that
// path pruned, all material configurations instantiate exactly one grid type.
template<bool Clustered, bool Mega, class TShading = FStandardShading>
    requires (!Mega || !std::is_void_v<TShading>)
using TLightCullingTraits = LightingShaders::TLightLists<Clustered, std::conditional_t<Mega, TShading, void>>;

template<class TTraits>
using TLightCullingRenderFeature = TGraphRenderFeature<TTraits>;
} // namespace Maho::GPUDriven
