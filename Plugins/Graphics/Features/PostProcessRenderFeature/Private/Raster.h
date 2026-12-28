// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <PostProcessRenderFeature/PostProcessRenderFeature.h>
#include <RDG/PassParameters.h>

namespace Maho::PostProcess
{
inline constexpr auto Vertex = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)glsl";

using EUsage = ERHITextureUsage;
inline constexpr auto FloatColor = ERHIFormat::R16G16B16A16_SFloat;

inline FRDGTextureHandle MakeTarget(FRDGGraphView& Graph, std::string_view Name, FRHIExtent2D Extent)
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

// Each translation unit supplies its program set. A compact specialization
// has no references to the desktop bloom or configurable tone-map programs.
template<class TConfig>
TBackend<TConfig>::TBackend(TConfig Settings) : Config(std::move(Settings)) {}

template<class TConfig>
TBackend<TConfig>::~TBackend() = default;

template<class TConfig>
bool TBackend<TConfig>::Initialize(const FRenderContext& Ctx, std::string& Error)
{
    if (Programs || !Ctx.Caps || !Ctx.RHI || !Ctx.RHI->IsInitialized() || !Ctx.ShaderCompiler)
    {
        Error = "PostProcess requires a single attachment, device and shader compiler";
        return false;
    }
    auto Next = std::make_unique<FPrograms>();
    if (!Next->Initialize(Ctx, Config, Error)) return false;
    Programs = std::move(Next);
    return true;
}

template<class TConfig>
bool TBackend<TConfig>::Record(const FRenderFrameContext& Ctx, FSceneColor Source, FDisplayColor& Out)
{
    if (!Programs || !Ctx.Builder) return false;
    const auto Desc = Ctx.Builder.GetTextureDesc(Source.Texture);
    if (!Desc || Desc->Format != FloatColor || !IsSampledViewColor(*Desc, Ctx.GetDisplayExtent(), Source.Alpha))
        return false;
    const auto Display = MakeTarget(Ctx.Builder, "PostProcess.DisplayColor", Ctx.GetDisplayExtent());
    if (!Display.IsValid() || !Programs->Record(Ctx, Config, Source, Display)) return false;
    Out = {Display, Source.Alpha};
    return true;
}

template<class TConfig>
void TBackend<TConfig>::Reset() noexcept { Programs.reset(); }
} // namespace Maho::PostProcess
