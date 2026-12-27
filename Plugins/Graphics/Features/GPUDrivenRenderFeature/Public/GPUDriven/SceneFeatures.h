// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/Detail/LightingResolve.h>
#include <GPUDriven/Detail/ViewResources.h>
#include <RenderFramework/IRenderFeature.h>

#include <memory>

namespace Maho::GPUDriven
{
// Independent declaration steps. The project chooses the set. Each step
// consumes this graph's FView / FCaptures and the matching FRenderViews.
// No stage takes ownership of the external providers or of a display target.
template<class TShadowPipeline>
struct TDeferredLightingTraits
{
    static constexpr std::string_view Name = "GPUDriven.DeferredLighting";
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

// Only deferred views request this step. The unlit / direct path already
// produced scene light. No tonemapping is performed here.
template<class TShadowPipeline>
class TDeferredLightingRenderFeature final : public TRenderFeatureBase<TDeferredLightingTraits<TShadowPipeline>>
{
    using FPolicies = typename TShadowPipeline::FPolicies;
    struct FPrograms
    {
        LightingShaders::FLightingPasses Common;
        decltype(LightingShaders::ResolveSets(static_cast<FPolicies*>(nullptr))) Resolve;
    };
    std::unique_ptr<FPrograms> Programs;

public:
    static constexpr std::size_t ResolveVariantCount = std::tuple_size_v<FPolicies> * LightingShaders::LightVariants;

    bool OnAttach(const FRenderContext& Context) override
    {
        if (Programs || !Context.ShaderCompiler || !Context.Caps) return false;
        auto Next = std::make_unique<FPrograms>();
        std::string Error;
        if (!Next->Common.Initialize(Context, Error)
            || !std::apply([&](auto&... Set) { return (Set.Initialize(Context, Error) && ...); }, Next->Resolve))
            return false;
        Programs = std::move(Next);
        return true;
    }

    void OnRecord(const FRenderFrameContext& Context) override
    {
        const typename TShadowPipeline::FViews* Shadows = nullptr;
        if (!Programs || !Context.Blackboard || !TShadowPipeline::Read(*Context.Blackboard, Shadows))
            return Context.RequestAbort();
        const auto* Views = Context.Blackboard->Find<FRenderViews>();
        if (Shadows && (!Views || !Shadows->MatchesViews(*Views))) return Context.RequestAbort();

        const typename TShadowPipeline::FSampling Empty{};
        const auto Record = [&](const FView& View, FOutput& Output, FRenderViewResources& Images, std::size_t Index)
        {
            const auto* Packet = Shadows ? Shadows->Find(Index) : nullptr;
            const auto& Sampling = Packet ? *Packet : Empty;
            if (!View.Lighting) return !Sampling.IsEnabled() && Images.SceneColor.Texture.IsValid();
            if (View.Lighting->bRequireShadows && !Sampling.IsEnabled()) return false;
            if (!Sampling.IsValidFor(Context.Builder) || Images.SceneColor.Texture.IsValid() || !Images.SceneDepth.ReverseZ
                || Images.DisplayColor.Texture.IsValid() || Images.OutputColor.Texture.IsValid()) return false;
            using T = ERHITextureUsage;
            const auto Target = Context.Builder.CreateTransientTexture({Context.TargetExtent.Width, Context.TargetExtent.Height,
                1, ERHIFormat::R16G16B16A16_SFloat, T::ColorAttachment | T::Sampled | T::TransferSrc, "Deferred.SceneColor"});

            // Select once per view. Only the selected policy contributes parameters
            // and resource edges to the resolve pass. No shadow data is retained.
            return Sampling.Visit([&](const auto& Bound)
            {
                using TPolicy = std::remove_cvref_t<decltype(Bound)>;
                const auto Match = [&](const FLocalLight& Light)
                {
                    using Shadow::ELocal;
                    const auto Kind = Light.Type == ELocalLight::Point ? ELocal::Point : ELocal::Spot;
                    return Bound.MatchesLocalLight(Light.ShadowProjection, Kind, Light.Position, Light.Radius);
                };
                LightingShaders::FResources Bind{};
                FLightingOutput Pending{};
                if (!Programs->Common.Prepare(Context, View, Images, Target, Pending, Match, Bind)) return false;
                auto& Set = std::get<LightingShaders::TResolveSet<TPolicy>>(Programs->Resolve);
                if (!Set.Record(Context, Bind, Bound, Target)) return false;
                Output.Lighting = Pending;
                Images.SceneColor = {Target, ERenderAlpha::Opaque};
                return true;
            });
        };
        if (!Private::VisitColorViews(Context, Record)) Context.RequestAbort();
    }

    void OnDetach(const FRenderContext&) noexcept override { Programs.reset(); }
    void OnDeviceFault() noexcept override { Programs.reset(); }
};

struct FTranslucencyTraits
{
    static constexpr std::string_view Name = "GPUDriven.Translucency";
    static constexpr std::int32_t Order = 400;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements = []
    {
        FRenderRequirements R{};
        // The geometry producer owns the programs and material bindings.
        // Transparent ranges use ordinary indirect draws with a fixed count.
        R.Material = true;
        R.Bindless = true;
        R.MultiDrawIndirect = true;
        R.DrawIndirectFirstInstance = true;
        R.ReverseZ = true;
        R.DepthFormat = ERHIFormat::D32_SFloat;
        R.SampleCount = ERHISampleCount::Count1;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinIndirectDrawCount = 1;
        R.MinColorAttachments = 1;
        R.MinPushConstantBytes = sizeof(FShaderMatrix4) + 6 * sizeof(std::uint32_t);
        R.MinBindlessTextures = 1;
        R.MinComputeWorkGroupInvocations = 64;
        R.MinComputeWorkGroupSize = {64, 1, 1};
        R.MinComputeWorkGroupCount = {1, 1, 1};
        R.MinUniformBufferRange = sizeof(FMaterialGlobalConstants);
        R.MinStorageBufferRange = sizeof(FCandidate);
        return R;
    }();
};

// Loads the most recently published scene colour and read-only scene depth.
// The project can insert sky and other scene effects before this step.
class FTranslucencyRenderFeature final : public TRenderFeatureBase<FTranslucencyTraits>
{
public:
    void OnRecord(const FRenderFrameContext&) override;
};
} // namespace Maho::GPUDriven
