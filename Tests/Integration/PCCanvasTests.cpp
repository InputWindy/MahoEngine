// Copyright (c) 2026 Maho Engine contributors.
// Off-screen PC renderer. The workload uses real material instances, RGBA8
// atlas uploads, rasterization and GPU timestamps. No readbacks inside a sample.
#include <Canvas2D/Canvas2D.h>
#include "PCColorChecks.h"
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <numbers>
#include <stdexcept>
#include <string>
#include <thread>

namespace
{
using namespace Maho;
using namespace Maho::PCCanvas;
using FClock = std::chrono::steady_clock;
using FPixel = std::array<int, 4>;
constexpr char ColorName[] = "PCCanvas.Color";

#define REQUIRE(Expr) do { if (!(Expr)) throw std::runtime_error( \
    std::string("PCCanvas line ") + std::to_string(__LINE__) + " failed " #Expr); } while (false)

double Micros(FClock::time_point Begin, FClock::time_point End)
{
    return std::chrono::duration<double, std::micro>(End - Begin).count();
}

void PrintDistribution(const char* Label, std::vector<double>& Values)
{
    if (Values.empty()) return;
    std::sort(Values.begin(), Values.end());
    const auto Percentile = [&](std::size_t P) { return Values[(P * Values.size() + 99) / 100 - 1]; };
    std::printf(" %s_us_p50=%.2f %s_us_p95=%.2f", Label, Percentile(50), Label, Percentile(95));
}

struct FCapture
{
    std::uint32_t Width = 0, Height = 0;
    std::vector<std::byte> Rgba;

    FCapture(FRenderer& Renderer, std::size_t Slot)
    {
        REQUIRE(Renderer.GetRDG()->ReadbackRenderTarget(ColorName, Slot, Width, Height, Rgba));
        REQUIRE(Rgba.size() == std::size_t{Width} * Height * 4);
        REQUIRE((Renderer.GetCurrentExtent() == FRHIExtent2D{Width, Height}));
    }

    void Check(std::uint32_t X, std::uint32_t Y, FPixel Expected) const
    {
        REQUIRE(X < Width && Y < Height);
        for (std::size_t C = 0; C < 4; ++C)
        {
            const int Actual = std::to_integer<int>(Rgba[(std::size_t{Y} * Width + X) * 4 + C]);
            if (std::abs(Actual - Expected[C]) > 2)
            {
                std::fprintf(stderr, "PCCanvas pixel (%u,%u) channel=%zu expected=%d actual=%d\n",
                    X, Y, C, Expected[C], Actual);
                throw std::runtime_error("Unexpected GPU pixel");
            }
        }
    }
};

void Populate(Sprite::FBatchBackend& Canvas)
{
    constexpr std::array<std::uint8_t, 16> A{
        255,0,0,255, 0,255,0,255, 0,0,255,255, 255,255,255,255};
    constexpr std::array<std::uint8_t, 16> B{
        0,255,255,255, 255,0,255,255, 255,255,0,255, 0,0,0,255};
    REQUIRE(!Canvas.AddAtlas({4, 2}, std::as_bytes(std::span(A))));
    REQUIRE(Canvas.AddAtlas({2, 2}, std::as_bytes(std::span(A))) == 0u);
    REQUIRE(Canvas.AddAtlas({2, 2}, std::as_bytes(std::span(B))) == 1u);
}

void WaitPermutation(IMaterialService& Mat, FMaterialInstanceHandle Instance)
{
    using namespace std::chrono_literals;
    const auto Deadline = FClock::now() + 15s;
    while (!Mat.IsPermutationReady(Instance, FactoryName, PassName))
    {
        Mat.PumpAsyncCompilations();
        if (Mat.IsPermutationReady(Instance, FactoryName, PassName)) break;
        FMaterialServiceInspectSnapshot State;
        Mat.GetInspectSnapshot(State);
        for (const auto& Job : State.Jobs)
            if (Job.StateCode == 3)
                throw std::runtime_error(Job.Diagnostic.Message + "\n" + Job.Diagnostic.RawCompilerLog);
        REQUIRE(FClock::now() < Deadline);
        std::this_thread::sleep_for(1ms);
    }
}

void WaitAccepted(FTaskSystem& Tasks, const FRDGExecution& Result)
{
    REQUIRE(Result);
    Tasks.Wait(Result.Task);
    if (Result.GetStatus() != ERDGSubmitStatus::Accepted)
    {
        const auto Failure = Result.GetFailure();
        std::fprintf(stderr, "PCCanvas submission failed, stage=%u pass=%u recording=%u\n",
            static_cast<unsigned>(Failure.Stage), Failure.PassIndex, static_cast<unsigned>(Failure.RecordingError));
        throw std::runtime_error("RDG submission rejected");
    }
}

void CheckOverlappingPackets(FRenderer& Renderer, Sprite::FBatchBackend& Canvas, FTaskSystem& Tasks,
    FMaterialInstanceHandle Instance)
{
    auto& Mat = *Renderer.GetMaterial();
    REQUIRE(Renderer.GetRDG()->GetSlotCount() == 2);
    constexpr std::array<std::uint8_t, 4> TransparentCyan{0, 255, 255, 0};
    REQUIRE(Canvas.AddAtlas({1, 1}, std::as_bytes(std::span(TransparentCyan))) == 2u);
    FSprite Sprite{Instance, {0, 0, 32, 32}, {0, 0, 0.5f, 0.5f}, 0, 0, 2};
    FFrame Packet{std::span(&Sprite, 1)};
    const auto Render = [&] { return Renderer.RenderFrame(Tasks, {.UserFrameData = &Packet}); };
    const auto TaskFrame = Tasks.Frame();

    // Reuse all input storage, including the same material instance. Each slot
    // must retain both its geometry and its parameter values after RenderFrame.
    REQUIRE(Mat.SetInstanceScalar(Instance, "Overlay", 0.5f));
    const auto Left = Render();
    REQUIRE(Left);
    Sprite.Rect.X = 32;
    Sprite.BaseAtlas = 1;
    REQUIRE(Mat.SetInstanceScalar(Instance, "Overlay", 0.f));
    REQUIRE(Mat.SetInstanceVector(Instance, "Tint", {1, 1, 1, 0.75f}));
    const auto Right = Render();
    REQUIRE(Right && Left.Slot != Right.Slot && Left.GraphId < Right.GraphId);
    Sprite.BaseAtlas = UINT32_MAX;
    REQUIRE(!Render()); // Cancellation must leave both submitted targets intact.
    REQUIRE(Renderer.WaitForSubmissions());
    REQUIRE(Left.GetStatus() == ERDGSubmitStatus::Accepted && Right.GetStatus() == ERDGSubmitStatus::Accepted);
    const FCapture A(Renderer, Left.Slot), B(Renderer, Right.Slot);
    A.Check(8, 8, {128, 0, 0, 128}); // Transparent cyan must contribute no RGB.
    A.Check(40, 8, {0, 0, 0, 0});
    B.Check(8, 8, {0, 0, 0, 0});
    B.Check(40, 8, {0, 191, 191, 191});

    Sprite.BaseAtlas = 0;
    REQUIRE(Mat.SetInstanceVector(Instance, "Tint", {1, 1, 1, 1}));
    const auto Retry = Render();
    WaitAccepted(Tasks, Retry);
    REQUIRE(Tasks.Frame() == TaskFrame);
    FCapture(Renderer, Retry.Slot).Check(40, 8, {255, 0, 0, 255});

    // Filtering is independent of the colour route selected by the sample.
    Sprite.Intent.Set(Gameplay::ERenderParticipation::MainView, false);
    Sprite.VisibilityMask = 2;
    const auto CheckUse = [&](bool Capture, std::uint32_t Mask, FPixel Expected)
    {
        Packet.bCapture = Capture;
        Packet.VisibilityMask = Mask;
        const auto Result = Render();
        WaitAccepted(Tasks, Result);
        FCapture(Renderer, Result.Slot).Check(40, 8, Expected);
    };
    for (auto Space : {ECanvasSpace::SceneLinear, ECanvasSpace::DisplayLinear})
    {
        Packet.Space = Space;
        CheckUse(false, 2, {0, 0, 0, 0});
        CheckUse(true, 1, {0, 0, 0, 0});
        CheckUse(true, 2, {255, 0, 0, 255});
    }
}

void CheckRendering(FRenderer& Renderer, Sprite::FBatchBackend& Canvas, FTaskSystem& Tasks, const char* Phase)
{
    auto& Mat = *Renderer.GetMaterial();
    auto& RDG = *Renderer.GetRDG();
    const auto Before = Mat.GetStats();
    const auto Start = FClock::now();
    Populate(Canvas);
    const auto Stale = Canvas.CreateInstance();
    REQUIRE(Stale.IsValid() && Canvas.DestroyInstance(Stale));
    const auto Plain = Canvas.CreateInstance();
    const auto Crossfade = Canvas.CreateInstance({0.5f, 1, 1, 1}, 0.25f);
    const auto Half = Canvas.CreateInstance({1, 1, 1, 0.5f});
    REQUIRE(Plain.IsValid() && Crossfade.IsValid() && Half.IsValid());
    REQUIRE(!Canvas.DestroyInstance(Stale) && !Mat.SetInstanceVector(Stale, "Tint", {}));
    REQUIRE(!Mat.SetInstanceScalar(Crossfade, "Tint", 0.5f));

    const FVec4 TopLeft{0, 0, 0.5f, 0.5f};
    std::array<FSprite, 6> Sprites{{
        {Plain, {0, 0, 32, 32}, {0, 0, 1, 1}, 0, 0, 1},
        {Crossfade, {32, 0, 32, 32}, {0, 0, 1, 1}, 0, 0, 1},
        {Plain, {64, 0, 32, 32}, TopLeft, 0, 0, 1},
        {Half, {64, 0, 32, 32}, TopLeft, 0, 1, 0},
        {Half, {64, 0, 32, 32}, {0.5f, 0, 1, 0.5f}, 0, 0, 1},
        {Plain, {0, 40, 32, 16}, TopLeft, std::numbers::pi_v<float> * 0.5f, 0, 1}
    }};
    const FFrame Packet{Sprites};
    const auto Render = [&] { return Renderer.RenderFrame(Tasks, {.UserFrameData = &Packet}); };
    const auto Loaded = FClock::now();
    WaitPermutation(Mat, Plain);
    const auto Ready = FClock::now();
    const auto First = Render();
    REQUIRE(Canvas.GetStats().Draws == 3);
    // Recording executes on workers. The original packet can already be recycled.
    Sprites[0].Material = Stale;
    WaitAccepted(Tasks, First);
    const auto Submitted = FClock::now();
    const FCapture Capture(Renderer, First.Slot);
    const auto Read = FClock::now();
    const auto After = Mat.GetStats();
    std::printf("PCCanvas phase=%s atlas_and_instances_us=%.2f permutation_ready_us=%.2f"
                " ddc_hits=%u ddc_misses=%u first_render_and_submit_us=%.2f first_readback_us=%.2f\n",
        Phase, Micros(Start, Loaded), Micros(Loaded, Ready), After.DdcHits - Before.DdcHits,
        After.DdcMisses - Before.DdcMisses, Micros(Ready, Submitted), Micros(Submitted, Read));
    Capture.Check(7, 7, {255, 0, 0, 255});
    Capture.Check(24, 7, {0, 255, 0, 255});
    Capture.Check(7, 24, {0, 0, 255, 255});
    Capture.Check(24, 24, {255, 255, 255, 255});
    Capture.Check(40, 7, {96, 64, 64, 255}); // lerp(red, cyan, .25) * Tint
    Capture.Check(72, 7, {64, 191, 64, 255}); // red, then 50% cyan, then 50% green
    Capture.Check(16, 35, {255, 0, 0, 255});
    Capture.Check(3, 44, {0, 0, 0, 0});

    FRDGGraphInspectSnapshot Graph;
    REQUIRE(RDG.GetLastCompiledGraphSnapshot(Graph) && Graph.GraphId == First.GraphId);
    REQUIRE(PCColorChecks::CheckGraph(Renderer.GetBlackboard(), Graph, PassName, ColorName, false));
    REQUIRE(!Renderer.GetBlackboard().Contains<FFrame>());
    const auto& Reads = Graph.Passes.front().ReadResources;
    REQUIRE(std::count(Reads.begin(), Reads.end(), "Sprite.Table") == 1);
    REQUIRE(std::count(Reads.begin(), Reads.end(), "Sprite.Globals") == 1);
    REQUIRE(std::count(Reads.begin(), Reads.end(), "Sprite.Instances") == 1);
    REQUIRE(std::count(Reads.begin(), Reads.end(), "Sprite.Atlas") == 2);

    REQUIRE(!Render()); // stale handle, even when its index is reused
    Sprites[0].Material = Plain;
    Sprites.back().OverlayAtlas = 2;
    REQUIRE(!Render() && !Renderer.GetBlackboard().Contains<FRenderViews>());
    REQUIRE(!Renderer.GetBlackboard().Contains<FFrame>());
    Sprites.back().OverlayAtlas = 1;
    REQUIRE(!Renderer.RenderFrame(Tasks, {.UserFrameData = &Packet, .bPumpMaterial = false}));
    REQUIRE(Mat.SetInstanceScalar(Crossfade, "Overlay", 1.f));
    REQUIRE(Renderer.NotifyResize({128, 80}));
    const auto Recovered = Render();
    WaitAccepted(Tasks, Recovered);
    FCapture(Renderer, Recovered.Slot).Check(40, 7, {0, 255, 255, 255});

    const FFrame Empty{{}, {0.5f, 0, 0, 1}};
    const auto Clear = Renderer.RenderFrame(Tasks, {.UserFrameData = &Empty});
    WaitAccepted(Tasks, Clear);
    REQUIRE(Canvas.GetStats().Draws == 0);
    FCapture(Renderer, Clear.Slot).Check(127, 79, {128, 0, 0, 255});
    REQUIRE(Renderer.WaitForSubmissions());
    CheckOverlappingPackets(Renderer, Canvas, Tasks, Plain);
    REQUIRE(Canvas.DestroyInstance(Plain) && Canvas.DestroyInstance(Crossfade) && Canvas.DestroyInstance(Half));
    REQUIRE(Mat.GetStats().InstanceCount == 0 && Mat.GetStats().GraphicsPipelineCount == 1);
}

void CheckColorSpaces(FRenderer& Renderer, FTaskSystem& Tasks)
{
    // Reinhard is applied to straight RGB (4, 2, .25), then coverage is
    // restored. Premature saturation or mapping premultiplied RGB fails here.
    FFrame Frame{{}, {2, 1, .125f, .5f}};
    const auto Render = [&]
    {
        const auto G = Renderer.RenderFrame(Tasks, {.UserFrameData = &Frame});
        WaitAccepted(Tasks, G);
        return FCapture(Renderer, G.Slot);
    };
    Render().Check(0, 0, {102, 85, 26, 128});
    REQUIRE(Renderer.GetLastCompileStats().ExecutedPassCount == 3);
    Frame.Space = ECanvasSpace::DisplayLinear;
    Frame.Clear = {.5f, .25f, .125f, .5f};
    Render().Check(0, 0, {128, 64, 32, 128});
    const auto* Views = Renderer.GetBlackboard().Find<FRenderViews>();
    REQUIRE(Views && !Views->Main.SceneColor.Texture.IsValid() && Views->Main.DisplayColor.Texture.IsValid());
    REQUIRE(Renderer.GetLastCompileStats().ExecutedPassCount == 2);
    Frame.Space = ECanvasSpace::SceneLinear;
    Frame.Clear = {0, 0, 0, 0};
    Render().Check(0, 0, {0, 0, 0, 0});
    REQUIRE(Renderer.GetLastCompileStats().ExecutedPassCount == 3);
}

void CheckEncodedOutput(FRenderer& Renderer, FTaskSystem& Tasks)
{
    REQUIRE(Renderer.NotifyResize({97, 65}));
    // The explicitly display-linear route must bypass exposure and bloom.
    // Only RGB is encoded. Alpha stays at .5 regardless of the output curve.
    FFrame Frame{{}, {.5f, .25f, .125f, .5f}, ECanvasSpace::DisplayLinear};
    const auto Draw = [&]
    {
        const auto G = Renderer.RenderFrame(Tasks, {.UserFrameData = &Frame});
        WaitAccepted(Tasks, G);
        const auto* Views = Renderer.GetBlackboard().Find<FRenderViews>();
        REQUIRE(Views && Views->Main.OutputColor.Encoding == EOutputEncoding::SRGB);
        return FCapture(Renderer, G.Slot);
    };
    Draw().Check(96, 64, {188, 137, 99, 128});
    REQUIRE(Renderer.GetLastCompileStats().ExecutedPassCount == 2);

    // The constant image survives the half-size blur unchanged, including
    // the unpaired row and column. A peak of 2 gives excess 1. With strength
    // 1 and exposure -2 EV the result is 0.75 before output encoding.
    Frame.Space = ECanvasSpace::SceneLinear;
    Frame.Clear = {2, 0, 0, 1};
    const auto Bloom = Draw();
    REQUIRE(Renderer.GetLastCompileStats().ExecutedPassCount == 6);
    Bloom.Check(0, 0, {225, 0, 0, 255});
    Bloom.Check(96, 64, {225, 0, 0, 255});
}

constexpr std::uint32_t Extent = 1024;
constexpr std::uint32_t RunSize = 128;
constexpr unsigned Warmup = 8;

struct FGrid
{
    std::vector<FSprite> Sprites;
    std::vector<FVec4> Tints;
    std::uint32_t Side;
    std::uint32_t Tick = 0;

    FGrid(Sprite::FBatchBackend& Canvas, std::uint32_t InSide) : Side(InSide)
    {
        const auto Count = Side * Side;
        const float Size = static_cast<float>(Extent / Side);
        Sprites.reserve(Count);
        Tints.reserve(Count);
        for (std::uint32_t I = 0; I < Count; ++I)
        {
            const auto Tint = TintFor(I);
            const auto Instance = Canvas.CreateInstance(Tint, OverlayFor(I));
            REQUIRE(Instance.IsValid());
            const auto Base = (I / RunSize) % 2;
            Sprites.push_back({Instance, {Size * (I % Side), Size * (I / Side), Size, Size},
                {0, 0, 1, 1}, 0, Base, 1 - Base});
            Tints.push_back(Tint);
        }
    }

    static float OverlayFor(std::size_t I) { return 0.125f * static_cast<float>(1 + I % 7); }

    FVec4 TintFor(std::uint32_t I) const
    {
        const auto Value = [](std::uint32_t V) { return static_cast<float>(64 + (V % 192)) / 255.f; };
        return {Value(I * 3 + Tick * 23), Value(I * 7 + Tick * 31), Value(I / 5 + Tick * 43), 1};
    }

    void Edit(IMaterialService& Mat, std::uint32_t Stride)
    {
        if (!Stride) return;
        ++Tick;
        for (std::uint32_t I = Tick % Stride; I < Sprites.size(); I += Stride)
        {
            Tints[I] = TintFor(I);
            REQUIRE(Mat.SetInstanceVector(Sprites[I].Material, "Tint", Tints[I]));
        }
    }

    void Verify(const FCapture& Image) const
    {
        // Probe each instance, including both sides of every firstInstance boundary.
        REQUIRE(Image.Width == Extent && Image.Height == Extent);
        const auto Cell = Extent / Side;
        for (std::uint32_t I = 0; I < Sprites.size(); ++I)
        {
            const auto T = Tints[I];
            const float Cyan = Sprites[I].BaseAtlas ? 1 - OverlayFor(I) : OverlayFor(I);
            const auto Byte = [](float V) { return static_cast<int>(std::lround(V * 255)); };
            Image.Check((I % Side) * Cell + Cell / 4, (I / Side) * Cell + Cell / 4,
                {Byte((1 - Cyan) * T.X), Byte(Cyan * T.Y), Byte(Cyan * T.Z), 255});
        }
    }
};

void Measure(FRenderer& Renderer, Sprite::FBatchBackend& Canvas, FTaskSystem& Tasks,
    FGrid& Grid, std::uint32_t Stride, unsigned Samples)
{
    auto& Mat = *Renderer.GetMaterial();
    auto& RDG = *Renderer.GetRDG();
    const auto Ring = RDG.GetSlotCount();
    const auto Before = Mat.GetStats();
    const auto Counters = Renderer.GetRHI()->GetCounters();
    const bool HardwareTiming = Renderer.GetRHI()->GetMaxGpuIntervalsPerSlot() > 0;
    const FFrame Packet{Grid.Sprites};
    const auto Draws = Grid.Sprites.size() / RunSize;
    const auto Updates = Stride ? Grid.Sprites.size() / Stride : 0;
    std::vector<double> Update, Render, Wait, Gpu, Total;
    std::vector<std::uint64_t> MeasuredGraphs;
    std::vector<FRDGPassGpuTiming> Timings;
    std::size_t Slot = SIZE_MAX;
    double WarmupUs = 0;
    const auto Start = FClock::now();
    // Extra graphs circulate each timed slot once. No edits during this drain.
    for (std::size_t I = 0; I < Warmup + Samples + Ring; ++I)
    {
        Tasks.Advance(Tasks.Frame() + 1);
        const auto T0 = FClock::now();
        if (I < Warmup + Samples) Grid.Edit(Mat, Stride);
        const auto T1 = FClock::now();
        const auto Result = Renderer.RenderFrame(Tasks, {.UserFrameData = &Packet});
        const auto T2 = FClock::now();
        WaitAccepted(Tasks, Result);
        const auto T3 = FClock::now();
        Slot = Result.Slot;
        REQUIRE(Canvas.GetStats().Draws == Draws);
        const auto& Stats = Renderer.GetLastCompileStats();
        REQUIRE(Stats.ExecutedPassCount == 3 && Stats.TransientBufferCount == 2 && Stats.TransientTextureCount == 2);
        if (I < Warmup)
        {
            WarmupUs = Micros(Start, T3);
            continue;
        }
        if (I < Warmup + Samples)
        {
            REQUIRE(Stats.Transient.BufferCreates == 0 && Stats.Transient.BufferReuses == 2);
            REQUIRE(Stats.Transient.TextureCreates == 0 && Stats.Transient.TextureReuses == 2);
            Update.push_back(Micros(T0, T1));
            Render.push_back(Micros(T1, T2));
            Wait.push_back(Micros(T2, T3));
            MeasuredGraphs.push_back(Result.GraphId);
        }
        // Submission includes the readback of the previous occupant's queries.
        // Read from RDG after the join, not the framework's earlier cached copy.
        if (HardwareTiming && I >= Warmup + Ring)
        {
            REQUIRE(RDG.GetLastGraphGpuTimings(Timings));
            Total.push_back(PCColorChecks::TotalGpuUs(Timings, MeasuredGraphs.at(Gpu.size()), PassName));
            Gpu.push_back(Timings.front().DurationMs * 1000);
        }
    }
    REQUIRE(Renderer.WaitForSubmissions() && Update.size() == Samples);
    REQUIRE(!HardwareTiming || Gpu.size() == Samples);
    const auto Final = Mat.GetStats();
    REQUIRE(Final.InstanceCount == Grid.Sprites.size());
    REQUIRE(Final.ShaderCompileCount == Before.ShaderCompileCount && Final.GraphicsPipelineCount == 1);
    REQUIRE(Final.PendingCompiles == 0 && Final.PendingPsoCreates == 0);
    REQUIRE(Final.SsboResizeCount == Before.SsboResizeCount);
    REQUIRE(Renderer.GetRHI()->GetCounters().BlockingUploads == Counters.BlockingUploads);
    REQUIRE(Renderer.GetRHI()->GetCounters().Readbacks == Counters.Readbacks);
    Grid.Verify(FCapture(Renderer, Slot));

    std::printf("PCCanvas instances=%zu draws=%zu updates=%zu mode=wait_each extent=%ux%u warmup=%u warmup_us=%.2f"
                " samples=%u psos=%u recompiles=%u gpu_samples=%zu",
        Grid.Sprites.size(), Draws, Updates, Extent, Extent, Warmup, WarmupUs, Samples,
        Final.GraphicsPipelineCount, Final.ShaderCompileCount - Before.ShaderCompileCount, Gpu.size());
    PrintDistribution("update", Update);
    PrintDistribution("render", Render);
    PrintDistribution("submit_wait", Wait);
    if (HardwareTiming)
    {
        PrintDistribution("gpu", Gpu);
        PrintDistribution("gpu_sum", Total);
    }
    else std::printf(" gpu_timing=unavailable");
    std::printf("\n");
}

// Same hot grid and full-rate edits as the last wait-each run. RenderFrame
// includes any slot-reuse wait. Only the final CPU join is timed separately.
void MeasureThroughput(FRenderer& Renderer, FTaskSystem& Tasks, FGrid& Grid)
{
    auto& Mat = *Renderer.GetMaterial();
    const auto Before = Mat.GetStats();
    const FFrame Packet{Grid.Sprites};
    std::array<FRDGExecution, 64> Results;
    REQUIRE(Renderer.WaitForSubmissions());
    Tasks.Advance(Tasks.Frame() + 1);
    const auto Begin = FClock::now();
    for (auto& Result : Results)
    {
        Grid.Edit(Mat, 1);
        Result = Renderer.RenderFrame(Tasks, {.UserFrameData = &Packet});
        REQUIRE(Result);
    }
    const auto Scheduled = FClock::now();
    REQUIRE(Renderer.WaitForSubmissions());
    const auto Joined = FClock::now();
    for (const auto& Result : Results) REQUIRE(Result.GetStatus() == ERDGSubmitStatus::Accepted);
    const auto After = Mat.GetStats();
    REQUIRE(After.ShaderCompileCount == Before.ShaderCompileCount && After.GraphicsPipelineCount == 1);
    Grid.Verify(FCapture(Renderer, Results.back().Slot));
    std::printf("PCCanvas mode=continuous instances=%zu updates=%zu graphs=%zu cpu_edit_and_render_us=%.2f"
                " cpu_final_join_us=%.2f cpu_us_per_graph=%.2f\n",
        Grid.Sprites.size(), Grid.Sprites.size(), Results.size(), Micros(Begin, Scheduled),
        Micros(Scheduled, Joined), Micros(Begin, Joined) / Results.size());
}

class FPCCanvasTests final : public FEngineBase
{
    bool Stress = false;

    bool OnParseCommandLine(int Argc, const char* const* Argv) override
    {
        for (int I = 1; I < Argc; ++I)
            if (std::string_view(Argv[I]) == "--stress") Stress = true;
        return true;
    }

    int OnRun() override try
    {
        FCanvasFeature Canvas, Conflict;
        auto& Batch = Canvas.GetBackend();
        TPostProcessRenderFeature<FDesktopPostProcessTraits> Post(FPostProcessConfig{.ToneMapping = EToneMapping::Clamp});
        TPostProcessRenderFeature<FDesktopPostProcessTraits> Film(FPostProcessConfig{.ToneMapping = EToneMapping::Reinhard});
        TOutputRenderFeature<FOutputTraits> Output(FOutputConfig{.TargetName = ColorName, .Encoding = EOutputEncoding::Linear});
        TOutputRenderFeature<FOutputTraits> Encoded(FOutputConfig{.TargetName = ColorName, .Encoding = EOutputEncoding::SRGB});
        TPostProcessRenderFeature<FDesktopPostProcessTraits> Bloom(FPostProcessConfig{
            .ToneMapping = EToneMapping::Clamp, .ExposureEV = -2.f, .BloomStrength = 1.f});
        TPostProcessRenderFeature<FDesktopPostProcessTraits> Invalid(FPostProcessConfig{.ExposureEV = 25.f});
        FRenderer Renderer;
        const auto Start = FClock::now();
        FRenderFrameworkDesc Desc;
        Desc.InitialExtent = {96, 64};
        Desc.DebugName = "PCCanvas";
        Desc.MaterialConfig.InitialMaxInstances = 16;
        Desc.MaterialConfig.InitialMaxParamVec4 = 32;
        REQUIRE(Renderer.AttachExternalFeature(&Canvas));
        REQUIRE(Renderer.AttachExternalFeature(&Post));
        REQUIRE(Renderer.AttachExternalFeature(&Output));
        if (!Renderer.Initialize(WorkerPool(), std::move(Desc)))
            throw std::runtime_error(std::string(Renderer.GetLastError()));
        std::printf("PCCanvas cold_initialize_us=%.2f material_ddc=default\n", Micros(Start, FClock::now()));
        REQUIRE(Renderer.GetMaterial() && Renderer.GetRHI() && Renderer.GetRDG());
        REQUIRE(!Renderer.GetRHI()->HasPresentationSurface());
        // Explicit atlas bindings work with no bindless table at all.
        auto NoTable = Renderer.GetResolvedCaps();
        NoTable.Raw.bBindless = NoTable.bBindlessActive = false;
        NoTable.Raw.MaxBindlessTextures = 0;
        const auto Requirements = Canvas.GetRequirements();
        REQUIRE(CheckRenderRequirements(Requirements, NoTable));
        NoTable.Raw.ShaderFormat = ERHIShaderFormat::Dxil;
        REQUIRE(!CheckRenderRequirements(Requirements, NoTable));
        REQUIRE(!Renderer.AttachExternalFeature(&Conflict));
        REQUIRE(!Renderer.AttachExternalFeature(&Encoded)); // Target name already owned.
        REQUIRE(!Renderer.AttachExternalFeature(&Invalid));
        REQUIRE(Renderer.GetActiveFeatureCount() == 3);
        auto& Tasks = TaskSystem();
        Tasks.Advance(1);
        CheckRendering(Renderer, Batch, Tasks, "first_attach");

        REQUIRE(Renderer.NotifyResize({Extent, Extent}));
        auto& Mat = *Renderer.GetMaterial();
        const auto OldRevision = Mat.GetParameterSnapshot(0).Revision;
        const auto Init = FClock::now();
        FGrid Grid(Batch, Stress ? 64 : 32);
        const auto Live = Mat.GetStats();
        std::printf("PCCanvas grid_setup_us=%.2f ssbo_resizes=%u\n", Micros(Init, FClock::now()), Live.SsboResizeCount);
        REQUIRE(Live.InstanceCount == Grid.Sprites.size() && Live.InstanceCapacity >= Live.InstanceCount);
        REQUIRE(Live.SsboResizeCount && OldRevision && Mat.GetParameterSnapshot(0).Revision != OldRevision);
        REQUIRE(Mat.TryFlushDirtyParameters(0, OldRevision) == EMaterialFlushResult::StaleSnapshot);
        REQUIRE(Mat.HasDirtyParameters(0));
        if (Stress)
            for (auto Stride : {0u, 16u, 4u, 1u}) Measure(Renderer, Batch, Tasks, Grid, Stride, 96);
        else Measure(Renderer, Batch, Tasks, Grid, 1, 48);
        MeasureThroughput(Renderer, Tasks, Grid);

        // Detach with outstanding work. The framework must join and drain
        // before it lets the feature retire its atlas textures and templates.
        const FFrame Packet{Grid.Sprites};
        {
            const auto Last = Renderer.RenderFrame(Tasks, {.UserFrameData = &Packet});
            REQUIRE(Last && Renderer.DetachExternalFeature(&Canvas));
            REQUIRE(Last.GetStatus() == ERDGSubmitStatus::Accepted);
        }
        REQUIRE(Batch.WasCleanupSuccessful() && Renderer.GetRDG()->HasRenderTarget(ColorName));
        REQUIRE(!Mat.FindVertexFactory(FactoryName) && !Mat.FindPassTemplate(PassName));
        REQUIRE(Mat.GetStats().InstanceCount == 0 && Mat.GetStats().MaterialCount == 0);
        REQUIRE(Renderer.NotifyResize({96, 64}) && Renderer.AttachExternalFeature(&Canvas));
        CheckRendering(Renderer, Batch, Tasks, "reattach");
        REQUIRE(Renderer.DetachExternalFeature(&Post) && Renderer.AttachExternalFeature(&Film));
        CheckColorSpaces(Renderer, Tasks);
        REQUIRE(Renderer.DetachExternalFeature(&Output) && !Renderer.GetRDG()->HasRenderTarget(ColorName));
        REQUIRE(Renderer.DetachExternalFeature(&Film));
        REQUIRE(Renderer.AttachExternalFeature(&Bloom) && Renderer.AttachExternalFeature(&Encoded));
        CheckEncodedOutput(Renderer, Tasks);
        REQUIRE(Renderer.DetachExternalFeature(&Canvas) && Batch.WasCleanupSuccessful());
        REQUIRE(Renderer.DetachExternalFeature(&Encoded) && !Renderer.GetRDG()->HasRenderTarget(ColorName));
        REQUIRE(Renderer.DetachExternalFeature(&Bloom) && Renderer.GetFeatureCount() == 0);
        REQUIRE(Renderer.GetRHI()->GetCounters().ValidationErrors == 0);
        Renderer.Shutdown();
        REQUIRE(!Renderer.GetRHI() && !Renderer.GetRDG() && !Renderer.GetMaterial());
        return 0;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr, "PCCanvas failed: %s\n", Error.what());
        return 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FPCCanvasTests)
