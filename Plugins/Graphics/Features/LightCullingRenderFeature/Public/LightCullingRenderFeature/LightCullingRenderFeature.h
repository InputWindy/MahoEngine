// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <GIRenderFeature/GIRenderFeature.h>
#include <LightCullingRenderFeature/LightParameters.h>
#include <ShadowRenderFeature/ShadowRenderFeature.h>

namespace Maho::GPUDriven
{
// Distinct shader layouts for a clustered grid, a reservoir and no lights.
// A project selecting both paths chooses per view; a single-path build
// never compiles the other compute programs or lighting variants.
// Charge grid and reservoir storage in bytes. A soft item is one MegaLights
// candidate at one pixel. Clustered binning never consumes this allowance.
template<class TShadows, class TGI, bool Clustered, bool Mega, class TShading = FStandardShading>
struct TLightCullingTraits
{
    using FShadowPipeline = TShadows;
    using FShading = TShading;
    static_assert(MaterialLighting::PayloadCount(TShading::Models) <= FGBuffer::MaxAttributes);
    using FInput = typename TGI::FOutput;
    struct FOutput
    {
        std::uint64_t GraphId{};
        std::vector<LightingShaders::FResources> Views;
    };
    using FConsumes = std::tuple<FInput, TShadingMode<TShading>>;
    using FProduces = std::tuple<FOutput>;
    static constexpr bool bClustered = Clustered, bMega = Mega, bCards = TGI::Cards;
    static constexpr std::string_view Name = "LightCulling";
    static constexpr int Order = 180;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements = []
    {
        FRenderRequirements R{};
        R.ShaderCompiler = true;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinUniformBufferRange = LightingShaders::LightingRows * sizeof(FShaderFloat4);
        if constexpr (Mega || Clustered)
        {
            R.MinComputeWorkGroupSize = {64, Mega ? 8u : 1u, 1};
            R.MinComputeWorkGroupInvocations = 64;
            R.MinComputeWorkGroupCount = {Clustered ? (LightingShaders::GridWords + 63u) / 64u : 1u, 1, 1};
            R.MinPushConstantBytes = 4;
            R.MinStorageBufferRange = Clustered ? LightingShaders::GridWords * sizeof(std::uint32_t) : 64u;
        }
        return R;
    }();

    struct FBackend
    {
        LightingShaders::FLightingPasses Passes;
        // A CPU index of immutable facts. No view filtering, projected
        // light data or GPU results survive a declaration.
        LightingShaders::FLightingPasses::FSceneLights SceneLights;

        bool Initialize(const FRenderContext& Ctx)
        {
            std::string Error;
            return Passes.Initialize(Ctx, Error, Clustered, Mega, TShading::Models);
        }

        bool Record(const FRenderFrameContext& Ctx, const FInput& GI, FOutput& Out)
        {
            const typename TShadows::FViews* Shadows = nullptr;
            const auto* Images = Ctx.Blackboard->Find<FRenderViews>();
            if (!Images || GI.GraphId != Ctx.Builder.GetGraphId() || GI.Views.size() != Images->Captures.size() + 1
                || !TShadows::Read(*Ctx.Blackboard, Shadows) || (Shadows && !Shadows->MatchesViews(*Images))) return false;
            Out.GraphId = GI.GraphId;
            Out.Views.resize(GI.Views.size());
            std::uint64_t CaptureFloor = 0;
            if constexpr (Mega)
            {
                if (Ctx.Budget.WorkItems != UINT64_MAX && !Images->Captures.empty())
                {
                    const auto* Inputs = Ctx.Blackboard->Find<FCaptures>();
                    if (!Inputs || Inputs->Views.size() != Images->Captures.size()
                        || !SceneLights.CaptureCandidateFloor(Inputs->Views, CaptureFloor)) return false;
                }
            }
            const typename TShadows::FSampling Empty{};
            return Private::VisitColorViews(Ctx, [&](const FView& View, auto& Geometry,
                                                     const FRenderViewResources& From, std::size_t Index)
            {
                const auto* Packet = Shadows ? Shadows->Find(Index) : nullptr;
                const auto& Sampling = Packet ? *Packet : Empty;
                if (!View.Lighting) return !Sampling.IsEnabled() && From.SceneColor.Texture.IsValid();
                if (View.Lighting->bRequireShadows && !Sampling.IsEnabled()) return false;
                if (!Sampling.IsValidFor(Ctx.Builder) || From.SceneColor.Texture.IsValid()) return false;
                return Sampling.Visit([&](const auto& Bound)
                {
                    const auto Match = [&](const FLocalLight& Light)
                    {
                        using Shadow::ELocal;
                        const auto Kind = Light.Type == ELocalLight::Point ? ELocal::Point : ELocal::Spot;
                        return Bound.MatchesLocalLight(Light.ShadowProjection, Kind, Light.Position, Light.Radius);
                    };
                    return Passes.Prepare(Ctx, View, Index, From, GI.Views[Index], Geometry.Lighting,
                        Match, SceneLights, CaptureFloor, Out.Views[Index]);
                });
            });
        }
    };
};

template<class TTraits>
using TLightCullingRenderFeature = TGraphRenderFeature<TTraits>;
} // namespace Maho::GPUDriven
