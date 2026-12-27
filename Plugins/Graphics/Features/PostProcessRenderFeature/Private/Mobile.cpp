// Copyright (c) 2026 Maho Engine contributors.
#include "Raster.h"

#include <cmath>

namespace Maho::PostProcess
{
namespace
{
struct FMobile
{
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Scene, NearestClamp)
        MAHO_SHADER_VALUE(float, Exposure)
        MAHO_SHADER_VALUE(std::uint32_t, Premultiplied)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_END_SHADER_PARAMETERS()

    static constexpr auto VertexSource = Vertex;
    static constexpr auto FragmentSource = R"glsl(#version 460
#include <Maho/Parameters.glsl>
layout(location=0) out vec4 Color;
void main() {
    vec4 s = texelFetch(Scene, ivec2(gl_FragCoord.xy), 0);
    float coverage = Params.Premultiplied != 0u ? s.a : 1.0;
    vec3 rgb = clamp(s.rgb, 0.0, 65504.0) * Params.Exposure;
    Color = vec4(coverage > 0.0 ? (rgb / (coverage + rgb)) * coverage : vec3(0), s.a);
}
)glsl";
};
} // namespace

template<>
struct TBackend<FMobilePostProcessConfig>::FPrograms
{
    TRaster<FMobile> Transform;

    bool Initialize(const FRenderContext& Ctx, const FMobilePostProcessConfig& Config, std::string& Error)
    {
        if (!(Config.ExposureEV >= -24 && Config.ExposureEV <= 24))
        {
            Error = "Mobile exposure must be finite and within [-24,24] EV";
            return false;
        }
        return Transform.Compile(Ctx, Error);
    }

    bool Record(const FRenderFrameContext& Ctx, const FMobilePostProcessConfig& Config,
                FSceneColor Source, FRDGTextureHandle Display)
    {
        const auto Premul = static_cast<std::uint32_t>(Source.Alpha == ERenderAlpha::Premultiplied);
        return Transform.Record(Ctx, "PostProcess.Mobile", Display, {Source.Texture, std::exp2(Config.ExposureEV), Premul});
    }
};

template class TBackend<FMobilePostProcessConfig>;
} // namespace Maho::PostProcess
