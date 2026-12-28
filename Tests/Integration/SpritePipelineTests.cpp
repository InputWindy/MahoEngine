// Copyright (c) 2026 Maho Engine contributors.
// Headless, real material instances, shader compilation, RDG and GPU readback.
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>
#include <RenderFramework/RenderFramework.h>
#include <OutputRenderFeature/OutputRenderFeature.h>
#include <PostProcessRenderFeature/PostProcessRenderFeature.h>
#include <SpriteRenderFeature/SpriteRenderFeature.h>
#include <SpriteRenderFeature/SpriteCSM.h>
#include <ShadowRenderFeature/CSM.h>
#include <UIRenderFeature/UIRenderFeature.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <numbers>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Sprite;
using FCanvas = TSpriteRenderFeature<TCanvasTraits<FSceneColor>>;
using FDisplayCanvas = TSpriteRenderFeature<TCanvasTraits<FDisplayColor>>;
using FOverlay = TSpriteRenderFeature<FSceneOverlayTraits>;
using FLight = TPostProcessRenderFeature<FLightweightPostProcessTraits>;
using FMobile = TPostProcessRenderFeature<FMobilePostProcessTraits>;
using FDesktop = TPostProcessRenderFeature<FDesktopPostProcessTraits>;
using FUI = TUIRenderFeature<FUIRenderTraits>;
using FOutput = TOutputRenderFeature<FOutputTraits>;
using FClock = std::chrono::steady_clock;
constexpr FRHIExtent2D Size{32, 16};

#define REQUIRE(Expr) do { if (!(Expr)) throw std::runtime_error( \
    std::string("Sprite pipeline line ") + std::to_string(__LINE__) + " failed " #Expr); } while (false)

struct FPacket
{
    std::span<const FSprite> Sprites;
    FRHIClearColor Clear{0, .25f, 0, 1};
    FUIDrawSnapshot UI;
    bool EmitBackdrop = false;
    std::uint32_t VisibilityMask = ~0u;
    bool bCapture = false;
};

struct FBackdropTraits
{
    static constexpr std::string_view Name = "Test.Backdrop";
    static constexpr int Order = 0;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements{};
    using FProduces = std::tuple<FSceneColor>;
};

struct FBackdrop final : TRenderFeatureBase<FBackdropTraits>
{
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        if (Ctx.UserFrameData) Write(Ctx, *static_cast<const FPacket*>(Ctx.UserFrameData));
    }
    static void Write(const FRenderFrameContext& Ctx, const FPacket& Packet)
    {
        if (!Packet.EmitBackdrop) return;

        const auto H = Ctx.Builder.CreateTransientTexture({Size.Width, Size.Height, 1,
            ERHIFormat::R16G16B16A16_SFloat, ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled,
            "Test.Background"});
        FRDGRenderTargetBindingSlots Targets{};
        Targets[0] = {H, ERHILoadOp::Clear, ERHIStoreOp::Store, Packet.Clear};
        if (!Ctx.Builder.AddPass("Test.Background", Targets,
            [](IRDGPassBuilder&, const FRHIRenderTargetLayout&) -> FRDGExecuteFn
            { return [](const FRDGPassContext&) {}; })) return Ctx.RequestAbort();
        auto& Views = Ctx.Blackboard->Emplace<FRenderViews>();
        Views.Main.SceneColor = {H, ERenderAlpha::Opaque};
        Views.Captures.emplace_back().SceneColor = Views.Main.SceneColor;
    }
};

template<class TSprite>
struct TPolicy : TExtendRenderPolicy<TRenderTraits<ERenderProfile::Canvas2D>, RenderPolicyMixins::THeadlessSurface>
{
    static constexpr bool bHasInlineFrameHooks = true;
    static void OnBeforeRecordInline(const FRenderFrameContext& Ctx)
    {
        if (!Ctx.UserFrameData) return;
        const auto& Packet = *static_cast<const FPacket*>(Ctx.UserFrameData);
        using FInput = typename TSprite::FInput;
        if constexpr (std::same_as<TSprite, FOverlay>)
            Ctx.Blackboard->Emplace<FInput>(FInput{Packet.Sprites, Packet.VisibilityMask, Packet.bCapture});
        else
            Ctx.Blackboard->Emplace<FInput>(FInput{Packet.Sprites, Packet.Clear, Packet.VisibilityMask, Packet.bCapture});
        if (Packet.UI) Ctx.Blackboard->Emplace<FUIDrawSnapshot>(Packet.UI);
        if constexpr (!std::same_as<TSprite, FOverlay>) FBackdrop::Write(Ctx, Packet);
    }
};

template<class TSprite>
using TRenderer = TRenderFramework<ERenderProfile::Canvas2D, TPolicy<TSprite>>;

static_assert(TRenderer<FCanvas>::SupportsPipeline<FCanvas, FLight, FUI, FOutput>());
using FUICanvas = TUIRenderFeature<FUICanvasTraits>;
static_assert(TRenderer<FCanvas>::SupportsPipeline<FUICanvas, FOutput>());
static_assert(TRenderer<FCanvas>::SupportsPipeline<FDisplayCanvas, FUI, FOutput>());
static_assert(!TRenderer<FCanvas>::SupportsPipeline<FDisplayCanvas, FLight, FOutput>());
static_assert(!TRenderer<FCanvas>::SupportsPipeline<FCanvas, FUICanvas, FLight, FOutput>());
static_assert(!TRenderer<FCanvas>::SupportsPipeline<FCanvas, FUI, FOutput>());
static_assert(!TRenderer<FCanvas>::SupportsPipeline<FOverlay, FLight, FOutput>());
static_assert(!TRenderer<FCanvas>::SupportsPipeline<FUI, FOutput>());
static_assert(!TRenderer<FCanvas>::SupportsPipeline<FCanvas, FLight, FDesktop, FOutput>());
static_assert(!TRenderer<FCanvas>::SupportsPipeline<FCanvas, FLight, FOutput, FOutput>());
static_assert(!TRenderFramework<ERenderProfile::HeadlessCompute>::SupportsPipeline<FCanvas>());
static_assert(!std::same_as<FCanvas::FInput, FDisplayCanvas::FInput>);
static_assert(!std::same_as<FCanvas::FInput, FOverlay::FInput>);
static_assert(!std::same_as<FMobilePostProcessTraits::Backend, FLightweightPostProcessTraits::Backend>);
static_assert(FMobilePostProcessTraits::Requirements.MinPushConstantBytes == 8);
static_assert(FLightweightPostProcessTraits::Requirements.MinPushConstantBytes == 4);

FUIDrawSnapshot MakeUI()
{
    auto Atlas = std::make_shared<FUIDrawAtlas>();
    Atlas->Width = Atlas->Height = 1;
    Atlas->Revision = 1;
    Atlas->RGBA = {std::byte{}, std::byte{}, std::byte{255}, std::byte{255}};
    auto P = std::make_shared<FUIDrawPacket>();
    P->Width = static_cast<float>(Size.Width);
    P->Height = static_cast<float>(Size.Height);
    P->Revision = 7;
    P->Vertices = {{0, 0, 0, 0, 0xffffffffu}, {6, 0, 0, 0, 0xffffffffu}, {0, 6, 0, 0, 0xffffffffu}};
    P->Indices = {0, 1, 2};
    P->Commands.push_back({0, 3, 0, 0, 6, 6});
    P->Atlases.push_back(std::move(Atlas));
    return P;
}

void WaitForProgram(IMaterialService& Materials, FMaterialInstanceHandle Instance)
{
    const auto Limit = FClock::now() + std::chrono::seconds(20);
    FMaterialCompileDiagnostic Diagnostic;
    for (;;)
    {
        const auto State = Materials.GetPermutationState(Instance, FactoryName, PassName, &Diagnostic);
        if (State == EMaterialPermutationState::Ready) return;
        if (State == EMaterialPermutationState::Failed)
            throw std::runtime_error(Diagnostic.Section + ":" + std::to_string(Diagnostic.Line)
                + " " + Diagnostic.Message);
        REQUIRE(State == EMaterialPermutationState::Pending && FClock::now() < Limit);
        Materials.PumpAsyncCompilations();
        std::this_thread::yield();
    }
}

FMaterialInstanceHandle Populate(FBatchBackend& Batch, IMaterialService& Materials)
{
    constexpr std::array<std::uint8_t, 4> White{255, 255, 255, 255};
    REQUIRE(Batch.AddAtlas({1, 1}, std::as_bytes(std::span(White))) == 0u);
    const auto Tint = Batch.CreateInstance({1, 0, 0, .5f});
    REQUIRE(Tint.IsValid());
    WaitForProgram(Materials, Tint);
    return Tint;
}

struct FImage
{
    std::vector<std::byte> Data;
    template<class TRenderer, class TPacket>
    FImage(TRenderer& Renderer, FTaskSystem& Tasks, const TPacket& Packet, FRHIExtent2D Internal = {})
    {
        const auto Result = Renderer.RenderFrame(Tasks, {.RenderExtent = Internal, .UserFrameData = &Packet});
        REQUIRE(Result);
        Tasks.Wait(Result.Task);
        REQUIRE(Result.GetStatus() == ERDGSubmitStatus::Accepted);
        std::uint32_t W = 0, H = 0;
        REQUIRE(Renderer.GetRDG()->ReadbackRenderTarget("Output.Color", Result.Slot, W, H, Data));
        REQUIRE(W == Size.Width && H == Size.Height && Data.size() == W * H * 4);
    }
    void Check(std::uint32_t X, std::uint32_t Y, std::array<int, 4> Expected) const
    {
        for (std::size_t C = 0; C < 4; ++C)
        {
            const int Actual = std::to_integer<int>(Data[(Y * Size.Width + X) * 4 + C]);
            if (std::abs(Actual - Expected[C]) > 2)
            {
                std::fprintf(stderr, "Sprite (%u,%u) channel=%zu actual=%d expected=%d\n", X, Y, C, Actual, Expected[C]);
                throw std::runtime_error("GPU readback mismatch");
            }
        }
    }
};

void Measure(TRenderer<FCanvas>& Renderer, FCanvas& Canvas, FTaskSystem& Tasks, FMaterialInstanceHandle Tint)
{
    constexpr std::size_t Count = 8192, Visible = 1024, Warmup = 8, Samples = 48;
    std::vector<FSprite> Sprites;
    Sprites.reserve(Count);
    for (std::size_t I = 0; I < Count; ++I)
    {
        const float X = I < Visible ? static_cast<float>(I % Size.Width) : -2.f;
        Sprites.push_back({Tint, {X, static_cast<float>((I / Size.Width) % Size.Height), 1, 1}});
    }
    FPacket P{Sprites};
    std::array<double, Samples> Times{};
    for (std::size_t I = 0; I < Warmup + Samples; ++I)
    {
        Tasks.Advance(Tasks.Frame() + 1);
        const auto Start = FClock::now();
        const auto G = Renderer.RenderFrame(Tasks, {.UserFrameData = &P});
        const auto End = FClock::now();
        REQUIRE(G);
        Tasks.Wait(G.Task);
        REQUIRE(G.GetStatus() == ERDGSubmitStatus::Accepted);
        const auto Stats = Canvas.GetBackend().GetStats();
        REQUIRE(Stats.Draws == 1 && Stats.Visible == Visible && Stats.Culled == Count - Visible);
        if (I >= Warmup) Times[I - Warmup] = std::chrono::duration<double, std::micro>(End - Start).count();
    }
    std::sort(Times.begin(), Times.end());
    std::printf("Sprite batch candidates=%zu visible=%zu draws=1 samples=%zu render_cpu_us_p50=%.2f p95=%.2f\n",
        Count, Visible, Samples, Times[Samples / 2], Times[Samples * 95 / 100]);
    // Vary visible counts inside one capacity class. The transient vertex
    // buffer must remain reusable even with a different initialized prefix.
    for (std::size_t Drop = 1; Drop < 128; Drop += 7)
    {
        Tasks.Advance(Tasks.Frame() + 1);
        for (std::size_t I = 0; I < Drop; ++I)
            Sprites[I].Intent.Set(Gameplay::ERenderParticipation::MainView,false);
        const auto G = Renderer.RenderFrame(Tasks, {.UserFrameData = &P});
        REQUIRE(G);
        Tasks.Wait(G.Task);
        REQUIRE(G.GetStatus() == ERDGSubmitStatus::Accepted);
        const auto& Stats = Renderer.GetLastCompileStats();
        REQUIRE(Canvas.GetBackend().GetStats().Visible == Visible - Drop);
        REQUIRE(Canvas.GetBackend().GetStats().Draws == 1);
        REQUIRE(!Stats.Transient.BufferCreates && !Stats.Transient.TextureCreates);
    }
    // Capture uses the same source without dropping main-view exclusions.
    P.bCapture = true;
    const FImage Image(Renderer, Tasks, P);
    Image.Check(0, 0, {191, 16, 0, 255});
    Image.Check(Size.Width-1, Size.Height-1, {191, 16, 0, 255});
}

using FCascade = Shadow::TCSMTraits<1, 64>;
using FShadow = FPlaneCSMTraits::FShadowPipeline::TProducer<FCascade>;
using FPlaneCanvas = TSpriteRenderFeature<FPlaneCSMTraits>;

struct FShadowFrame
{
    FPlaneRequest Layer;
    bool bEmit = true;
    float Strength = 1;
};

struct FShadowPolicy : TPolicy<FPlaneCanvas>
{
    static void OnBeforeRecordInline(const FRenderFrameContext& Ctx)
    {
        if (!Ctx.UserFrameData) return;
        const auto& Frame = *static_cast<const FShadowFrame*>(Ctx.UserFrameData);
        Ctx.Blackboard->Emplace<FPlaneRequest>(Frame.Layer);
        if (Frame.bEmit) EmitShadow(Ctx, Frame.Strength);
    }

    static void EmitShadow(const FRenderFrameContext& Ctx, float Strength)
    {
        // A live caster covers the left half of an orthographic receiver.
        static constexpr std::array<Shadow::FCascadeVertex, 4> Vertices{{
            {{-1, -1, .2f}}, {{0, -1, .2f}}, {{0, 1, .2f}}, {{-1, 1, .2f}}
        }};
        static constexpr std::array<std::uint32_t, 6> Indices{0, 1, 2, 0, 2, 3};
        static constexpr std::array Draws{Shadow::FCascadeDraw{0, 6}};
        static constexpr std::array<FShaderMatrix4, 1> Matrices{{
            {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}
        }};
        const auto Upload = [&](const auto& Data, ERHIBufferUsage Usage, const char* Name)
        {
            const auto Bytes = std::as_bytes(std::span(Data));
            return Ctx.Builder.CreateTransientBuffer({Bytes.size(), Usage, ERHIMemoryUsage::CpuToGpu, Name}, Bytes);
        };
        Shadow::FCascadeGeometry Geometry{};
        Geometry.Vertices = Upload(Vertices, ERHIBufferUsage::Vertex, "Sprite.CasterVertices");
        Geometry.Indices = Upload(Indices, ERHIBufferUsage::Index, "Sprite.CasterIndices");
        Geometry.Draws = Draws;
        Shadow::FCSMRequest Request{};
        Request.Cascades.WorldToClip = Matrices;
        Request.Cascades.NormalOffset = Request.Cascades.OffsetPerLevel = 0;
        Request.Cascades.Strength = Strength;
        Request.Geometry = Ctx.Builder.AllocObject<Shadow::FCascadeGeometry>(Geometry);
        if (!Request.Geometry) return Ctx.RequestAbort();
        const auto* Bound = Ctx.Builder.AllocObject<Shadow::FCSMRequest>(Request);
        if (!Bound) return Ctx.RequestAbort();
        Ctx.Blackboard->Emplace<Shadow::TShadowRequests<FCascade>>().Main = Bound;
    }
};

struct FPrograms
{
    static constexpr std::array<std::string_view,2> Programs{
        R"glsl(
            surf.BaseColor *= custom0.rgb;
            ao = custom0.a;
            surf.Emissive = custom1.rgb;
        )glsl",
        R"glsl(
            surf.BaseColor = vec3(mp.WorldPos.x > 8.0 ? 0.25 : 0.75, uv.x, abs(dx.x)*4.0);
        )glsl"};
};

struct FInvalidPrograms
{
    static constexpr std::array<std::string_view,1> Programs{"surf.Metallic = 0.5;"};
};

struct FCompilerError
{
    static constexpr std::array<std::string_view,2> Programs{
        "surf.BaseColor *= custom0.rgb;",
        "surf.BaseColor = invalidSpriteExpression;"};
};

template<class TSprite, bool Shadowed>
struct TProgramPolicy : TPolicy<TSprite>
{
    static void OnBeforeRecordInline(const FRenderFrameContext& Ctx)
    {
        using FInput = typename TSprite::FInput;
        if (!Ctx.UserFrameData) return;
        Ctx.Blackboard->Emplace<FInput>(*static_cast<const FInput*>(Ctx.UserFrameData));
        if constexpr (Shadowed) FShadowPolicy::EmitShadow(Ctx, 1);
    }
};
static_assert(!std::same_as<TCanvasTraits<FSceneColor, FPrograms>::FInput, FCanvas::FInput>);
static_assert(!std::same_as<TPlaneCSMTraits<FPrograms>::FInput, FPlaneRequest>);

class FSpritePipelineTests final : public FEngineBase
{
    template<class TSprite, class TPost>
    void Run()
    {
        TSprite Canvas;
        TPost Post;
        FUI UI;
        FOutput Output;
        FBackdrop Backdrop;
        TRenderer<TSprite> Renderer;
        // Deliberately register in reverse. Declaration order belongs to Traits.
        if constexpr (std::same_as<TSprite, FDisplayCanvas>)
            REQUIRE(Renderer.AssemblePipeline(Output, UI, Canvas));
        else if constexpr (std::same_as<TSprite, FOverlay>)
            REQUIRE(Renderer.AssemblePipeline(Output, UI, Post, Canvas, Backdrop));
        else
            REQUIRE(Renderer.AssemblePipeline(Output, UI, Post, Canvas));
        FRenderFrameworkDesc Desc;
        Desc.InitialExtent = Size;
        Desc.DebugName = "SpritePipeline";
        if (!Renderer.Initialize(WorkerPool(), std::move(Desc)))
            throw std::runtime_error(std::string(Renderer.GetLastError()));
        constexpr auto Stages = std::same_as<TSprite, FDisplayCanvas> ? 3u
            : std::same_as<TSprite, FOverlay> ? 5u : 4u;
        REQUIRE(Renderer.GetActiveFeatureCount() == Stages);
        REQUIRE(!Renderer.DetachExternalFeature(&Canvas));
        auto& Tasks = TaskSystem();
        Tasks.Advance(Tasks.Frame() + 1);
        auto& Batch = Canvas.GetBackend();
        const auto Tint = Populate(Batch, *Renderer.GetMaterial());
        std::array<FSprite, 4> Sprites{{
            {Tint, {8, 4, 12, 8}}, {Tint, {-32, 0, 1, 1}}, {Tint, {12, 4, 12, 8}},
            {Tint, {-6, 0, 2, 16}, {0, 0, 1, 1}, std::numbers::pi_v<float> * .5f}
        }};
        FPacket P{Sprites};
        P.UI = MakeUI();
        REQUIRE(!Renderer.RenderFrame(Tasks)); // No typed request.
        const auto Rejected = [&]
        {
            REQUIRE(!Renderer.RenderFrame(Tasks, {.UserFrameData = &P}));
            REQUIRE(!Renderer.GetBlackboard().template Contains<typename TSprite::FInput>());
        };
        if constexpr (std::same_as<TSprite, FOverlay>)
        {
            Rejected(); // No scene to load.
            P.EmitBackdrop = true;
        }
        else
        {
            P.EmitBackdrop = true;
            Rejected(); // A second producer cannot replace the scene.
            P.EmitBackdrop = false;
        }
        Sprites[1].Radians = std::numeric_limits<float>::quiet_NaN();
        Rejected();
        Sprites[1].Radians = 0;
        Sprites[1].BaseAtlas = 9;
        Rejected();
        Sprites[1].BaseAtlas = 0;
        Sprites[1].Intent.Flags = 0x80000000u;
        Rejected();
        Sprites[1].Intent = {};

        std::array Grants{FRenderAllocation{.Feature=&Canvas,.WorkItems=2,.Bytes=1}};
        REQUIRE(!Renderer.RenderFrame(Tasks, {.UserFrameData=&P,.Budget={.Allocations=Grants}}));
        REQUIRE(Grants[0].Usage.Rejected);
        Grants[0].Bytes = UINT64_MAX;
        REQUIRE(Renderer.RenderFrame(Tasks, {.UserFrameData=&P,.Budget={.Allocations=Grants}}));
        REQUIRE(Grants[0].Usage.Charged==3 && Grants[0].Usage.OverTarget && Grants[0].Usage.Bytes>3*44);
        REQUIRE(Renderer.WaitForSubmissions());
        const FImage Image(Renderer, Tasks, P);
        REQUIRE(UI.GetLastFrameStats().DrawCalls == 1);
        Image.Check(1, 1, {0, 0, 255, 255});
        const auto Stats = Batch.GetStats();
        REQUIRE(Stats.Visible == 3 && Stats.Culled == 1 && Stats.Draws == 1);
        const auto* Views = Renderer.GetBlackboard().template Find<FRenderViews>();
        REQUIRE(!Renderer.GetBlackboard().template Contains<typename TSprite::FInput>());
        REQUIRE(Views && Views->Main.OutputColor.Texture.IsValid());
        REQUIRE(Views->Main.DisplayColor.Texture.IsValid());
        if constexpr (std::same_as<TSprite, FDisplayCanvas>)
        {
            REQUIRE(!Views->Main.SceneColor.Texture.IsValid());
            REQUIRE(Renderer.GetLastCompileStats().ExecutedPassCount == 3);
            const FImage Scaled(Renderer, Tasks, P, {16,8});
            REQUIRE(Scaled.Data == Image.Data);
        }
        else REQUIRE(Views->Main.SceneColor.Texture.IsValid());
        if constexpr (std::same_as<TSprite, FOverlay>)
        {
            REQUIRE(Views->Captures.size() == 1 && !Views->Captures.front().OutputColor.Texture.IsValid());
            REQUIRE(Views->Main.SceneColor.Alpha == ERenderAlpha::Opaque);
        }
        if constexpr (std::same_as<TPost, FMobile>)
        {
            Image.Check(1, 8, {85, 28, 0, 255});
            Image.Check(13, 8, {109, 15, 0, 255});
        }
        else
        {
            Image.Check(1, 8, {128, 32, 0, 255});
            Image.Check(13, 8, {191, 16, 0, 255});
        }
        using E = Gameplay::ERenderParticipation;
        Sprites[0].Intent.Set(E::Capture,false);
        Sprites[2].Intent.Set(E::MainView,false);
        Sprites[3].VisibilityMask = 2;
        P.VisibilityMask = 1;
        const int Red = std::same_as<TPost,FMobile> ? 85 : 128;
        const int Background = std::same_as<TPost,FMobile> ? 51 : 64;
        const int Green = std::same_as<TPost,FMobile> ? 28 : 32;
        const FImage Main(Renderer, Tasks, P);
        Main.Check(9, 8, {Red, Green, 0, 255});
        Main.Check(22, 8, {0, Background, 0, 255});
        Main.Check(1, 8, {0, Background, 0, 255});
        REQUIRE(Batch.GetStats().Visible == 1 && Batch.GetStats().Draws == 1);
        P.bCapture = true;
        const FImage Capture(Renderer, Tasks, P);
        Capture.Check(9, 8, {0, Background, 0, 255});
        Capture.Check(22, 8, {Red, Green, 0, 255});
        REQUIRE(Batch.GetStats().Visible == 1 && Batch.GetStats().Draws == 1);
        P.VisibilityMask = 0;
        const FImage Hidden(Renderer, Tasks, P);
        Hidden.Check(1, 1, {0, 0, 255, 255});
        Hidden.Check(22, 8, {0, Background, 0, 255});
        REQUIRE(Batch.GetStats().Draws == 0 && Batch.GetStats().Culled == 4);
        P.bCapture = false;
        P.VisibilityMask = ~0u;
        P.UI.reset();
        P.Sprites = {&Sprites[1], 1};
        const FImage Culled(Renderer, Tasks, P);
        REQUIRE(Batch.GetStats().Draws == 0 && Batch.GetStats().Culled == 1);
        Culled.Check(1, 1, {0, std::same_as<TPost, FMobile> ? 51 : 64, 0, 255});
        if constexpr (std::same_as<TSprite, FCanvas> && std::same_as<TPost, FLight>)
        {
            Measure(Renderer, Canvas, Tasks, Tint);
        }
        if constexpr (std::same_as<TSprite, FCanvas> && std::same_as<TPost, FMobile>)
        {
            P.Clear = {2, 1, .125f, .5f};
            FImage(Renderer, Tasks, P).Check(1, 1, {102, 85, 26, 128});
        }
        REQUIRE(Renderer.GetRHI()->GetCounters().ValidationErrors == 0);
        Renderer.Shutdown();
        REQUIRE(Batch.WasCleanupSuccessful());
    }

    void InvalidMobile()
    {
        FCanvas Canvas;
        FMobile Invalid({.ExposureEV = std::numeric_limits<float>::infinity()});
        FOutput Output;
        TRenderer<FCanvas> Renderer;
        REQUIRE(Renderer.AssemblePipeline(Canvas, Invalid, Output));
        FRenderFrameworkDesc Desc;
        Desc.InitialExtent = Size;
        Desc.DebugName = "SpriteInvalidMobile";
        REQUIRE(!Renderer.Initialize(WorkerPool(), std::move(Desc)));
        REQUIRE(Invalid.GetAttachError().find("exposure") != std::string_view::npos);
        REQUIRE(Canvas.GetBackend().WasCleanupSuccessful());
        Renderer.Shutdown();
    }

    void Shadowed()
    {
        FShadow ShadowFeature;
        FPlaneCanvas Canvas;
        FLight Post;
        FUI UI;
        FOutput Output;
        TRenderFramework<ERenderProfile::Canvas2D, FShadowPolicy> Renderer;
        REQUIRE(Renderer.AssemblePipeline(Output, UI, Post, Canvas, ShadowFeature));
        FRenderFrameworkDesc Desc;
        Desc.InitialExtent = Size;
        Desc.DebugName = "SpriteCSM";
        if (!Renderer.Initialize(WorkerPool(), std::move(Desc)))
            throw std::runtime_error(std::string(Renderer.GetLastError()));
        auto& Tasks = TaskSystem();
        Tasks.Advance(Tasks.Frame() + 1);
        auto& Batch = Canvas.GetBackend();
        constexpr std::array<std::uint8_t, 8> A{255, 0, 0, 128, 0, 255, 0, 0};
        constexpr std::array<std::uint8_t, 8> B{0, 0, 255, 128, 255, 255, 255, 0};
        REQUIRE(Batch.AddAtlas({1, 2}, std::as_bytes(std::span(A))) == 0u);
        REQUIRE(Batch.AddAtlas({1, 2}, std::as_bytes(std::span(B))) == 1u);
        const auto Instance = Batch.CreateInstance({1, 1, 1, 1}, .5f);
        REQUIRE(Instance.IsValid());
        auto& Materials = *Renderer.GetMaterial();
        WaitForProgram(Materials, Instance);
        const FSprite Sprite{Instance, {0, 0, 32, 16}, {0, 0, 1, 1}, 0, 0, 1};
        const FReceiverPlane Plane{{-1, -1, .7f}, {2.f/32, 0, 0}, {0, 2.f/16, 0}};
        FShadowFrame P{{{&Sprite, 1}, {0, .25f, 0, .5f}, Plane}};
        const auto Rejected = [&] { REQUIRE(!Renderer.RenderFrame(Tasks, {.UserFrameData = &P})); };
        P.bEmit = false;
        Rejected();
        P.bEmit = true;
        P.Layer.Plane.PixelY = Plane.PixelX;
        Rejected();
        P.Layer.Plane = Plane;
        P.Layer.Plane.Origin[0] = std::numeric_limits<float>::infinity();
        Rejected();
        P.Layer.Plane = Plane;
        const FImage Image(Renderer, Tasks, P);
        REQUIRE(Batch.GetStats().Draws == 1);
        REQUIRE(!Renderer.GetBlackboard().Contains<FPlaneRequest>());
        REQUIRE(!Renderer.GetBlackboard().Contains<Shadow::TShadowRequests<FCascade>>());
        REQUIRE(Renderer.GetLastCompileStats().ExecutedPassCount == 4);
        Image.Check(6, 3, {0, 32, 0, 191});
        Image.Check(24, 3, {64, 32, 64, 191});
        Image.Check(6, 12, {0, 64, 0, 128});
        // Both sprites overlap the shadowed half and share one atlas pair.
        // The second row ignores the shadow without changing its opacity.
        std::array Pair{Sprite,Sprite};
        Pair[0].Rect = {0,0,8,16};
        Pair[1].Rect = {8,0,24,16};
        Pair[1].Intent.Set(Gameplay::ERenderParticipation::ReceiveShadow,false);
        P.Layer.Sprites = Pair;
        const FImage Mixed(Renderer, Tasks, P);
        Mixed.Check(4, 3, {0, 32, 0, 191});
        Mixed.Check(10, 3, {64, 32, 64, 191});
        REQUIRE(Batch.GetStats().Visible == 2 && Batch.GetStats().Draws == 1);
        P.Layer.Sprites = {&Sprite,1};
        P.Strength = .5f;
        FImage(Renderer, Tasks, P).Check(6, 3, {32, 32, 32, 191});
        P.Strength = 0;
        FImage(Renderer, Tasks, P).Check(6, 3, {64, 32, 64, 191});
        REQUIRE(Renderer.GetRHI()->GetCounters().ValidationErrors == 0);
        Renderer.Shutdown();
        REQUIRE(Batch.WasCleanupSuccessful());
    }

    void UnsupportedSurface()
    {
        using FBad = TSpriteRenderFeature<TCanvasTraits<FSceneColor, FInvalidPrograms>>;
        FBad Sprite;
        FLight Post;
        FOutput Output;
        TRenderFramework<ERenderProfile::Canvas2D,TProgramPolicy<FBad,false>> Renderer;
        REQUIRE(Renderer.AssemblePipeline(Sprite, Post, Output));
        REQUIRE(!Renderer.Initialize(WorkerPool(), {.InitialExtent=Size}));
        REQUIRE(Sprite.GetBackend().WasCleanupSuccessful());
        REQUIRE(Sprite.GetBackend().GetAttachError().find("program 1") != std::string_view::npos);
    }

    void CompilerDiagnostic()
    {
        using FBad = TSpriteRenderFeature<TCanvasTraits<FSceneColor, FCompilerError>>;
        FBad Sprite;
        FLight Post;
        FOutput Output;
        TRenderFramework<ERenderProfile::Canvas2D,TProgramPolicy<FBad,false>> Renderer;
        REQUIRE(Renderer.AssemblePipeline(Sprite, Post, Output));
        REQUIRE(Renderer.Initialize(WorkerPool(), {.InitialExtent=Size}));
        auto& Batch = Sprite.GetBackend();
        const auto I = Batch.CreateInstance();
        REQUIRE(I.IsValid());
        auto& Materials = *Renderer.GetMaterial();
        const auto Limit = FClock::now() + std::chrono::seconds(20);
        FMaterialCompileDiagnostic Diagnostic;
        while (Materials.GetPermutationState(I, FactoryName, PassName, &Diagnostic) == EMaterialPermutationState::Pending)
        {
            REQUIRE(FClock::now() < Limit);
            Materials.PumpAsyncCompilations();
            std::this_thread::yield();
        }
        REQUIRE(Materials.GetPermutationState(I, FactoryName, PassName, &Diagnostic) == EMaterialPermutationState::Failed);
        REQUIRE(Diagnostic.Section == "SpriteVariant2" && Diagnostic.Line == 1 && !Diagnostic.Message.empty());
        Renderer.Shutdown();
        REQUIRE(Batch.WasCleanupSuccessful());
    }

    template<bool Plane>
    void Authored()
    {
        using T = std::conditional_t<Plane, TPlaneCSMTraits<FPrograms>, TCanvasTraits<FSceneColor,FPrograms>>;
        using FStage = TSpriteRenderFeature<T>;
        FStage Canvas;
        FShadow ShadowFeature;
        FLight Post;
        FOutput Output;
        TRenderFramework<ERenderProfile::Canvas2D,TProgramPolicy<FStage,Plane>> Renderer;
        if constexpr (Plane) REQUIRE(Renderer.AssemblePipeline(ShadowFeature, Canvas, Post, Output));
        else REQUIRE(Renderer.AssemblePipeline(Canvas, Post, Output));
        REQUIRE(Renderer.Initialize(WorkerPool(), {.InitialExtent=Size}));
        auto& Tasks = TaskSystem();
        Tasks.Advance(Tasks.Frame() + 1);
        auto& Batch = Canvas.GetBackend();
        constexpr std::array<std::uint8_t,8> Pixels{255,255,255,128, 255,255,255,0};
        REQUIRE(Batch.AddAtlas({1,2}, std::as_bytes(std::span(Pixels))) == 0u);
        const auto Handle = Batch.CreateInstance();
        REQUIRE(Handle.IsValid());
        auto& Materials = *Renderer.GetMaterial();
        WaitForProgram(Materials, Handle);

        // All programs share the same material row and atlas run.
        const auto Quad = [&](float X, float Width)
        {
            return FProgramSprite{FSprite{Handle, {X,0,Width,16}}, 1, {.8f,.4f,0,.5f}, {0,.1f,.5f,0}};
        };
        std::array Items{Quad(0,16), Quad(16,8), FProgramSprite{FSprite{Handle,{24,0,8,16}},2}};
        typename FStage::FInput Request{Items};
        if constexpr (Plane) Request.Plane = {{-1,-1,.7f}, {2.f/32,0,0}, {0,2.f/16,0}};
        const auto Check = [&]
        {
            FImage Image(Renderer, Tasks, Request);
            REQUIRE(Batch.GetStats().Visible == 3 && Batch.GetStats().Draws == 1);
            Image.Check(4, 2, {Plane ? 0 : 51, Plane ? 13 : 38, 64, 128});
            Image.Check(18, 2, {51,38,64,128});
            Image.Check(28, 2, {Plane ? 96 : 32,72,64,128});
            Image.Check(4, 11, {0,0,0,0});
            Image.Check(28, 11, {0,0,0,0});
        };
        Check();
        Items[0].Intent.Set(Gameplay::ERenderParticipation::ReceiveShadow,false);
        FImage(Renderer,Tasks,Request).Check(4,2,{51,38,64,128});
        REQUIRE(Batch.GetStats().Visible == 3 && Batch.GetStats().Draws == 1);
        Items[0].Intent.Set(Gameplay::ERenderParticipation::ReceiveShadow,true);
        const auto Reject = [&]
        {
            REQUIRE(!Renderer.RenderFrame(Tasks, {.UserFrameData=&Request}));
            REQUIRE(!Renderer.GetBlackboard().template Contains<typename FStage::FInput>());
        };
        const auto Original = Items[1];
        Items[1].Rect.X = -100;
        Items[1].Program = 3;
        Reject(); // Even offscreen variants must be valid.
        Items[1] = Original;
        Items[1].Custom1[2] = std::numeric_limits<float>::quiet_NaN();
        Reject();
        Items[1].Program = 0;
        Items[1].Custom1 = {};
        Reject(); // Program zero consumes no custom inputs.
        Items[1].Custom0 = {};
        FImage(Renderer, Tasks, Request).Check(18, 2, {128,128,128,128});

        Items[1] = Original;
        Items[1].Custom1 = {0,0,1,0};
        REQUIRE(Materials.SetInstanceVector(Handle, "Tint", {1,0,1,.5f}));
        FImage(Renderer, Tasks, Request).Check(18, 2, {26,0,64,64});
        Items[1] = Original;
        REQUIRE(Materials.SetInstanceVector(Handle, "Tint", {1,1,1,1}));
        for (std::size_t I = 0; I < Renderer.GetRDG()->GetSlotCount(); ++I) Check();
        REQUIRE(!Renderer.GetRHI()->GetCounters().ValidationErrors);
        Renderer.Shutdown();
        REQUIRE(Batch.WasCleanupSuccessful());
    }

    int OnRun() override try
    {
        Run<FCanvas, FLight>();
        InvalidMobile();
        Run<FCanvas, FMobile>();
        Run<FDisplayCanvas, FLight>();
        Run<FOverlay, FLight>();
        Shadowed();
        UnsupportedSurface();
        CompilerDiagnostic();
        Authored<false>();
        Authored<true>();
        return 0;
    }
    catch (const std::exception& Ex)
    {
        std::fprintf(stderr, "SpritePipeline failed: %s\n", Ex.what());
        return 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FSpritePipelineTests)
