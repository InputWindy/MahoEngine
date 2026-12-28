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
    return Config.ToneMapping <= EToneMapping::ACES
        && Config.ExposureEV >= -24 && Config.ExposureEV <= 24
        && Config.BloomStrength >= 0 && Config.BloomStrength <= 65504
        && Config.BloomThreshold >= 0 && std::isfinite(Config.BloomThreshold);
}

} // namespace

template<>
struct TBackend<FPostProcessConfig>::FPrograms
{
    TRaster<FExtract> Extract;
    TRaster<FBlur> Blur;
    TRaster<TToneMap<true>> WithBloom;
    TRaster<TToneMap<false>> WithoutBloom;

    bool Initialize(const FRenderContext& Ctx, const FPostProcessConfig& Config, std::string& Error)
    {
        if (!IsValid(Config))
        {
            Error = "PostProcess requires valid exposure and bloom settings";
            return false;
        }
        if (Config.BloomStrength > 0)
            return Extract.Compile(Ctx, Error) && Blur.Compile(Ctx, Error) && WithBloom.Compile(Ctx, Error);
        return WithoutBloom.Compile(Ctx, Error);
    }

    bool Record(const FRenderFrameContext& Ctx, const FPostProcessConfig& Options,
                const FSceneColor Source, FRDGTextureHandle Display)
    {
        auto& Graph = Ctx.Builder;
        const auto Extent = Ctx.GetDisplayExtent();
        const auto Exposure = std::exp2(Options.ExposureEV);
        const auto Curve = static_cast<std::uint32_t>(Options.ToneMapping);
        const auto Premul = static_cast<std::uint32_t>(Source.Alpha == ERenderAlpha::Premultiplied);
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
        return true;
    }
};

template class TBackend<FPostProcessConfig>;
} // namespace Maho::PostProcess
