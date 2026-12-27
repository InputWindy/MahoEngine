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

struct FEncode
{
    MAHO_BEGIN_PASS_PARAMETERS(FParameters)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
        MAHO_SAMPLED_TEXTURE_2D(Display, NearestClamp)
        MAHO_SHADER_VALUE(FShaderFloat4, DisplayLookup)
        MAHO_SHADER_VALUE(std::uint32_t, Encode)
    MAHO_END_PASS_PARAMETERS()

    static constexpr auto VertexSource = R"(#version 450
#include <Maho/Parameters.glsl>
void main() {
    vec2 p=vec2((gl_VertexIndex<<1)&2, gl_VertexIndex&2);
    gl_Position=vec4(p*2.0-1.0,0.0,1.0);
}
)";
    static constexpr auto FragmentSource = R"(#version 450
#include <Maho/Parameters.glsl>
layout(location=0) out vec4 Color;
void main() {
    vec4 m=Params.DisplayLookup;
    vec2 p=gl_FragCoord.xy;
    ivec2 pixel=ivec2(m.x*p+m.y*vec2(p.y,-p.x)+m.zw);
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

struct FOutputRenderFeature::FState
{
    TCompiledShader<FEncode> Shader;
    TGraphicsPipeline<FEncode> Pipeline;

    bool Record(const FRenderFrameContext& Ctx, const FOutputConfig& Config)
    {
        auto& Graph = Ctx.Builder;
        auto* Views = Ctx.Blackboard->Find<FRenderViews>();
        if (!Views || Graph.GetPresentSource().IsValid()) return false;
        auto& Main = Views->Main;
        if (Main.OutputColor.Texture.IsValid()) return false;
        const auto Display = Main.DisplayColor;
        if (Main.bDepthOnly)
        {
            const auto Depth = Graph.GetTextureDesc(Main.SceneDepth.Texture);
            return Depth && IsDepthFormat(Depth->Format) && !Main.SceneColor.Texture.IsValid() && !Display.Texture.IsValid();
        }
        const auto Desc = Graph.GetTextureDesc(Display.Texture);
        if (!Desc || Display.Texture == Main.SceneColor.Texture
            || !IsSampledViewColor(*Desc, Ctx.TargetExtent, Display.Alpha)
            || (!IsSDR(Desc->Format) && Desc->Format != ERHIFormat::R16G16B16A16_SFloat)) return false;

        const auto Transform = Config.bPresent ? Graph.GetSwapchainTransform() : ERHISurfaceTransform::Identity;
        const auto Physical = Config.bPresent ? Graph.GetSwapchainExtent() : Ctx.TargetExtent;
        if (Config.bPresent)
        {
            if (!IsSDR(Graph.GetSwapchainFormat()) || Transform > ERHISurfaceTransform::Rotate270
                || LogicalViewExtent(Physical, Transform) != Ctx.TargetExtent) return false;
        }
        else if (Ctx.Blackboard->HasTexture(Config.TargetName)) return false;
        const auto Target = Config.bPresent ? Graph.ImportSwapchainTexture() : Graph.ImportRenderTarget(Config.TargetName);
        const auto Attachment = Graph.GetTextureDesc(Target);
        if (!Attachment || Target == Display.Texture || Target == Main.SceneColor.Texture
            || Attachment->Width != Physical.Width || Attachment->Height != Physical.Height
            || Attachment->SampleCount != ERHISampleCount::Count1
            || !HasFlag(Attachment->Usage,ERHITextureUsage::ColorAttachment)
            || (!Config.bPresent && Attachment->Format != ERHIFormat::R8G8B8A8_UNorm)) return false;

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

        FEncode::FParameters P{};
        P.RenderTargets[0] = {Target, ERHILoadOp::DontCare, ERHIStoreOp::Store};
        P.Display = Display.Texture;
        P.DisplayLookup = DisplayLookup(Ctx.TargetExtent, Transform);
        P.Encode = Config.Encoding == EOutputEncoding::SRGB && !HardwareSRGB(Attachment->Format);
        if (!Graph.AddPass("Output.Encode", Pipeline, P, [](FGraphicsPassContext& Cmd) { Cmd.Draw(3); })) return false;
        Main.OutputColor = {Target, Config.Encoding, Display.Alpha};
        if (!Config.bPresent) Ctx.Blackboard->SetTexture(Config.TargetName, Target);
        return true;
    }
};

FOutputRenderFeature::FOutputRenderFeature(FOutputConfig Settings) : Config(std::move(Settings)) {}
FOutputRenderFeature::~FOutputRenderFeature() = default;

bool FOutputRenderFeature::OnAttach(const FRenderContext& Ctx)
{
    if (State || !Ctx.RHI || !Ctx.RHI->IsInitialized() || !Ctx.RDG || !Ctx.ShaderCompiler
        || (Config.Encoding != EOutputEncoding::Linear && Config.Encoding != EOutputEncoding::SRGB)) return false;
    if (Config.bPresent)
    {
        if (Config.Encoding != EOutputEncoding::SRGB || !Ctx.RHI->HasPresentationSurface()
            || !Ctx.RHI->GetCapabilities().bSupportsDirectSwapchainRender) return false;
    }
    else if (Config.TargetName.empty() || Ctx.RDG->HasRenderTarget(Config.TargetName)) return false;

    auto Next = std::make_unique<FState>();
    std::string Error;
    Next->Shader = Ctx.ShaderCompiler->Compile<FEncode>(Error);
    if (!Next->Shader || Next->Shader.GetProgram().Format != Ctx.RHI->GetCapabilities().ShaderFormat) return false;
    if (!Config.bPresent && !SetTarget(*Ctx.RDG, Config.TargetName, Ctx.CurrentExtent)) return false;
    State = std::move(Next);
    return true;
}

void FOutputRenderFeature::OnResize(const FRenderContext& Ctx, FRHIExtent2D Extent)
{
    if (!Config.bPresent && (!State || !Ctx.RDG || !SetTarget(*Ctx.RDG, Config.TargetName, Extent)))
        throw std::runtime_error("Output target resize failed");
}

void FOutputRenderFeature::OnRecord(const FRenderFrameContext& Ctx)
{
    if (!State || !Ctx.Blackboard || !Ctx.Builder || !State->Record(Ctx, Config)) Ctx.RequestAbort();
}

void FOutputRenderFeature::OnDetach(const FRenderContext& Ctx) noexcept
{
    if (State && !Config.bPresent)
    {
        bool Destroyed = false;
        try { Destroyed = Ctx.RDG && Ctx.RDG->DestroyRenderTarget(Config.TargetName); }
        catch (...) {}
        if (!Destroyed) std::fputs("Failed to release the named output target\n", stderr);
    }
    State.reset();
}

void FOutputRenderFeature::OnDeviceFault() noexcept { State.reset(); }
} // namespace Maho
