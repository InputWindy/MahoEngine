// Copyright (c) 2026 Maho Engine contributors.
#include <PostProcessRenderFeature/PostProcessRenderFeature.h>
#include "PostProcessShaders.h"

#include <cmath>
#include <utility>

namespace Maho::PostProcess
{
namespace
{
bool IsValid(const FPostProcessConfig& Config)
{
    if (Config.DepthOfField)
    {
        const auto& P = *Config.DepthOfField;
        if (!(P.Lens>0 && P.SensorWidth>0 && P.FNumber>0 && P.FocusDistance>P.Lens
              && P.Near>0 && P.Far>P.Near && std::isfinite(P.FocusDistance) && std::isfinite(P.Far)
              && P.FilterRadius >= 0 && P.FilterRadius <= 12
              && std::isfinite(P.SensorWidth) && std::isfinite(P.FNumber))) return false;
    }
    const auto& D = Config.LatticeDesc;
    if (Config.ToneMapping == EToneMapping::LogLattice)
    {
        if (!Config.Lattice.IsValid() || D.Height < 2 || D.Width != std::uint64_t(D.Height)*D.Height
            || D.Format != FloatColor || D.MipLevels != 1
            || !IsSampledViewColor(D,{D.Width,D.Height},ERenderAlpha::Opaque)) return false;
    }
    else if (Config.Lattice.IsValid()) return false;
    return Config.ToneMapping <= EToneMapping::LogLattice
        && Config.ExposureEV >= -24 && Config.ExposureEV <= 24
        && Config.BloomStrength >= 0 && Config.BloomStrength <= 65504
        && Config.BloomThreshold >= 0 && std::isfinite(Config.BloomThreshold);
}

} // namespace

template<>
struct TBackend<FPostProcessConfig>::FPrograms
{
    TRaster<FLensGather> Lens;
    TRaster<FExtract> Extract;
    TRaster<FBlur> Blur;
    TRaster<TToneMap<true>> WithBloom;
    TRaster<TToneMap<false>> WithoutBloom;
    TRaster<TToneMap<true,true>> GradedBloom;
    TRaster<TToneMap<false,true>> Graded;

    bool Initialize(const FRenderContext& Ctx, const FPostProcessConfig& Config, std::string& Error)
    {
        if (!IsValid(Config))
        {
            Error = "Invalid display curve, exposure, lens or bloom settings";
            return false;
        }
        if (Config.DepthOfField && !Lens.Compile(Ctx,Error)) return false;
        const bool Lut = Config.ToneMapping == EToneMapping::LogLattice;
        if (Config.BloomStrength > 0)
            return Extract.Compile(Ctx, Error) && Blur.Compile(Ctx, Error)
                && (Lut ? GradedBloom.Compile(Ctx,Error) : WithBloom.Compile(Ctx,Error));
        return Lut ? Graded.Compile(Ctx,Error) : WithoutBloom.Compile(Ctx, Error);
    }

    bool Record(const FRenderFrameContext& Ctx, const FPostProcessConfig& Options,
                const FSceneColor Source, FRDGTextureHandle Display)
    {
        auto& Graph = Ctx.Builder;
        const auto Extent = Ctx.GetDisplayExtent();
        auto Image = Source.Texture;
        if (Options.DepthOfField)
        {
            const auto* Views = Ctx.Blackboard ? Ctx.Blackboard->Find<FRenderViews>() : nullptr;
            if (!Views || !Views->Main.SceneDepth.ReverseZ) return false;
            const auto Z = Views->Main.SceneDepth.Texture;
            const auto Desc = Graph.GetTextureDesc(Z);
            if (!Desc || !IsDepthFormat(Desc->Format) || Desc->Width != Extent.Width || Desc->Height != Extent.Height
                || Desc->SampleCount!=ERHISampleCount::Count1 || !HasFlag(Desc->Usage,ERHITextureUsage::Sampled)) return false;
            auto P = *Options.DepthOfField;
            if (const auto* Focus = Ctx.Blackboard->Find<FLensFocus>())
            {
                if (!(Focus->Distance > P.Lens) || !std::isfinite(Focus->Distance)) return false;
                P.FocusDistance = Focus->Distance;
            }
            const auto Radius = double(Extent.Width)*P.Lens*P.Lens
                / (2.0*P.FNumber*P.SensorWidth*(P.FocusDistance-P.Lens));
            const float Bias = static_cast<float>(Radius*(1.0-double(P.FocusDistance)/P.Far));
            const float Scale = static_cast<float>(Radius*P.FocusDistance*(1.0/P.Near-1.0/P.Far));
            if (!std::isfinite(Scale) || !std::isfinite(Bias)) return false;
            Image = MakeTarget(Graph,"PostProcess.Defocus",Extent);
            if (!Lens.Record(Ctx,"PostProcess.Defocus",Image,{Source.Texture,Z,Bias,Scale,P.FilterRadius})) return false;
        }
        const auto Exposure = std::exp2(Options.ExposureEV);
        const auto Curve = static_cast<std::uint32_t>(Options.ToneMapping);
        const auto Premul = static_cast<std::uint32_t>(Source.Alpha == ERenderAlpha::Premultiplied);
        FRDGTextureHandle Lut{};
        if (Options.ToneMapping == EToneMapping::LogLattice)
        {
            Lut = Graph.ImportExternalTexture("PostProcess.DisplayLattice",Options.Lattice,Options.LatticeDesc);
            if (!Lut.IsValid()) return false;
        }
        if (Options.BloomStrength > 0)
        {
            // Allocate distinct logical images. RDG controls physical aliasing.
            const FRHIExtent2D Half{(Extent.Width + 1) / 2, (Extent.Height + 1) / 2};
            const auto Bright = MakeTarget(Graph, "PostProcess.Bright", Half);
            const auto Horizontal = MakeTarget(Graph, "PostProcess.Horizontal", Half);
            const auto Bloom = MakeTarget(Graph, "PostProcess.Bloom", Half);
            if (!Extract.Record(Ctx, "PostProcess.Extract", Bright, {Image, Options.BloomThreshold, Premul})
                || !Blur.Record(Ctx, "PostProcess.BlurX", Horizontal, {Bright, 0})
                || !Blur.Record(Ctx, "PostProcess.BlurY", Bloom, {Horizontal, 1})) return false;
            const FBloom Glow{Bloom, Options.BloomStrength};
            if (Lut.IsValid()) return GradedBloom.Record(Ctx,"PostProcess.ToneMapping",Display,
                {Image, Exposure, Curve, Premul, Glow, {Lut}});
            return WithBloom.Record(Ctx,"PostProcess.ToneMapping",Display,
                {Image, Exposure, Curve, Premul, Glow});
        }
        if (Lut.IsValid()) return Graded.Record(Ctx,"PostProcess.ToneMapping",Display,
            {Image, Exposure, Curve, Premul, {}, {Lut}});
        return WithoutBloom.Record(Ctx, "PostProcess.ToneMapping", Display,
            {Image, Exposure, Curve, Premul});
    }
};

template class TBackend<FPostProcessConfig>;
} // namespace Maho::PostProcess
