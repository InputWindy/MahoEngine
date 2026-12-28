// Copyright (c) 2026 Maho Engine contributors.
#include "Game.h"
#include "Atlas.h"

#include <Input/IInputFrames.h>
#include <OutputRenderFeature/OutputRenderFeature.h>
#include <RenderFramework/RenderFramework.h>
#include <Window/IWindow.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <thread>

namespace Maho::LuaGame
{
namespace
{
using FClock = std::chrono::steady_clock;
using FCanvas = Sprite::TSpriteRenderFeature<Sprite::TCanvasTraits<FDisplayColor>>;
using FPacket = Sprite::TCanvasRequest<FDisplayColor>;

struct FPolicy : TRenderTraits<ERenderProfile::Canvas2D>
{
    static constexpr bool bHasInlineFrameHooks = true;
    static void OnBeforeRecordInline(const FRenderFrameContext& Ctx)
    {
        if (!Ctx.UserFrameData || !Ctx.Blackboard) return Ctx.RequestAbort();
        Ctx.Blackboard->Emplace<FPacket>(*static_cast<const FPacket*>(Ctx.UserFrameData));
    }
};

struct FOfflinePolicy : FPolicy
{
    static constexpr bool bUseWindowSurface = false;
    static constexpr bool bPreferDirectSwapchain = false;
};

bool WarmUp(IMaterialService& Material, const FAtlas& Atlas, auto Pump)
{
    const auto Deadline = FClock::now() + std::chrono::seconds(30);
    while (!Material.IsPermutationReady(Atlas.Plain, Sprite::FactoryName, Sprite::PassName))
    {
        Material.PumpAsyncCompilations();
        FMaterialCompileDiagnostic Why;
        if (Material.GetPermutationState(Atlas.Plain, Sprite::FactoryName, Sprite::PassName, &Why)
            == EMaterialPermutationState::Failed)
            throw std::runtime_error("sprite shader: " + Why.Message);
        if (FClock::now() > Deadline) throw std::runtime_error("sprite shader timed out");
        if (!Pump()) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

void DrawList(const FScriptValue& Snapshot, FRHIExtent2D Size, const FAtlas& Atlas,
              std::vector<Sprite::FSprite>& Out)
{
    const auto* List = Snapshot.FindMapValue("sprites");
    if (!List || !List->TryGetArray()) throw std::runtime_error("expected sprite list");
    Out.clear();
    const float Scale = std::min(float(Size.Width) / 320, float(Size.Height) / 200);
    const float X0 = (float(Size.Width) - 320 * Scale) / 2, Y0 = (float(Size.Height) - 200 * Scale) / 2;
    for (const auto& Item : *List->TryGetArray())
    {
        const auto* Args = Item.TryGetArray();
        if (!Args || Args->size() < 5) throw std::runtime_error("incomplete sprite");
        const auto Number = [&](unsigned I)
        {
            const auto& V = Args->at(I);
            if (!V.IsNumber() || !std::isfinite(V.AsDouble()) || std::abs(V.AsDouble()) > 8192)
                throw std::runtime_error("invalid sprite coordinate");
            return static_cast<float>(V.AsDouble()) * Scale;
        };
        const auto Name = Args->front().AsString();
        float X = X0 + Number(1);
        const float Y = Y0 + Number(2);
        if (Name == "text")
        {
            const auto FontSize = Number(4);
            const auto Ink = Atlas.Ink.at(Args->at(5).AsString());
            for (const char Letter : Args->at(3).AsString())
            {
                if (Letter != ' ')
                {
                    const auto Index = FAtlas::Letters.find(Letter);
                    const auto UV = Atlas.Glyphs.at(Index).UV;
                    Out.push_back({Ink, {X, Y, 4 * FontSize, 6 * FontSize}, UV});
                }
                X += 5 * FontSize;
            }
        }
        else
        {
            const auto Tile = Atlas.Tiles.find(Name);
            if (Tile == Atlas.Tiles.end()) throw std::runtime_error("unknown tile " + std::string(Name));
            Out.push_back({Atlas.Plain, {X, Y, Number(3), Number(4)}, Tile->second.UV});
        }
    }
}

struct FDesktop
{
    TServiceLease<IWindow> Window = GetWindow();
    TServiceLease<IInputFrames> Input = GetInputFrames();
    HAL::FWindowId Id{};
    std::vector<HAL::FWindowEvent> Events;
    std::vector<FInputFrame> Batch;
    std::uint64_t Cursor = 0;
    HAL::FWindowMetrics Metrics{};
    std::string_view Press;

    bool Poll(HAL::EKey Tap = HAL::EKey::Unknown)
    {
        std::error_code Error;
        if (!Window->PollEvents(Events, Error)) throw std::system_error(Error, "polling window");
        for (const auto& E : Events)
        {
            if (E.Window == Id && E.Type == HAL::EWindowEvent::Destroyed) { Id = 0; return false; }
            if (E.Type == HAL::EWindowEvent::FilesDropped)
            {
                std::vector<std::filesystem::path> Files;
                if (!Window->DrainDroppedFiles(Files, Error)) throw std::system_error(Error, "file drop");
            }
        }
        const auto State = Window->GetMainWindow();
        if (State.bShouldClose || State.Id != Id) return false;
        Metrics = State.Metrics;
        // Test the same edge detection and action mapping as a physical tap.
        if (Tap != HAL::EKey::Unknown)
        {
            Events.push_back({.Type=HAL::EWindowEvent::KeyDown, .Window=Id, .Key=Tap});
            Events.push_back({.Type=HAL::EWindowEvent::KeyUp, .Window=Id, .Key=Tap});
        }
        if (!Input->PollEvents(Cursor + 1, Events, Id, Metrics, State.bCaptured)
            || Input->ReadInputFrames(Cursor, Batch) != EInputFrameRead::Complete || Batch.size() != 1)
            throw std::runtime_error("input discontinuity");
        using K = HAL::EKey;
        const auto Key = [&](K Code) { return Batch.front().KeysPressed[static_cast<unsigned>(Code)]; };
        Press = {};
        if (Key(K::Escape)) return false;
        if (Key(K::R)) Press = "reset";
        else if (Key(K::Space) || Key(K::Enter)) Press = "start";
        else if (Key(K::A) || Key(K::Left)) Press = "left";
        else if (Key(K::D) || Key(K::Right)) Press = "right";
        else if (Key(K::W) || Key(K::Up)) Press = "up";
        else if (Key(K::S) || Key(K::Down)) Press = "down";
        return true;
    }

    void Close()
    {
        std::error_code Error;
        if (Id && !Window->DestroyWindow(Id, Error)) throw std::system_error(Error, "closing game");
        Id = 0;
    }

    ~FDesktop()
    {
        try { Close(); }
        catch (...) { std::fputs("Lumen Hop: window close failed\n", stderr); }
    }
};

bool Present(FDesktop& Desktop, FSession& Session, const FWorkerPool& Pool, FTaskSystem& Tasks, bool Smoke)
{
    using namespace std::chrono_literals;
    FRenderFrameworkDesc Desc;
    std::error_code Error;
    if (!Desktop.Window->AcquireSurface(Desktop.Id, Desc.Surface, Error))
        throw std::system_error(Error, "acquiring surface");
    const auto Deadline = FClock::now() + 30s;
    while (!Desc.Surface.GetState().CanPresent())
    {
        if (FClock::now() > Deadline) throw std::runtime_error("surface timed out");
        std::this_thread::sleep_for(2ms);
        if (!Desktop.Poll()) return false;
    }

    FCanvas Canvas;
    TOutputRenderFeature<FPresentOutputTraits> Screen;
    TRenderFrameworkWithPolicy<FPolicy> Renderer;
    if (!Renderer.AssemblePipeline(Canvas, Screen) || !Renderer.Initialize(Pool, std::move(Desc)))
        throw std::runtime_error("initializing renderer: " + std::string(Renderer.GetLastError()));
    const FAtlas Atlas(Canvas.GetBackend());
    if (!WarmUp(*Renderer.GetMaterial(), Atlas, [&] { return Desktop.Poll(); })) return false;

    std::vector<Sprite::FSprite> Sprites;
    unsigned Presented = 0, Misses = 0;
    auto Last = FClock::now();
    bool Refresh = false;
    unsigned Tick = 0;
    while (true)
    {
        auto Tap = HAL::EKey::Unknown;
        if (Smoke && Tick == 4) Tap = HAL::EKey::Space;
        if (Smoke && Tick == 8) Tap = HAL::EKey::Right;
        if (!Desktop.Poll(Tap)) return false;
        const auto& M = Desktop.Metrics;
        if (M.PixelWidth <= 0 || M.PixelHeight <= 0 || (!Smoke && Presented && !M.Focused))
        {
            std::this_thread::sleep_for(16ms);
            Last = FClock::now();
            continue;
        }
        const FRHIExtent2D Extent{static_cast<unsigned>(M.PixelWidth), static_cast<unsigned>(M.PixelHeight)};
        if (Refresh || Renderer.GetCurrentExtent() != Extent)
        {
            if (!Renderer.NotifyResize(Extent))
            {
                if (++Misses > 5) throw std::runtime_error("surface resize failed");
                Refresh = true;
                std::this_thread::sleep_for(16ms);
                continue;
            }
            Refresh = false;
        }
        const auto Now = FClock::now();
        const auto Delta = Smoke ? 1.0 / 60 : std::clamp(std::chrono::duration<double>(Now - Last).count(), 0., .1);
        Last = Now;
        const auto Frame = Tasks.Frame() + 1;
        if (Tasks.Advance(Frame).Frame != Frame) throw std::runtime_error("cannot advance frame");
        const auto& Snapshot = Session.Tick(Delta, Desktop.Press);
        ++Tick;
        DrawList(Snapshot, Renderer.GetCurrentExtent(), Atlas, Sprites);
        const FPacket Packet{Sprites, {.007f, .013f, .035f, 1}};
        const auto Work = Renderer.RenderFrame(Tasks, {.UserFrameData = &Packet});
        if (!Work)
        {
            if (++Misses > 2 || Renderer.GetRHI()->GetDeviceFault() != ERHIDeviceFault::None)
                throw std::runtime_error("recording frame: " + std::string(Renderer.GetLastError()));
            Refresh = true;
            continue;
        }
        Tasks.Wait(Work.Task);
        if (Work.GetStatus() != ERDGSubmitStatus::Accepted) throw std::runtime_error("submission rejected");
        const auto Status = Work.GetSubmitResult().Presentation;
        if (Status != ERHIPresentationResult::Presented)
        {
            Refresh = Status == ERHIPresentationResult::ResizeNeeded || Status == ERHIPresentationResult::Suspended;
            if ((!Refresh && Status != ERHIPresentationResult::TimedOut) || ++Misses > 10)
                throw std::runtime_error("presentation failed");
            std::this_thread::sleep_for(16ms);
            continue;
        }
        Misses = 0;
        if (++Presented == 24 && Smoke)
        {
            const auto* X = Snapshot.FindMapValue("x");
            const auto Stats = Canvas.GetBackend().GetStats();
            if (!X || X->AsInt() != 2 || Stats.Visible == 0 || !Stats.Draws)
                throw std::runtime_error("window smoke: missing movement or empty frame");
            std::printf("Lumen Hop: %u presented frames, %zu visible sprites, draw calls=%zu\n",
                Presented, Stats.Visible, Stats.Draws);
            return true;
        }
    }
}
} // namespace

void Capture(FSession& Session, const FWorkerPool& Pool, FTaskSystem& Tasks, const std::filesystem::path& Path)
{
    // The offline terminal alone performs a synchronous readback. The window
    // path never stalls the device for pixels.
    FCanvas Canvas;
    TOutputRenderFeature<FOutputTraits> Image(FOutputConfig{.Encoding=EOutputEncoding::SRGB});
    TRenderFrameworkWithPolicy<FOfflinePolicy> Renderer;
    if (!Renderer.AssemblePipeline(Canvas, Image) || !Renderer.Initialize(Pool, {.InitialExtent={960, 600}}))
        throw std::runtime_error("capture renderer: " + std::string(Renderer.GetLastError()));
    const FAtlas Atlas(Canvas.GetBackend());
    WarmUp(*Renderer.GetMaterial(), Atlas, [] { return true; });
    std::vector<Sprite::FSprite> Sprites;
    DrawList(Session.Tick(0), Renderer.GetCurrentExtent(), Atlas, Sprites);
    const FPacket Packet{Sprites};
    if (Tasks.Advance(1).Frame != 1) throw std::runtime_error("capture frame advance failed");
    const auto Work = Renderer.RenderFrame(Tasks, {.UserFrameData=&Packet});
    if (!Work || !Renderer.WaitForSubmissions() || Work.GetStatus() != ERDGSubmitStatus::Accepted)
        throw std::runtime_error("capture submission failed");
    std::vector<std::byte> Pixels;
    std::uint32_t W{}, H{};
    if (!Renderer.GetRDG()->ReadbackRenderTarget("Output.Color", Work.Slot, W, H, Pixels)
        || W != 960 || H != 600 || Pixels.size() != W * H * 4)
        throw std::runtime_error("capture readback failed");
    std::ofstream File(Path, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!File) throw std::filesystem::filesystem_error("opening PPM", Path, {errno, std::generic_category()});
    File << "P6\n" << W << ' ' << H << "\n255\n";
    for (std::size_t I = 0; I < Pixels.size(); I += 4)
        File.write(reinterpret_cast<const char*>(Pixels.data() + I), 3);
    File.close();
    if (!File) throw std::runtime_error("cannot write PPM");
}

int Play(FSession& Session, const FWorkerPool& Pool, FTaskSystem& Tasks, bool Smoke)
{
    FDesktop Desktop;
    if (!Desktop.Window || !Desktop.Input) throw std::runtime_error("Window or Input is unavailable");
    std::error_code Error;
    Desktop.Id = Desktop.Window->CreateWindow({.Title="Lumen Hop | Maho", .Width=960, .Height=600}, Error);
    if (!Desktop.Id)
    {
        std::fprintf(stderr, "Lumen Hop: cannot create window (%s)\n", Error.message().c_str());
        return Smoke ? 77 : 1;
    }
    if (!Desktop.Window->SetMainWindow(Desktop.Id, Error)) throw std::system_error(Error, "main window");
    const bool Completed = Present(Desktop, Session, Pool, Tasks, Smoke);
    Desktop.Close();
    return Smoke && !Completed ? 1 : 0;
}
} // namespace Maho::LuaGame
