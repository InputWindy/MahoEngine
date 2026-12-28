// Copyright (c) 2026 Maho Engine contributors.
#include <OutputRenderFeature/OutputRenderFeature.h>

#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <utility>

namespace Maho
{
namespace
{
// Inverse surface mapping for pixel centers. (+X right, +Y down.) The first
// two coefficients are cos/sin of the forward clockwise rotation, followed
// by a translation into the logical display rectangle.
constexpr FShaderFloat4 DisplayLookup(FRHIExtent2D Logical, ERHISurfaceTransform Transform)
{
    const auto W = static_cast<float>(Logical.Width);
    const auto H = static_cast<float>(Logical.Height);
    using T = ERHISurfaceTransform;
    switch (Transform)
    {
    case T::Rotate90:  return { 0,  1, 0, H};
    case T::Rotate180: return {-1,  0, W, H};
    case T::Rotate270: return { 0, -1, W, 0};
    default:           return { 1,  0, 0, 0};
    }
}

static_assert([]
{
    using T = ERHISurfaceTransform;
    constexpr FRHIExtent2D Physical{7, 3};
    for (auto Transform : {T::Identity, T::Rotate90, T::Rotate180, T::Rotate270})
    {
        const auto Size = LogicalViewExtent(Physical, Transform);
        const auto M = DisplayLookup(Size, Transform);
        // Map every logical pixel forward and prove the supplied inverse
        // coefficients return its exact center on a non-square surface.
        for (float U = .5f; U < Size.Width; ++U)
            for (float V = .5f; V < Size.Height; ++V)
            {
                float X = U, Y = V;
                if (Transform == T::Rotate90)  { X = 7 - V; Y = U; }
                if (Transform == T::Rotate180) { X = 7 - U; Y = 3 - V; }
                if (Transform == T::Rotate270) { X = V; Y = 3 - U; }
                if (X < 0 || X >= 7 || Y < 0 || Y >= 3 || M[0]*X + M[1]*Y + M[2] != U
                    || M[0]*Y - M[1]*X + M[3] != V) return false;
            }
    }
    return true;
}());

MAHO_BEGIN_SHADER_PARAMETERS(FSurfaceTransform)
    MAHO_SHADER_VALUE(FShaderFloat4, DisplayLookup)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FNoTransform)
MAHO_END_SHADER_PARAMETERS()

template<bool Present>
struct TEncode
{
    using FLookup = std::conditional_t<Present, FSurfaceTransform, FNoTransform>;
    MAHO_BEGIN_PASS_PARAMETERS(FParameters)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
        MAHO_SAMPLED_TEXTURE_2D(Display, NearestClamp)
        MAHO_INCLUDE_SHADER_PARAMETERS(FLookup, Lookup)
        MAHO_SHADER_VALUE(std::uint32_t, Encode)
    MAHO_END_PASS_PARAMETERS()

    static constexpr auto VertexSource = R"(#version 450
#include <Maho/Parameters.glsl>
void main() {
    vec2 p=vec2((gl_VertexIndex<<1)&2, gl_VertexIndex&2);
    gl_Position=vec4(p*2.0-1.0,0.0,1.0);
}
)";
    static inline const auto FragmentSource = std::string("#version 450\n#include <Maho/Parameters.glsl>\n")
        + (Present ? "#define MAHO_SURFACE_TRANSFORM\n" : "") + R"(
layout(location=0) out vec4 Color;
void main() {
#ifdef MAHO_SURFACE_TRANSFORM
    vec4 m=Params.DisplayLookup;
    vec2 p=gl_FragCoord.xy;
    ivec2 pixel=ivec2(m.x*p+m.y*vec2(p.y,-p.x)+m.zw);
#else
    ivec2 pixel=ivec2(gl_FragCoord.xy);
#endif
    vec4 c=texelFetch(Display,pixel,0);
    if (Params.Encode!=0u) {
        vec3 v=clamp(c.rgb,0.0,1.0);
        c.rgb=mix(12.92*v,1.055*pow(v,vec3(1.0/2.4))-0.055,greaterThan(v,vec3(0.0031308)));
    }
    Color=c;
}
)";
};

bool HardwareSRGB(ERHIFormat Format) noexcept
{
    return Format == ERHIFormat::R8G8B8A8_SRGB || Format == ERHIFormat::B8G8R8A8_SRGB;
}

bool IsSDR(ERHIFormat Format) noexcept
{
    return HardwareSRGB(Format) || Format == ERHIFormat::R8G8B8A8_UNorm || Format == ERHIFormat::B8G8R8A8_UNorm;
}

bool SetTarget(IRDGTargets& Graphs, std::string_view Name, FRHIExtent2D Size)
{
    using U = ERHITextureUsage;
    return Graphs.CreateOrResizeRenderTarget(Name, {Size.Width, Size.Height, 1, ERHIFormat::R8G8B8A8_UNorm,
        U::ColorAttachment | U::TransferSrc | U::Sampled, Name});
}

} // namespace

template<class TConfig>
struct TSDROutputBackend<TConfig>::FState
{
    static constexpr bool Present = TSDROutputTraits<TConfig>::Present;
    using FEncode = TEncode<Present>;
    TCompiledShader<FEncode> Shader;
    TGraphicsPipeline<FEncode> Pipeline;

    bool Record(const FRenderFrameContext& Ctx, const TConfig& Config, FDisplayColor Display, FOutputColor& Out)
    {
        auto& Graph = Ctx.Builder;
        const auto Desc = Graph.GetTextureDesc(Display.Texture);
        if (!Desc || !IsSampledViewColor(*Desc, Ctx.GetDisplayExtent(), Display.Alpha)
            || (!IsSDR(Desc->Format) && Desc->Format != ERHIFormat::R16G16B16A16_SFloat)) return false;

        auto Transform = ERHISurfaceTransform::Identity;
        auto Physical = Ctx.GetDisplayExtent();
        FRDGTextureHandle Target{};
        if constexpr (Present)
        {
            Transform = Graph.GetSwapchainTransform();
            Physical = Graph.GetSwapchainExtent();
            if (!IsSDR(Graph.GetSwapchainFormat()) || Transform > ERHISurfaceTransform::Rotate270
                || LogicalViewExtent(Physical, Transform) != Ctx.GetDisplayExtent()) return false;
            Target = Graph.ImportSwapchainTexture();
        }
        else
        {
            if (Ctx.Blackboard->HasTexture(Config.TargetName)) return false;
            Target = Graph.ImportRenderTarget(Config.TargetName);
        }
        const auto Attachment = Graph.GetTextureDesc(Target);
        if (!Attachment || Target == Display.Texture
            || Attachment->Width != Physical.Width || Attachment->Height != Physical.Height
            || Attachment->SampleCount != ERHISampleCount::Count1
            || !HasFlag(Attachment->Usage,ERHITextureUsage::ColorAttachment)
            || (!Present && Attachment->Format != ERHIFormat::R8G8B8A8_UNorm)) return false;

        if (!Pipeline.IsValid())
        {
            FRHIGraphicsPipelineState Raster{};
            Raster.bDepthTest = Raster.bDepthWrite = false;
            Raster.CullMode = ERHICullMode::None;
            Raster.DebugName = "Output.Encode";
            Pipeline = Ctx.Pipelines.PrepareGraphicsPipeline(Shader, Raster);
            if (!Pipeline.IsValid()) return false;
            Shader = {};
        }

        typename FEncode::FParameters P{};
        P.RenderTargets[0] = {Target, ERHILoadOp::DontCare, ERHIStoreOp::Store};
        P.Display = Display.Texture;
        if constexpr (Present) P.Lookup.DisplayLookup = DisplayLookup(Ctx.GetDisplayExtent(), Transform);
        P.Encode = Config.Encoding == EOutputEncoding::SRGB && !HardwareSRGB(Attachment->Format);
        if (!Graph.AddPass("Output.Encode", Pipeline, P, [](FGraphicsPassContext& Cmd) { Cmd.Draw(3); })) return false;
        Out = {Target, Config.Encoding, Display.Alpha};
        return true;
    }
};

template<class TConfig>
TSDROutputBackend<TConfig>::TSDROutputBackend(TConfig Settings) : Config(std::move(Settings)) {}

template<class TConfig>
TSDROutputBackend<TConfig>::~TSDROutputBackend() = default;

template<class TConfig>
bool TSDROutputBackend<TConfig>::Initialize(const FRenderContext& Ctx)
{
    if (State || !Ctx.Caps || !Ctx.RHI || !Ctx.RHI->IsInitialized() || !Ctx.RDG || !Ctx.ShaderCompiler) return false;
    if constexpr (!FState::Present)
    {
        if (Config.TargetName.empty() || Ctx.RDG->HasRenderTarget(Config.TargetName)
            || (Config.Encoding != EOutputEncoding::Linear && Config.Encoding != EOutputEncoding::SRGB)) return false;
    }
    auto Next = std::make_unique<FState>();
    std::string Error;
    Next->Shader = Ctx.ShaderCompiler->Compile<typename FState::FEncode>(Error);
    if (!Next->Shader || Next->Shader.GetProgram().Format != Ctx.Caps->Raw.ShaderFormat) return false;
    if constexpr (!FState::Present)
        if (!SetTarget(*Ctx.RDG, Config.TargetName, Ctx.CurrentExtent)) return false;
    State = std::move(Next);
    return true;
}

template<class TConfig>
void TSDROutputBackend<TConfig>::Resize(const FRenderContext& Ctx, FRHIExtent2D Extent)
{
    if constexpr (!FState::Present)
        if (!State || !Ctx.RDG || !SetTarget(*Ctx.RDG, Config.TargetName, Extent))
            throw std::runtime_error("Output target resize failed");
}

template<class TConfig>
bool TSDROutputBackend<TConfig>::Record(const FRenderFrameContext& Ctx, FDisplayColor Input, FOutputColor& Out)
{
    return State && Ctx.Blackboard && Ctx.Builder && State->Record(Ctx, Config, Input, Out);
}

template<class TConfig>
void TSDROutputBackend<TConfig>::Shutdown(const FRenderContext& Ctx) noexcept
{
    if constexpr (!FState::Present)
    {
        if (!State) return;
        bool Destroyed = false;
        try { Destroyed = Ctx.RDG && Ctx.RDG->DestroyRenderTarget(Config.TargetName); }
        catch (...) {}
        if (!Destroyed) std::fputs("Failed to release the named output target\n", stderr);
    }
    State.reset();
}

template<class TConfig>
void TSDROutputBackend<TConfig>::DeviceFault() noexcept { State.reset(); }

template class TSDROutputBackend<FOutputConfig>;
template class TSDROutputBackend<FPresentOutputConfig>;
} // namespace Maho
