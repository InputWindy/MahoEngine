// Copyright (c) 2026 Maho Engine contributors.
// End-to-end UI packet -> render graph -> GPU readback. No native window required.
#include <EntryPoint.h>
#include <RenderFramework/RenderFramework.h>
#include <Runtime/EngineBase.h>
#include <UIRenderFeature/IUIRenderFeature.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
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
        Desc.DebugName = "SceneColor";
        return Targets.CreateOrResizeRenderTarget("SceneColor", Desc);
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        (void)Ctx.RDG->DestroyRenderTarget("SceneColor");
    }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        auto& Graph = Ctx.Builder;
        Slot = Graph.GetSlot();
        auto Target = Graph.ImportRenderTarget("SceneColor");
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
        Ctx.Blackboard->SetTexture("SceneColor", Stale ? Previous : Target);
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
        const auto Source = Ctx.Blackboard->FindTexture("SceneColor");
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
            && Renderer.GetRDG()->ReadbackRenderTarget("SceneColor", Slot, W, H, Data)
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

class FUIRenderFeatureTestApp final : public FEngineBase
{
protected:
    int OnRun() override { return RunTests() ? 0 : 1; }

private:
    bool RunTests()
    {
        auto UI = GetUIService();
        auto Provider = GetUIRenderFeatureProvider();
        CHECK(UI && Provider);
        FRenderer Renderer;
        auto* Background = Renderer.AddFeature<FProducer>();
        auto* Post = Renderer.AddFeature<FAfterUI>();
        CHECK(Background && Post && Renderer.AttachExternalFeature(Provider->GetRenderFeature()));
        FRenderFrameworkDesc Desc{};
        Desc.DebugName = "UIRenderTest";
        Desc.InitialExtent = Extent;
        CHECK(Renderer.Initialize(WorkerPool(), std::move(Desc)));
        auto& Device = *Renderer.GetRHI();
        auto& RDG = *Renderer.GetRDG();
        auto& Tasks = TaskSystem();
        CHECK(RDG.GetSlotCount() == 2);
        const auto Render = [&] { return Renderer.RenderFrame(Tasks); };
        const auto InitialUploads = Device.GetCounters().BlockingUploads;
        Tasks.Advance(1);
        CHECK(Render() && Renderer.WaitForSubmissions()); // No published UI tick.
        CHECK(Renderer.GetLastCompileStats().ExecutedPassCount == 1);
        const auto InitialPipelines = RDG.GetCachedPipelineCount();

        CHECK(UI->RegisterView(Overlay("HUD", 128, 96)));
        std::vector<FUINode> Hud;
        FUIBuilder(Hud).ColoredText("Maho", {1, 0.5f, 0.25f, 1});
        CHECK(UI->UpdateViewTree("HUD", std::move(Hud)));
        FUIUpdateOptions Options{};
        Options.Width = 128;
        Options.Height = 96;
        Options.RenderScope = "HUD";
        CHECK(UI->Update(Tick, Options));
        const auto Packet = UI->GetDrawPacket();
        CHECK(Packet && !Packet->Vertices.empty() && !Packet->Indices.empty() && !Packet->Atlases.empty());
        CHECK(Packet->Width == 128 && Packet->Height == 96);

        // A later feature can discard the entire declaration. Do not publish an
        // atlas revision, overwrite another graph's resources or submit anything.
        const auto Epoch = Device.GetCurrentFrameEpoch();
        Post->Cancel = true;
        CHECK(!Render() && Provider->GetLastFrameStats().DrawCalls > 0);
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
            const auto Stats = Provider->GetLastFrameStats();
            CHECK(Stats.PacketRevision == Packet->Revision && Stats.ViewsRendered == 1);
            CHECK(Stats.TotalVertexCount == Packet->Vertices.size() && Stats.TotalIndexCount == Packet->Indices.size());
            CHECK(Stats.DrawCalls && !Stats.ImageDrawCalls && Stats.AtlasUploads == (I < 2 ? 1u : 0u));
        }
        CHECK(Device.GetCounters().BlockingUploads == InitialUploads + 2 && UI->GetDrawPacket() == Packet);
        FCapture Capture;
        CHECK(Capture.Read(Renderer, Background->Slot));
        CHECK(RDG.GetCachedPipelineCount() == InitialPipelines + 1);
        FRDGGraphInspectSnapshot Snapshot{};
        CHECK(RDG.GetLastCompiledGraphSnapshot(Snapshot) && Snapshot.Passes.size() == 2);
        CHECK(Snapshot.Passes.back().Name == "UI.Render" && Snapshot.Stats.TransientBufferCount == 2);
        CHECK(Snapshot.Passes.back().Dependencies == std::vector<std::uint32_t>{0});
        CHECK(Snapshot.Passes.back().WriteResources == std::vector<std::string>{"SceneColor"});
        CHECK(std::ranges::find(Snapshot.Passes.back().ReadResources, "UI.Atlas")
            != Snapshot.Passes.back().ReadResources.end());
        std::size_t GlyphPixels = 0;
        for (std::size_t I = 0; I < Capture.Data.size(); I += 4)
            if (Capture.Data[I] > std::byte{160} && Capture.Data[I + 1] < Capture.Data[I]
                && Capture.Data[I + 2] < Capture.Data[I + 1]) ++GlyphPixels;
        CHECK(GlyphPixels > 20 && Capture.Pixel(240, 180, 0, 0, 0));

        auto Config = Provider->GetConfig();
        Config.TargetBlackboardKey = "Absent";
        Provider->SetConfig(Config);
        const auto NoTarget = Render();
        CHECK(NoTarget && Renderer.WaitForSubmissions());
        CHECK(!Provider->GetLastFrameStats().DrawCalls && Renderer.GetLastCompileStats().ExecutedPassCount == 1);
        CHECK(NoTarget.GetSubmitResult().Presentation == ERHIPresentationResult::NotRequested);
        Config.TargetBlackboardKey = "SceneColor";
        Provider->SetConfig(Config);
        Background->Stale = true;
        CHECK(!Render() && !Renderer.GetLastError().empty());
        Background->Stale = false;
        CHECK(Render() && Renderer.WaitForSubmissions());

        Tasks.Advance(2);
        Options.RenderScope = "Empty";
        CHECK(UI->Update(Tick, Options) && Render() && Renderer.WaitForSubmissions());
        CHECK(!Provider->GetLastFrameStats().TotalVertexCount && Renderer.GetLastCompileStats().ExecutedPassCount == 1);

        // Change the glyph set and size. A late cancellation must leave the slot
        // dirty. The original CPU packet and its texture bytes remain readable.
        std::vector<FUINode> Other;
        FUIBuilder(Other).Text("XYZ!?");
        CHECK(UI->UpdateViewTree("HUD", std::move(Other)));
        Options.RenderScope = "HUD";
        Options.FontSize = 36;
        CHECK(UI->Update(Tick, Options));
        auto NewPacket = UI->GetDrawPacket();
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
            CHECK(Provider->GetLastFrameStats().AtlasUploads == (I < 2 ? 1u : 0u));
        }
        CHECK(Renderer.WaitForSubmissions() && !Device.GetCounters().ValidationErrors);

        // An 88-unit image is clipped by a smaller view and drawn at 2x. Test a
        // transient producer, generation-sensitive binding, UV, RGB tint and alpha.
        Tasks.Advance(3);
        Options.FontSize = 15;
        Options.RenderScope = "Icons";
        auto View = Overlay("Icons", 76, 76);
        View.DefaultPosX = View.DefaultPosY = 4;
        CHECK(UI->RegisterView(View));
        std::vector<FUINode> Nodes;
        auto& Image = FUIBuilder(Nodes).Image("Icon", Icon, 88, 88);
        Image.bHasColorTint = true;
        Image.Vec4Value = {1.0f, 0.5f, 0.25f, 0.5f};
        CHECK(UI->UpdateViewTree("Icons", std::move(Nodes)) && UI->Update(Tick, Options));
        CHECK(!Provider->RegisterImageTexture({}, "CurrentIcon") && !Provider->RegisterImageTexture(Icon, ""));
        CHECK(Provider->RegisterImageTexture({Icon.Index, Icon.Generation - 1}, "CurrentIcon"));
        Background->PublishIcon = true;
        CHECK(!Render()); // Same index, different generation.
        CHECK(Provider->RegisterImageTexture(Icon, std::string("CurrentIcon")));
        Background->PublishIcon = false;
        CHECK(!Render()); // Missing producer.
        Background->PublishIcon = true;
        CHECK(Render() && Capture.Read(Renderer, Background->Slot));
        CHECK(Provider->GetLastFrameStats().ImageDrawCalls == 1);
        CHECK(RDG.GetLastCompiledGraphSnapshot(Snapshot) && Snapshot.Passes.size() == 3);
        CHECK(Snapshot.Passes[1].Name == "ProduceImage" && Snapshot.Passes[1].bAlive);
        const std::vector<std::uint32_t> Dependencies{0, 1};
        CHECK(Snapshot.Passes.back().Dependencies == Dependencies);
        CHECK(Capture.Pixel(24, 24, 128, 0, 0));
        CHECK(Capture.Pixel(112, 24, 0, 64, 0));
        CHECK(Capture.Pixel(24, 112, 0, 0, 32));
        CHECK(Capture.Pixel(112, 112, 128, 64, 32));
        CHECK(Capture.Pixel(170, 24, 0, 0, 0) && Capture.Pixel(24, 170, 0, 0, 0));

        // Keep the UI packet and provider attached. A half-intensity red pixel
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
        // Resolve after UI, then reuse the same provider on a single-sample target.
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

        CHECK(Provider->RegisterImageTexture(Icon, "SceneColor"));
        CHECK(!Render()); // Cannot sample and overwrite the same target.
        Provider->UnregisterImageTexture(Icon);
        CHECK(!Render());
        CHECK(Provider->RegisterImageTexture(Icon, "CurrentIcon"));

        // Ensure a 32-bit absolute index actually reaches a sentinel *after*
        // the 16-bit vertex boundary. It must survive all buffer allocations.
        Tasks.Advance(4);
        Options.Width = Options.Height = 2048;
        Options.RenderScope = "Large";
        CHECK(UI->RegisterView(Overlay("Large", 2048, 2048)));
        std::vector<FUINode> Large;
        FUIBuilder Canvas(FUIBuilder(Large).AddCanvas("Root").Children);
        std::string Lines;
        for (unsigned Row = 0; Row < 100; ++Row) Lines += std::string(188, 'W') + '\n';
        auto& Text = Canvas.Text(Lines);
        Text.Width = 2048;
        Text.Height = 1700;
        auto& Tail = Canvas.Image("Tail", Icon, 256, 256);
        Tail.Anchor.OffsetLeft = Tail.Anchor.OffsetTop = 1760;
        CHECK(UI->UpdateViewTree("Large", std::move(Large)) && UI->Update(Tick, Options));
        const auto Big = UI->GetDrawPacket();
        CHECK(Big && Big->Vertices.size() > 65536 && Big->Indices.size() > 65536);
        CHECK(*std::max_element(Big->Indices.begin(), Big->Indices.end()) > 65535);
        CHECK(Render() && Capture.Read(Renderer, Background->Slot));
        const auto Stats = Provider->GetLastFrameStats();
        CHECK(Stats.TotalVertexCount == Big->Vertices.size() && Stats.TotalIndexCount == Big->Indices.size());
        CHECK(Stats.ImageDrawCalls == 1 && Capture.Pixel(225, 169, 255, 0, 0));
        std::printf("UI stress: %u vertices, %u indices, %u draws, %u samples in MSAA test\n",
            Stats.TotalVertexCount, Stats.TotalIndexCount, Stats.DrawCalls, static_cast<unsigned>(Multi));

        // Tear down while the final graphs may still be recording, then attach
        // again. No texture, pipeline or stale slot survives across detach.
        CHECK(Render() && Render());
        CHECK(Renderer.DetachExternalFeature(Provider->GetRenderFeature()));
        CHECK(Renderer.AttachExternalFeature(Provider->GetRenderFeature()));
        CHECK(Render() && Capture.Read(Renderer, Background->Slot));
        CHECK(Provider->GetLastFrameStats().AtlasUploads > 0 && Capture.Pixel(225, 169, 255, 0, 0));
        CHECK(WaitForTestDevice() && Device.GetCounters().ValidationErrors == 0);
        CHECK(Renderer.DetachExternalFeature(Provider->GetRenderFeature()));
        Renderer.Shutdown();
        CHECK(UI->UnregisterView("Large") && UI->UnregisterView("Icons") && UI->UnregisterView("HUD"));
        std::printf("MahoUIRenderFeatureTests: ALL PASSED\n");
        return true;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FUIRenderFeatureTestApp)
