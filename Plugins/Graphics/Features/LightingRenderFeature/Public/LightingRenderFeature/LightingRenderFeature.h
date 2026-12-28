// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <LightCullingRenderFeature/LightCullingRenderFeature.h>
#include <LightingRenderFeature/LightingResolve.h>

namespace Maho::GPUDriven
{
struct FLitViews { std::size_t Count = 0; };

template<class TLights>
struct TDeferredLightingTraits
{
    using TShadowPipeline = typename TLights::FShadowPipeline;
    using FShading = typename TLights::FShading;
    using FShadowPipeline = TShadowPipeline;
    using FInput = typename TLights::FOutput;
    using FOutput = FLitViews;
    using FConsumes = std::tuple<FInput>;
    using FProduces = std::tuple<FOutput>;
    struct FBackend;
    static consteval auto Variants()
    {
        using Local = std::conditional_t<TLights::bClustered,
            std::conditional_t<TLights::bMega, std::index_sequence<0,1,2>, std::index_sequence<0,1>>,
            std::conditional_t<TLights::bMega, std::index_sequence<0,2>, std::index_sequence<0>>>;
        return []<std::size_t... I>(std::index_sequence<I...>)
        {
            if constexpr (TLights::bCards) return std::index_sequence<I..., (I+3)..., (I+6)...>{};
            else return std::index_sequence<I...>{};
        }(Local{});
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


template<class TLights>
struct TDeferredLightingTraits<TLights>::FBackend
{
    using FPolicies = typename TShadowPipeline::FPolicies;
    decltype(LightingShaders::ResolveSets<FVariants,FShading>(static_cast<FPolicies*>(nullptr))) Resolve;

    bool Initialize(const FRenderContext& Ctx)
    {
        if (!Ctx.ShaderCompiler || !Ctx.Caps || !MaterialLighting::Validate(FShading::Models)) return false;
        std::string Error;
        return std::apply([&](auto&... Set) { return (Set.Initialize(Ctx, Error) && ...); }, Resolve);
    }

    bool Record(const FRenderFrameContext& Ctx, const FInput& In, FOutput& Out)
    {
        const typename TShadowPipeline::FViews* Shadows = nullptr;
        const auto* Views = Ctx.Blackboard->Find<FRenderViews>();
        if (!Views || In.GraphId != Ctx.Builder.GetGraphId() || In.Views.size() != Views->Captures.size() + 1
            || !TShadowPipeline::Read(*Ctx.Blackboard, Shadows) || (Shadows && !Shadows->MatchesViews(*Views))) return false;
        const typename TShadowPipeline::FSampling Empty{};
        return Private::VisitColorViews(Ctx, [&](const FView& View, auto&, FRenderViewResources& Images, std::size_t Index)
        {
            const auto* Packet = Shadows ? Shadows->Find(Index) : nullptr;
            const auto& Sampling = Packet ? *Packet : Empty;
            if (!View.Lighting) return !Sampling.IsEnabled() && Images.SceneColor.Texture.IsValid();
            const auto& Bind = In.Views[Index];
            const auto& Resources = Bind.Surface;
            if (Images.SceneColor.Texture.IsValid() || Images.DisplayColor.Texture.IsValid()
                || Images.OutputColor.Texture.IsValid() || Resources.BaseMetal != Images.GBuffer.BaseColorMetallic
                || Resources.NormalRoughness != Images.GBuffer.NormalRoughness || Bind.Attributes != Images.GBuffer.Attributes
                || Bind.ShadingSignature != Images.GBuffer.ShadingSignature
                || Resources.ReverseDepth != Images.SceneDepth.Texture || Resources.SurfaceData != Images.GBuffer.SurfaceData
                || (View.Lighting->bRequireShadows && !Sampling.IsEnabled())
                || !Sampling.IsValidFor(Ctx.Builder)) return false;
            using U = ERHITextureUsage;
            const auto Target = Ctx.Builder.CreateTransientTexture({Ctx.TargetExtent.Width, Ctx.TargetExtent.Height,
                1, ERHIFormat::R16G16B16A16_SFloat, U::ColorAttachment | U::Sampled | U::TransferSrc, "Deferred.SceneColor"});
            if (!Target.IsValid()) return false;
            return Sampling.Visit([&](const auto& Bound)
            {
                using TPolicy = std::remove_cvref_t<decltype(Bound)>;
                auto& Set = std::get<LightingShaders::TResolveSet<TPolicy, FVariants, FShading>>(Resolve);
                if (!Set.Record(Ctx, Bind, Bound, Target)) return false;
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
