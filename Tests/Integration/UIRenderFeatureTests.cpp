// Copyright (c) 2026 Maho Engine contributors.
// Integration test for `Plugins/Graphics/UIRenderFeature`:
//   - Verifies both `IUIFeatureService` and `IUIRenderFeatureProvider` register cleanly.
//   - Attaches `UIRenderFeature` to `TRenderFramework` alongside a clear background feature.
//   - Builds a declarative UI view (panel, text, button, progress bar), renders via RDG,
//     verifies MSDF atlas upload, non-empty vertex/index/glyph batch counts, non-background
//     rendered pixels via GPU readback, and pointer click -> `FUIEvent` round-trip.
#include <EntryPoint.h>
#include <RenderFramework/RenderFramework.h>
#include <Runtime/EngineBase.h>
#include <UI/IUI.h>
#include <UIRenderFeature/IUIRenderFeature.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace
{

using namespace Maho;

#define CHECK(Expr)                                                                               \
    do                                                                                            \
    {                                                                                             \
        if (!(Expr))                                                                              \
        {                                                                                         \
            std::fprintf(stderr, "UIRenderFeatureTests FAILED at line %d: %s\n", __LINE__, #Expr);\
            return false;                                                                         \
        }                                                                                         \
    } while (false)

enum class EUiTestProfile : std::uint8_t
{
    OffscreenUi = 1,
};

} // namespace

template <>
struct Maho::TRenderTraits<EUiTestProfile::OffscreenUi>
{
    static constexpr bool            bUseWindowSurface         = false;
    static constexpr bool            bUseMaterial              = false;
    static constexpr bool            bUseShaderCompiler        = true;
    static constexpr std::size_t     DefaultFramesInFlight     = 2;
    static constexpr bool            bUseReverseZ              = false;
    static constexpr ERHIFormat      ColorFormat               = ERHIFormat::R8G8B8A8_UNorm;
    static constexpr ERHIFormat      DepthFormat               = ERHIFormat::Unknown;
    static constexpr ERHISampleCount SampleCount               = ERHISampleCount::Count1;
    static constexpr bool            bUseGpuTimings            = false;
    static constexpr bool            bRequireBindless          = false;
    static constexpr bool            bRequireAsyncCompute      = false;
    static constexpr bool            bRequireMultiDrawIndirect = false;
    static constexpr bool            bRequireMeshShaders       = false;
    static constexpr bool            bRequireRayTracing        = false;
    static constexpr bool            bPreferBindless           = false;
    static constexpr bool            bPreferAsyncCompute       = false;
    static constexpr bool            bPreferDirectSwapchain    = false;
    static constexpr bool            bPreferTileTransient      = false;
    static constexpr bool            bPreferMultiDrawIndirect  = false;
    static constexpr bool            bPreferMeshShaders        = false;
    static constexpr bool            bPreferRayTracing         = false;
};

namespace
{

class FBgClearFeature final : public IRenderFeature
{
public:
    std::size_t LastSlot = 0;
    FRDGTextureHandle LastTarget{};
    bool bPublishStaleTarget = false;

    std::string_view GetName() const noexcept override { return "TestBgClear"; }
    std::int32_t     GetOrder() const noexcept override { return 10; }

    bool OnAttach(const FRenderContext& Ctx) override
    {
        FRHITextureDesc Desc{};
        Desc.Width     = Ctx.CurrentExtent.Width;
        Desc.Height    = Ctx.CurrentExtent.Height;
        Desc.Format    = Ctx.Caps->ColorFormat;
        Desc.Usage     = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc;
        Desc.DebugName = "SceneColor";
        return Ctx.RDG->CreateOrResizeRenderTarget("SceneColor", Desc);
    }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const FRDGTextureHandle Rt = Ctx.Builder->ImportRenderTarget("SceneColor");
        LastSlot = Ctx.Slot;
        Ctx.Blackboard->SetTexture("SceneColor", bPublishStaleTarget ? LastTarget : Rt);
        LastTarget = Rt;
        const FRHIExtent2D Ext = Ctx.Builder->GetTextureExtent(Rt);
        (void)Ctx.Builder->AddPass("ClearSceneColor",
            [Rt, Ext](IRDGPassBuilder& Pass) -> FRDGExecuteFn
            {
                (void)Pass.WriteTexture(Rt, ERHITextureState::ColorAttachment);
                return [Rt, Ext](const FRDGPassContext& PassCtx)
                {
                    FRHIRenderingColorAttachment Att{};
                    Att.Texture    = PassCtx.GetRHITexture(Rt);
                    Att.LoadOp     = ERHILoadOp::Clear;
                    Att.StoreOp    = ERHIStoreOp::Store;
                    Att.ClearValue = { 0.0f, 0.0f, 0.0f, 1.0f };
                    FRHIRenderingInfo Info{};
                    Info.RenderArea       = Ext;
                    Info.ColorAttachments = std::span(&Att, 1);
                    PassCtx.CommandList.BeginRendering(Info);
                    PassCtx.CommandList.EndRendering();
                };
            });
    }

    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        if (Ctx.RDG != nullptr && Ctx.RDG->IsInitialized())
        {
            (void)Ctx.RDG->DestroyRenderTarget("SceneColor");
        }
    }
};

class FUIRenderFeatureTestApp final : public Maho::FEngineBase
{
protected:
    int OnRun() override { return RunTests() ? 0 : 1; }

private:
    bool RunTests()
    {
        auto UiSvc       = GetUIService();
        auto UiFeatSvc   = GetUIFeatureService();
        auto UiProvider  = GetUIRenderFeatureProvider();
        CHECK(UiSvc && UiFeatSvc && UiProvider);

        // Register a test UI view with a bright button and text label.
        FUIViewDesc ViewDesc{};
        ViewDesc.Id            = "TestHud";
        ViewDesc.Title         = "HUD";
        ViewDesc.RenderScope   = "Default";
        ViewDesc.bVisible      = true;
        ViewDesc.DefaultPosX   = 10.0f;
        ViewDesc.DefaultPosY   = 10.0f;
        ViewDesc.DefaultWidth  = 220.0f;
        ViewDesc.DefaultHeight = 160.0f;
        CHECK(UiSvc->RegisterView(ViewDesc));

        std::vector<FUINode> Roots;
        FUINode Root{};
        Root.Type          = EUIWidgetType::VerticalBox;
        Root.Id            = "root";
        Root.LayoutSpacing = 4.0f;
        Root.Anchor.MaxX   = 1.0f;
        Root.Anchor.MaxY   = 1.0f;

        FUINode Btn{};
        Btn.Type          = EUIWidgetType::Button;
        Btn.Id            = "build_btn";
        Btn.Label         = "BUILD";
        Btn.Height        = 40.0f;
        Btn.bHasColorTint = true;
        Btn.Vec4Value     = { 0.2f, 0.8f, 0.3f, 1.0f };
        Root.Children.push_back(std::move(Btn));

        FUINode Bar{};
        Bar.Type       = EUIWidgetType::ProgressBar;
        Bar.Id         = "prog";
        Bar.Height     = 16.0f;
        Bar.FloatValue = 0.75f;
        Root.Children.push_back(std::move(Bar));

        Roots.push_back(std::move(Root));
        CHECK(UiSvc->UpdateViewTree("TestHud", std::move(Roots)));

        // Initialize RenderFramework and attach UIRenderFeature.
        TRenderFramework<EUiTestProfile::OffscreenUi> Renderer;
        auto* Background = Renderer.AddFeature<FBgClearFeature>();
        CHECK(Background);
        FUIRenderFeatureConfig Cfg{};
        Cfg.TargetBlackboardKey  = "SceneColor";
        Cfg.RenderOrder          = 900;
        Cfg.bFallbackToSwapchain = false;
        UiProvider->SetConfig(Cfg);
        CHECK(Renderer.AttachExternalFeature(UiProvider->GetRenderFeature()));

        FRenderFrameworkDesc Desc{};
        Desc.DebugName     = "UIRenderTest";
        Desc.InitialExtent = { 256u, 256u };
        CHECK(Renderer.Initialize(WorkerPool(), std::move(Desc)));

        // Verify font atlas metrics via IUIFeatureService.
        FUIFontAtlasMetrics Metrics{};
        CHECK(UiFeatSvc->GetFontAtlasMetrics(Metrics) && Metrics.bBuilt && Metrics.GlyphCount > 0u);
        CHECK(UiFeatSvc->MeasureTextWidth("BUILD", 15.0f) > 0.0f);

        // Simulate a click right on the button (View origin=(10,10), Title=26, Pad=6 -> button y=42..82).
        UiProvider->UpdatePointer(FUIPointerInput{ 60.0f, 55.0f, true, true, false });

        TaskSystem().Advance(1u);
        CHECK(Renderer.RenderFrame(TaskSystem()));
        TaskSystem().Wait();
        CHECK(Renderer.WaitForSubmissions() && Renderer.GetRHI()->WaitIdle());

        // Check stats, capture state, click event round-trip, and GPU pixels.
        const FUIRenderStats Stats = UiProvider->GetLastFrameStats();
        CHECK(Stats.ViewsRendered == 1u);
        CHECK(Stats.SolidQuadCount > 0u);
        CHECK(Stats.GlyphQuadCount > 0u);
        CHECK(Stats.bAtlasUploaded && Stats.bPipelineReady);
        CHECK(UiFeatSvc->WantCaptureMouse());

        std::vector<FUIEvent> Events;
        UiSvc->DrainEvents("TestHud", Events);
        CHECK(Events.size() == 1u);
        CHECK(Events[0].Type == EUIEventType::Clicked && Events[0].NodeId == "build_btn");

        CHECK(Renderer.GetRDG() && Renderer.GetRDG()->GetFramesInFlight() != 0);
        const auto Slot = Background->LastSlot;
        const FRHITextureHandle OutTex = Renderer.GetRDG()->GetRenderTargetTexture("SceneColor", Slot);
        CHECK(OutTex.IsValid());
        std::uint32_t W = 0, H = 0;
        std::vector<std::byte> Pixels;
        CHECK(Renderer.GetRHI()->ReadbackTexture(OutTex, W, H, Pixels, ERHITextureState::ColorAttachment));
        CHECK(W == 256u && H == 256u);

        // Pixel inside panel/button area should be non-black (UI rendered over black background).
        const std::size_t SampleIdx = (static_cast<std::size_t>(55u) * W + 60u) * 4u;
        const int R = static_cast<int>(std::to_integer<std::uint8_t>(Pixels[SampleIdx + 0u]));
        const int G = static_cast<int>(std::to_integer<std::uint8_t>(Pixels[SampleIdx + 1u]));
        const int B = static_cast<int>(std::to_integer<std::uint8_t>(Pixels[SampleIdx + 2u]));
        CHECK((R + G + B) > 30);
        CHECK(Renderer.GetRHI()->GetValidationErrorCount() == 0u);

        // No window or no visible UI must keep the background submission intact.
        Cfg.TargetBlackboardKey = "Missing";
        Cfg.bFallbackToSwapchain = true;
        UiProvider->SetConfig(Cfg);
        UiProvider->UpdatePointer(FUIPointerInput{ 60.0f, 55.0f, true, true, false });
        TaskSystem().Advance(2u);
        CHECK(Renderer.RenderFrame(TaskSystem()));
        CHECK(Renderer.WaitForSubmissions());
        CHECK(Renderer.GetLastCompileStats().ExecutedPassCount == 1u);
        CHECK(UiProvider->GetLastFrameStats().ViewsRendered == 0u && !UiFeatSvc->WantCaptureMouse());
        CHECK(Renderer.GetRHI()->GetLastPresentationResult() == ERHIPresentationResult::NotRequested);

        Cfg.TargetBlackboardKey = "SceneColor";
        UiProvider->SetConfig(Cfg);
        UiFeatSvc->SetRenderScope("Empty");
        TaskSystem().Advance(3u);
        CHECK(Renderer.RenderFrame(TaskSystem()));
        CHECK(Renderer.WaitForSubmissions());
        CHECK(Renderer.GetLastCompileStats().ExecutedPassCount == 1u);
        CHECK(UiProvider->GetLastFrameStats().TotalIndexCount == 0u);

        // A stale published target is an error even when optional fallback is enabled.
        UiFeatSvc->SetRenderScope("Default");
        Background->bPublishStaleTarget = true;
        UiProvider->UpdatePointer(FUIPointerInput{ 60.0f, 55.0f, true, true, false });
        const auto Epoch = Renderer.GetRHI()->GetCurrentFrameEpoch();
        TaskSystem().Advance(4u);
        CHECK(!Renderer.RenderFrame(TaskSystem()));
        CHECK(!Renderer.GetLastError().empty());
        CHECK(Renderer.GetRHI()->GetCurrentFrameEpoch() == Epoch);

        Background->bPublishStaleTarget = false;
        TaskSystem().Advance(5u);
        CHECK(Renderer.RenderFrame(TaskSystem()));
        CHECK(Renderer.WaitForSubmissions() && Renderer.GetRHI()->WaitIdle());
        CHECK(Renderer.GetLastCompileStats().ExecutedPassCount == 2u);
        CHECK(UiProvider->GetLastFrameStats().GlyphQuadCount > 0u);
        Events.clear();
        UiSvc->DrainEvents("TestHud", Events);
        CHECK(Events.empty());
        CHECK(Renderer.GetRHI()->GetValidationErrorCount() == 0u);

        // Strict reverse teardown.
        CHECK(Renderer.DetachExternalFeature(UiProvider->GetRenderFeature()));
        Renderer.Shutdown();
        CHECK(UiSvc->UnregisterView("TestHud"));

        std::printf("MahoUIRenderFeatureTests: ALL PASSED\n");
        return true;
    }
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FUIRenderFeatureTestApp)
