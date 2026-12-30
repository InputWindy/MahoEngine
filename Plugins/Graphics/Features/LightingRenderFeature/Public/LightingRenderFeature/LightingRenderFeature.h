// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <GIRenderFeature/GIRenderFeature.h>
#include <LightCullingRenderFeature/LightCullingRenderFeature.h>
#include <LightingRenderFeature/LightingResolve.h>
#include <ShadowRenderFeature/ShadowRenderFeature.h>

namespace Maho::GPUDriven
{
struct FLitViews { std::size_t Count = 0; };

template<class TLights, class TShadowPipeline, class TGI,
         class TShading = std::conditional_t<TLights::bMega, typename TLights::FMegaShading, FStandardShading>,
         bool WithPanorama = false, bool WithDiffuseVolume = false, bool FilterSun = false>
struct TDeferredLightingTraits
{
    using FShading = TShading;
    static_assert(!TLights::bMega || std::is_same_v<FShading, typename TLights::FMegaShading>);
    static_assert(MaterialLighting::PayloadCount(FShading::Models) <= FGBuffer::MaxAttributes);
    using FShadowPipeline = TShadowPipeline;
    using FInput = typename TLights::FOutput;
    using FIndirect = typename TGI::FOutput;
    using FOutput = FLitViews;
    using FConsumes = std::tuple<FInput, FIndirect, FResolvedViews, TShadingMode<FShading>>;
    using FProduces = std::tuple<FOutput>;
    struct FBackend;
    static consteval auto Variants()
    {
        using Local = std::conditional_t<TLights::bClustered,
            std::conditional_t<TLights::bMega, std::index_sequence<0,1,2>, std::index_sequence<0,1>>,
            std::conditional_t<TLights::bMega, std::index_sequence<0,2>, std::index_sequence<0>>>;
        const auto Layouts = []<std::size_t... I>(std::index_sequence<I...>)
        {
            if constexpr (TGI::Cards) return std::index_sequence<I..., (I+3)..., (I+6)...>{};
            else return std::index_sequence<I...>{};
        }(Local{});
        return []<std::size_t... I>(std::index_sequence<I...>)
        {
            if constexpr (WithPanorama && WithDiffuseVolume)
                return std::index_sequence<I..., (I+9)..., (I+18)..., (I+27)...>{};
            else if constexpr (WithDiffuseVolume) return std::index_sequence<I..., (I+18)...>{};
            else if constexpr (WithPanorama) return std::index_sequence<I..., (I+9)...>{};
            else return std::index_sequence<I...>{};
        }(Layouts);
    }
    using FVariants = decltype(Variants());
    static constexpr std::size_t ResolveVariantCount =
        std::tuple_size_v<typename TShadowPipeline::FPolicies> * FVariants::size();
    static constexpr std::string_view Name = "Lighting.Deferred";
    static constexpr std::int32_t Order = 200;
    static constexpr bool Required = true;
private:
    static consteval FRenderRequirements RequiredCapabilities()
    {
        FRenderRequirements R{};
        R.ShaderCompiler = true;
        R.ReverseZ = true;
        R.DepthFormat = ERHIFormat::D32_SFloat;
        R.SampleCount = ERHISampleCount::Count1;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinColorAttachments = 1;
        // Local-light grids and reservoirs are optional per-view resources.
        R.MinUniformBufferRange = LightingShaders::LightingRows * sizeof(FShaderFloat4);
        return CombineRenderRequirements(R, TShadowPipeline::Requirements);
    }
public:
    static constexpr FRenderRequirements Requirements = RequiredCapabilities();
};


template<class TLights, class TShadowPipeline, class TGI, class TShading, bool WithPanorama, bool WithDiffuseVolume, bool FilterSun>
struct TDeferredLightingTraits<TLights, TShadowPipeline, TGI, TShading, WithPanorama, WithDiffuseVolume, FilterSun>::FBackend
{
    using FPolicies = typename TShadowPipeline::FPolicies;
    decltype(LightingShaders::ResolveSets<FVariants,FShading,FilterSun>(static_cast<FPolicies*>(nullptr))) Resolve;
    LightingShaders::FSurfaceLayout Layout;

    bool Initialize(const FRenderContext& Ctx)
    {
        if (!Ctx.ShaderCompiler || !Ctx.Caps || !Layout.Initialize(FShading::Models)) return false;
        std::string Error;
        return std::apply([&](auto&... Set) { return (Set.Initialize(Ctx, Error) && ...); }, Resolve);
    }

    bool Record(const FRenderFrameContext& Ctx, const FInput& In, FOutput& Out)
    {
        const typename TShadowPipeline::FViews* Shadows = nullptr;
        const auto* Views = Ctx.Blackboard->Find<FRenderViews>();
        const auto* GI = Ctx.Blackboard->Find<FIndirect>();
        if (!Views || In.GraphId != Ctx.Builder.GetGraphId() || In.Views.size() != Views->Captures.size() + 1
            || !GI || GI->GraphId != In.GraphId || GI->Views.size() != In.Views.size()
            || !TShadowPipeline::Read(*Ctx.Blackboard, Shadows) || (Shadows && !Shadows->MatchesViews(*Views))) return false;
        const typename TShadowPipeline::FSampling Empty{};
        return Private::VisitColorViews(Ctx, [&](const FView& View, auto& Geometry, FRenderViewResources& Images, std::size_t Index)
        {
            const auto* Packet = Shadows ? Shadows->Find(Index) : nullptr;
            const auto& Sampling = Packet ? *Packet : Empty;
            if (!View.Lighting) return !Sampling.IsEnabled() && Images.SceneColor.Texture.IsValid();
            if (Images.SceneColor.Texture.IsValid() || Images.DisplayColor.Texture.IsValid()
                || Images.OutputColor.Texture.IsValid() || (View.Lighting->bRequireShadows && !Sampling.IsEnabled())
                || !Sampling.IsValidFor(Ctx.Builder)) return false;
            const auto& List = In.Views[Index];
            const LightingShaders::FSurfaceInputs* Sampled = nullptr;
            if constexpr (TLights::bMega)
                if (List.Buffers.Reservoirs.IsValid()) Sampled = &List.Sampled;
            LightingShaders::FResources Bind{};
            if (!LightingShaders::PrepareLighting(Ctx, View, Images, Layout, List, Sampled, GI->Views[Index], Bind))
                return false;
            using U = ERHITextureUsage;
            const auto Target = Ctx.Builder.CreateTransientTexture({Ctx.TargetExtent.Width, Ctx.TargetExtent.Height,
                1, ERHIFormat::R16G16B16A16_SFloat, U::ColorAttachment | U::Sampled | U::TransferSrc, "Deferred.SceneColor"});
            if (!Target.IsValid()) return false;
            return Sampling.Visit([&](const auto& Bound)
            {
                for (const auto& Light : List.Projected)
                {
                    using Shadow::ELocal;
                    const auto Kind = Light.Type == ELocalLight::Point ? ELocal::Point : ELocal::Spot;
                    if (!Bound.MatchesLocalLight(Light.Projection, Kind, Light.Position, Light.Radius)) return false;
                }
                using TPolicy = std::remove_cvref_t<decltype(Bound)>;
                auto& Set = std::get<LightingShaders::TResolveSet<TPolicy, FVariants, FShading, FilterSun>>(Resolve);
                if (!Set.Record(Ctx, Bind, Bound, Target)) return false;
                Geometry.Lighting = List.Buffers;
                Images.SceneColor = {Target, ERenderAlpha::Opaque};
                ++Out.Count;
                return true;
            });
        });
    }
};

template<class TTraits>
using TLightingRenderFeature = TGraphRenderFeature<TTraits>;
} // namespace Maho::GPUDriven
