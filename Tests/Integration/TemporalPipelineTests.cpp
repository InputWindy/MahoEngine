// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <OutputRenderFeature/OutputRenderFeature.h>
#include <PostProcessRenderFeature/PostProcessRenderFeature.h>
#include <RenderFramework/RenderFramework.h>
#include <Runtime/EngineBase.h>
#include <TemporalRenderFeature/TemporalRenderFeature.h>
#include <UIRenderFeature/UIRenderFeature.h>
#include <Window/IWindow.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

namespace
{
using namespace Maho;
constexpr FRHIExtent2D Extent{16, 8};
constexpr FShaderMatrix4 Identity{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};

struct FPolicy : FEmptyRenderPolicy
{
    static constexpr bool bUseWindowSurface = false;
    static constexpr bool bUseMaterial = false;
    static constexpr bool bUseShaderCompiler = true;
    static constexpr bool bUseGpuTimings = true;
    static constexpr ERHIFormat DepthFormat = ERHIFormat::D32_SFloat;
};

struct FWindowPolicy : FPolicy
{
    static constexpr bool bUseWindowSurface = true;
    static constexpr bool bPreferDirectSwapchain = true;
};

using FRenderer = TRenderFramework<FPolicy>;
using FTemporal = Temporal::TTemporalRenderFeature<Temporal::FTemporalTraits>;
using FPost = TPostProcessRenderFeature<FDesktopPostProcessTraits>;
using FOverlay = TUIRenderFeature<FUIRenderTraits>;
using FOutput = TOutputRenderFeature<FOutputTraits>;

FUIDrawSnapshot Triangle(std::byte Red)
{
    auto Atlas = std::make_shared<FUIDrawAtlas>();
    Atlas->Revision = 1;
    Atlas->Width = Atlas->Height = 1;
    Atlas->RGBA = {Red, std::byte{}, std::byte{}, std::byte{255}};
    auto Packet = std::make_shared<FUIDrawPacket>();
    Packet->Revision = 1;
    Packet->Width = Packet->Height = 1;
    Packet->Vertices = {{0, 0, .5f, .5f, 0xFFFFFFFFu}, {1, 0, .5f, .5f, 0xFFFFFFFFu},
                        {0, 1, .5f, .5f, 0xFFFFFFFFu}};
    Packet->Indices = {0, 1, 2};
    Packet->Commands.push_back({0, 3, 0, 0, 1, 1});
    Packet->Atlases.push_back(std::move(Atlas));
    return Packet;
}

// On the central scanline x = mid-1/mid/mid+1 is 1/Paint.y/0.
// A flat field instead makes the entire clipping box equal to Paint.y.
struct FPattern
{
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SHADER_VALUE(FShaderFloat4, Paint)
        MAHO_SHADER_VALUE(FShaderFloat4, Movement)
        MAHO_SHADER_VALUE(FShaderFloat2, DepthPair)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto VertexSource = R"(#version 460
#include <Maho/Parameters.glsl>
void main() {
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
    static constexpr auto FragmentSource = R"(#version 460
#include <Maho/Parameters.glsl>
layout(location=0) out vec4 Color;
layout(location=1) out vec4 Velocity;
void main() {
    int offset = int(gl_FragCoord.x) - int(Params.Paint.x);
    float x = Params.Paint.y;
    if (Params.Paint.z > 0.0 && abs(offset) == 1) x = offset < 0 ? 1.0 : 0.0;
    Color = vec4(vec3(x * Params.Paint.w), Params.Paint.w);
    Velocity = Params.Movement;
    gl_FragDepth = offset == 1 ? Params.DepthPair.y : Params.DepthPair.x;
}
)";
};

struct FSourceTraits
{
    static constexpr std::string_view Name = "Test.Pattern";
    static constexpr bool Required = true;
    static constexpr int Order = 0;
    static constexpr FRenderRequirements Requirements{.ShaderCompiler = true, .MinColorAttachments = 2};
    using FProduces = std::tuple<FSceneColor, FSceneDepth>;
};

struct FSource final : TRenderFeatureBase<FSourceTraits>
{
    enum class EError { None, Stale, Duplicate, Missing, InvalidVelocity, Mismatch, NoDepth };
    Temporal::FHistory A, B;
    Temporal::FHistory* Main = &A;
    Temporal::FHistory* Capture{};
    FShaderFloat2 CaptureJitter{};
    FUIDrawSnapshot Overlay;
    Temporal::FCamera Camera{.ViewProjection = Identity, .HistoryWeight = .5f, .MotionFalloff = 0};
    float Center = .25f, Other = .75f, Depth = .5f, Alpha = 1;
    bool Vary = true, Motion = false, Reverse = true, SplitDepth = false;
    bool CheckReservation = false;
    FShaderFloat4 Velocity{};
    EError Error{};
    unsigned Resizes = 0;
    TCompiledShader<FPattern> Program;
    TGraphicsPipeline<FPattern> Pipeline;
    FTemporalProjection Last{};

    bool OnAttach(const FRenderContext& Ctx) override
    {
        std::string Log;
        Program = Ctx.ShaderCompiler->Compile<FPattern>(Log);
        if (!Program || !A.Initialize(*Ctx.RHI, Ctx.CurrentExtent)) return false;
        try
        {
            if (B.Initialize(*Ctx.RHI, Ctx.CurrentExtent)) return true;
        }
        catch (...)
        {
            A.Shutdown();
            throw;
        }
        A.Shutdown();
        return false;
    }
    void OnResize(const FRenderContext&, FRHIExtent2D Size) override
    {
        if (!A.Resize(Size) || !B.Resize(Size)) throw std::runtime_error("Temporal resize");
        ++Resizes;
    }
    void OnDetach(const FRenderContext&) noexcept override
    {
        A.Shutdown();
        B.Shutdown();
        Pipeline = {};
    }
    void OnDeviceFault() noexcept override
    {
        A.DeviceFault();
        B.DeviceFault();
        Pipeline = {};
    }

    bool Pattern(const FRenderFrameContext& Ctx, FRenderViewResources& View, float Value)
    {
        if (!Pipeline.IsValid())
        {
            FRHIGraphicsPipelineState State{};
            State.CullMode = ERHICullMode::None;
            State.bDepthTest = State.bDepthWrite = true;
            State.DepthCompareOp = ERHICompareOp::Always;
            State.DebugName = "Test.Pattern";
            Pipeline = Ctx.Pipelines.PrepareGraphicsPipeline(Program, State);
            if (!Pipeline.IsValid()) return false;
        }
        const auto Size = Ctx.TargetExtent;
        using U = ERHITextureUsage;
        const auto Make = [&](std::string_view Name) {
            return Ctx.Builder.CreateTransientTexture({Size.Width, Size.Height, 1, ERHIFormat::R16G16B16A16_SFloat,
                U::ColorAttachment | U::Sampled, Name});
        };
        View.SceneColor = {Make("Pattern.Color"), Alpha < 1 ? ERenderAlpha::Premultiplied : ERenderAlpha::Opaque};
        View.SceneDepth = {Ctx.Builder.CreateTransientTexture({Size.Width, Size.Height, 1, ERHIFormat::D32_SFloat,
            U::DepthStencilAttachment | U::Sampled, "Pattern.Depth"}), Reverse};
        const auto Movement = Make("Pattern.Movement");
        if (Motion) View.Velocity.Texture = Movement;
        FPattern::FParameters P{};
        P.Paint = {float(Size.Width / 2), Value, Vary ? 1.f : 0.f, Alpha};
        P.Movement = Velocity;
        P.DepthPair = {Depth, SplitDepth ? .125f : Depth};
        P.RenderTargets[0] = {View.SceneColor.Texture, ERHILoadOp::DontCare, ERHIStoreOp::Store};
        P.RenderTargets[1] = {Movement, ERHILoadOp::DontCare, ERHIStoreOp::Store};
        P.RenderTargets.DepthStencil = {View.SceneDepth.Texture, ERHILoadOp::Clear, ERHIStoreOp::Store, Depth};
        return Ctx.Builder.AddPass("Test.Pattern", Pipeline, P, [](FGraphicsPassContext& Cmd) { Cmd.Draw(3); });
    }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        auto& Board = *Ctx.Blackboard;
        auto& Views = Board.Emplace<FRenderViews>();
        auto& Projections = Board.Emplace<FTemporalViews>();
        auto& Requests = Board.Emplace<Temporal::FRequests>();
        Board.Emplace<FUIDrawSnapshot>(Overlay);
        Board.RequireResult<Temporal::FResult>();
        if (!Main->Prepare(Ctx, Camera, Projections.Main) || !Pattern(Ctx, Views.Main, Center))
            return Ctx.RequestAbort();
        Requests.Main = Main;
        Last = Projections.Main;
        if (CheckReservation)
        {
            // No execution exists yet. Neither a second proposal for this
            // camera nor an unused proposal on B may advance the history.
            FTemporalProjection Unused{};
            if (Main->Poll() != ERDGSubmitStatus::Pending || Main->Prepare(Ctx, Camera, Unused)
                || !B.Prepare(Ctx, Camera, Unused)) return Ctx.RequestAbort();
        }
        if (Capture)
        {
            auto CaptureCamera = Camera;
            CaptureCamera.JitterPixels = CaptureJitter;
            if (!Capture->Prepare(Ctx, CaptureCamera, Projections.Captures.emplace_back())
                || !Pattern(Ctx, Views.Captures.emplace_back(), Other)) return Ctx.RequestAbort();
            Requests.Captures = {Capture};
        }
        switch (Error)
        {
        case EError::None: break;
        case EError::Stale: ++Projections.Main.GraphId; break;
        case EError::Duplicate:
            Projections.Captures = {Projections.Main};
            Views.Captures = {Views.Main};
            Requests.Captures = {Main};
            break;
        case EError::Missing: Requests.Main = nullptr; break;
        case EError::InvalidVelocity: Views.Main.Velocity.Texture = Views.Main.SceneColor.Texture; break;
        case EError::Mismatch: Requests.Captures = {nullptr}; break;
        case EError::NoDepth: Views.Main.SceneDepth.Texture = {}; break;
        }
    }
};

struct FFailureTraits
{
    static constexpr std::string_view Name = "Test.Failure";
    static constexpr bool Required = true;
    static constexpr int Order = 601;
    static constexpr FRenderRequirements Requirements{};
    using FConsumes = std::tuple<Temporal::FResult>;
};

struct FFailure final : TRenderFeatureBase<FFailureTraits>
{
    bool Cancel = false, FailRecording = false;
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        if (Cancel) return Ctx.RequestAbort();
        if (FailRecording && !Ctx.Builder.AddPass("Test.RecordingFailure",
            [](IRDGPassBuilder&) -> FRDGExecuteFn
            {
                return [](const FRDGPassContext&) { throw std::runtime_error("Expected recording failure"); };
            }, ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }
};

static_assert(FRenderer::SupportsPipeline<FSource, FTemporal, FFailure, FPost, FOverlay, FOutput>());
static_assert(!FRenderer::SupportsPipeline<FTemporal, FPost, FOutput>());
static_assert(!FRenderer::SupportsPipeline<FSource, FTemporal, FTemporal, FPost, FOutput>());

class FTemporalApp final : public FEngineBase
{
    FSource Source;
    FTemporal Resolve;
    FFailure Failure;
    FPost Post{{.ToneMapping = EToneMapping::Clamp}};
    FOverlay UI;
    FOutput Output;
    FRenderer Renderer;
    std::vector<std::byte> Bytes;

    bool Run(FRHIExtent2D RenderSize = {}, bool Read = true, FRenderBudgetPlan Budget = {})
    {
        const auto Graph = Renderer.RenderFrame(TaskSystem(), {.RenderExtent = RenderSize, .Budget = Budget});
        if (!Graph) return false;
        const auto& Board = Renderer.GetBlackboard();
        const auto* Result = Board.Find<Temporal::FResult>();
        if (Board.Contains<Temporal::FRequests>() || !Result || !Result->Main.Color.IsValid()
            || !Result->Main.Depth.IsValid() || Result->Main.HistoryUsed != Source.Last.HasHistory
            || Result->Main.VelocityUsed != (Source.Last.HasHistory && Source.Motion)
            || (Source.Capture && (Result->Captures.size() != 1 || !Result->Captures[0].Color.IsValid()
                || Result->Captures[0].Color == Result->Main.Color))) return false;
        if (!Renderer.WaitForSubmissions() || Source.Main->GetCommittedGraphId() != Graph.GraphId
            || Source.Main->Poll() != ERDGSubmitStatus::Accepted || Source.Main->GetCommittedGraphId() != Graph.GraphId
            || (Source.Capture && (Source.Capture->Poll() != ERDGSubmitStatus::Accepted
                || Source.Capture->GetCommittedGraphId() != Graph.GraphId))) return false;
        if (!Read) return true;
        std::uint32_t W{}, H{};
        return Renderer.GetRDG()->ReadbackRenderTarget("Output.Color", Graph.Slot, W, H, Bytes)
            && FRHIExtent2D{W,H} == Renderer.GetCurrentExtent() && Bytes.size() == std::size_t(W)*H*4;
    }

    bool Check(float Center, float Alpha = 1.f)
    {
        const auto Size = Renderer.GetCurrentExtent();
        const auto Pixel = 4 * (std::size_t(Size.Width) * (Size.Height / 2) + Size.Width / 2);
        for (std::size_t I = 0; I < 4; ++I)
        {
            const float Expected = I < 3 ? Center : Alpha;
            const auto Actual = std::to_integer<int>(Bytes[Pixel + I]);
            if (std::abs(float(Actual) - Expected * 255) > 2)
            {
                std::printf("pixel %zu expected %.4f actual %d/255\n", I, Expected, Actual);
                return false;
            }
        }
        return true;
    }

    bool Windowed = false;
    bool OnParseCommandLine(int Count, const char* const* Values) override
    {
        for (int I = 1; I < Count; ++I)
            if (std::string_view(Values[I]) == "--window") Windowed = true;
        return true;
    }

    int OnRun() override
    {
        if (Windowed) return WindowTest();
        const auto Result = Validate();
        if (Result) std::printf("Temporal failure %d: %s\n", Result, Renderer.GetLastError().data());
        Renderer.Shutdown();
        return Result;
    }

    int WindowTest()
    {
        auto Window = GetWindow();
        if (!Window) return 50;
        std::error_code Error;
        const auto Id = Window->CreateWindow({.Title="Maho Temporal", .Width=320, .Height=240}, Error);
        if (!Id)
        {
            std::printf("Temporal: desktop unavailable (%d)\n", Error.value());
            return 77;
        }
        // Release all surface leases before attempting to close the window.
        const auto ValidateWindow = [&]() -> int
        {
            const auto Pump = [&](auto Ready)
            {
                std::vector<HAL::FWindowEvent> Events;
                const auto End = std::chrono::steady_clock::now() + std::chrono::seconds(3);
                do
                {
                    if (!Window->PollEvents(Events, Error) || Error) return false;
                    if (Ready()) return true;
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                } while (std::chrono::steady_clock::now() < End);
                return false;
            };
            FRenderFrameworkDesc Desc;
            Desc.VSync = false;
            if (!Window->AcquireSurface(Id, Desc.Surface, Error)
                || !Pump([&] { return Desc.Surface.GetState().CanPresent(); })) return 51;

            TOutputRenderFeature<FPresentOutputTraits> Present;
            TRenderFramework<FWindowPolicy> Host;
            if (!Host.AssemblePipeline(Source, Resolve, Post, UI, Present)
                || !Host.Initialize(WorkerPool(), std::move(Desc)))
            {
                std::printf("Temporal: window attach failed: %s\n", Host.GetLastError().data());
                return 52;
            }
            Source.Overlay = Triangle(std::byte{255});
            std::uint64_t Frame = 0;
            const auto Draw = [&](FRHIExtent2D Scene, FRHIExtent2D Display, bool HasHistory)
            {
                TaskSystem().Advance(++Frame);
                const auto G = Host.RenderFrame(TaskSystem(), {.RenderExtent = Scene});
                if (!G)
                {
                    std::printf("Temporal: window recording failed: %s\n", Host.GetLastError().data());
                    return false;
                }
                if (!Host.WaitForSubmissions() || Source.A.Poll() != ERDGSubmitStatus::Accepted) return false;
                const auto Swapchain = Host.GetRHI()->GetSwapchainInfo();
                return G.GetSubmitResult().Presentation == ERHIPresentationResult::Presented
                    && Source.Last.HasHistory == HasHistory && UI.GetLastFrameStats().DrawCalls == 1
                    && Host.GetCurrentExtent() == Display && Source.A.GetDisplayExtent() == Display
                    && LogicalViewExtent(Swapchain.Extent, Swapchain.Transform) == Display;
            };

            const auto Initial = Host.GetCurrentExtent();
            if (!Draw({160,120}, Initial, false) || !Draw({224,168}, Initial, true)
                || !Draw({}, Initial, true) || Source.Resizes != 0) return 53;
            if (!Window->SetSize(Id, 400, 300, Error)
                || !Pump([&] {
                    const auto M = Window->GetMainWindow().Metrics;
                    return M.Width == 400 && M.Height == 300 && M.PixelWidth > 0 && M.PixelHeight > 0;
                })) return 54;
            const auto Metrics = Window->GetMainWindow().Metrics;
            const FRHIExtent2D Next{std::uint32_t(Metrics.PixelWidth), std::uint32_t(Metrics.PixelHeight)};
            if (Next == Initial || !Host.NotifyResize(Next) || !Draw({200,150}, Next, false)
                || !Draw({300,225}, Next, true) || Source.Resizes != 1) return 55;
            const auto Counters = Host.GetRHI()->GetCounters();
            if (Counters.ValidationErrors || Counters.ValidationWarnings) return 56;
            std::printf("Temporal presented 5 graphs, %ux%u -> %ux%u, %u resize\n",
                        Initial.Width, Initial.Height, Next.Width, Next.Height, Source.Resizes);
            return 0;
        };
        const auto Status = ValidateWindow();
        if (!Window->DestroyWindow(Id, Error) || Error) return 57;
        if (Status) std::printf("Temporal: window test failed (%d)\n", Status);
        return Status;
    }

    int Validate()
    {
        if (!Renderer.AssemblePipeline(Source, Resolve, Failure, Post, UI, Output)
            || !Renderer.Initialize(WorkerPool(), {.InitialExtent = Extent})) return 1;
        TaskSystem().Advance(1);
        Source.CheckReservation = true;
        if (!Run() || Source.Last.HasHistory || !Check(.25f)
            || Source.B.Poll() != ERDGSubmitStatus::Invalid || Source.B.GetCommittedGraphId()) return 2;
        Source.CheckReservation = false;
        Source.Center = .75f;
        if (!Run() || !Source.Last.HasHistory || !Check(.5f)) return 3;
        // Two graphs in one application frame. An unjittered translation
        // of one pixel to the right must sample the old left neighbor.
        auto& C = Source.Camera;
        C.ViewProjection[12] = .125f;
        Source.Center = .25f;
        if (!Run() || !Check(.625f) || Source.Last.PreviousViewProjection != Identity) return 4;

        // Dynamic geometry replaces camera reprojection, including the
        // old Z of a moving object. A stale surface or invalid sample rejects.
        Source.Motion = true;
        Source.Depth = .2f;
        Source.Velocity = {1.f/16, 0, .5f, 1};
        // The prior pan carried 0.125 into the right neighbor after clipping.
        if (!Run() || !Check(.1875f)) return 5;
        if (!Run() || !Check(.25f)) return 6;
        Source.Center = .4f;
        Source.Velocity = {0,0,.2f,-1};
        if (!Run() || !Check(.4f)) return 7;
        Source.Center = .2f;
        Source.Velocity = {};
        if (!Run() || !Check(.3f)) return 8;
        Source.Center = .6f;
        Source.Velocity = {1,0,.2f,1};
        if (!Run() || !Check(.6f)) return 9;
        Source.Center = .1f;
        Source.Velocity = {.5f/16,0,.2f,1};
        if (!Run() || !Check(.2f)) return 10;

        // Only one of the two bilinear taps survives the depth test.
        C.CameraCut = true;
        Source.SplitDepth = true;
        Source.Depth = .5f;
        Source.Center = .75f;
        if (!Run() || Source.Last.HasHistory || !Check(.75f)) return 11;
        C.CameraCut = false;
        Source.SplitDepth = false;
        Source.Center = .25f;
        Source.Velocity = {.5f/16,0,.5f,1};
        if (!Run() || !Check(.375f)) return 12;
        Source.Motion = false;
        Source.Depth = .85f;
        Source.Center = .75f;
        if (!Run() || !Check(.75f)) return 13;
        Source.Vary = false;
        Source.Center = .125f;
        if (!Run() || !Source.Last.HasHistory || !Check(.125f)) return 14;

        // Representation changes need an explicit cut. Old coverage is
        // rescaled to this frame's coverage without dragging its alpha.
        Source.Alpha = .5f;
        if (!Reject()) return 15;
        Source.Vary = true;
        Source.Center = .75f;
        C.CameraCut = true;
        if (!Run() || !Check(.375f,.5f)) return 16;
        C.CameraCut = false;
        Source.Alpha = Source.Center = .25f;
        if (!Run() || !Check(.125f,.25f)) return 17;
        Source.Reverse = false;
        if (!Reject()) return 18;
        Source.Reverse = true;
        Source.Alpha = 1;
        C.ViewProjection = Identity;
        C.CameraCut = true;
        Source.Capture = &Source.B;
        if (!Run() || !Check(.25f)) return 19;
        C.CameraCut = false;
        std::swap(Source.Main, Source.Capture);
        Source.Other = .25f;
        if (!Run() || !Check(.5f)) return 20;
        std::swap(Source.Main, Source.Capture);
        if (!Run() || !Check(.25f)) return 21;
        if (!HistoryBudget()) return 44;
        Source.Capture = nullptr;

        // Corrupt or incomplete proposals never become a history. This
        // includes a graph aborted after declaration and a worker exception.
        using E = FSource::EError;
        for (const auto Bad : {E::Stale, E::Duplicate, E::Missing, E::InvalidVelocity, E::Mismatch, E::NoDepth})
        {
            Source.Error = Bad;
            if (!Reject()) return 22;
        }
        Source.Error = E::None;
        C.ViewProjection = {};
        if (!Reject()) return 23;
        C.ViewProjection = Identity;
        C.ViewProjection[1] = std::numeric_limits<float>::infinity();
        if (!Reject()) return 24;
        C.ViewProjection = Identity;
        C.HistoryWeight = std::numeric_limits<float>::quiet_NaN();
        if (!Reject()) return 25;
        C.HistoryWeight = .5f;
        C.JitterPixels[0] = .75f;
        if (!Reject()) return 26;
        C.JitterPixels = {};
        Source.Center = .75f;
        Failure.Cancel = true;
        if (!Reject() || Source.A.Poll() != ERDGSubmitStatus::Invalid) return 27;
        Failure.Cancel = false;
        const auto Before = Source.A.GetCommittedGraphId();
        C.SourceId = 31;
        Failure.FailRecording = true;
        {
            const auto Failed = Renderer.RenderFrame(TaskSystem());
            if (!Failed) return 28;
            if (Renderer.WaitForSubmissions() || Source.A.Poll() != ERDGSubmitStatus::Failed
                || Source.A.GetCommittedGraphId() != Before) return 29;
        }
        Failure.FailRecording = false;
        C.SourceId = 0;
        if (!Run() || !Source.Last.HasHistory || !Check(.5f)) return 30;
        if (!Reject({8,0}) || !Reject({0,4}) || !Reject({UINT32_MAX,4})) return 31;

        // Jitter is expressed in scene pixels and unwarped before history
        // blending. The internal and display grids change independently.
        C.CameraCut = true;
        C.JitterPixels = {.25f,-.5f};
        Source.Center = .25f;
        if (!Run() || !Check(.1875f) || Source.Last.RasterViewProjection[12] != .03125f
            || Source.Last.RasterViewProjection[13] != -.125f) return 32;
        C.JitterPixels = {};
        if (!Run() || !Check(.25f)) return 33;
        C.CameraCut = false;
        Source.Overlay = Triangle(std::byte{255});
        if (!Run({8,4}) || !Check(.34375f) || !Source.Last.HasHistory
            || Renderer.GetCurrentExtent() != Extent || Source.Resizes != 0) return 34;
        constexpr auto Inside = 4 * (16 + 7);
        if (Bytes[Inside] != std::byte{255} || Bytes[Inside+1] != std::byte{}
            || Bytes[Inside+2] != std::byte{}) return 35;
        Source.Overlay.reset();
        if (!Run() || !Check(.296875f) || Source.Resizes != 0 || Bytes[Inside] != Bytes[Inside+1]) return 36;
        if (!Renderer.NotifyResize({17,11}) || !Run({13,9}) || Source.Last.HasHistory || Source.Resizes != 1
            || Source.A.GetDisplayExtent() != FRHIExtent2D{17,11}) return 37;
        if (!Run({1,1}) || Source.Resizes != 1 || !Check(.25f)) return 38;

        if (!Renderer.NotifyResize(Extent) || !Stability()) return 42;
        if (!RetryWithoutPolling()) return 45;
        return Benchmark();
    }

    bool RetryWithoutPolling()
    {
        // All three graphs share a single application frame. Do not touch
        // either history between attempts, including the cancellation.
        Source.Capture = &Source.B;
        Source.CaptureJitter = {-.375f, .25f};
        Source.Camera = {.ViewProjection = Identity, .CameraCut = true, .HistoryWeight = .5f, .MotionFalloff = 0};
        Source.Center = .25f;
        const auto Seed = Renderer.RenderFrame(TaskSystem());
        if (!Seed || !Renderer.WaitForSubmissions()) return false;
        Failure.Cancel = true;
        Source.Camera.SourceId = 8;
        Source.Camera.JitterPixels = {.25f,.125f};
        Source.Center = 0.f;
        if (Renderer.RenderFrame(TaskSystem())) return false;
        Failure.Cancel = false;
        Source.Camera.SourceId = 0;
        Source.Camera.CameraCut = false;
        Source.Camera.JitterPixels = {};
        Source.Center = .75f;
        if (!Run() || !Source.Last.HasHistory || Source.Last.PreviousGraphId != Seed.GraphId
            || Source.Last.PreviousJitterUV != FShaderFloat2{}
            || !Check(.5f)) return false;
        // Camera B moves to the main slot. It retains its own accepted raster phase.
        std::swap(Source.Main, Source.Capture);
        Source.CaptureJitter = {};
        if (!Run() || !Source.Last.HasHistory || Source.Last.PreviousJitterUV !=
            FShaderFloat2{-.375f/Extent.Width,.25f/Extent.Height}) return false;
        std::swap(Source.Main, Source.Capture);
        Source.Capture = nullptr;
        return true;
    }

    bool Reject(FRHIExtent2D Size = {}, FRenderBudgetPlan Budget = {})
    {
        const auto Before = Source.Main->GetCommittedGraphId();
        if (Renderer.RenderFrame(TaskSystem(), {.RenderExtent = Size, .Budget = Budget})) return false;
        return Before == Source.Main->GetCommittedGraphId();
    }

    bool HistoryBudget()
    {
        constexpr auto PagePair = Temporal::FHistory::RequiredBytes(Extent);
        constexpr auto Pixels = std::uint64_t{Extent.Width} * Extent.Height;
        static_assert(PagePair == 24 * Pixels);
        static_assert(!Temporal::FHistory::RequiredBytes({0, 1}));
        static_assert(!Temporal::FHistory::RequiredBytes({UINT32_MAX, UINT32_MAX}));
        FRenderAllocation Limit{.Feature = &Resolve, .WorkItems = 0, .Bytes = 2 * PagePair - 1};
        const FRenderBudgetPlan Plan{.Allocations = {&Limit, 1}};
        const auto BeforeCapture = Source.Capture->GetCommittedGraphId();
        auto& Id = Source.Camera.SourceId;
        // The capture exceeds the hard limit after the main view has been
        // declared. Neither its image nor the attempted new source can commit.
        Id = 17;
        Source.Center = .75f;
        if (!Reject({}, Plan) || !Limit.Usage.Rejected || Source.Last.HasHistory
            || Source.Capture->GetCommittedGraphId() != BeforeCapture) return false;
        Limit.Bytes = 2 * PagePair;
        Id = 0;
        if (!Run({}, true, Plan) || !Source.Last.HasHistory || !Check(.5f) || Limit.Usage.Rejected
            || !Limit.Usage.OverTarget || Limit.Usage.Charged != 2 * Pixels
            || Limit.Usage.Bytes != 2 * PagePair) return false;

        // Same matrix, depth, and dimensions. Reassigning a camera slot must
        // still seed the new source and only that source can reuse the seed.
        Id = 17;
        Limit.WorkItems = 2 * Pixels;
        if (!Run({}, true, Plan) || Source.Last.HasHistory || !Check(.75f)
            || Limit.Usage.OverTarget) return false;
        Source.Center = .25f;
        if (!Run() || !Source.Last.HasHistory || !Check(.5f)) return false;
        Id = 0;
        return Run() && !Source.Last.HasHistory && Check(.25f);
    }

    // A subpixel edge toggles one pixel's coverage as the sample moves.
    // Compare the same jitter sequence with and without temporal feedback.
    bool Stability()
    {
        auto& C = Source.Camera;
        std::array<int, 2> Variation{};
        for (std::size_t Mode = 0; Mode < Variation.size(); ++Mode)
        {
            C.HistoryWeight = Mode == 0 ? 0.f : .9f;
            int Previous = 0;
            for (unsigned I = 0; I < 32; ++I)
            {
                C.CameraCut = I == 0;
                C.JitterPixels = Temporal::Jitter(I);
                Source.Center = C.JitterPixels[0] >= 0.f ? 1.f : 0.f;
                if (!Run()) return false;
                const auto Current = std::to_integer<int>(Bytes[4 * (16 * 4 + 8)]);
                if (I > 4) Variation[Mode] += std::abs(Current - Previous);
                Previous = Current;
            }
        }
        std::printf("Temporal edge accumulated delta raw=%d filtered=%d (27 pairs, 8 bit)\n",
                    Variation[0], Variation[1]);
        return Variation[0] > 0 && Variation[1] * 4 < Variation[0];
    }

    int Benchmark()
    {
        if (!Renderer.NotifyResize({1920,1080})) return 39;
        const auto BeginResizes = Source.Resizes;
        Source.Motion = true;
        Source.Velocity = {};
        std::vector<double> CPU, GPU;
        std::uint64_t LastTimed = 0;
        std::uint64_t Created = 0, Destroyed = 0;
        for (unsigned I = 0; I < 96; ++I)
        {
            TaskSystem().Advance(I+2);
            Source.Camera.JitterPixels = Temporal::Jitter(I);
            const auto SceneSize = I % 3 == 0 ? FRHIExtent2D{960,540} : FRHIExtent2D{1440,810};
            const auto T = std::chrono::steady_clock::now();
            if (!Run(SceneSize, false) || Source.Resizes != BeginResizes
                || Source.Last.HasHistory != (I != 0)) return 40;
            if (I < 32) continue;
            CPU.push_back(std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now() - T).count());
            const auto Activity = Renderer.GetLastCompileStats().Transient;
            Created += Activity.TextureCreates;
            Destroyed += Activity.TextureDestroys;
            for (const auto& Timing : Renderer.GetLastGpuTimings())
            {
                if (Timing.PassName == "Temporal.Motion" && Timing.GraphId > LastTimed)
                {
                    LastTimed = Timing.GraphId;
                    GPU.push_back(Timing.DurationMs);
                }
            }
        }
        std::ranges::sort(CPU);
        std::ranges::sort(GPU);
        std::printf("Temporal 1080p 50/75%% CPU submit median=%.3f p95=%.3f ms (%zu graphs), "
                    "transient texture creates=%llu destroys=%llu, resize callbacks=%u\n",
                    CPU[CPU.size()/2], CPU[CPU.size()*95/100], CPU.size(),
                    static_cast<unsigned long long>(Created), static_cast<unsigned long long>(Destroyed),
                    Source.Resizes - BeginResizes);
        if (!GPU.empty()) std::printf("Temporal.Motion GPU median=%.3f p95=%.3f ms (%zu timestamps)\n",
            GPU[GPU.size()/2], GPU[GPU.size()*95/100], GPU.size());
        const auto Counters = Renderer.GetRHI()->GetCounters();
        if (Counters.ValidationErrors || Counters.ValidationWarnings) return 41;
        if (Created || Destroyed) return 43;
        return 0;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FTemporalApp)
