// Copyright (c) 2026 Maho Engine contributors.
#include "Raster.h"

namespace Maho::PostProcess
{
namespace
{
struct FLightweight
{
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Scene, NearestClamp)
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
    Color = vec4(clamp(s.rgb, vec3(0), vec3(coverage)), s.a);
}
)glsl";
};
} // namespace

template<>
struct TBackend<FLightweightPostProcessConfig>::FPrograms
{
    TRaster<FLightweight> Transform;

    bool Initialize(const FRenderContext& Ctx, const FLightweightPostProcessConfig&, std::string& Error)
    {
        return Transform.Compile(Ctx, Error);
    }

    bool Record(const FRenderFrameContext& Ctx, const FLightweightPostProcessConfig&,
                FSceneColor Source, FRDGTextureHandle Display)
    {
        const auto Premul = static_cast<std::uint32_t>(Source.Alpha == ERenderAlpha::Premultiplied);
        return Transform.Record(Ctx, "PostProcess.Lightweight", Display, {Source.Texture, Premul});
    }
};

template class TBackend<FLightweightPostProcessConfig>;
} // namespace Maho::PostProcess
