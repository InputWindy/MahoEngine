// Copyright (c) 2026 Maho Engine contributors.
#include <PostProcessRenderFeature/PostProcessRenderFeature.h>
#include "PostProcessShaders.h"

#include <cmath>
#include <utility>

namespace Maho
{
namespace
{
using EUsage = ERHITextureUsage;
constexpr auto FloatColor = ERHIFormat::R16G16B16A16_SFloat;

bool IsValid(const FPostProcessConfig& Config)
{
    return Config.ToneMapping <= EToneMapping::ACES
        && Config.ExposureEV >= -24 && Config.ExposureEV <= 24
        && Config.BloomStrength >= 0 && Config.BloomStrength <= 65504
        && Config.BloomThreshold >= 0 && std::isfinite(Config.BloomThreshold);
}

FRDGTextureHandle MakeTarget(FRDGGraphView& Graph, std::string_view Name, FRHIExtent2D Extent)
{
    return Graph.CreateTransientTexture({Extent.Width, Extent.Height, 1, FloatColor,
        EUsage::ColorAttachment | EUsage::Sampled, Name});
}

// Prepared raster variants are owned by this attachment. The driver alone
// updates this cache. RDG copies the typed inputs and owns submitted work.
template<class S>
struct TRaster
{
    TCompiledShader<S> Shader;
    TGraphicsPipeline<S> Pipeline;

    bool Compile(const FRenderContext& Ctx, std::string& Error)
    {
        Shader = Ctx.ShaderCompiler->Compile<S>(Error);
        if (!Shader) return false;
        if (Shader.GetProgram().Format == Ctx.Caps->Raw.ShaderFormat) return true;
        Error = "PostProcess shader format does not match the device";
        return false;
    }

    bool Record(const FRenderFrameContext& Ctx, std::string_view Name,
                FRDGTextureHandle Target, typename S::FParameters Params)
    {
        if (!Target.IsValid()) return false;
        if (!Pipeline.IsValid())
        {
            FRHIGraphicsPipelineState Raster{};
            Raster.bDepthTest = Raster.bDepthWrite = false;
            Raster.CullMode = ERHICullMode::None;
            Raster.DebugName = Name;
            Pipeline = Ctx.Pipelines.PrepareGraphicsPipeline(Shader, Raster);
            if (!Pipeline.IsValid()) return false;
            Shader = {};
        }
        Params.RenderTargets[0] = {Target, ERHILoadOp::DontCare, ERHIStoreOp::Store};
        return Ctx.Builder.AddPass(Name, Pipeline, Params, [](FGraphicsPassContext& Cmd) { Cmd.Draw(3); });
    }
};
} // namespace

struct FPostProcessRenderFeature::FPrograms
{
    TRaster<PostProcess::FExtract> Extract;
    TRaster<PostProcess::FBlur> Blur;
    TRaster<PostProcess::TToneMap<true>> WithBloom;
    TRaster<PostProcess::TToneMap<false>> WithoutBloom;

    bool Record(const FRenderFrameContext& Ctx, const FPostProcessConfig& Options,
                const FSceneColor Source, FDisplayColor& Output)
    {
        auto& Graph = Ctx.Builder;
        const auto Extent = Ctx.TargetExtent;
        const auto Desc = Graph.GetTextureDesc(Source.Texture);
        if (!Desc || Desc->Format != FloatColor || !IsSampledViewColor(*Desc, Extent, Source.Alpha)) return false;

        const auto Exposure = std::exp2(Options.ExposureEV);
        const auto Curve = static_cast<std::uint32_t>(Options.ToneMapping);
        const auto Premul = static_cast<std::uint32_t>(Source.Alpha == ERenderAlpha::Premultiplied);
        const auto Display = MakeTarget(Graph, "PostProcess.DisplayColor", Extent);
        if (Options.BloomStrength > 0)
        {
            // Allocate distinct logical images. RDG controls physical aliasing.
            const FRHIExtent2D Half{(Extent.Width + 1) / 2, (Extent.Height + 1) / 2};
            const auto Bright = MakeTarget(Graph, "PostProcess.Bright", Half);
            const auto Horizontal = MakeTarget(Graph, "PostProcess.Horizontal", Half);
            const auto Bloom = MakeTarget(Graph, "PostProcess.Bloom", Half);
            if (!Extract.Record(Ctx, "PostProcess.Extract", Bright, {Source.Texture, Options.BloomThreshold, Premul})
                || !Blur.Record(Ctx, "PostProcess.BlurX", Horizontal, {Bright, 0})
                || !Blur.Record(Ctx, "PostProcess.BlurY", Bloom, {Horizontal, 1})
                || !WithBloom.Record(Ctx, "PostProcess.ToneMapping", Display,
                    {Source.Texture, Exposure, Curve, Premul, {Bloom, Options.BloomStrength}})) return false;
        }
        else if (!WithoutBloom.Record(Ctx, "PostProcess.ToneMapping", Display,
                     {Source.Texture, Exposure, Curve, Premul})) return false;
        Output = {Display, Source.Alpha};
        return true;
    }
};

FPostProcessRenderFeature::FPostProcessRenderFeature(FPostProcessConfig Options) : Config(Options) {}
FPostProcessRenderFeature::~FPostProcessRenderFeature() = default;

bool FPostProcessRenderFeature::OnAttach(const FRenderContext& Ctx)
{
    Error.clear();
    if (Programs || !Ctx.Caps || !Ctx.RHI || !Ctx.RHI->IsInitialized() || !Ctx.ShaderCompiler || !IsValid(Config))
    {
        Error = "PostProcess requires a single attachment, shader compiler and valid exposure and bloom settings";
        return false;
    }

    auto Next = std::make_unique<FPrograms>();
    if (Config.BloomStrength > 0)
    {
        if (!Next->Extract.Compile(Ctx, Error) || !Next->Blur.Compile(Ctx, Error)
            || !Next->WithBloom.Compile(Ctx, Error)) return false;
    }
    else if (!Next->WithoutBloom.Compile(Ctx, Error)) return false;
    Programs = std::move(Next);
    return true;
}

void FPostProcessRenderFeature::OnRecord(const FRenderFrameContext& Ctx)
{
    auto* Views = Ctx.Blackboard ? Ctx.Blackboard->Find<FRenderViews>() : nullptr;
    if (!Programs || !Ctx.Builder || !Views) return Ctx.RequestAbort();
    auto& View = Views->Main;
    if (View.OutputColor.Texture.IsValid()) return Ctx.RequestAbort();
    if (View.bDepthOnly)
    {
        const auto Depth = Ctx.Builder.GetTextureDesc(View.SceneDepth.Texture);
        if (!Depth || !IsDepthFormat(Depth->Format) || View.SceneColor.Texture.IsValid()
            || View.DisplayColor.Texture.IsValid()) Ctx.RequestAbort();
        return;
    }
    if (View.DisplayColor.Texture.IsValid())
    {
        // Canvas views can publish display light directly. A second conversion
        // after scene tone mapping is an error, even with a different config.
        const auto Desc = Ctx.Builder.GetTextureDesc(View.DisplayColor.Texture);
        if (View.SceneColor.Texture.IsValid() || !Desc || !IsSampledViewColor(*Desc, Ctx.TargetExtent, View.DisplayColor.Alpha))
            Ctx.RequestAbort();
        return;
    }
    if (!Programs->Record(Ctx, Config, View.SceneColor, View.DisplayColor)) Ctx.RequestAbort();
}

void FPostProcessRenderFeature::OnDetach(const FRenderContext&) noexcept { Programs.reset(); }
void FPostProcessRenderFeature::OnDeviceFault() noexcept { Programs.reset(); }
} // namespace Maho
