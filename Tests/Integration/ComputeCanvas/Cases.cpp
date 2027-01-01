// Copyright (c) 2026 Maho Engine contributors.
// CPU spark rows -> two orthographic projections -> headless 2D sprite canvas.
#include <ComputeSparks/SparkGraph.h>
#include <EntryPoint.h>
#include <OutputRenderFeature/OutputRenderFeature.h>
#include <RenderFramework/RenderFramework.h>
#include <Runtime/EngineBase.h>
#include <SpriteRenderFeature/SpriteRenderFeature.h>
#include "../RenderTestPolicies.h"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Compute;
namespace Sparks = Maho::ComputeSparks;
using FCanvas = Sprite::TSpriteRenderFeature<Sprite::TCanvasTraits<FDisplayColor>>;
using FOutput = TOutputRenderFeature<FOutputTraits>;
constexpr FRHIExtent2D Extent{64, 48};
constexpr std::array<Sparks::FCamera, 2> Cameras{{
    {{1, 0, 0}, {0, 1, 0}}, {{0, 1, 0}, {-1, 0, 0}}
}};

struct FPolicy : RenderTests::FOfflineCanvas
{
    static constexpr bool bHasInlineFrameHooks = true;
    static void OnBeforeRecordInline(const FRenderFrameContext& Ctx)
    {
        if (Ctx.UserFrameData)
            Ctx.Blackboard->Emplace<FCanvas::FInput>(*static_cast<const FCanvas::FInput*>(Ctx.UserFrameData));
    }
};
using FRenderer = TRenderFramework<FPolicy>;
static_assert(FRenderer::SupportsPipeline<FCanvas, FOutput>());

void Check(bool Ok, const char* Message)
{
    if (!Ok) throw std::runtime_error(Message);
}

struct FPalette
{
    std::vector<std::pair<Sparks::FLight, FMaterialInstanceHandle>> Colors;

    FMaterialInstanceHandle Get(Sprite::FBatchBackend& Batch, IMaterialService& Materials, Sparks::FLight Light)
    {
        for (const auto& [Color, Handle] : Colors)
            if (Color == Light) return Handle;
        const auto Handle = Batch.CreateInstance({Light.R, Light.G, Light.B, Light.A});
        Check(Handle.IsValid(), "invalid sprite instance");
        const auto Limit = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        for (;;)
        {
            FMaterialCompileDiagnostic Diagnostic;
            const auto State = Materials.GetPermutationState(Handle, Sprite::FactoryName, Sprite::PassName, &Diagnostic);
            if (State == EMaterialPermutationState::Ready) break;
            if (State == EMaterialPermutationState::Failed) throw std::runtime_error(Diagnostic.Message);
            Check(State == EMaterialPermutationState::Pending && std::chrono::steady_clock::now() < Limit,
                "sprite material did not become ready");
            Materials.PumpAsyncCompilations();
            std::this_thread::yield();
        }
        Colors.emplace_back(Light, Handle);
        return Handle;
    }
};

// Eight pixels per metre. FaceCamera returns bottom-left through top-right.
FVec4 Rectangle(const Sparks::FQuad& Quad, const Sparks::FCamera& Camera)
{
    const auto Dot = [](Sparks::FVector A, Sparks::FVector B) { return A.X*B.X + A.Y*B.Y + A.Z*B.Z; };
    const auto& Lo = Quad.Corners[0];
    const auto& Hi = Quad.Corners[2];
    const float Left = Dot(Lo, Camera.Right), Top = Dot(Hi, Camera.Up);
    return {32 + 8*Left, 24 - 8*Top, 8*(Dot(Hi, Camera.Right) - Left), 8*(Top - Dot(Lo, Camera.Up))};
}

void ReadPixels(FRenderer& Renderer, FTaskSystem& Tasks, std::span<const Sprite::FSprite> Sprites,
                std::size_t Camera, int HalfWidth, int HalfHeight, bool Expired)
{
    Tasks.Advance(Tasks.Frame() + 1);
    const FCanvas::FInput Request{Sprites, {0, 0, 0, 1}};
    const auto Frame = Renderer.RenderFrame(Tasks, {.UserFrameData = &Request});
    Check(bool(Frame), "canvas declaration failed");
    Tasks.Wait(Frame.Task);
    Check(Frame.GetStatus() == ERDGSubmitStatus::Accepted, "canvas submission failed");
    std::uint32_t W = 0, H = 0;
    std::vector<std::byte> Pixels;
    Check(Renderer.GetRDG()->ReadbackRenderTarget("Output.Color", Frame.Slot, W, H, Pixels),
        "offscreen output readback failed");
    Check(W == Extent.Width && H == Extent.Height && Pixels.size() == W*H*4, "wrong extent");

    // Independent oracle. At step 2 the older source moved +1 m on X and
    // reached half opacity. The newer source is still at its spawn position.
    for (int Y = 0; Y < int(H); ++Y)
        for (int X = 0; X < int(W); ++X)
        {
            const auto Inside = [&](int CX, int CY) {
                return !Expired && X >= CX-HalfWidth && X < CX+HalfWidth && Y >= CY-HalfHeight && Y < CY+HalfHeight;
            };
            std::array<int, 4> Expected{0, 0, 0, 255};
            if (Inside(Camera ? 40 : 16, Camera ? 8 : 16)) Expected = {0, 64, 128, 255};
            if (Inside(Camera ? 24 : 48, Camera ? 40 : 32)) Expected = {255, 64, 0, 255};
            for (std::size_t C = 0; C < 4; ++C)
            {
                const int Actual = std::to_integer<int>(Pixels[(std::size_t(Y)*W+X)*4+C]);
                if (std::abs(Actual - Expected[C]) > 2)
                {
                    std::fprintf(stderr, "view=%zu xy=(%d,%d) channel=%zu expected=%d got=%d\n",
                        Camera, X, Y, C, Expected[C], Actual);
                    throw std::runtime_error("canvas pixel mismatch");
                }
            }
        }
}

class FComputeCanvasCases final : public FEngineBase
{
    int OnRun() override try
    {
        Sparks::FSparkGraph Graph;
        std::string Error;
        if (!Graph.Plan.Compile(Error)) throw std::runtime_error(Error);
        FInstance World;
        Sparks::FRecipe Recipe;
        Recipe.Frequency = Recipe.Steps = 4;
        Recipe.SourcesPerStep = 2;
        Recipe.RaysPerSource = 1;
        Recipe.Capacity = 8;
        Recipe.LowSpeed = Recipe.HighSpeed = 2;
        Recipe.ApertureDegrees = 0;
        Recipe.Acceleration = {};
        Recipe.Ramp = {{0, {1, .25f, 0, 1}}, {.5f, {0, .5f, 1, .5f}}, {1, {0, 0, 0, 0}}};
        Sparks::FWindow Window{2, {{2, 21, 4, {2, -1, 0}}, {0, 11, 5, {-3, 1, 0}, {1, 0, 0}}}};

        FCanvas Canvas;
        FOutput Output;
        FRenderer Renderer;
        Check(Renderer.AssemblePipeline(Canvas, Output), "canvas assembly failed");
        if (!Renderer.Initialize(WorkerPool(), {.InitialExtent=Extent}))
            throw std::runtime_error(std::string(Renderer.GetLastError()));
        auto& Batch = Canvas.GetBackend();
        constexpr std::array<std::uint8_t, 4> White{255, 255, 255, 255};
        Check(Batch.AddAtlas({1, 1}, std::as_bytes(std::span(White))) == 0u, "white atlas upload failed");
        FPalette Palette;
        std::shared_ptr<const Sparks::FDataSet> Original;
        for (int Phase = 0; Phase < 4; ++Phase)
        {
            const bool Small = Phase >= 2, Expired = Phase == 3;
            if (Expired) Window.Now = 6;
            const Sparks::FSize Size = Small ? Sparks::FSize{.5f, .5f} : Sparks::FSize{1.5f, 1};
            FRun Run(Graph.Plan, World);
            Check(Run.Bind(Graph.Recipe, 1, Recipe) && Run.Bind(Graph.Window, Window.Now, Window) &&
                  Run.Bind(Graph.DiscSize, Small ? 2 : 1, Size) && Run.Require(Graph.Rows), "spark inputs");
            for (std::size_t I = 0; I < Cameras.size(); ++I)
            {
                const auto View = Phase == 1 ? 1-I : I;
                Check(Run.Bind(Graph.Camera, 1, Cameras[View], View+1) && Run.Require(Graph.Discs, View+1),
                    "view requests");
            }
            if (!Run.Execute()) throw std::runtime_error(Run.Error());
            const auto Rows = Run.Get<Sparks::FDataSet>(Graph.Rows);
            constexpr std::array<std::size_t, 4> Work{3, 0, 2, 3};
            Check(Rows && Rows->Keys().size() == (Expired ? 0u : 2u) &&
                  Run.Stats().Executed == Work[Phase] && Run.Stats().Reused == 3-Work[Phase], "wrong demand closure");
            if (!Phase) Original = Rows;
            if (!Expired) Check(Rows == Original, "world recomputed for view or size");
            for (std::size_t I = 0; I < Cameras.size(); ++I)
            {
                const auto Quads = Run.Get<Sparks::FBatch>(Graph.Discs, I+1);
                Check(Quads && Quads->size() == Rows->Keys().size(), "missing quad output");
                std::vector<Sprite::FSprite> Sprites;
                for (const auto& Q : *Quads)
                    Sprites.push_back({Palette.Get(Batch, *Renderer.GetMaterial(), Q.Light), Rectangle(Q, Cameras[I])});
                ReadPixels(Renderer, TaskSystem(), Sprites, I, Small ? 2 : 6, Small ? 2 : 4, Expired);
                Check(Batch.GetStats().Visible == Sprites.size(), "sprite visibility mismatch");
            }
            Check(Run.Commit(), "spark commit failed");
        }
        Check(Renderer.GetRHI()->GetCounters().ValidationErrors == 0, "RHI validation errors");
        Renderer.Shutdown();
        Check(Batch.WasCleanupSuccessful(), "canvas cleanup failed");
        std::puts("PASS ComputeCanvas views=2 frames=8 pixels=24576 executed=3,0,2,3");
        return 0;
    }
    catch (const std::exception& Ex)
    {
        std::fprintf(stderr, "ComputeCanvas: %s\n", Ex.what());
        return 1;
    }
};
}

MAHO_IMPLEMENT_ENGINE(FComputeCanvasCases)
