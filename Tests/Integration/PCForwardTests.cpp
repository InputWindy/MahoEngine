// Copyright (c) 2026 Maho Engine contributors.
#include <Forward3D/Forward3D.h>
#include "PCColorChecks.h"

#include <EntryPoint.h>
#include <Math/IMath.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <numbers>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

namespace
{
using namespace Maho;
using namespace Maho::PCForward;
using Clock = std::chrono::steady_clock;
using Pixel = std::array<std::uint8_t, 4>;

#define EXPECT(Expr) do { if (!(Expr)) { \
    std::fprintf(stderr, "PCForward failed at line %d: %s\n", __LINE__, #Expr); \
    throw std::runtime_error(#Expr); } } while (false)

constexpr char ColorName[] = "PCForward.Color";
constexpr unsigned Resolution = 1024;
constexpr unsigned FirstPattern = 8;
constexpr unsigned TextureCount = 32;
constexpr unsigned Slots = 2;
constexpr unsigned Samples = 48;

double Micros(Clock::time_point Start)
{
    return std::chrono::duration<double, std::micro>(Clock::now() - Start).count();
}

// The feature and renderer outlive this guard. Detaching joins recorders and
// drains the GPU before the host releases Bindless registrations and textures.
struct FTextures
{
    IRHI& Device;
    FRenderer& Renderer;
    FMaterialPreview* Attached = nullptr;
    std::vector<FTexture> Items;

    ~FTextures() noexcept
    {
        if (!Release()) std::fprintf(stderr, "PCForward asset cleanup deferred to device teardown\n");
    }

    bool Attach(FMaterialPreview& Feature)
    {
        if (Attached || !Renderer.AttachExternalFeature(&Feature)) return false;
        Attached = &Feature;
        return true;
    }

    bool Detach() noexcept
    {
        if (!Attached) return true;
        if (!Renderer.DetachExternalFeature(Attached)) return false;
        return std::exchange(Attached, nullptr)->Materials().WasReleased();
    }

    bool Release() noexcept
    {
        // A failed drain must retain registrations and storage for teardown.
        if (!Detach()) return false;
        if (Items.empty()) return true;
        if (!Device.IsInitialized() || Device.GetDeviceFault() != ERHIDeviceFault::None) return false;
        try
        {
            while (!Items.empty())
            {
                const auto& Texture = Items.back();
                if (Texture.BindlessIndex != KInvalidBindlessIndex)
                    Device.UnregisterBindlessTexture(Texture.BindlessIndex);
                if (Texture.Handle.IsValid()) Device.DestroyTexture(Texture.Handle);
                Items.pop_back();
            }
        }
        catch (...) { return false; }
        return true;
    }

    void Upload()
    {
        constexpr std::array<Pixel, FirstPattern> Swatches{{
            {255,255,255,255}, {255,0,0,255}, {0,255,0,255}, {0,0,255,255}, // white, R, G, B
            {128,128,255,255}, {227,128,207,255}, // flat and tilted tangent normals
            {255,255,255,255}, {185,175,208,255}  // AO, roughness, metallic
        }};
        for (unsigned I = 0; I < TextureCount; ++I)
        {
            std::array<Pixel, 8 * 8> Tiles{};
            for (unsigned J = 0; J < Tiles.size(); ++J)
            {
                const auto Channel = [&](unsigned Phase)
                {
                    return static_cast<std::uint8_t>(60 + (37 * I + Phase + ((J ^ (J / 8)) & 1) * 86) % 196);
                };
                Tiles[J] = I < FirstPattern ? Swatches[I] : Pixel{Channel(0), Channel(73), Channel(147), 255};
            }
            auto& Texture = Items.emplace_back();
            Texture.Desc.Width = Texture.Desc.Height = 8;
            Texture.Desc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
            Texture.Desc.DebugName = "PCForward.Tile";
            Texture.Handle = Device.CreateTexture(Texture.Desc);
            EXPECT(Texture.Handle.IsValid());
            EXPECT(Device.UploadTextureBlocking(Texture.Handle, std::as_bytes(std::span(Tiles))));
            Texture.BindlessIndex = Device.RegisterBindlessTexture(Texture.Handle);
            EXPECT(Texture.BindlessIndex != KInvalidBindlessIndex);
            for (unsigned J = 0; J < I; ++J)
                EXPECT(Items[J].BindlessIndex != Texture.BindlessIndex);
        }
    }
};

void CheckForwardRequirements(const FResolvedRenderCaps& Caps, const FTextures& Textures)
{
    // Synthetic metadata for admission only. The largest dimension and the
    // highest sparse slot belong to different textures, including unused slots
    // that SetAlbedo can select later.
    FScene Scene;
    Scene.Textures.assign(Textures.Items.begin(), Textures.Items.begin() + 2);
    Scene.Textures[0].BindlessIndex = 63;
    Scene.Textures[1].BindlessIndex = 2;
    Scene.Textures[1].Desc.Width = 513;
    const FMaterialPreview Feature(std::move(Scene));
    const auto R = Feature.GetRequirements();
    EXPECT(R.MinBindlessTextures == 64 && R.MinTextureDimension2D == 513);
    auto Limit = Caps;
    Limit.Raw.MaxBindlessTextures = 64;
    Limit.Raw.MaxTextureDimension2D = 513;
    EXPECT(CheckRenderRequirements(R, Limit));
    Limit.Raw.MaxBindlessTextures = 63;
    EXPECT(!CheckRenderRequirements(R, Limit));
    Limit.Raw.MaxBindlessTextures = 64;
    Limit.Raw.MaxTextureDimension2D = 512;
    EXPECT(!CheckRenderRequirements(R, Limit));
    Limit.Raw.MaxTextureDimension2D = 513;
    Limit.Raw.ShaderFormat = ERHIShaderFormat::Dxil;
    EXPECT(!CheckRenderRequirements(R, Limit));
}

void Cube(FScene& Scene)
{
    // Four independent vertices per face retain hard normals and UV seams.
    const auto Face = [&](FVec3 N, FVec3 T)
    {
        const auto Base = static_cast<unsigned>(Scene.Vertices.size());
        for (const FVec2 UV : {FVec2{0,0}, FVec2{1,0}, FVec2{1,1}, FVec2{0,1}})
        {
            const auto P = N + T * (2 * UV.X - 1) + N.Cross(T) * (2 * UV.Y - 1);
            Scene.Vertices.push_back({{P.X,P.Y,P.Z}, {N.X,N.Y,N.Z}, {T.X,T.Y,T.Z,1}, {UV.X,UV.Y}});
        }
        for (const auto I : {0u,1u,2u,0u,2u,3u}) Scene.Indices.push_back(Base + I);
    };
    Face({0,0,1}, {1,0,0});
    Face({0,0,-1}, {-1,0,0});
    Face({1,0,0}, {0,0,-1});
    Face({-1,0,0}, {0,0,1});
    Face({0,1,0}, {1,0,0});
    Face({0,-1,0}, {1,0,0});
}

unsigned Cell(unsigned I, unsigned Side)
{
    // Move the two depth witnesses and their neighbors close to the optic axis.
    return I ^ (Side * (Side / 2) + Side / 2);
}

FScene MakeScene(const FTextures& Assets, unsigned Side)
{
    FScene Scene;
    Cube(Scene);
    Scene.Textures = Assets.Items;
    const unsigned Count = Side * Side;
    Scene.Surfaces.reserve(Count);
    Scene.Objects.reserve(Count + 1);
    const auto Place = [&](unsigned Location, unsigned Material, float Distance)
    {
        const auto Coord = [&](unsigned Grid) { return ((2.f * Grid + 1.f) / Side - 1.f) * Distance; };
        const unsigned Grid = Cell(Location, Side);
        FObject Object;
        Object.Surface = Material;
        Object.PositionScale = {Coord(Grid % Side), Coord(Grid / Side), -Distance, Distance * 0.55f / Side};
        const float Angle = Location < 4 ? 0.f : 0.043f * (Location % 9);
        Object.Rotation = {0, std::sin(Angle), 0, std::cos(Angle)};
        Scene.Objects.push_back(Object);
    };
    for (unsigned I = 0; I < Count; ++I)
    {
        FSurface Surface;
        Surface.Albedo = FirstPattern + I % (TextureCount - FirstPattern);
        Surface.Normal = 4 + I % 2;
        Surface.OcclusionRoughnessMetallic = 6 + (I / 2) % 2;
        Surface.BaseRoughness = {0.65f, 0.45f + (I % 23) * 0.02f, 0.75f, 0.24f + (I % 13) * 0.06f};
        Surface.EmissionMetallic = {0.005f, 0.012f, 0.003f, (I % 11) * 0.09f};
        if (I < 4)
        {
            Surface = {};
            Surface.Albedo = I == 0 ? 2u : I == 1 ? 1u : 0u;
            Surface.Normal = I == 2 ? 5u : 4u;
            Surface.OcclusionRoughnessMetallic = 6;
        }
        Scene.Surfaces.push_back(Surface);
        Place(I, I, I == 0 ? 2.f : 5.f);
    }
    // Draw the farther red cube last. Without reverse-Z the green near sample is lost.
    Place(0, 1, 5.f);
    return Scene;
}

FView View(float Near = 0.1f)
{
    const auto Projection = FMat4::Perspective(std::numbers::pi_v<float> / 2, 1.f, Near, 32.f);
    FView Data;
    std::copy_n(Projection.M, 16, Data.ViewProjection.begin());
    Data.EyeAmbient = {0, 0, 0, 0.16f};
    Data.Sun = {-0.4f, 0.3f, 1.f, 3.f};
    Data.Lamp = {1, 1, -0.25f, 6.f};
    return Data;
}

void WaitForShaders(FMaterialPreview& Feature, IMaterialService& Material)
{
    const auto Deadline = Clock::now() + std::chrono::seconds(20);
    while (!Feature.Materials().IsReady())
    {
        Material.PumpAsyncCompilations();
        if (!Material.GetStats().PendingCompiles || Clock::now() > Deadline)
        {
            if (Feature.Materials().IsReady()) return;
            FMaterialServiceInspectSnapshot Info;
            Material.GetInspectSnapshot(Info);
            for (const auto& Job : Info.Jobs)
                std::fprintf(stderr, "%s %s %s\n", Job.DebugName.c_str(), Job.Diagnostic.Message.c_str(),
                    Job.Diagnostic.RawCompilerLog.c_str());
            throw std::runtime_error("PCForward shader compilation failed or timed out");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

struct FRun
{
    FRenderer& Renderer;
    FMaterialPreview& Feature;
    FTaskSystem& Tasks;
    unsigned Side;
    std::size_t Slot = 0;

    void Advance()
    {
        const auto Number = Tasks.Frame() + 1;
        EXPECT(Tasks.Advance(Number).Frame == Number);
    }

    FRDGExecution Render(const FView& Data)
    {
        const auto Result = Renderer.RenderFrame(Tasks, {.UserFrameData = &Data});
        if (!Result)
        {
            const auto Error = Renderer.GetLastError();
            std::fprintf(stderr, "PCForward rendering failed: %.*s\n", static_cast<int>(Error.size()), Error.data());
        }
        EXPECT(Result && Result.Slot < Slots);
        Slot = Result.Slot;
        return Result;
    }

    double Submit(const FRDGExecution& Result)
    {
        const auto Start = Clock::now();
        EXPECT(Renderer.WaitForSubmissions());
        const auto WaitUs = Micros(Start);
        EXPECT(Result.GetStatus() == ERDGSubmitStatus::Accepted);
        EXPECT(Result.GetSubmitResult().Presentation == ERHIPresentationResult::NotRequested);
        EXPECT(!Renderer.GetMaterial()->HasDirtyParameters(Result.Slot));
        EXPECT(Renderer.GetLastCompileStats().ExecutedPassCount == 3);
        return WaitUs;
    }

    void Draw(const FView& Data)
    {
        Advance();
        Submit(Render(Data));
    }

    std::vector<Pixel> Read(std::size_t SlotIndex) const
    {
        std::uint32_t Width{}, Height{};
        std::vector<std::byte> Data;
        EXPECT(Renderer.GetRDG()->ReadbackRenderTarget(ColorName, SlotIndex, Width, Height, Data));
        EXPECT(Width == Height && Width == Renderer.GetCurrentExtent().Width && Width >= Side * 8);
        EXPECT(Data.size() == Width * Height * sizeof(Pixel));
        std::vector<Pixel> SamplesAtCenters;
        for (unsigned I = 0; I < Side * Side; ++I)
        {
            const unsigned Grid = Cell(I, Side);
            const unsigned X = ((Grid % Side) * 2 + 1) * Width / (2 * Side);
            const unsigned Y = ((Grid / Side) * 2 + 1) * Height / (2 * Side);
            Pixel P{};
            for (unsigned C = 0; C < 4; ++C) P[C] = std::to_integer<std::uint8_t>(Data[(Y * Width + X) * 4 + C]);
            EXPECT(P[3] == 255);
            SamplesAtCenters.push_back(P);
        }
        const auto Gap = (Height / 2 * Width + Width / 2) * 4;
        for (unsigned C = 0; C < 4; ++C) EXPECT(Data[Gap + C] == std::byte{});
        return SamplesAtCenters;
    }

    void CheckBurst(const std::vector<Pixel>& Bright, const std::vector<Pixel>& Dark)
    {
        // One task frame, 64 independent graphs. No per-graph host checkpoint.
        // The final two values differ from each other and all preceding edits.
        constexpr unsigned Count = 64;
        std::array<FRDGExecution, Count> Results;
        const auto Data = View();
        Advance();
        const auto Frame = Tasks.Frame();
        const auto Before = Renderer.GetMaterial()->GetStats();
        const auto Start = Clock::now();
        for (unsigned I = 0; I < Count; ++I)
        {
            const float Blue = I == Count - 2 ? 1.f : I == Count - 1 ? 0.1f : 0.2f + 0.01f * I;
            EXPECT(Feature.Materials().SetTint(0, {0,0,Blue,1}));
            Results[I] = Render(Data);
        }
        const auto ScheduleUs = Micros(Start);
        EXPECT(Renderer.WaitForSubmissions());
        const auto BatchUs = Micros(Start);
        EXPECT(Tasks.Frame() == Frame);
        for (unsigned I = 0; I < Count; ++I)
        {
            EXPECT(Results[I].GetStatus() == ERDGSubmitStatus::Accepted);
            EXPECT(I == 0 || (Results[I].Slot != Results[I - 1].Slot && Results[I].GraphId > Results[I - 1].GraphId));
        }
        const auto After = Renderer.GetMaterial()->GetStats();
        EXPECT(After.ShaderCompileCount == Before.ShaderCompileCount);
        EXPECT(After.ShaderCacheHits - Before.ShaderCacheHits == Count);
        EXPECT(Read(Results[Count - 2].Slot) == Bright && Read(Results.back().Slot) == Dark);
        std::printf("PCForward burst_graphs=%u updates_per_graph=1 checkpoints=1 schedule_us=%.3f "
            "batch_cpu_us=%.3f cpu_graphs_per_second=%.1f\n", Count, ScheduleUs, BatchUs, 1.e6 * Count / BatchUs);
    }

    std::vector<Pixel> CheckOutput()
    {
        // Recording cancellation leaves pending edits for the next admitted slot.
        const auto Epoch = Renderer.GetRHI()->GetCurrentFrameEpoch();
        Advance();
        EXPECT(!Renderer.RenderFrame(Tasks));
        const auto ViewData = View();
        EXPECT(!Renderer.RenderFrame(Tasks, {.UserFrameData = &ViewData, .bPumpMaterial = false}));
        EXPECT(Renderer.GetRHI()->GetCurrentFrameEpoch() == Epoch);
        EXPECT(Renderer.GetMaterial()->HasDirtyParameters(0) && Renderer.GetMaterial()->HasDirtyParameters(1));
        Advance();
        const auto Begin = Clock::now();
        const auto InitialGraph = Render(ViewData);
        const auto RenderUs = Micros(Begin);
        const auto WaitUs = Submit(InitialGraph);
        std::printf("PCForward first_render_us=%.3f first_submit_wait_us=%.3f\n", RenderUs, WaitUs);
        const auto First = Read(Slot);
        EXPECT(First[0][1] > 100 && First[0][0] < 32 && First[0][2] < 32);
        EXPECT(First[1][0] > 100 && First[1][1] < 32);
        EXPECT(First[3][0] > 100 && First[3][1] > 100);
        FRDGGraphInspectSnapshot Graph;
        EXPECT(Renderer.GetRDG()->GetLastCompiledGraphSnapshot(Graph));
        EXPECT(PCColorChecks::CheckGraph(Renderer.GetBlackboard(), Graph, FBindlessPreview::PassName, ColorName, true));
        const auto& Pass = Graph.Passes.front();
        EXPECT(Pass.bAlive && Pass.ReadResources.size() == TextureCount + 5 && Pass.WriteResources.size() == 2);
        EXPECT(std::ranges::count(Pass.ReadResources, "PCForward.Bindless") == TextureCount);
        EXPECT(std::ranges::count(Pass.WriteResources, "PCForward.Depth") == 1);
        // Use only a known ambient term. Green must stay at 4.0 through
        // forward shading, then become 4/(1+4) once in the shared post pass.
        auto Hdr = ViewData;
        Hdr.Sun[3] = Hdr.Lamp[3] = 0.f;
        Hdr.EyeAmbient[3] = 4.f;
        Draw(Hdr);
        const auto Witness = Read(Slot);
        EXPECT(std::abs(int(Witness[0][1]) - 204) <= 1 && Witness[0][0] == 0 && Witness[0][2] == 0);

        // Exclude only the nearest cube. Now the later red cube must be visible.
        Draw(View(3.f));
        const auto Far = Read(Slot);
        EXPECT(Far[0][0] > 100 && Far[0][1] < 32);
        EXPECT(!Feature.Materials().SetAlbedo(0, TextureCount) && !Feature.Materials().SetTint(Side * Side, {}));
        EXPECT(Feature.Materials().SetAlbedo(0, 3) && Feature.Materials().SetNormalScale(2, 0));
        EXPECT(Feature.Materials().SetBaseRoughness(3, {1,0,0,0.7f}));
        Draw(ViewData);
        const auto Changed = Read(Slot);
        EXPECT(Changed[0][2] > 100 && Changed[0][1] < 32 && Changed[1] == First[1]);
        EXPECT(Changed[2][0] > First[2][0] + 30);
        EXPECT(Changed[3][0] > 100 && Changed[3][1] < 32);
        EXPECT(std::equal(First.begin() + 4, First.end(), Changed.begin() + 4));
        const auto BrightSlot = Slot;
        EXPECT(Feature.Materials().SetTint(0, {0,0,0.1f,1}));
        Draw(ViewData);
        const auto Dark = Read(Slot);
        EXPECT(Slot != BrightSlot && Read(BrightSlot) == Changed);
        EXPECT(Dark[0][2] > Dark[0][0] + 15 && Dark[0][2] > Dark[0][1] + 15);
        EXPECT(Dark[0][2] > 20 && Dark[0][2] + 45 < Changed[0][2]);
        EXPECT(std::equal(Changed.begin() + 1, Changed.end(), Dark.begin() + 1));
        Draw(ViewData);
        EXPECT(Read(0) == Dark && Read(1) == Dark);
        CheckBurst(Changed, Dark);

        EXPECT(Feature.Materials().SetTint(0, {1,1,1,1}) && Feature.Materials().SetAlbedo(0, 2));
        EXPECT(Feature.Materials().SetNormalScale(2, 1) && Feature.Materials().SetBaseRoughness(3, {1,1,1,0.7f}));
        EXPECT(Renderer.NotifyResize({Resolution / 2, Resolution / 2}));
        Draw(ViewData);
        EXPECT(Read(Slot)[0][1] > 100);
        EXPECT(Renderer.NotifyResize({Resolution, Resolution}));
        Draw(ViewData);
        EXPECT(Read(Slot) == First);
        return First;
    }
};

struct FTimes
{
    std::vector<double> Values;
    void Print(const char* Name)
    {
        if (Values.empty())
        {
            std::printf(" %s_us_p50=NA %s_us_p95=NA", Name, Name);
            return;
        }
        std::ranges::sort(Values);
        const auto At = [&](unsigned Percent) { return Values[(Values.size() * Percent + 99) / 100 - 1]; };
        std::printf(" %s_us_p50=%.3f %s_us_p95=%.3f", Name, At(50), Name, At(95));
    }
};

enum class EEdit { Clean, Mixed, Tint };

// Keep the last value for each parameter across densities and warmups. Prepare
// and validate changes before timing the actual Material service calls.
struct FSurfaceState
{
    FVec4 BaseRoughness;
    unsigned Albedo;
    float NormalScale = 1.f;
    FVec4 Tint{1,1,1,1};
};

struct FEdit
{
    enum class EField { BaseRoughness, NormalScale, Albedo, Tint };
    EField Field;
    unsigned Surface;
    FVec4 Value{};
    unsigned Texture = 0;

    bool Apply(FMaterialPreview& Feature) const
    {
        switch (Field)
        {
        case EField::BaseRoughness: return Feature.Materials().SetBaseRoughness(Surface, Value);
        case EField::NormalScale:   return Feature.Materials().SetNormalScale(Surface, Value.X);
        case EField::Albedo:        return Feature.Materials().SetAlbedo(Surface, Texture);
        case EField::Tint:          return Feature.Materials().SetTint(Surface, Value);
        }
        return false;
    }
};

struct FMeasuredScene
{
    EEdit Mode;
    unsigned Stride;
    std::vector<FSurfaceState> History;
    std::array<std::vector<Pixel>, Slots> Centers;
};

// Rebuild the final image from the CPU state, without replaying any of the
// measured edit lists. Rotate the surface table and remap the object stream
// so high logical indices exercise different material slots on the second run.
void CheckMeasuredScene(FRun& Run, FTextures& Textures, const FMeasuredScene& Result,
    const std::vector<Pixel>& Previous)
{
    auto Scene = MakeScene(Textures, Run.Side);
    const auto Count = Run.Side * Run.Side;
    EXPECT(Count == Result.History.size() && Count == Previous.size());
    const auto Remap = [Count](unsigned Index) { return (Index + Count / 2) % Count; };
    std::rotate(Scene.Surfaces.begin(), Scene.Surfaces.begin() + Count / 2, Scene.Surfaces.end());
    for (auto& Object : Scene.Objects) Object.Surface = Remap(Object.Surface);
    for (unsigned I = 0; I < Count; ++I)
    {
        auto& Surface = Scene.Surfaces[Remap(I)];
        const auto& State = Result.History[I];
        // Bake CustomData into the initial uniforms using ReadSurface's
        // multiplication order. Leave the fresh instance's tint at identity.
        Surface.Albedo = State.Albedo;
        Surface.BaseRoughness = State.BaseRoughness;
        Surface.BaseRoughness.X *= State.Tint.X;
        Surface.BaseRoughness.Y *= State.Tint.Y;
        Surface.BaseRoughness.Z *= State.Tint.Z;
        Surface.EmissionMetallic.X *= State.Tint.W;
        Surface.EmissionMetallic.Y *= State.Tint.W;
        Surface.EmissionMetallic.Z *= State.Tint.W;
    }

    FMaterialPreview Fresh(std::move(Scene));
    EXPECT(Textures.Attach(Fresh));
    struct FDetachOnError
    {
        FTextures& Owner;
        ~FDetachOnError()
        {
            if (!Owner.Detach() && Owner.Attached)
            {
                // A failed drain must still relinquish the external feature
                // while it is alive. Device teardown owns any unsafe resources.
                Owner.Renderer.Shutdown();
                Owner.Attached = nullptr;
            }
        }
    } Guard{Textures};
    WaitForShaders(Fresh, *Run.Renderer.GetMaterial());
    // NormalScale has no FSurface initializer. Populate it once, densely,
    // before the first upload and in a different order from the measured path.
    for (unsigned I = Count; I-- > 0;)
        EXPECT(Fresh.Materials().SetNormalScale(Remap(I), Result.History[I].NormalScale));
    FRun Reference{Run.Renderer, Fresh, Run.Tasks, Run.Side};
    Reference.Draw(View());
    const auto Expected = Reference.Read(Reference.Slot);
    EXPECT(Textures.Detach());

    unsigned Changed = 0, HighChanged = 0;
    for (unsigned I = 0; I < Count; ++I)
    {
        if (Expected[I] != Previous[I])
        {
            ++Changed;
            if (I >= Count - Run.Side) ++HighChanged;
        }
        for (unsigned Slot = 0; Slot < Slots; ++Slot)
        {
            const auto& Actual = Result.Centers[Slot][I];
            if (Actual == Expected[I]) continue;
            std::fprintf(stderr, "PCForward pixel mismatch stride=%u slot=%u surface=%u "
                "expected=(%d,%d,%d,%d) actual=(%d,%d,%d,%d)\n", Result.Stride, Slot, I,
                Expected[I][0], Expected[I][1], Expected[I][2], Expected[I][3],
                Actual[0], Actual[1], Actual[2], Actual[3]);
            throw std::runtime_error("PCForward material history mismatch");
        }
    }
    // CheckOutput restores its probes. The clean reference must equal the
    // original baseline. Every edited workload must visibly affect high IDs.
    if (Result.Mode == EEdit::Clean) EXPECT(Changed == 0);
    else EXPECT(HighChanged > 0);
    std::printf("PCForward verified_centers=%u slots=%u stride=%u changed=%u high_changed=%u\n",
        Count, Slots, Result.Stride, Changed, HighChanged);
}

FMeasuredScene Measure(FRun& Run, std::vector<FSurfaceState>& History, EEdit Mode, unsigned Stride)
{
    auto& Renderer = Run.Renderer;
    auto& Material = *Renderer.GetMaterial();
    const unsigned Count = Run.Side * Run.Side;
    const unsigned Updates = Mode == EEdit::Clean ? 0 : Count / Stride;
    const auto StartStats = Material.GetStats();
    const auto Counters = Renderer.GetRHI()->GetCounters();
    const auto ViewData = View();
    constexpr unsigned Warmup = 8;
    constexpr unsigned PatternCount = TextureCount - FirstPattern;
    std::bitset<PatternCount> Used;
    unsigned TextureChanges = 0;
    std::vector<FEdit> Edits(Updates);
    const auto Prepare = [&](unsigned Frame)
    {
        using Field = FEdit::EField;
        for (unsigned J = 0; J < Updates; ++J)
        {
            const unsigned I = J * Stride + Frame % Stride;
            auto& Old = History[I];
            const float T = (I * 7 + Frame * 13) % 100 * 0.01f;
            if (Mode == EEdit::Tint)
            {
                const FVec4 Next{T, 1.f - T, 0.3f, 1.f};
                EXPECT(Next != Old.Tint);
                Edits[J] = {Field::Tint, I, Next};
                Old.Tint = Next;
                continue;
            }
            switch ((J + Frame) % 3)
            {
            case 0:
            {
                const FVec4 Next{Old.BaseRoughness.X < 0.7f ? 0.8f : 0.6f, T, 1.f - T, 0.24f + T * 0.6f};
                EXPECT(Next != Old.BaseRoughness);
                Edits[J] = {Field::BaseRoughness, I, Next};
                Old.BaseRoughness = Next;
                break;
            }
            case 1:
            {
                const float Next = Old.NormalScale > 0.75f ? 0.2f + T * 0.5f : 0.8f + T * 0.5f;
                EXPECT(Next != Old.NormalScale);
                Edits[J] = {Field::NormalScale, I, {Next,0,0,0}};
                Old.NormalScale = Next;
                break;
            }
            case 2:
            {
                const unsigned Next = FirstPattern + (Old.Albedo < FirstPattern
                    ? Old.Albedo : (Old.Albedo - FirstPattern + 1) % PatternCount);
                EXPECT(Next != Old.Albedo && Next < TextureCount);
                Edits[J] = {Field::Albedo, I, {}, Next};
                Old.Albedo = Next;
                if (Frame >= Warmup)
                {
                    Used.set(Next - FirstPattern);
                    ++TextureChanges;
                }
                break;
            }
            }
        }
    };
    const auto Apply = [&] { for (const auto& Edit : Edits) EXPECT(Edit.Apply(Run.Feature)); };

    const auto Start = Clock::now();
    for (unsigned Frame = 0; Frame < Warmup; ++Frame)
    {
        Prepare(Frame);
        Apply();
        Run.Draw(ViewData);
    }
    const auto WarmUs = Micros(Start);

    FTimes Update, Render, Wait, GPU, Total;
    const bool Timed = Renderer.GetRHI()->GetMaxGpuIntervalsPerSlot() > 0;
    std::array<std::uint64_t, Slots> Expected{};
    std::vector<FRDGPassGpuTiming> Times;
    const auto BeforeHits = Material.GetStats().ShaderCacheHits;
    unsigned Hits = 0;
    // GPU queries are read only upon re-entry into the same render slot.
    // Two trailing draws retire the measured graphs without counting their CPU times.
    for (unsigned Frame = 0; Frame < Samples + Slots; ++Frame)
    {
        if (Frame < Samples) Prepare(Warmup + Frame);
        if (Frame == Samples) Hits = Material.GetStats().ShaderCacheHits - BeforeHits;
        Run.Advance();
        const auto BeginEdit = Clock::now();
        if (Frame < Samples) Apply();
        const auto UpdateUs = Micros(BeginEdit);
        const auto BeginRecord = Clock::now();
        const auto Graph = Run.Render(ViewData);
        const auto RenderUs = Micros(BeginRecord);
        const auto WaitUs = Run.Submit(Graph);
        if (Frame < Samples)
        {
            Update.Values.push_back(UpdateUs);
            Render.Values.push_back(RenderUs);
            Wait.Values.push_back(WaitUs);
        }
        if (Frame < Samples)
        {
            const auto& Stats = Renderer.GetLastCompileStats();
            EXPECT(Stats.TransientTextureCount == 3 && Stats.Transient.TextureCreates == 0);
            EXPECT(Stats.TransientBufferCount == 1 && Stats.Transient.BufferCreates == 0);
        }
        auto& Previous = Expected[Graph.Slot];
        if (Timed && Previous != 0)
        {
            EXPECT(Renderer.GetRDG()->GetLastGraphGpuTimings(Times));
            Total.Values.push_back(PCColorChecks::TotalGpuUs(Times, Previous, FBindlessPreview::PassName));
            GPU.Values.push_back(Times.front().DurationMs * 1000);
        }
        Previous = Frame < Samples ? Graph.GraphId : 0;
    }
    EXPECT(GPU.Values.size() == (Timed ? Samples : 0u));
    const auto EndStats = Material.GetStats();
    EXPECT(EndStats.ShaderCompileCount == StartStats.ShaderCompileCount);
    EXPECT(EndStats.GraphicsPipelineCount == 1 && EndStats.SsboResizeCount == StartStats.SsboResizeCount);
    EXPECT(Hits == Samples);
    if (Mode == EEdit::Mixed) EXPECT(Used.all() && TextureChanges == Samples * Updates / 3);
    EXPECT(Renderer.GetRHI()->GetCounters().BlockingUploads == Counters.BlockingUploads);
    EXPECT(Renderer.GetRHI()->GetCounters().Readbacks == Counters.Readbacks);

    const auto* Edit = Mode == EEdit::Mixed ? "uniform_texture" : Mode == EEdit::Tint ? "custom" : "clean";
    std::printf("PCForward instances=%u objects=%u draws=1 textures=%u updates=%u mode=%s frames=%u "
        "warmup_frames=%u warmup_us=%.3f gpu_samples=%zu pso_hits=%u texture_changes=%u unique_patterns=%zu",
        Count, Count + 1, TextureCount, Updates, Edit, Samples, Warmup, WarmUs, GPU.Values.size(),
        Hits, TextureChanges, Used.count());
    Update.Print("update");
    Render.Print("render");
    Wait.Print("submit_wait");
    GPU.Print("gpu");
    Total.Print("gpu_sum");
    std::printf("\n");

    // Both trailing graphs used the last measured state. Only now perform
    // blocking readbacks, after all counters and timing samples are finalized.
    FMeasuredScene Result{Mode, Stride, History, {}};
    for (unsigned Slot = 0; Slot < Slots; ++Slot)
    {
        EXPECT(!Material.HasDirtyParameters(Slot));
        Result.Centers[Slot] = Run.Read(Slot);
        EXPECT(Result.Centers[Slot].size() == Count);
    }
    return Result;
}

// Keep the parameter layout identical while varying actual fragment work.
// Each bit enables a separate surface operation in a project-authored master.
std::string Finish(unsigned Mask, bool Revised)
{
    std::string Code(FBindlessPreview::StandardSurface());
    if (Mask & 1) Code += "s.Albedo *= mix(vec3(0.55), vec3(1.0), smoothstep(0.1, 0.8, mp.UV.x));\n";
    if (Mask & 2) Code += "s.Roughness = mix(s.Roughness, 0.25, pow(1.0 - abs(s.Normal.z), 2.0));\n";
    if (Mask & 4) Code += "s.Emission += vec3(0.25,0.04,0.0) * (0.5 + 0.5 * sin(mp.WorldPos.x * 25.0));\n";
    if (Mask & 8) Code += "s.Albedo = mix(s.Albedo, s.Albedo.bgr, 0.5 * MahoSampleTexture2D(PARAM_OrmMap, mp.UV * 2.0).b);\n";
    if (Revised) Code += "s.Emission.b += " + std::to_string(Mask + 4) + ".0 / 8.0;\n";
    return Code;
}

void CheckPrograms(FRenderer& Renderer, FTaskSystem& Tasks, unsigned Side, FTextures& Textures, std::optional<FMaterialPreview>& Feature, unsigned Programs)
{
    EXPECT(Textures.Detach());
    auto& Material = *Renderer.GetMaterial();
    auto Scene = MakeScene(Textures, Side);
    for (unsigned I = 0; I < Programs; ++I) Scene.SurfacePrograms.push_back(Finish(I, false));
    const unsigned Count = Side * Side;
    Scene.PipelinePolicy = EMaterialPipelinePolicy::AllowFallback;
    const auto Group = [Programs](unsigned I) { return (I * 7u + 1u) % Programs; };
    for (unsigned I = 0; I < Count; ++I) Scene.Surfaces[I].Program = Group(I);
    auto& Multi = Feature.emplace(std::move(Scene));
    FRun Batch{Renderer, Multi, Tasks, Side};
    const auto Begin = Clock::now();
    EXPECT(Textures.Attach(Multi) && Multi.Materials().GetDrawCount() == Programs);
    WaitForShaders(Multi, Material);
    auto Data = View();
    Batch.Draw(Data);
    const auto InitialUs = Micros(Begin);
    EXPECT(Material.GetStats().MaterialCount == Programs && Material.GetStats().GraphicsPipelineCount == Programs);
    const auto Baseline = Batch.Read(Batch.Slot);

    // First edit one master, then replace all others in a single burst.
    // Unaffected groups must keep identical pixels while the changed groups
    // pick up the new shader. All reads and compile waits are outside steady state.
    std::array<double, 2> UpdateUs{}, ReadyUs{};
    std::array<unsigned, 2> Drawn{};
    auto PreviousPixels = Baseline;
    // After all exact PSOs exist, explicitly permit the previous compatible
    // version during a live edit. The driver continues rendering during both
    // shader compilation and asynchronous pipeline creation.
    Material.SetAsyncPsoCreationEnabled(true);
    EXPECT(Material.IsAsyncPsoCreationEnabled());
    const auto BeforeReload = Material.GetStats().AsyncPsoBuilds;
    for (unsigned Round = 0; Round < 2; ++Round)
    {
        const auto Edit = Clock::now();
        const auto End = Round == 0 ? 1u : Programs;
        for (unsigned I = Round; I < End; ++I) EXPECT(Multi.Materials().UpdateProgram(I, Finish(I, true)));
        UpdateUs[Round] = Micros(Edit);
        Batch.Draw(Data);
        ++Drawn[Round];
        // At least one pump must dispatch and collect the replacement PSO.
        // The first draw still consumes the exact, previously published PSO.
        EXPECT(Batch.Read(Batch.Slot) == PreviousPixels);
        const auto Deadline = Edit + std::chrono::seconds(30);
        do
        {
            EXPECT(Clock::now() < Deadline);
            Batch.Draw(Data);
            ++Drawn[Round];
        } while (!Multi.Materials().IsReady() || Material.GetStats().PendingPsoCreates);
        ReadyUs[Round] = Micros(Edit);
        const auto Changed = Batch.Read(Batch.Slot);
        PreviousPixels = Changed;
        for (unsigned I = 0; I < Count; ++I)
        {
            if (Group(I) >= End) EXPECT(Changed[I] == Baseline[I]);
            else EXPECT(Changed[I][2] > Baseline[I][2] && Changed[I][0] == Baseline[I][0]
                && Changed[I][1] == Baseline[I][1]);
        }
    }
    Material.SetAsyncPsoCreationEnabled(false);
    const auto Stats = Material.GetStats();
    EXPECT(Stats.AsyncPsoBuilds - BeforeReload == Programs);
    EXPECT(Stats.GraphicsPipelineCount == Programs && !Stats.PendingCompiles);
    std::printf("PCForward programs=%u attach_compile_first_submit_us=%.3f edit_one_us=%.3f "
        "one_to_submit_us=%.3f edit_others_us=%.3f others_to_submit_us=%.3f ddc_hits=%u live_graphs_one=%u live_graphs_others=%u\n",
        Programs, InitialUs, UpdateUs[0], ReadyUs[0], UpdateUs[1], ReadyUs[1], Stats.DdcHits, Drawn[0], Drawn[1]);

    // A single task frame and checkpoint. The last two slots have contrasting
    // inputs. Use the exact same geometry, mappings and programs throughout.
    const auto Lit = Batch.Read(Batch.Slot);
    constexpr unsigned Graphs = 64;
    std::array<FRDGExecution, Graphs> Results;
    FTimes Update, Render;
    Batch.Advance();
    const auto Counters = Renderer.GetRHI()->GetCounters();
    const auto Start = Clock::now();
    for (unsigned I = 0; I < Graphs; ++I)
    {
        const auto Tint = I % 2 ? FVec4{1,1,1,1} : FVec4{0,0,0,0};
        const auto Edit = Clock::now();
        for (unsigned J = 0; J < Count; ++J) EXPECT(Multi.Materials().SetTint(J, Tint));
        Update.Values.push_back(Micros(Edit));
        const auto Record = Clock::now();
        const auto Result = Batch.Render(Data);
        Results[I] = Result;
        Render.Values.push_back(Micros(Record));
    }
    EXPECT(Renderer.WaitForSubmissions());
    const auto Elapsed = Micros(Start);
    for (const auto& Result : Results) EXPECT(Result.GetStatus() == ERDGSubmitStatus::Accepted);
    const auto Final = Material.GetStats();
    EXPECT(Final.ShaderCompileCount == Stats.ShaderCompileCount && Final.SsboResizeCount == Stats.SsboResizeCount);
    EXPECT(Final.GraphicsPipelineCount == Programs && Final.ShaderCacheHits - Stats.ShaderCacheHits == Graphs * Programs);
    EXPECT(Renderer.GetRHI()->GetCounters().BlockingUploads == Counters.BlockingUploads);
    EXPECT(Renderer.GetRHI()->GetCounters().Readbacks == Counters.Readbacks);
    EXPECT(Batch.Read(Results.back().Slot) == Lit);
    const auto Dim = Batch.Read(Results[Graphs - 2].Slot);
    for (unsigned I = 0; I < Count; ++I) EXPECT(Dim[I] != Lit[I]);
    // Isolate each group's program number in the blue channel. With no
    // lights and zero tint, the expected value follows directly from x/(1+x).
    auto Marker = View();
    Marker.Sun[3] = Marker.Lamp[3] = Marker.EyeAmbient[3] = 0;
    for (unsigned J = 0; J < Count; ++J) EXPECT(Multi.Materials().SetTint(J, {}));
    Batch.Draw(Marker);
    const auto Markers = Batch.Read(Batch.Slot);
    for (unsigned I = 0; I < Count; ++I)
    {
        const float K = float(Group(I) + 4u);
        EXPECT(std::abs(float(Markers[I][2]) - 255.f * K / (8.f + K)) <= 1.f);
    }
    for (unsigned J = 0; J < Count; ++J) EXPECT(Multi.Materials().SetTint(J, {1,1,1,1}));
    std::printf("PCForward mode=continuous instances=%u programs=%u draws=%zu graphs=%u changes=%u "
        "pso_hits=%u cpu_us_per_graph=%.3f", Count, Programs, Multi.Materials().GetDrawCount(),
        Graphs, Count * Graphs, Graphs * Programs, Elapsed / Graphs);
    Update.Print("update");
    Render.Print("render");
    std::printf("\n");

    // Timers are asynchronous. Sample a separate run with one CPU submission
    // checkpoint per graph. Both trailing graphs are outside the sample set.
    if (Renderer.GetRHI()->GetMaxGpuIntervalsPerSlot())
    {
        FTimes GPU, Total;
        std::array<std::uint64_t, Slots> Previous{};
        std::vector<FRDGPassGpuTiming> Times;
        for (unsigned I = 0; I < Samples + Slots; ++I)
        {
            Batch.Advance();
            const auto Result = Batch.Render(Data);
            Batch.Submit(Result);
            auto& Id = Previous[Result.Slot];
            if (Id)
            {
                EXPECT(Renderer.GetRDG()->GetLastGraphGpuTimings(Times));
                Total.Values.push_back(PCColorChecks::TotalGpuUs(Times, Id, FBindlessPreview::PassName));
                GPU.Values.push_back(Times.front().DurationMs * 1000);
            }
            Id = I < Samples ? Result.GraphId : 0;
        }
        EXPECT(GPU.Values.size() == Samples);
        std::printf("PCForward mode=programs_timed instances=%u programs=%u gpu_samples=%zu",
            Count, Programs, GPU.Values.size());
        GPU.Print("gpu");
        Total.Print("gpu_sum");
        std::printf("\n");
    }
}

class FForwardTests final : public FEngineBase
{
    bool Stress = false;
    struct FEarlyExit {};

    bool OnParseCommandLine(int Argc, const char* const* Argv) override
    {
        for (int I = 1; I < Argc; ++I)
            if (std::string_view(Argv[I]) == "--stress") Stress = true;
        return true;
    }

    void ExerciseScene(IRHI& Device, FRenderer& Renderer, std::optional<FMaterialPreview>& Feature,
        std::size_t OriginalDescriptors, unsigned Side)
    {
        auto& Mat = *Renderer.GetMaterial();
        const auto Initial = Mat.GetStats();
        const auto Small = Mat.GetParameterSnapshot(0);
        FTextures Textures{Device, Renderer, nullptr, {}};
        const auto Upload = Clock::now();
        Textures.Upload();
        const auto UploadUs = Micros(Upload);
        FRHIResourceInspectStats During{};
        Device.GetResourceInspectStats(During);
        EXPECT(During.BindlessOccupiedCount == OriginalDescriptors + TextureCount);
        CheckForwardRequirements(Renderer.GetResolvedCaps(), Textures);

        for (auto Format : {ERHIFormat::R32_UInt, ERHIFormat::R32G32_UInt,
            ERHIFormat::D32_SFloat, ERHIFormat::Unknown})
        {
            auto Invalid = MakeScene(Textures, 2);
            Invalid.Textures[0].Desc.Format = Format;
            Feature.emplace(std::move(Invalid));
            EXPECT(!Textures.Attach(*Feature) && Renderer.GetFeatureCount() == 2);
        }
        auto Scene = MakeScene(Textures, Side);
        std::vector<FSurfaceState> History;
        History.reserve(Scene.Surfaces.size());
        for (const auto& Surface : Scene.Surfaces)
            History.push_back({Surface.BaseRoughness, Surface.Albedo});
        Feature.emplace(std::move(Scene));

        // Reserve the real pass. Attachment must unwind its already acquired
        // factory and model while preserving the output and existing template.
        const auto* Reserved = &FBindlessPreview::OpaqueTemplate();
        EXPECT(Mat.RegisterPassTemplate(Reserved));
        EXPECT(!Textures.Attach(*Feature));
        EXPECT(Feature->Materials().WasReleased() && !Feature->Materials().IsReady() && Renderer.GetFeatureCount() == 2);
        EXPECT(Renderer.GetRDG()->HasRenderTarget(ColorName));
        EXPECT(Mat.FindPassTemplate(Reserved->GetName()) == Reserved);
        const auto RolledBack = Mat.GetStats();
        EXPECT(RolledBack.VertexFactoryCount == Initial.VertexFactoryCount
            && RolledBack.ShadingModelCount == Initial.ShadingModelCount
            && RolledBack.PassTemplateCount == Initial.PassTemplateCount + 1);
        EXPECT(Mat.UnregisterPassTemplate(Reserved->GetName()));

        const auto Attach = Clock::now();
        EXPECT(Textures.Attach(*Feature));
        const auto AttachUs = Micros(Attach);
        EXPECT(!Renderer.SetFeatureEnabled(Feature->GetName(), false));
        EXPECT(Renderer.GetActiveFeatureCount() == 3);
        const auto Large = Mat.GetParameterSnapshot(0);
        EXPECT(Large.Revision != Small.Revision && Large.Buffer != Small.Buffer);
        EXPECT(Large.BufferDesc.SizeBytes > Small.BufferDesc.SizeBytes);
        EXPECT(Mat.TryFlushDirtyParameters(0, Small.Revision) == EMaterialFlushResult::StaleSnapshot);
        EXPECT(Large.Constants.MaxInstances >= Side * Side);
        EXPECT(Large.Buffer != Mat.GetParameterSnapshot(1).Buffer);
        auto Unsupported = Renderer.GetResolvedCaps();
        Unsupported.bBindlessActive = false;
        std::string Missing;
        EXPECT(!CheckRenderRequirements(Feature->GetRequirements(), Unsupported, &Missing));
        EXPECT(Missing.find("Bindless") != std::string::npos && Missing.find("disabled") != std::string::npos);
        const auto Compile = Clock::now();
        WaitForShaders(*Feature, Mat);
        std::printf("PCForward texture_upload_us=%.3f cold_attach_us=%.3f shader_wait_us=%.3f\n",
            UploadUs, AttachUs, Micros(Compile));

        FRun Run{Renderer, *Feature, TaskSystem(), Side};
        const auto Baseline = Run.CheckOutput();
        const auto Ready = Mat.GetStats();
        EXPECT(Ready.InstanceCount == Side * Side && Ready.MaterialCount == 1);
        EXPECT(Ready.GraphicsPipelineCount == 1 && Ready.PendingCompiles == 0);
        std::printf("PCForward shaders=%u pipelines=%u resizes=%u ddc_hits=%u\n",
            Ready.ShaderCompileCount, Ready.GraphicsPipelineCount, Ready.SsboResizeCount, Ready.DdcHits);

        std::vector<FMeasuredScene> Cases;
        Cases.push_back(Measure(Run, History, EEdit::Clean, 1));
        if (Stress) Cases.push_back(Measure(Run, History, EEdit::Mixed, 16));
        Cases.push_back(Measure(Run, History, EEdit::Mixed, 1));
        Cases.push_back(Measure(Run, History, EEdit::Tint, 1));
        EXPECT(Device.GetCounters().ValidationErrors == 0);
        EXPECT(Textures.Detach());
        for (std::size_t I = 0; I < Cases.size(); ++I)
            CheckMeasuredScene(Run, Textures, Cases[I], I == 0 ? Baseline : Cases[I - 1].Centers[0]);
        EXPECT(Feature->Materials().WasReleased() && !Feature->Materials().IsReady());
        EXPECT(Renderer.GetRDG()->HasRenderTarget(ColorName));
        const auto Restored = Mat.GetStats();
        EXPECT(Restored.InstanceCount == Initial.InstanceCount && Restored.MaterialCount == Initial.MaterialCount);
        EXPECT(Restored.VertexFactoryCount == Initial.VertexFactoryCount
            && Restored.ShadingModelCount == Initial.ShadingModelCount && Restored.PassTemplateCount == Initial.PassTemplateCount);

        // Reallocated material slots need not match object order.
        EXPECT(Textures.Attach(*Feature));
        WaitForShaders(*Feature, Mat);
        for (unsigned I = 0; I < Slots; ++I) Run.Draw(View());
        EXPECT(Run.Read(0) == Baseline && Run.Read(1) == Baseline);
        CheckPrograms(Renderer, TaskSystem(), Side, Textures, Feature, Stress ? 16u : 4u);
        // Leave a real submission outstanding. Both exit paths must detach
        // and release the same registrations while the device is still alive.
        FRun Pending{Renderer, *Feature, TaskSystem(), Side};
        Pending.Advance();
        (void)Pending.Render(View());
        if (Stress) throw FEarlyExit{};
        EXPECT(Textures.Release());
    }

    int OnRun() override
    {
        const unsigned Side = Stress ? 64u : 32u;
        const auto Start = Clock::now();
        auto Device = GetRHI();
        EXPECT(Device);
        std::optional<FMaterialPreview> Feature;
        TPostProcessRenderFeature<FDesktopPostProcessTraits> Post(FPostProcessConfig{.ToneMapping = EToneMapping::Reinhard});
        TOutputRenderFeature<FOutputTraits> Output(FOutputConfig{.TargetName = ColorName, .Encoding = EOutputEncoding::Linear});
        FRenderer Renderer;
        EXPECT(Renderer.AttachExternalFeature(&Post) && Renderer.AttachExternalFeature(&Output));
        FRenderFrameworkDesc Desc;
        Desc.DebugName = "PCForward";
        Desc.InitialExtent = {Resolution, Resolution};
        Desc.FramesInFlight = Slots;
        if (!Renderer.Initialize(WorkerPool(), std::move(Desc)))
        {
            const auto Error = Renderer.GetLastError();
            std::fprintf(stderr, "PCForward requires Bindless. Initialization failed: %.*s\n",
                static_cast<int>(Error.size()), Error.data());
            return 1;
        }
        const auto& Caps = Renderer.GetResolvedCaps();
        std::printf("PCForward bindless=%u capacity=%u width=%u height=%u slots=%u init_us=%.3f\n",
            unsigned(Caps.bBindlessActive), Caps.Raw.MaxBindlessTextures, Resolution, Resolution, Slots, Micros(Start));
        EXPECT(Caps.bBindlessActive && Caps.bReverseZ && !Device->HasPresentationSurface());
        EXPECT(Renderer.GetRDG()->GetSlotCount() == Slots);
        FRHIResourceInspectStats Before{}, After{};
        Device->GetResourceInspectStats(Before);
        bool Unwound = false;
        try { ExerciseScene(*Device, Renderer, Feature, Before.BindlessOccupiedCount, Side); }
        catch (FEarlyExit) { Unwound = true; }
        EXPECT(Unwound == Stress && Device->IsInitialized());
        EXPECT(Feature && Feature->Materials().WasReleased() && Renderer.GetFeatureCount() == 2);
        EXPECT(Renderer.GetRDG()->HasRenderTarget(ColorName));
        EXPECT(Renderer.DetachExternalFeature(&Output) && !Renderer.GetRDG()->HasRenderTarget(ColorName));
        EXPECT(Renderer.DetachExternalFeature(&Post) && Renderer.GetFeatureCount() == 0);
        EXPECT(Renderer.GetMaterial()->GetStats().InstanceCount == 0);
        Device->GetResourceInspectStats(After);
        EXPECT(After.BindlessOccupiedCount == Before.BindlessOccupiedCount);
        EXPECT(Device->GetCounters().ValidationErrors == 0);
        Renderer.Shutdown();
        EXPECT(!Device->IsInitialized());

        // Required feature failure after service initialization must unwind
        // device, RDG and Material. No real scene means there is nothing to draw.
        EXPECT(Renderer.AddFeature<FMaterialPreview>(FScene{}));
        EXPECT(!Renderer.Initialize(WorkerPool()));
        EXPECT(Renderer.GetLastError().find("OnAttach") != std::string_view::npos);
        EXPECT(!Renderer.IsInitialized() && !Device->IsInitialized());
        EXPECT(!Renderer.GetRDG() && !Renderer.GetMaterial() && !Renderer.GetRHI());
        Renderer.Shutdown();
        std::printf("PCForward passed\n");
        return 0;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FForwardTests)
