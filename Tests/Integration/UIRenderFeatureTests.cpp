// Copyright (c) 2026 Maho Engine contributors.
// End-to-end UI packet -> render graph -> GPU readback. No native window required.
#include <EntryPoint.h>
#include <RenderFramework/RenderFramework.h>
#include <Runtime/EngineBase.h>
#include <UIRenderFeature/UIRenderFeature.h>
#include <GameplayFramework/GameplayFramework.h>
#include <UIFeature/UIFeature.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace
{
bool WaitForTestDevice()
{
    const auto Device = Maho::GetRHI();
    return Device && Device->WaitIdle();
}
}

namespace
{
using namespace Maho;

#define CHECK(Expr) do { if (!(Expr)) { \
    std::fprintf(stderr, "UIRenderFeatureTests FAILED at line %d: %s\n", __LINE__, #Expr); \
    return false; } } while (false)

struct FOffscreen : FEmptyRenderPolicy
{
    static constexpr bool bUseWindowSurface = false;
    static constexpr bool bUseMaterial = false;
    static constexpr bool bUseShaderCompiler = true;
    static constexpr ERHIFormat DepthFormat = ERHIFormat::Unknown;
};

using FRenderer = TRenderFrameworkWithPolicy<FOffscreen>;
constexpr FUITextureHandle Icon{7, 2};
constexpr FRHIExtent2D Extent{256, 192};
constexpr float Tick = 1.0f / 60.0f;

class FProducer final : public IRenderFeature
{
public:
    std::size_t Slot{};
    FRDGTextureHandle Previous{};
    bool Stale = false;
    bool PublishTarget = true;
    bool SceneAlias = false;
    bool PublishIcon = false;
    ERHISampleCount Samples = ERHISampleCount::Count1;
    ERHISampleCount IconSamples = ERHISampleCount::Count1;

    std::string_view GetName() const noexcept override { return "Test.Background"; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        return SetTargetFormat(*Ctx.RDG, ERHIFormat::R8G8B8A8_UNorm);
    }
    static bool SetTargetFormat(IRDGTargets& Targets, ERHIFormat Format)
    {
        FRHITextureDesc Desc{};
        Desc.Width = Extent.Width;
        Desc.Height = Extent.Height;
        Desc.Format = Format;
        Desc.Usage = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc | ERHITextureUsage::Sampled;
        Desc.DebugName = "Test.Display";
        return Targets.CreateOrResizeRenderTarget("Test.Display", Desc);
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        (void)Ctx.RDG->DestroyRenderTarget("Test.Display");
    }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        if (Ctx.UserFrameData)
            Ctx.Blackboard->Emplace<FUIDrawSnapshot>(*static_cast<const FUIDrawSnapshot*>(Ctx.UserFrameData));
        auto& Graph = Ctx.Builder;
        Slot = Graph.GetSlot();
        auto Target = Graph.ImportRenderTarget("Test.Display");
        if (Samples != ERHISampleCount::Count1)
        {
            Ctx.Blackboard->SetTexture("Resolve", Target);
            FRHITextureDesc Msaa{};
            Msaa.Width = Extent.Width;
            Msaa.Height = Extent.Height;
            Msaa.SampleCount = Samples;
            Msaa.DebugName = "Test.MSAA";
            Target = Graph.CreateTransientTexture(Msaa);
        }
        if (PublishTarget)
        {
            auto& Main = Ctx.Blackboard->Emplace<FRenderViews>().Main;
            Main.DisplayColor = {Stale ? Previous : Target, ERenderAlpha::Opaque};
            if (SceneAlias) Main.SceneColor.Texture = Target;
            // Deliberate self-sampling probe through the registered image API.
            Ctx.Blackboard->SetTexture("Test.Display", Target);
        }
        Previous = Target;
        const bool Clear = Graph.AddPass("Clear", [Target](IRDGPassBuilder& Pass) -> FRDGExecuteFn
        {
            if (!Pass.WriteTexture(Target, ERHITextureState::ColorAttachment)) return {};
            return [Target](const FRDGPassContext& C)
            {
                FRHIRenderingColorAttachment Color{};
                Color.Texture = C.GetRHITexture(Target);
                Color.LoadOp = ERHILoadOp::Clear;
                Color.ClearValue = {0, 0, 0, 1};
                FRHIRenderingInfo Info{};
                Info.RenderArea = Extent;
                Info.ColorAttachments = std::span(&Color, 1);
                C.CommandList.BeginRendering(Info);
                C.CommandList.EndRendering();
            };
        });
        if (!Clear || (PublishIcon && !ProduceIcon(Ctx))) Ctx.RequestAbort();
    }

private:
    bool ProduceIcon(const FRenderFrameContext& Ctx) const
    {
        FRHITextureDesc Desc{};
        Desc.Width = Desc.Height = 8;
        Desc.SampleCount = IconSamples;
        Desc.Usage = ERHITextureUsage::Sampled | (IconSamples == ERHISampleCount::Count1
            ? ERHITextureUsage::TransferDst : ERHITextureUsage::ColorAttachment);
        Desc.DebugName = "ImageSource";
        const auto Image = Ctx.Builder.CreateTransientTexture(Desc);
        Ctx.Blackboard->SetTexture("CurrentIcon", Image);
        if (IconSamples != ERHISampleCount::Count1) return Image.IsValid(); // Must reject before execution.

        // Opaque red, green, blue and white quadrants reveal UV flips and channel order.
        std::array<std::uint8_t, 8 * 8 * 4> Rgba{};
        for (std::size_t Y = 0; Y < 8; ++Y)
        {
            for (std::size_t X = 0; X < 8; ++X)
            {
                const auto Base = (Y * 8 + X) * 4;
                Rgba[Base] = (X < 4) == (Y < 4) ? 255 : 0;
                Rgba[Base + 1] = X >= 4 ? 255 : 0;
                Rgba[Base + 2] = Y >= 4 ? 255 : 0;
                Rgba[Base + 3] = 255;
            }
        }
        const auto Pixels = Ctx.Builder.CreateTransientBuffer(
            {Rgba.size(), ERHIBufferUsage::TransferSrc, ERHIMemoryUsage::CpuToGpu, "Test.RGBA"},
            std::as_bytes(std::span(Rgba)));
        return Ctx.Builder.AddPass("ProduceImage", [=](IRDGPassBuilder& Pass) -> FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Pixels, ERHIBufferState::TransferSrc)
                || !Pass.WriteTexture(Image, ERHITextureState::TransferDst)) return {};
            return [=](const FRDGPassContext& C)
            {
                C.CommandList.CopyBufferToTexture(C.GetRHIBuffer(Pixels), C.GetRHITexture(Image));
            };
        });
    }
};

class FAfterUI final : public IRenderFeature
{
public:
    bool Cancel = false;
    std::string_view GetName() const noexcept override { return "Test.AfterUI"; }
    std::int32_t GetOrder() const noexcept override { return 1000; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        if (Cancel) { Ctx.RequestAbort(); return; }
        const auto Output = Ctx.Blackboard->FindTexture("Resolve");
        if (!Output.IsValid()) return;
        const auto* Views = Ctx.Blackboard->Find<FRenderViews>();
        if (!Views) return Ctx.RequestAbort();
        const auto Source = Views->Main.DisplayColor.Texture;
        if (!Ctx.Builder.AddPass("Resolve", [=](IRDGPassBuilder& Pass) -> FRDGExecuteFn
        {
            constexpr auto Color = ERHITextureState::ColorAttachment;
            if (!Pass.ReadTexture(Source, Color) || !Pass.WriteTexture(Source, Color)
                || !Pass.WriteTexture(Output, Color)) return {};
            return [=](const FRDGPassContext& C)
            {
                FRHIRenderingColorAttachment Att{};
                Att.Texture = C.GetRHITexture(Source);
                Att.LoadOp = ERHILoadOp::Load;
                Att.ResolveTexture = C.GetRHITexture(Output);
                FRHIRenderingInfo Info{};
                Info.RenderArea = Extent;
                Info.ColorAttachments = std::span(&Att, 1);
                C.CommandList.BeginRendering(Info);
                C.CommandList.EndRendering();
            };
        })) Ctx.RequestAbort();
    }
};

struct FCapture
{
    std::vector<std::byte> Data;

    bool Read(FRenderer& Renderer, std::size_t Slot)
    {
        std::uint32_t W{}, H{};
        return Renderer.WaitForSubmissions()
            && Renderer.GetRDG()->ReadbackRenderTarget("Test.Display", Slot, W, H, Data)
            && W == Extent.Width && H == Extent.Height && Data.size() == W * H * 4;
    }

    bool Pixel(std::uint32_t X, std::uint32_t Y, int R, int G, int B) const
    {
        if (X >= Extent.Width || Y >= Extent.Height) return false;
        const auto At = [&](unsigned C) { return std::to_integer<int>(Data[(Y * Extent.Width + X) * 4 + C]); };
        if (std::abs(At(0) - R) <= 2 && std::abs(At(1) - G) <= 2 && std::abs(At(2) - B) <= 2 && At(3) == 255)
            return true;
        std::fprintf(stderr, "pixel(%u, %u) actual %d %d %d %d expected %d %d %d 255\n",
            X, Y, At(0), At(1), At(2), At(3), R, G, B);
        return false;
    }
};

FUIViewDesc Overlay(std::string Id, float Width, float Height)
{
    FUIViewDesc View{};
    View.Id = std::move(Id);
    View.RenderScope = View.Id;
    View.bOverlay = View.bNoPadding = true;
    View.DefaultPosX = View.DefaultPosY = 0;
    View.DefaultWidth = Width;
    View.DefaultHeight = Height;
    return View;
}

// Independent producers can legitimately restart both revision counters at one.
FUIDrawSnapshot SolidTriangle(std::byte R, std::byte B)
{
    auto Page = std::make_shared<FUIDrawAtlas>();
    Page->Width = Page->Height = 1;
    Page->Revision = 1;
    Page->RGBA = {R, std::byte{}, B, std::byte{255}};
    auto Packet = std::make_shared<FUIDrawPacket>();
    Packet->Revision = 1;
    Packet->Width = Packet->Height = 1;
    Packet->Vertices = {{0, 0, .5f, .5f, 0xFFFFFFFFu}, {1, 0, .5f, .5f, 0xFFFFFFFFu},
                        {0, 1, .5f, .5f, 0xFFFFFFFFu}};
    Packet->Indices = {0, 1, 2};
    Packet->Commands.push_back({0, 3, 0, 0, 1, 1});
    Packet->Atlases.push_back(std::move(Page));
    return Packet;
}

class FUIRenderFeatureTestApp final : public FEngineBase
{
protected:
    int OnRun() override { return RunTests() ? 0 : 1; }

private:
    bool RunTests()
    {
        FUIContext UI;
        CHECK(UI.Initialize());
        TUIRenderFeature<FUIRenderTraits> External({.VertexEncoding = EOutputEncoding::SRGB});
        TUIRenderFeature<FUICanvasTraits> CanvasFeature({.CanvasClear = FRHIClearColor{}});
        FRenderer Renderer;
        auto* Background = Renderer.AddFeature<FProducer>();
        auto* Post = Renderer.AddFeature<FAfterUI>();
        auto* OverlayDraw = Renderer.AddFeature<TUIRenderFeature<FUIRenderTraits>>();
        CHECK(Background && Post && OverlayDraw);
        FRenderFrameworkDesc Desc{};
        Desc.DebugName = "UIRenderTest";
        Desc.InitialExtent = Extent;
        CHECK(Renderer.Initialize(WorkerPool(), std::move(Desc)));
        auto& Device = *Renderer.GetRHI();
        auto& RDG = *Renderer.GetRDG();
        auto& Tasks = TaskSystem();
        CHECK(RDG.GetSlotCount() == 2);
        FUIDrawSnapshot Frozen;
        const auto Render = [&] { return Renderer.RenderFrame(Tasks, {.UserFrameData = &Frozen}); };
        const auto InitialUploads = Device.GetCounters().BlockingUploads;
        Tasks.Advance(1);
        CHECK(Renderer.RenderFrame(Tasks) && Renderer.WaitForSubmissions()); // No UI entry.
        CHECK(Render() && Renderer.WaitForSubmissions()); // Explicit null snapshot.
        CHECK(Renderer.GetLastCompileStats().ExecutedPassCount == 1);
        const auto InitialPipelines = RDG.GetCachedPipelineCount();

        CHECK(UI.RegisterView(Overlay("HUD", 128, 96)));
        std::vector<FUINode> Hud;
        FUIBuilder(Hud).ColoredText("Maho", {1, 0.5f, 0.25f, 1});
        CHECK(UI.UpdateViewTree("HUD", std::move(Hud)));
        FUIUpdateOptions Options{};
        Options.Width = 128;
        Options.Height = 96;
        Options.RenderScope = "HUD";
        CHECK(UI.Update(Tick, Options));
        const auto Packet = UI.GetDrawPacket();
        Frozen = Packet;
        CHECK(Packet && !Packet->Vertices.empty() && !Packet->Indices.empty() && !Packet->Atlases.empty());
        CHECK(Packet->Width == 128 && Packet->Height == 96);

        // A later feature can discard the entire declaration. Do not publish an
        // atlas revision, overwrite another graph's resources or submit anything.
        const auto Epoch = Device.GetCurrentFrameEpoch();
        Post->Cancel = true;
        CHECK(!Render() && OverlayDraw->GetLastFrameStats().DrawCalls > 0);
        Post->Cancel = false;
        CHECK(Device.GetCounters().BlockingUploads == InitialUploads && Device.GetCurrentFrameEpoch() == Epoch);
        CHECK(RDG.GetCachedPipelineCount() == InitialPipelines);
        const auto CancelledSlot = Background->Slot;

        // Several outstanding graphs consume one frozen packet, rotating physical
        // slots even within the same task frame. Only the first use per slot uploads.
        for (unsigned I = 0; I != 24; ++I)
        {
            const auto Execution = Render();
            CHECK(Execution && Execution.Slot == Background->Slot && Tasks.Frame() == 1);
            CHECK((Execution.Slot == CancelledSlot) == (I % 2 == 1));
            const auto Stats = OverlayDraw->GetLastFrameStats();
            CHECK(Stats.PacketRevision == Packet->Revision);
            CHECK(Stats.TotalVertexCount == Packet->Vertices.size() && Stats.TotalIndexCount == Packet->Indices.size());
            CHECK(Stats.DrawCalls && !Stats.ImageDrawCalls && Stats.AtlasUploads == (I < 2 ? 1u : 0u));
        }
        CHECK(Device.GetCounters().BlockingUploads == InitialUploads + 2 && UI.GetDrawPacket() == Packet);
        FCapture Capture;
        CHECK(Capture.Read(Renderer, Background->Slot));
        CHECK(RDG.GetCachedPipelineCount() == InitialPipelines + 1);
        FRDGGraphInspectSnapshot Snapshot{};
        CHECK(RDG.GetLastCompiledGraphSnapshot(Snapshot) && Snapshot.Passes.size() == 2);
        CHECK(Snapshot.Passes.back().Name == "UI.Render" && Snapshot.Stats.TransientBufferCount == 2);
        CHECK(Snapshot.Passes.back().Dependencies == std::vector<std::uint32_t>{0});
        CHECK(Snapshot.Passes.back().WriteResources == std::vector<std::string>{"Test.Display"});
        CHECK(std::ranges::find(Snapshot.Passes.back().ReadResources, "UI.Atlas")
            != Snapshot.Passes.back().ReadResources.end());
        std::size_t GlyphPixels = 0;
        for (std::size_t I = 0; I < Capture.Data.size(); I += 4)
            if (Capture.Data[I] > std::byte{160} && Capture.Data[I + 1] < Capture.Data[I]
                && Capture.Data[I + 2] < Capture.Data[I + 1]) ++GlyphPixels;
        CHECK(GlyphPixels > 20 && Capture.Pixel(240, 180, 0, 0, 0));

        Background->PublishTarget = false;
        CHECK(!Render() && !OverlayDraw->GetLastFrameStats().DrawCalls);
        Background->PublishTarget = true;
        Background->Stale = true;
        CHECK(!Render() && !Renderer.GetLastError().empty());
        Background->Stale = false;
        Background->SceneAlias = true;
        CHECK(!Render() && !OverlayDraw->GetLastFrameStats().DrawCalls);
        Background->SceneAlias = false;
        CHECK(Render() && Renderer.WaitForSubmissions());

        Tasks.Advance(2);
        Options.RenderScope = "Empty";
        CHECK(UI.Update(Tick, Options));
        const auto Empty = UI.GetDrawPacket();
        CHECK(Empty && Empty->Commands.empty());
        // Advancing the producer cannot change an older graph's explicit selection.
        CHECK(Render() && Capture.Read(Renderer, Background->Slot));
        CHECK(OverlayDraw->GetLastFrameStats().PacketRevision == Packet->Revision);
        Frozen = Empty;
        CHECK(Render() && Renderer.WaitForSubmissions());
        CHECK(!OverlayDraw->GetLastFrameStats().TotalVertexCount && Renderer.GetLastCompileStats().ExecutedPassCount == 1);

        // Change the glyph set and size. A late cancellation must leave the slot
        // dirty. The original CPU packet and its texture bytes remain readable.
        std::vector<FUINode> Other;
        FUIBuilder(Other).Text("XYZ!?");
        CHECK(UI.UpdateViewTree("HUD", std::move(Other)));
        Options.RenderScope = "HUD";
        Options.FontSize = 36;
        CHECK(UI.Update(Tick, Options));
        auto NewPacket = UI.GetDrawPacket();
        Frozen = NewPacket;
        CHECK(NewPacket && NewPacket->Revision > Packet->Revision && !NewPacket->Atlases.empty());
        CHECK(NewPacket->Atlases[0]->Revision > Packet->Atlases[0]->Revision);
        CHECK(!Packet->Atlases[0]->RGBA.empty());
        const auto Before = Device.GetCounters().BlockingUploads;
        Post->Cancel = true;
        CHECK(!Render() && Device.GetCounters().BlockingUploads == Before);
        Post->Cancel = false;
        for (unsigned I = 0; I != 6; ++I)
        {
            CHECK(Render());
            CHECK(OverlayDraw->GetLastFrameStats().AtlasUploads == (I < 2 ? 1u : 0u));
        }
        CHECK(Renderer.WaitForSubmissions() && !Device.GetCounters().ValidationErrors);

        // An 88-unit image is clipped by a smaller view and drawn at 2x. Test a
        // transient producer, generation-sensitive binding, UV, RGB tint and alpha.
        Tasks.Advance(3);
        Options.FontSize = 15;
        Options.RenderScope = "Icons";
        auto View = Overlay("Icons", 76, 76);
        View.DefaultPosX = View.DefaultPosY = 4;
        CHECK(UI.RegisterView(View));
        std::vector<FUINode> Nodes;
        auto& Image = FUIBuilder(Nodes).Image("Icon", Icon, 88, 88);
        Image.bHasColorTint = true;
        Image.Vec4Value = {1.0f, 0.5f, 0.25f, 0.5f};
        CHECK(UI.UpdateViewTree("Icons", std::move(Nodes)) && UI.Update(Tick, Options));
        Frozen = UI.GetDrawPacket();
        CHECK(!OverlayDraw->RegisterImageTexture({}, "CurrentIcon") && !OverlayDraw->RegisterImageTexture(Icon, ""));
        CHECK(OverlayDraw->RegisterImageTexture({Icon.Index, Icon.Generation - 1}, "CurrentIcon"));
        Background->PublishIcon = true;
        CHECK(!Render()); // Same index, different generation.
        CHECK(OverlayDraw->RegisterImageTexture(Icon, std::string("CurrentIcon")));
        Background->PublishIcon = false;
        CHECK(!Render()); // Missing producer.
        Background->PublishIcon = true;
        CHECK(Render() && Capture.Read(Renderer, Background->Slot));
        CHECK(OverlayDraw->GetLastFrameStats().ImageDrawCalls == 1);
        CHECK(RDG.GetLastCompiledGraphSnapshot(Snapshot) && Snapshot.Passes.size() == 3);
        CHECK(Snapshot.Passes[1].Name == "ProduceImage" && Snapshot.Passes[1].bAlive);
        const std::vector<std::uint32_t> Dependencies{0, 1};
        CHECK(Snapshot.Passes.back().Dependencies == Dependencies);
        CHECK(Capture.Pixel(24, 24, 128, 0, 0));
        CHECK(Capture.Pixel(112, 24, 0, 64, 0));
        CHECK(Capture.Pixel(24, 112, 0, 0, 32));
        CHECK(Capture.Pixel(112, 112, 128, 64, 32));
        CHECK(Capture.Pixel(170, 24, 0, 0, 0) && Capture.Pixel(24, 170, 0, 0, 0));

        // Keep the same UI packet and feature attached. A half-intensity red pixel
        // encodes to 188 on sRGB, then back to 128 on the original UNorm target.
        CHECK(RDG.GetCachedPipelineCount() == InitialPipelines + 1);
        CHECK(FProducer::SetTargetFormat(RDG.Targets(), ERHIFormat::R8G8B8A8_SRGB));
        CHECK(Render() && Capture.Read(Renderer, Background->Slot));
        CHECK(Capture.Pixel(24, 24, 188, 0, 0));
        CHECK(RDG.GetCachedPipelineCount() == InitialPipelines + 2);
        CHECK(FProducer::SetTargetFormat(RDG.Targets(), ERHIFormat::R8G8B8A8_UNorm));
        CHECK(Render() && Capture.Read(Renderer, Background->Slot));
        CHECK(Capture.Pixel(24, 24, 128, 0, 0));
        CHECK(RDG.GetCachedPipelineCount() == InitialPipelines + 2);

        // Actual attachment samples can differ from the single-sample profile.
        // Resolve after UI, then reuse the same feature on a single-sample target.
        const auto Mask = Device.GetCapabilities().SupportedSampleCountsMask;
        const auto Multi = (Mask & 4u) ? ERHISampleCount::Count4
            : (Mask & 2u) ? ERHISampleCount::Count2 : ERHISampleCount::Count1;
        if (Multi != ERHISampleCount::Count1)
        {
            Background->Samples = Multi;
            CHECK(Render() && Capture.Read(Renderer, Background->Slot));
            CHECK(Capture.Pixel(24, 24, 128, 0, 0) && Capture.Pixel(112, 24, 0, 64, 0));
            CHECK(RDG.GetCachedPipelineCount() == InitialPipelines + 3);
            Background->Samples = ERHISampleCount::Count1;
            Background->IconSamples = Multi;
            CHECK(!Render()); // A sampler2D cannot read a multisampled texture.
            Background->IconSamples = ERHISampleCount::Count1;
            CHECK(Render() && Capture.Read(Renderer, Background->Slot));
            CHECK(Capture.Pixel(24, 112, 0, 0, 32));
            CHECK(RDG.GetCachedPipelineCount() == InitialPipelines + 3);
        }
        else std::printf("UIRenderFeatureTests: multisampling unavailable on this device\n");

        CHECK(OverlayDraw->RegisterImageTexture(Icon, "Test.Display"));
        CHECK(!Render()); // Cannot sample and overwrite the same target.
        OverlayDraw->UnregisterImageTexture(Icon);
        CHECK(!Render());
        CHECK(OverlayDraw->RegisterImageTexture(Icon, "CurrentIcon"));

        // Ensure a 32-bit absolute index actually reaches a sentinel *after*
        // the 16-bit vertex boundary. It must survive all buffer allocations.
        Tasks.Advance(4);
        Options.Width = Options.Height = 2048;
        Options.RenderScope = "Large";
        CHECK(UI.RegisterView(Overlay("Large", 2048, 2048)));
        std::vector<FUINode> Large;
        FUIBuilder Canvas(FUIBuilder(Large).AddCanvas("Root").Children);
        std::string Lines;
        for (unsigned Row = 0; Row < 100; ++Row) Lines += std::string(188, 'W') + '\n';
        auto& Text = Canvas.Text(Lines);
        Text.Width = 2048;
        Text.Height = 1700;
        auto& Tail = Canvas.Image("Tail", Icon, 256, 256);
        Tail.Anchor.OffsetLeft = Tail.Anchor.OffsetTop = 1760;
        CHECK(UI.UpdateViewTree("Large", std::move(Large)) && UI.Update(Tick, Options));
        const auto Big = UI.GetDrawPacket();
        Frozen = Big;
        CHECK(Big && Big->Vertices.size() > 65536 && Big->Indices.size() > 65536);
        CHECK(*std::max_element(Big->Indices.begin(), Big->Indices.end()) > 65535);
        CHECK(Render() && Capture.Read(Renderer, Background->Slot));
        const auto Stats = OverlayDraw->GetLastFrameStats();
        CHECK(Stats.TotalVertexCount == Big->Vertices.size() && Stats.TotalIndexCount == Big->Indices.size());
        CHECK(Stats.ImageDrawCalls == 1 && Capture.Pixel(225, 169, 255, 0, 0));
        std::printf("UI stress: %u vertices, %u indices, %u draws, %u samples in MSAA test\n",
            Stats.TotalVertexCount, Stats.TotalIndexCount, Stats.DrawCalls, static_cast<unsigned>(Multi));

        CHECK(UI.UnregisterView("Large") && UI.UnregisterView("Icons") && UI.UnregisterView("HUD"));
        UI.Shutdown();
        // No live UI context. After both slots are warm, repeated graphs need no
        // atlas uploads. Time RenderFrame scheduling including slot backpressure.
        CHECK(Render() && Render() && Renderer.WaitForSubmissions());
        const auto WarmUploads = Device.GetCounters().BlockingUploads;
        std::array<double, 40> Durations{};
        for (auto& Sample : Durations)
        {
            const auto Start = std::chrono::steady_clock::now();
            CHECK(Render());
            Sample = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - Start).count();
            CHECK(OverlayDraw->GetLastFrameStats().AtlasUploads == 0);
        }
        CHECK(Device.GetCounters().BlockingUploads == WarmUploads);
        CHECK(Capture.Read(Renderer, Background->Slot) && Capture.Pixel(225, 169, 255, 0, 0));
        std::sort(Durations.begin(), Durations.end());
        std::printf("UI warm RenderFrame 40 graphs: p50=%.2f p95=%.2f us, 0 blocking uploads\n",
            Durations[19], Durations[37]);

        // Revisions are local to one UI context. Keep the older snapshot alive,
        // alternate producers on the same slots, and verify the actual page bytes.
        Tasks.Advance(5);
        auto Red = SolidTriangle(std::byte{255}, std::byte{});
        auto Blue = SolidTriangle(std::byte{}, std::byte{255});
        Background->PublishIcon = false;
        for (unsigned I = 0; I < 6; ++I)
        {
            const bool IsBlue = I == 2 || I == 3;
            Frozen = IsBlue ? Blue : Red;
            CHECK(Render() && Capture.Read(Renderer, Background->Slot));
            CHECK(OverlayDraw->GetLastFrameStats().AtlasUploads == 1);
            CHECK(Capture.Pixel(24, 24, IsBlue ? 0 : 255, 0, IsBlue ? 255 : 0));
        }
        {
            // Two visible commands share the same page. The third command
            // references another page but lies entirely outside the target.
            auto Mixed = std::make_shared<FUIDrawPacket>(*Red);
            Mixed->Atlases.push_back(Blue->Atlases.front());
            Mixed->Commands.push_back({0, 3, 0, 0, 1, 1});
            Mixed->Commands.push_back({0, 3, 2, 2, 3, 3, {}, 1});
            Frozen = std::move(Mixed);
            FRenderAllocation Grant{.Feature = OverlayDraw, .WorkItems = 0, .Bytes = 84};
            FRenderBudgetPlan Plan;
            Plan.Allocations = {&Grant, 1};
            const auto Submit = [&] { return Renderer.RenderFrame(Tasks, {.UserFrameData = &Frozen, .Budget = Plan}); };
            CHECK(Submit() && Capture.Read(Renderer, Background->Slot) && Capture.Pixel(24, 24, 255, 0, 0));
            CHECK(Grant.Usage.Bytes == 84 && Grant.Usage.OverTarget && Grant.Usage.Charged == 72);
            CHECK(OverlayDraw->GetLastFrameStats().DrawCalls == 2 && !OverlayDraw->GetLastFrameStats().AtlasUploads);
            auto Clipped = std::make_shared<FUIDrawPacket>(*Blue);
            Clipped->Commands[0].Left = 2;
            Frozen = std::move(Clipped);
            Grant.Bytes = 0;
            CHECK(Submit() && Capture.Read(Renderer, Background->Slot) && Capture.Pixel(24, 24, 0, 0, 0));
            CHECK(!Grant.Usage.Rejected && !Grant.Usage.Bytes && !Grant.Usage.Charged);
            // A rejected update must leave a valid red atlas in both slots.
            Frozen = Blue;
            Grant.Bytes = 83;
            CHECK(!Submit() && Grant.Usage.Rejected && !Grant.Usage.Charged);
            Frozen = Red;
            Grant.Bytes = 84;
            for (int I = 0; I < 2; ++I)
            {
                CHECK(Submit() && Capture.Read(Renderer, Background->Slot) && Capture.Pixel(24, 24, 255, 0, 0));
                CHECK(!OverlayDraw->GetLastFrameStats().AtlasUploads && Grant.Usage.Charged == 72);
            }
        }
        const auto BeforeBadInput = Device.GetCounters().BlockingUploads;
        const auto Reject = [&](auto Mutate)
        {
            auto Invalid = std::make_shared<FUIDrawPacket>(*Red);
            Mutate(*Invalid);
            Frozen = std::move(Invalid);
            return !Render() && !OverlayDraw->GetLastFrameStats().DrawCalls;
        };
        CHECK(Reject([](FUIDrawPacket& P) { P.Indices.front() = UINT32_MAX; }));
        CHECK(Reject([](FUIDrawPacket& P) { P.Vertices.back().X = std::numeric_limits<float>::quiet_NaN(); }));
        CHECK(Reject([](FUIDrawPacket& P) { P.Commands.front().FirstIndex = UINT32_MAX; }));
        CHECK(Reject([](FUIDrawPacket& P) { P.Commands.front().Right = std::numeric_limits<float>::infinity(); }));
        CHECK(Reject([](FUIDrawPacket& P) { P.Commands.front().AtlasIndex = UINT32_MAX; }));
        CHECK(Reject([](FUIDrawPacket& P) { P.Atlases.front().reset(); }));
        CHECK(Reject([&](FUIDrawPacket& P)
        {
            P.Atlases.front() = std::shared_ptr<const FUIDrawAtlas>(std::shared_ptr<void>{}, Red->Atlases.front().get());
        }));
        Frozen = FUIDrawSnapshot(std::shared_ptr<void>{}, Red.get());
        CHECK(!Render() && !OverlayDraw->GetLastFrameStats().DrawCalls);
        CHECK(Reject([](FUIDrawPacket& P) { P.Width = 0; }));
        CHECK(Reject([](FUIDrawPacket& P)
        {
            auto Invalid = std::make_shared<FUIDrawAtlas>(*P.Atlases.front());
            Invalid->RGBA.pop_back();
            P.Atlases.front() = std::move(Invalid);
        }));
        Frozen = Red;
        CHECK(Render() && Capture.Read(Renderer, Background->Slot) && Capture.Pixel(24, 24, 255, 0, 0));
        CHECK(Device.GetCounters().BlockingUploads == BeforeBadInput);

        // Releasing host snapshots must release CPU geometry and pages, even
        // while a live feature keeps its validation and uploaded-texture cache.
        const std::weak_ptr<const FUIDrawPacket> WeakPacket = Red;
        const std::weak_ptr<const FUIDrawAtlas> WeakPage = Red->Atlases.front();
        Red.reset();
        Frozen.reset();
        CHECK(Renderer.RenderFrame(Tasks) && Renderer.WaitForSubmissions());
        CHECK(WeakPacket.expired() && WeakPage.expired());
        CHECK(Renderer.GetLastCompileStats().ExecutedPassCount == 1);

        // The world can advance and tear down while this project keeps an
        // earlier extraction. Explicitly replay it without querying the UI.
        Tasks.Advance(6);
        FUIDrawSnapshot Hidden;
        {
            TGameplayFramework<ESpaceDimType::Space3D> Game;
            auto* Logic = Game.AddFeature<FUIFeature>();
            CHECK(Logic && Game.Initialize());
            Logic->SetOptions({.Width = 128, .Height = 96, .RenderScope = "Tools"});
            auto WorldView = Overlay("Tools", 128, 96);
            WorldView.ActivationKey = 91;
            auto& Views = Logic->Views();
            CHECK(Views.RegisterView(WorldView));
            std::vector<FUINode> WorldNodes;
            FUIBuilder(WorldNodes).ColoredText("Snapshot", {0, 1, 0, 1});
            CHECK(Views.UpdateViewTree("Tools", std::move(WorldNodes)));
            const auto Owner = Game.GetRegistry().CreateEntity(FUIViewComponent{91});
            CHECK(Owner.IsValid() && Game.Tick({}) == EGameplayTickResult::Success);
            Frozen = Views.GetDrawPacket();
            CHECK(Frozen && !Frozen->Commands.empty());
            CHECK(Game.GetRegistry().DestroyEntity(Owner));
            CHECK(Game.Tick({}) == EGameplayTickResult::Success);
            Hidden = Views.GetDrawPacket();
            CHECK(Hidden && Hidden->Commands.empty());
        }
        const auto Active = Frozen;
        for (const auto& Input : {Active, Hidden, Active})
        {
            Frozen = Input;
            CHECK(Render() && Capture.Read(Renderer, Background->Slot));
            std::size_t Green = 0;
            for (std::size_t I = 0; I < Capture.Data.size(); I += 4)
                if (Capture.Data[I + 1] > std::byte{160}) ++Green;
            CHECK((Input == Hidden) ? Green == 0 : Green > 20);
        }

        // A UI-only canvas must never replace a published display target.
        CHECK(Renderer.SetFeatureEnabled("UIRenderFeature", false));
        CHECK(Renderer.AttachExternalFeature(&CanvasFeature));
        Frozen = Blue;
        CHECK(!Render());
        CHECK(Renderer.DetachExternalFeature(&CanvasFeature));

        // Tear down while the final graphs may still be recording, then attach
        // again. No texture, pipeline or stale slot survives across detach.
        Background->PublishIcon = true;
        Frozen = Big;
        CHECK(External.RegisterImageTexture(Icon, "CurrentIcon"));
        CHECK(Renderer.AttachExternalFeature(&External));
        CHECK(Render() && Render());
        CHECK(Renderer.DetachExternalFeature(&External));
        CHECK(Renderer.AttachExternalFeature(&External));
        CHECK(Render() && Capture.Read(Renderer, Background->Slot));
        CHECK(External.GetLastFrameStats().AtlasUploads > 0 && Capture.Pixel(225, 169, 255, 0, 0));
        // Encoded vertex tint must be decoded before blending. Half opacity
        // attenuates linear red/blue but remains independent of the sRGB curve.
        auto Tinted = std::make_shared<FUIDrawPacket>(*SolidTriangle(std::byte{255}, std::byte{255}));
        for (auto& V : Tinted->Vertices) V.Color = 0x80FF0080u;
        Frozen = std::move(Tinted);
        CHECK(Render() && Capture.Read(Renderer, Background->Slot) && Capture.Pixel(24, 24, 28, 0, 128));
        CHECK(WaitForTestDevice() && Device.GetCounters().ValidationErrors == 0);
        CHECK(Renderer.DetachExternalFeature(&External));
        Renderer.Shutdown();
        std::printf("MahoUIRenderFeatureTests: ALL PASSED\n");
        return true;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FUIRenderFeatureTestApp)
