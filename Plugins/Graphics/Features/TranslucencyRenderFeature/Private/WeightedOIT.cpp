// Copyright (c) 2026 Maho Engine contributors.
#include <TranslucencyRenderFeature/TranslucencyRenderFeature.h>

#include <string>
#include <utility>

namespace Maho::Translucency
{
namespace
{
struct FResolveShader
{
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Accumulated, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(OpticalDepth, NearestClamp)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_END_SHADER_PARAMETERS()

    static constexpr auto VertexSource = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)glsl";

    static constexpr auto FragmentSource = R"glsl(#version 460
#include <Maho/Parameters.glsl>
layout(location=0) out vec4 Color;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 accum = texelFetch(Accumulated, p, 0);
    if (!(accum.a > 0.0)) discard;
    float coverage = 1.0 - exp2(-texelFetch(OpticalDepth, p, 0).r);
    vec3 average = accum.rgb * (1024.0 / accum.a);
    Color = vec4(clamp(average, vec3(-65504.0), vec3(65504.0)), coverage);
}
)glsl";
};
} // namespace

struct FWeightedOIT::FResolve
{
    TCompiledShader<FResolveShader> Shader;
    TGraphicsPipeline<FResolveShader> Pipeline;
};

FWeightedOIT::FWeightedOIT() = default;
FWeightedOIT::~FWeightedOIT() = default;

bool FWeightedOIT::Attach(const FRenderContext& Context)
{
    if (Resolve || !Context.ShaderCompiler || !Context.Caps) return false;
    auto Next = std::make_unique<FResolve>();
    std::string Error;
    Next->Shader = Context.ShaderCompiler->Compile<FResolveShader>(Error);
    if (!Next->Shader || Next->Shader.GetProgram().Format != Context.Caps->Raw.ShaderFormat) return false;
    Resolve = std::move(Next);
    return true;
}

bool FWeightedOIT::Begin(const FRenderFrameContext& Context, FSceneColor, FRDGRenderTargetBindingSlots& Targets)
{
    if (!Resolve) return false;
    const auto Extent = Context.TargetExtent;
    const auto Target = [&](ERHIFormat Format, std::string_view Name)
    {
        return Context.Builder.CreateTransientTexture({Extent.Width, Extent.Height, 1, Format,
            ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled, Name});
    };
    const auto Accum = Target(ERHIFormat::R16G16B16A16_SFloat, "OIT.Accumulated");
    const auto Optical = Target(ERHIFormat::R16_SFloat, "OIT.OpticalDepth");
    if (!Accum.IsValid() || !Optical.IsValid()) return false;
    Targets[0] = {Accum, ERHILoadOp::Clear, ERHIStoreOp::Store, {0,0,0,0}};
    Targets[1] = {Optical, ERHILoadOp::Clear, ERHIStoreOp::Store, {0,0,0,0}};
    return true;
}

bool FWeightedOIT::Finish(const FRenderFrameContext& Context, FSceneColor Color,
                          const FRDGRenderTargetBindingSlots& Targets)
{
    if (!Resolve) return false;
    if (!Resolve->Pipeline.IsValid())
    {
        FRHIGraphicsPipelineState Raster{};
        Raster.bDepthTest = Raster.bDepthWrite = false;
        Raster.CullMode = ERHICullMode::None;
        Raster.ColorBlendModes[0] = ERHIBlendModeType::AlphaBlend;
        Raster.DebugName = "OIT.Composite";
        Resolve->Pipeline = Context.Pipelines.PrepareGraphicsPipeline(Resolve->Shader, Raster);
        if (!Resolve->Pipeline.IsValid()) return false;
        Resolve->Shader = {};
    }
    FResolveShader::FParameters Params{};
    Params.Accumulated = Targets[0].Texture;
    Params.OpticalDepth = Targets[1].Texture;
    Params.RenderTargets[0] = {Color.Texture, ERHILoadOp::Load, ERHIStoreOp::Store};
    return Context.Builder.AddPass("OIT.Composite", Resolve->Pipeline, Params,
        [](FGraphicsPassContext& Cmd) { Cmd.Draw(3); });
}
} // namespace Maho::Translucency
