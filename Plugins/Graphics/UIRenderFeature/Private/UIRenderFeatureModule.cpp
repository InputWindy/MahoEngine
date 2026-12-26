// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief `MahoUIRenderFeature` default Graphics UI rendering plugin.
///
/// Implements both `IUIFeatureService` and `IUIRenderFeatureProvider`, exposing a reusable
/// `IRenderFeature` that plugs directly into `TRenderFramework<Profile, TTraits>`:
///   - Reads visible UI view snapshots from `IUIService` for the configured `RenderScope`.
///   - Evaluates retained two-pass layout (`IUIService::ComputeViewLayout` / `CopyViewLayout`).
///   - Performs pointer hit-testing and pushes `Clicked` / `BoolChanged` / `Selected` events back
///     into `IUIService` (`WantCaptureMouse()` reports true when the pointer hovers any view).
///   - Uploads the CPU-baked MSDF font atlas (`FUIFontAtlas`) to an `RGBA8_UNorm` RHI texture and
///     draws batched 2D UI quads (solid panels, buttons, progress bars, separators, MSDF text
///     glyphs, and custom `Image` textures) in one RDG graphics pass onto the blackboard target
///     (`"SceneColor"`) or directly onto the swapchain.
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <RDG/IRDG.h>
#include <RHI/IRHI.h>
#include <ShaderCompiler/IShaderCompiler.h>
#include <UI/IUI.h>
#include <UIRenderFeature/IUIRenderFeature.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

constexpr std::string_view KUiQuadVertGlsl = R"(#version 450
layout(location = 0) in vec2 inPos;
layout(location = 1) in vec2 inUV;
layout(location = 2) in vec4 inColor;

layout(push_constant) uniform PC {
    vec2 ViewportSize;
    float Mode;          // 0 = solid, 1 = MSDF text, 2 = textured image
    float ScreenPxRange;
} pc;

layout(location = 0) out vec2 vUV;
layout(location = 1) out vec4 vColor;

void main()
{
    vec2 ndc = (inPos / max(pc.ViewportSize, vec2(1.0))) * 2.0 - 1.0;
    gl_Position = vec4(ndc.x, ndc.y, 0.0, 1.0);
    vUV    = inUV;
    vColor = inColor;
}
)";

constexpr std::string_view KUiQuadFragGlsl = R"(#version 450
layout(set = 0, binding = 4) uniform sampler2D uTex;

layout(push_constant) uniform PC {
    vec2 ViewportSize;
    float Mode;          // 0 = solid, 1 = MSDF text, 2 = textured image
    float ScreenPxRange;
} pc;

layout(location = 0) in vec2 vUV;
layout(location = 1) in vec4 vColor;
layout(location = 0) out vec4 outColor;

float median3(float r, float g, float b)
{
    return max(min(r, g), min(max(r, g), b));
}

void main()
{
    if (pc.Mode < 0.5)
    {
        outColor = vColor;
    }
    else if (pc.Mode < 1.5)
    {
        vec3 msdf = texture(uTex, vUV).rgb;
        float sd  = median3(msdf.r, msdf.g, msdf.b);
        float pxDist = pc.ScreenPxRange * (sd - 0.5);
        float alpha  = clamp(pxDist + 0.5, 0.0, 1.0);
        if (alpha <= 0.01) { discard; }
        outColor = vec4(vColor.rgb, vColor.a * alpha);
    }
    else
    {
        vec4 texel = texture(uTex, vUV);
        outColor = texel * vColor;
    }
}
)";

struct FUiVertex
{
    float Pos[2];
    float UV[2];
    float Color[4];
};
static_assert(sizeof(FUiVertex) == 32 && std::is_trivially_copyable_v<FUiVertex>);

struct FUiPushConstants
{
    float ViewportWidth  = 1280.0f;
    float ViewportHeight = 720.0f;
    float Mode           = 0.0f;
    float ScreenPxRange  = 4.0f;
};
static_assert(sizeof(FUiPushConstants) == 16);

enum class EUiDrawMode : std::uint8_t
{
    Solid = 0,
    Msdf  = 1,
    Image = 2,
};

struct FUiDrawBatch
{
    EUiDrawMode             Mode         = EUiDrawMode::Solid;
    Maho::FRHITextureHandle Texture{};
    std::uint32_t           FirstIndex   = 0u;
    std::uint32_t           IndexCount   = 0u;
    float                   ScreenPxRange = 4.0f;
};

struct FUiThemePalette
{
    Maho::FUIVal4 PanelBg      { 0.09f, 0.11f, 0.14f, 0.92f };
    Maho::FUIVal4 PanelBorder  { 0.25f, 0.32f, 0.42f, 1.00f };
    Maho::FUIVal4 TitleBg      { 0.14f, 0.18f, 0.24f, 0.96f };
    Maho::FUIVal4 ButtonBg     { 0.18f, 0.23f, 0.30f, 1.00f };
    Maho::FUIVal4 ButtonHover  { 0.26f, 0.35f, 0.47f, 1.00f };
    Maho::FUIVal4 ButtonActive { 0.32f, 0.46f, 0.62f, 1.00f };
    Maho::FUIVal4 SelectedBg   { 0.24f, 0.42f, 0.56f, 1.00f };
    Maho::FUIVal4 ProgressBg   { 0.06f, 0.08f, 0.10f, 1.00f };
    Maho::FUIVal4 ProgressFill { 0.22f, 0.72f, 0.42f, 1.00f };
    Maho::FUIVal4 SeparatorCol { 0.28f, 0.35f, 0.45f, 0.85f };
    Maho::FUIVal4 TextColor    { 0.93f, 0.95f, 0.98f, 1.00f };
};

[[nodiscard]] FUiThemePalette GetThemePalette(Maho::EUIThemeType Theme) noexcept
{
    FUiThemePalette P{};
    if (Theme == Maho::EUIThemeType::Default)
    {
        P.PanelBg      = { 0.11f, 0.13f, 0.16f, 0.90f };
        P.TitleBg      = { 0.16f, 0.20f, 0.27f, 0.95f };
        P.ButtonBg     = { 0.20f, 0.26f, 0.34f, 1.00f };
        P.ButtonHover  = { 0.30f, 0.40f, 0.52f, 1.00f };
        P.ProgressFill = { 0.25f, 0.78f, 0.45f, 1.00f };
    }
    return P;
}

void LogUiRender(Maho::FServiceRegistry* Services, Maho::ELogLevel Level, std::string_view Message) noexcept
{
#if MAHO_WITH_LOGGING
    if (Services == nullptr) { return; }
    try
    {
        if (auto Log = Services->Acquire<Maho::ILog>())
        {
            Log->LogRaw(Level, "UIRenderFeature", Message);
        }
    }
    catch (...) {}
#else
    (void)Services;
    (void)Level;
    (void)Message;
#endif
}

[[nodiscard]] std::uint64_t PackUiTextureKey(Maho::FUITextureHandle H) noexcept
{
    return (static_cast<std::uint64_t>(H.Generation) << 32u) | static_cast<std::uint64_t>(H.Index);
}

class FUIRenderFeatureServiceImpl final
    : public Maho::IUIRenderFeatureProvider
    , public Maho::IUIFeatureService
    , public Maho::IRenderFeature
{
public:
    FUIRenderFeatureServiceImpl()
    {
        FontFaces = Maho::UIMakeDefaultFontFallbackChain();
        RebuildCpuAtlasLocked();
    }

    void SetServiceRegistry(Maho::FServiceRegistry* InServices) noexcept
    {
        Services = InServices;
    }

    void MarkStopping() noexcept
    {
        bStopping.store(true, std::memory_order_release);
    }

    // ── IUIRenderFeatureProvider ───────────────────────────────────────────────────────────────

    void SetConfig(const Maho::FUIRenderFeatureConfig& InConfig) override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        Config = InConfig;
    }

    [[nodiscard]] Maho::FUIRenderFeatureConfig GetConfig() const override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        return Config;
    }

    void UpdatePointer(const Maho::FUIPointerInput& InPointer) noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        Pointer = InPointer;
    }

    void RegisterImageTexture(Maho::FUITextureHandle UiHandle, Maho::FRHITextureHandle RhiTexture) override
    {
        if (!UiHandle.IsValid() || !RhiTexture.IsValid()) { return; }
        std::lock_guard<std::mutex> Lock(Mutex);
        ImageTextures[PackUiTextureKey(UiHandle)] = RhiTexture;
    }

    void UnregisterImageTexture(Maho::FUITextureHandle UiHandle) noexcept override
    {
        if (!UiHandle.IsValid()) { return; }
        std::lock_guard<std::mutex> Lock(Mutex);
        ImageTextures.erase(PackUiTextureKey(UiHandle));
    }

    [[nodiscard]] Maho::IRenderFeature* GetRenderFeature() noexcept override { return this; }
    [[nodiscard]] Maho::IUIFeatureService* GetFeatureService() noexcept override { return this; }

    [[nodiscard]] Maho::FUIRenderStats GetLastFrameStats() const noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        return LastStats;
    }

    // ── IUIFeatureService ──────────────────────────────────────────────────────────────────────

    void SetRenderScope(std::string_view Scope) override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        RenderScope = Scope.empty() ? std::string("Default") : std::string(Scope);
    }

    [[nodiscard]] std::string GetRenderScope() const override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        return RenderScope;
    }

    void SetTheme(Maho::EUIThemeType Type) override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        Theme = Type;
    }

    [[nodiscard]] Maho::EUIThemeType GetTheme() const noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        return Theme;
    }

    [[nodiscard]] bool WantCaptureMouse() const noexcept override
    {
        return bWantCaptureMouse.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool WantCaptureKeyboard() const noexcept override
    {
        return bWantCaptureKeyboard.load(std::memory_order_acquire);
    }

    void SetFontRasterType(Maho::EUIFontRasterType Type) override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        RasterType = Type;
    }

    [[nodiscard]] Maho::EUIFontRasterType GetFontRasterType() const noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        return RasterType;
    }

    bool SetFontFallbackFaces(const std::vector<Maho::FUIFontFaceDesc>& Faces) override
    {
        if (Faces.empty()) { return false; }
        std::lock_guard<std::mutex> Lock(Mutex);
        FontFaces = Faces;
        if (!RebuildCpuAtlasLocked()) { return false; }
        bAtlasDirty = true;
        return true;
    }

    [[nodiscard]] std::vector<Maho::FUIFontFaceDesc> GetFontFallbackFaces() const override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        return FontFaces;
    }

    [[nodiscard]] bool GetFontAtlasMetrics(Maho::FUIFontAtlasMetrics& OutMetrics) const override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        if (!FontAtlas.IsBuilt()) { return false; }
        OutMetrics = FontAtlas.GetMetrics();
        return true;
    }

    [[nodiscard]] float MeasureTextWidth(std::string_view Utf8, float FontPixelSize) const override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        return FontAtlas.MeasureText(Utf8, FontPixelSize);
    }

    // ── IRenderFeature ─────────────────────────────────────────────────────────────────────────

    [[nodiscard]] std::string_view GetName() const noexcept override { return "UIRenderFeature"; }

    [[nodiscard]] std::int32_t GetOrder() const noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        return Config.RenderOrder;
    }

    bool OnAttach(const Maho::FRenderContext& Ctx) override
    {
        if (Ctx.RHI == nullptr || Ctx.RDG == nullptr || Ctx.Caps == nullptr)
        {
            return false;
        }

        std::lock_guard<std::mutex> Lock(Mutex);
        ReleaseGpuResourcesLocked(Ctx.RHI);

        // Compile UI vertex & fragment shaders via IShaderCompiler (prefer Ctx.ShaderCompiler, else lease).
        Maho::IShaderCompiler* Compiler = Ctx.ShaderCompiler;
        Maho::TServiceLease<Maho::IShaderCompiler> FallbackCompiler;
        if (Compiler == nullptr && Services != nullptr)
        {
            FallbackCompiler = Services->Acquire<Maho::IShaderCompiler>();
            Compiler         = FallbackCompiler ? FallbackCompiler.operator->() : nullptr;
        }
        if (Compiler == nullptr)
        {
            LogUiRender(Services, Maho::ELogLevel::Error,
                "UIRenderFeature requires IShaderCompiler to compile built-in UI shaders");
            return false;
        }

        std::string CompileErr;
        VertSpirv.clear();
        FragSpirv.clear();
        if (!Compiler->CompileGlslStageToSpirvWithDiagnostics(KUiQuadVertGlsl,
                Maho::EShaderStageType::Vertex, "MahoUIQuad", VertSpirv, CompileErr)
            || !Compiler->CompileGlslStageToSpirvWithDiagnostics(KUiQuadFragGlsl,
                Maho::EShaderStageType::Fragment, "MahoUIQuad", FragSpirv, CompileErr))
        {
            LogUiRender(Services, Maho::ELogLevel::Error,
                "Failed to compile UI shaders: " + CompileErr);
            return false;
        }

        // Create 1x1 white fallback texture so binding 4 always has a valid sampled image.
        Maho::FRHITextureDesc WhiteDesc{};
        WhiteDesc.Width     = 1u;
        WhiteDesc.Height    = 1u;
        WhiteDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
        WhiteDesc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
        WhiteDesc.DebugName = "UIWhite1x1";
        WhiteTexture        = Ctx.RHI->CreateTexture(WhiteDesc);
        if (!WhiteTexture.IsValid())
        {
            return false;
        }
        const std::array<std::uint8_t, 4> WhitePx{ 255u, 255u, 255u, 255u };
        if (!Ctx.RHI->UploadTexture(WhiteTexture, std::as_bytes(std::span(WhitePx))))
        {
            ReleaseGpuResourcesLocked(Ctx.RHI);
            return false;
        }

        // Upload initial MSDF font atlas.
        if (!UploadAtlasTextureLocked(Ctx.RHI))
        {
            ReleaseGpuResourcesLocked(Ctx.RHI);
            return false;
        }

        // Create per-slot dynamic vertex & index buffers (256 KB VB, 128 KB IB per ring slot).
        const std::size_t SlotCount = (std::max)(std::size_t{ 1 }, Ctx.RDG->GetFramesInFlight());
        SlotBuffers.resize(SlotCount);
        for (std::size_t S = 0; S < SlotCount; ++S)
        {
            Maho::FRHIBufferDesc VbDesc{};
            VbDesc.SizeBytes = KMaxVerticesPerFrame * sizeof(FUiVertex);
            VbDesc.Usage     = Maho::ERHIBufferUsage::Vertex | Maho::ERHIBufferUsage::TransferDst;
            VbDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
            VbDesc.DebugName = "UIVertexBuffer";

            Maho::FRHIBufferDesc IbDesc{};
            IbDesc.SizeBytes = KMaxIndicesPerFrame * sizeof(std::uint32_t);
            IbDesc.Usage     = Maho::ERHIBufferUsage::Index | Maho::ERHIBufferUsage::TransferDst;
            IbDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
            IbDesc.DebugName = "UIIndexBuffer";

            SlotBuffers[S].VertexBuffer = Ctx.RHI->CreateBuffer(VbDesc);
            SlotBuffers[S].IndexBuffer  = Ctx.RHI->CreateBuffer(IbDesc);
            if (!SlotBuffers[S].VertexBuffer.IsValid() || !SlotBuffers[S].IndexBuffer.IsValid())
            {
                ReleaseGpuResourcesLocked(Ctx.RHI);
                return false;
            }
        }

        CachedPipelineFormat = Maho::ERHIFormat::Unknown;
        Pipeline             = {};
        LastStats            = {};
        LastStats.bAtlasUploaded = AtlasTexture.IsValid();
        return true;
    }

    void OnRecord(const Maho::FRenderFrameContext& Ctx) override
    {
        if (bStopping.load(std::memory_order_acquire) || Ctx.Builder == nullptr
            || Ctx.RHI == nullptr || Ctx.RDG == nullptr)
        {
            return;
        }

        if (Services == nullptr) { return; }
        auto UiService = Services->Acquire<Maho::IUIService>();
        if (!UiService) { return; }

        // Resolve target RDG texture from blackboard or fallback swapchain.
        Maho::FUIRenderFeatureConfig LocalConfig;
        std::string                  LocalScope;
        Maho::EUIThemeType           LocalTheme;
        Maho::FUIPointerInput        LocalPointer;
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            LocalConfig  = Config;
            LocalScope   = RenderScope;
            LocalTheme   = Theme;
            LocalPointer = Pointer;
            // Clear edge flags after sampling once per frame.
            Pointer.bLeftPressed  = false;
            Pointer.bLeftReleased = false;
            LastStats = {};
            bWantCaptureMouse.store(false, std::memory_order_release);
            bWantCaptureKeyboard.store(false, std::memory_order_release);
        }

        Maho::FRDGTextureHandle TargetHandle{};
        if (Ctx.Blackboard != nullptr && !LocalConfig.TargetBlackboardKey.empty())
        {
            TargetHandle = Ctx.Blackboard->FindTexture(LocalConfig.TargetBlackboardKey);
        }
        const bool bTargetHasPriorContent = TargetHandle.IsValid();
        if (!bTargetHasPriorContent && (!LocalConfig.bFallbackToSwapchain
            || Ctx.Builder->GetPresentSource().IsValid() || !Ctx.RHI->HasPresentationSurface()
            || !Ctx.RHI->GetCapabilities().bSupportsDirectSwapchainRender))
        {
            return;
        }

        std::vector<Maho::FUIViewSnapshot> Views;
        UiService->SnapshotViewsForScope(LocalScope, Views);
        if (std::none_of(Views.begin(), Views.end(), [](const auto& View) { return View.Desc.bVisible; }))
        {
            return;
        }

        // Admission may recreate the swapchain. Use its current metadata to lay out
        // UI, but defer acquiring an image until the entire draw is ready.
        if (!bTargetHasPriorContent && !Ctx.Builder->WaitForSlot())
        {
            Ctx.RequestAbort();
            return;
        }
        const auto TargetExtent = bTargetHasPriorContent
            ? Ctx.Builder->GetTextureExtent(TargetHandle) : Ctx.RHI->GetSwapchainExtent();
        const auto TargetFormat = bTargetHasPriorContent
            ? Ctx.Builder->GetTextureFormat(TargetHandle) : Ctx.Builder->GetSwapchainFormat();
        if (!TargetExtent.Width || !TargetExtent.Height || TargetFormat == Maho::ERHIFormat::Unknown)
        {
            // A missing surface is optional. A stale published target is a frame error.
            if (bTargetHasPriorContent) { Ctx.RequestAbort(); }
            return;
        }

        std::vector<Maho::FUIEvent> Events;
        std::vector<FUiVertex>      Vertices;
        std::vector<std::uint32_t>  Indices;
        std::vector<FUiDrawBatch>   Batches;
        Maho::FUIRenderStats        FrameStats{};
        bool                        bHoverAnyView = false;

        {
            std::lock_guard<std::mutex> Lock(Mutex);

            const FUiThemePalette Palette = GetThemePalette(LocalTheme);

            for (const Maho::FUIViewSnapshot& View : Views)
            {
                if (!View.Desc.bVisible) { continue; }
                ++FrameStats.ViewsRendered;

                const float ViewX = View.Desc.DefaultPosX;
                const float ViewY = View.Desc.DefaultPosY;
                const float ViewW = (View.Desc.DefaultWidth > 0.0f)
                    ? View.Desc.DefaultWidth
                    : static_cast<float>(TargetExtent.Width);
                const float ViewH = (View.Desc.DefaultHeight > 0.0f)
                    ? View.Desc.DefaultHeight
                    : static_cast<float>(TargetExtent.Height);

                const bool bPointerInView =
                    LocalPointer.X >= ViewX && LocalPointer.X <= (ViewX + ViewW)
                    && LocalPointer.Y >= ViewY && LocalPointer.Y <= (ViewY + ViewH);
                if (bPointerInView) { bHoverAnyView = true; }

                // View panel background & border.
                if (!View.Desc.bOverlay)
                {
                    AppendQuad(Vertices, Indices, Batches, EUiDrawMode::Solid, WhiteTexture, 4.0f,
                        ViewX, ViewY, ViewW, ViewH, 0.0f, 0.0f, 1.0f, 1.0f, Palette.PanelBg);
                    // 1px border
                    AppendBorder(Vertices, Indices, Batches, WhiteTexture,
                        ViewX, ViewY, ViewW, ViewH, 1.0f, Palette.PanelBorder);
                    FrameStats.SolidQuadCount += 5u;

                    if (!View.Desc.Title.empty())
                    {
                        const float TitleH = 24.0f;
                        AppendQuad(Vertices, Indices, Batches, EUiDrawMode::Solid, WhiteTexture, 4.0f,
                            ViewX + 1.0f, ViewY + 1.0f, (std::max)(0.0f, ViewW - 2.0f), TitleH,
                            0.0f, 0.0f, 1.0f, 1.0f, Palette.TitleBg);
                        ++FrameStats.SolidQuadCount;
                        FrameStats.GlyphQuadCount += AppendTextLocked(Vertices, Indices, Batches,
                            View.Desc.Title, ViewX + 8.0f, ViewY + 4.0f, LocalConfig.FontPixelSize,
                            Palette.TextColor);
                    }
                }

                // Compute retained layout inside view rect.
                const float HeaderOffset = (!View.Desc.bOverlay && !View.Desc.Title.empty()) ? 26.0f : 0.0f;
                const float Pad          = View.Desc.bNoPadding ? 0.0f : 6.0f;
                Maho::FUILayoutContext LayoutCtx{};
                LayoutCtx.ViewportWidth  = (std::max)(1.0f, ViewW - Pad * 2.0f);
                LayoutCtx.ViewportHeight = (std::max)(1.0f, ViewH - HeaderOffset - Pad * 2.0f);
                LayoutCtx.FontPixelSize  = LocalConfig.FontPixelSize;
                LayoutCtx.FontFaces      = &FontFaces;

                (void)UiService->ComputeViewLayout(View.Desc.Id, LayoutCtx);
                Maho::FUILayoutDocument LayoutDoc;
                if (!UiService->CopyViewLayout(View.Desc.Id, LayoutDoc))
                {
                    continue;
                }

                // Flatten node pointers in matching pre-order so record index maps 1:1 to FUINode.
                std::vector<const Maho::FUINode*> FlatNodes;
                FlatNodes.reserve(LayoutDoc.Records.size());
                FlattenNodesPreOrder(View.Children, FlatNodes);

                const std::size_t Count = (std::min)(FlatNodes.size(), LayoutDoc.Records.size());
                const float OriginX = ViewX + Pad;
                const float OriginY = ViewY + HeaderOffset + Pad;

                for (std::size_t I = 0; I < Count; ++I)
                {
                    const Maho::FUINode&         Node = *FlatNodes[I];
                    const Maho::FUILayoutRecord& Rec  = LayoutDoc.Records[I];
                    if (!Rec.Rect.bValid || Rec.Rect.IsEmpty()) { continue; }
                    ++FrameStats.WidgetsVisited;

                    const float X = OriginX + Rec.Rect.X;
                    const float Y = OriginY + Rec.Rect.Y;
                    const float W = Rec.Rect.Width;
                    const float H = Rec.Rect.Height;

                    const bool bHovered = LocalPointer.X >= X && LocalPointer.X <= (X + W)
                        && LocalPointer.Y >= Y && LocalPointer.Y <= (Y + H);
                    const Maho::FUIVal4 Tint = Node.bHasColorTint ? Node.Vec4Value : Palette.TextColor;

                    switch (Node.Type)
                    {
                    case Maho::EUIWidgetType::Canvas:
                    case Maho::EUIWidgetType::VerticalBox:
                    case Maho::EUIWidgetType::HorizontalBox:
                    case Maho::EUIWidgetType::Grid:
                    case Maho::EUIWidgetType::Overlay:
                    case Maho::EUIWidgetType::ScrollBox:
                        if (Node.bHasColorTint)
                        {
                            AppendQuad(Vertices, Indices, Batches, EUiDrawMode::Solid, WhiteTexture, 4.0f,
                                X, Y, W, H, 0.0f, 0.0f, 1.0f, 1.0f, Node.Vec4Value);
                            ++FrameStats.SolidQuadCount;
                        }
                        break;

                    case Maho::EUIWidgetType::Text:
                    {
                        const std::string_view TextStr = !Node.TextValue.empty()
                            ? std::string_view(Node.TextValue)
                            : std::string_view(Node.Label);
                        FrameStats.GlyphQuadCount += AppendTextLocked(Vertices, Indices, Batches,
                            TextStr, X + 2.0f, Y + (std::max)(0.0f, (H - LocalConfig.FontPixelSize) * 0.5f),
                            LocalConfig.FontPixelSize, Tint);
                        break;
                    }

                    case Maho::EUIWidgetType::Button:
                    case Maho::EUIWidgetType::Selectable:
                    {
                        Maho::FUIVal4 Bg = (Node.bSelected)
                            ? Palette.SelectedBg
                            : (bHovered ? (LocalPointer.bLeftDown ? Palette.ButtonActive : Palette.ButtonHover)
                                        : Palette.ButtonBg);
                        if (Node.bHasColorTint && !bHovered)
                        {
                            Bg = Node.Vec4Value;
                        }
                        AppendQuad(Vertices, Indices, Batches, EUiDrawMode::Solid, WhiteTexture, 4.0f,
                            X, Y, W, H, 0.0f, 0.0f, 1.0f, 1.0f, Bg);
                        AppendBorder(Vertices, Indices, Batches, WhiteTexture,
                            X, Y, W, H, 1.0f, Palette.PanelBorder);
                        FrameStats.SolidQuadCount += 5u;

                        if (!Node.Label.empty())
                        {
                            FrameStats.GlyphQuadCount += AppendTextLocked(Vertices, Indices, Batches,
                                Node.Label, X + 6.0f, Y + (std::max)(0.0f, (H - LocalConfig.FontPixelSize) * 0.5f),
                                LocalConfig.FontPixelSize, Palette.TextColor);
                        }

                        if (bHovered && LocalPointer.bLeftPressed)
                        {
                            Maho::FUIEvent Ev{};
                            Ev.Type     = (Node.Type == Maho::EUIWidgetType::Selectable)
                                ? Maho::EUIEventType::Selected
                                : Maho::EUIEventType::Clicked;
                            Ev.ViewId   = View.Desc.Id;
                            Ev.NodeId   = Node.Id;
                            Ev.PosX     = LocalPointer.X;
                            Ev.PosY     = LocalPointer.Y;
                            Ev.bHovered = true;
                            Events.push_back(std::move(Ev));
                        }
                        break;
                    }

                    case Maho::EUIWidgetType::Checkbox:
                    {
                        const float BoxSize = (std::min)(16.0f, H - 4.0f);
                        const float BoxY    = Y + (H - BoxSize) * 0.5f;
                        AppendQuad(Vertices, Indices, Batches, EUiDrawMode::Solid, WhiteTexture, 4.0f,
                            X + 2.0f, BoxY, BoxSize, BoxSize, 0.0f, 0.0f, 1.0f, 1.0f,
                            Node.BoolValue ? Palette.ProgressFill : Palette.ProgressBg);
                        AppendBorder(Vertices, Indices, Batches, WhiteTexture,
                            X + 2.0f, BoxY, BoxSize, BoxSize, 1.0f, Palette.PanelBorder);
                        FrameStats.SolidQuadCount += 5u;

                        if (!Node.Label.empty())
                        {
                            FrameStats.GlyphQuadCount += AppendTextLocked(Vertices, Indices, Batches,
                                Node.Label, X + BoxSize + 8.0f,
                                Y + (std::max)(0.0f, (H - LocalConfig.FontPixelSize) * 0.5f),
                                LocalConfig.FontPixelSize, Tint);
                        }
                        if (bHovered && LocalPointer.bLeftPressed)
                        {
                            Maho::FUIEvent Ev{};
                            Ev.Type      = Maho::EUIEventType::BoolChanged;
                            Ev.ViewId    = View.Desc.Id;
                            Ev.NodeId    = Node.Id;
                            Ev.BoolValue = !Node.BoolValue;
                            Ev.bHovered  = true;
                            Events.push_back(std::move(Ev));
                        }
                        break;
                    }

                    case Maho::EUIWidgetType::ProgressBar:
                    {
                        const float Fraction = std::clamp(Node.FloatValue, 0.0f, 1.0f);
                        AppendQuad(Vertices, Indices, Batches, EUiDrawMode::Solid, WhiteTexture, 4.0f,
                            X, Y, W, H, 0.0f, 0.0f, 1.0f, 1.0f, Palette.ProgressBg);
                        if (Fraction > 0.0f)
                        {
                            const Maho::FUIVal4 FillCol = Node.bHasColorTint ? Node.Vec4Value : Palette.ProgressFill;
                            AppendQuad(Vertices, Indices, Batches, EUiDrawMode::Solid, WhiteTexture, 4.0f,
                                X + 1.0f, Y + 1.0f, (std::max)(0.0f, (W - 2.0f) * Fraction),
                                (std::max)(0.0f, H - 2.0f), 0.0f, 0.0f, 1.0f, 1.0f, FillCol);
                            ++FrameStats.SolidQuadCount;
                        }
                        AppendBorder(Vertices, Indices, Batches, WhiteTexture,
                            X, Y, W, H, 1.0f, Palette.PanelBorder);
                        FrameStats.SolidQuadCount += 5u;

                        if (!Node.Label.empty())
                        {
                            FrameStats.GlyphQuadCount += AppendTextLocked(Vertices, Indices, Batches,
                                Node.Label, X + 6.0f, Y + (std::max)(0.0f, (H - LocalConfig.FontPixelSize) * 0.5f),
                                LocalConfig.FontPixelSize, Palette.TextColor);
                        }
                        break;
                    }

                    case Maho::EUIWidgetType::Separator:
                    {
                        AppendQuad(Vertices, Indices, Batches, EUiDrawMode::Solid, WhiteTexture, 4.0f,
                            X, Y + H * 0.5f, W, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, Palette.SeparatorCol);
                        ++FrameStats.SolidQuadCount;
                        break;
                    }

                    case Maho::EUIWidgetType::Image:
                    {
                        Maho::FRHITextureHandle Tex = WhiteTexture;
                        EUiDrawMode Mode = EUiDrawMode::Solid;
                        if (Node.Texture.IsValid())
                        {
                            const auto It = ImageTextures.find(PackUiTextureKey(Node.Texture));
                            if (It != ImageTextures.end() && It->second.IsValid())
                            {
                                Tex  = It->second;
                                Mode = EUiDrawMode::Image;
                            }
                        }
                        const Maho::FUIVal4 ImgCol = Node.bHasColorTint
                            ? Node.Vec4Value
                            : Maho::FUIVal4{ 1.0f, 1.0f, 1.0f, 1.0f };
                        AppendQuad(Vertices, Indices, Batches, Mode, Tex, 4.0f,
                            X, Y, W, H, 0.0f, 0.0f, 1.0f, 1.0f, ImgCol);
                        ++FrameStats.SolidQuadCount;
                        break;
                    }

                    default:
                        break;
                    }
                }
            }

            if (Vertices.empty() || Indices.empty()) { return; }

            if (!Pipeline.IsValid() || CachedPipelineFormat != TargetFormat)
            {
                Pipeline             = CreateUiPipelineLocked(Ctx.RDG, TargetFormat);
                CachedPipelineFormat = TargetFormat;
            }
            if (!Pipeline.IsValid() || (bAtlasDirty && !UploadAtlasTextureLocked(Ctx.RHI)))
            {
                Ctx.RequestAbort();
                return;
            }

            const std::size_t Slot = Ctx.Slot;
            if (Slot >= SlotBuffers.size() || (!Ctx.RHI->IsSlotComplete(Slot) && !Ctx.Builder->WaitForSlot()))
            {
                Ctx.RequestAbort();
                return;
            }
            // AppendQuad checks both buffer capacities before emitting a complete quad.
            const auto& Pair = SlotBuffers[Slot];
            if (!Ctx.RHI->UploadBuffer(Pair.VertexBuffer, std::as_bytes(std::span(Vertices)))
                || !Ctx.RHI->UploadBuffer(Pair.IndexBuffer, std::as_bytes(std::span(Indices))))
            {
                Ctx.RequestAbort();
                return;
            }

            if (!bTargetHasPriorContent)
            {
                TargetHandle = Ctx.Builder->ImportSwapchainTexture();
                if (!TargetHandle.IsValid())
                {
                    if (Ctx.Builder->HasBuildError() || Ctx.RHI->GetDeviceFault() != Maho::ERHIDeviceFault::None)
                    {
                        Ctx.RequestAbort();
                    }
                    return;
                }
                if (Ctx.Builder->GetTextureExtent(TargetHandle) != TargetExtent
                    || Ctx.Builder->GetTextureFormat(TargetHandle) != TargetFormat)
                {
                    // A resize between layout and acquire invalidates this draw. RDG
                    // releases the acquired image when the framework aborts the frame.
                    Ctx.RequestAbort();
                    return;
                }
            }

            const Maho::FRHIPipelineHandle PassPipeline = Pipeline;
            const Maho::FRHIBufferHandle   PassVb       = Pair.VertexBuffer;
            const Maho::FRHIBufferHandle   PassIb       = Pair.IndexBuffer;
            const Maho::FRHITextureHandle  PassWhite    = WhiteTexture;
            const Maho::FRHITextureHandle  PassAtlas    = AtlasTexture;

            const bool bAdded = Ctx.Builder->AddPass("UI.Render",
                [TargetHandle, TargetExtent, bTargetHasPriorContent, PassPipeline, PassVb, PassIb,
                 PassWhite, PassAtlas, DrawBatches = std::move(Batches)](Maho::IRDGPassBuilder& Pass) mutable
                    -> Maho::FRDGExecuteFn
                {
                    if (!Pass.WriteTexture(TargetHandle, Maho::ERHITextureState::ColorAttachment)) { return {}; }
                    return [TargetHandle, TargetExtent, bTargetHasPriorContent, PassPipeline, PassVb, PassIb,
                            PassWhite, PassAtlas, Batches = std::move(DrawBatches)](const Maho::FRDGPassContext& PassCtx)
                    {
                        Maho::FRHIRenderingColorAttachment ColorAtt{};
                        ColorAtt.Texture    = PassCtx.GetRHITexture(TargetHandle);
                        ColorAtt.LoadOp     = bTargetHasPriorContent ? Maho::ERHILoadOp::Load : Maho::ERHILoadOp::Clear;
                        ColorAtt.StoreOp    = Maho::ERHIStoreOp::Store;
                        ColorAtt.ClearValue = { 0.05f, 0.06f, 0.08f, 1.0f };

                        Maho::FRHIRenderingInfo Info{};
                        Info.RenderArea       = TargetExtent;
                        Info.ColorAttachments = std::span(&ColorAtt, 1);

                        PassCtx.CommandList.BeginRendering(Info);
                        PassCtx.CommandList.SetViewport(0.0f, 0.0f,
                            static_cast<float>(TargetExtent.Width),
                            static_cast<float>(TargetExtent.Height));
                        PassCtx.CommandList.SetScissor(0, 0, TargetExtent.Width, TargetExtent.Height);
                        PassCtx.CommandList.BindPipeline(PassPipeline);
                        PassCtx.CommandList.BindVertexBuffer(0u, PassVb, 0u);
                        PassCtx.CommandList.BindIndexBuffer(PassIb, 0u, true);

                        for (const FUiDrawBatch& Batch : Batches)
                        {
                            if (Batch.IndexCount == 0u) { continue; }
                            Maho::FRHITextureHandle BoundTex = PassWhite;
                            if (Batch.Mode == EUiDrawMode::Msdf && PassAtlas.IsValid())
                            {
                                BoundTex = PassAtlas;
                            }
                            else if (Batch.Mode == EUiDrawMode::Image && Batch.Texture.IsValid())
                            {
                                BoundTex = Batch.Texture;
                            }
                            PassCtx.CommandList.BindSampledTexture(0u, BoundTex,
                                Maho::ERHISamplerType::LinearClamp);

                            FUiPushConstants Pc{};
                            Pc.ViewportWidth  = static_cast<float>(TargetExtent.Width);
                            Pc.ViewportHeight = static_cast<float>(TargetExtent.Height);
                            Pc.Mode           = static_cast<float>(Batch.Mode);
                            Pc.ScreenPxRange  = Batch.ScreenPxRange;
                            PassCtx.CommandList.PushConstants(PassPipeline, 0u, sizeof(Pc), &Pc);
                            PassCtx.CommandList.DrawIndexed(Batch.IndexCount, 1u, Batch.FirstIndex, 0, 0u);
                        }

                        PassCtx.CommandList.EndRendering();
                    };
                });
            if (!bAdded)
            {
                Ctx.RequestAbort();
                return;
            }

            FrameStats.bPipelineReady   = true;
            FrameStats.bAtlasUploaded   = AtlasTexture.IsValid();
            FrameStats.TotalVertexCount = static_cast<std::uint32_t>(Vertices.size());
            FrameStats.TotalIndexCount  = static_cast<std::uint32_t>(Indices.size());
            LastStats                   = FrameStats;
            bWantCaptureMouse.store(bHoverAnyView, std::memory_order_release);
        }
        for (auto& Event : Events) { UiService->PushEvent(std::move(Event)); }
    }

    void OnDetach(const Maho::FRenderContext& Ctx) noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        ReleaseGpuResourcesLocked(Ctx.RHI);
    }

private:
    static constexpr std::size_t KMaxVerticesPerFrame = 8192u;
    static constexpr std::size_t KMaxIndicesPerFrame  = 16384u;

    struct FSlotBufferPair
    {
        Maho::FRHIBufferHandle VertexBuffer{};
        Maho::FRHIBufferHandle IndexBuffer{};
    };

    bool RebuildCpuAtlasLocked()
    {
        Maho::FUIFontAtlasConfig AtlasCfg{};
        AtlasCfg.GlyphPixelSize  = 24.0f;
        AtlasCfg.PixelRange      = 4.0f;
        AtlasCfg.AtlasWidthCells = 16u;
        AtlasCfg.MaxGlyphs       = 256u;
        return FontAtlas.Build(AtlasCfg, FontFaces);
    }

    bool UploadAtlasTextureLocked(Maho::IRHI* RHI)
    {
        if (RHI == nullptr || !FontAtlas.IsBuilt()) { return false; }

        const Maho::FUIFontAtlasMetrics& M = FontAtlas.GetMetrics();
        const std::vector<std::uint8_t>& Rgb = FontAtlas.GetMsdfPixels();
        if (M.Width == 0u || M.Height == 0u || Rgb.size() < static_cast<std::size_t>(M.Width) * M.Height * 3u)
        {
            return false;
        }

        if (AtlasTexture.IsValid() && (AtlasWidth != M.Width || AtlasHeight != M.Height))
        {
            RHI->DestroyTexture(AtlasTexture);
            AtlasTexture = {};
        }

        if (!AtlasTexture.IsValid())
        {
            Maho::FRHITextureDesc AtlasDesc{};
            AtlasDesc.Width     = M.Width;
            AtlasDesc.Height    = M.Height;
            AtlasDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
            AtlasDesc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
            AtlasDesc.DebugName = "UIMsdfFontAtlas";
            AtlasTexture        = RHI->CreateTexture(AtlasDesc);
            if (!AtlasTexture.IsValid()) { return false; }
            AtlasWidth  = M.Width;
            AtlasHeight = M.Height;
        }

        const std::size_t PixelCount = static_cast<std::size_t>(M.Width) * M.Height;
        std::vector<std::uint8_t> Rgba(PixelCount * 4u);
        for (std::size_t I = 0; I < PixelCount; ++I)
        {
            Rgba[I * 4u + 0u] = Rgb[I * 3u + 0u];
            Rgba[I * 4u + 1u] = Rgb[I * 3u + 1u];
            Rgba[I * 4u + 2u] = Rgb[I * 3u + 2u];
            Rgba[I * 4u + 3u] = 255u;
        }

        if (!RHI->UploadTexture(AtlasTexture, std::as_bytes(std::span(Rgba))))
        {
            return false;
        }
        bAtlasDirty = false;
        return true;
    }

    Maho::FRHIPipelineHandle CreateUiPipelineLocked(Maho::IRDGService* RDG, Maho::ERHIFormat ColorFormat)
    {
        if (RDG == nullptr || VertSpirv.empty() || FragSpirv.empty()) { return {}; }

        const std::array<Maho::FRHIVertexBinding, 1> Bindings = {
            Maho::FRHIVertexBinding{ 0u, sizeof(FUiVertex), false }
        };
        const std::array<Maho::FRHIVertexAttribute, 3> Attrs = {
            Maho::FRHIVertexAttribute{ 0u, 0u, Maho::ERHIVertexFormat::Float2, static_cast<std::uint32_t>(offsetof(FUiVertex, Pos)) },
            Maho::FRHIVertexAttribute{ 1u, 0u, Maho::ERHIVertexFormat::Float2, static_cast<std::uint32_t>(offsetof(FUiVertex, UV)) },
            Maho::FRHIVertexAttribute{ 2u, 0u, Maho::ERHIVertexFormat::Float4, static_cast<std::uint32_t>(offsetof(FUiVertex, Color)) },
        };

        Maho::FRHIGraphicsPipelineDesc PsoDesc{};
        PsoDesc.VertexShader               = Maho::FRHIShaderBytecode::FromSpirV(VertSpirv);
        PsoDesc.FragmentShader             = Maho::FRHIShaderBytecode::FromSpirV(FragSpirv);
        PsoDesc.VertexBindings             = Bindings;
        PsoDesc.VertexAttributes           = Attrs;
        PsoDesc.ColorFormat                = ColorFormat;
        PsoDesc.DepthFormat                = Maho::ERHIFormat::Unknown;
        PsoDesc.PushConstantBytes          = sizeof(FUiPushConstants);
        PsoDesc.SampledTextureBindingCount = 1u;
        PsoDesc.BlendMode                  = Maho::ERHIBlendModeType::AlphaBlend;
        PsoDesc.bAlphaBlend                = true;
        PsoDesc.bDepthTest                 = false;
        PsoDesc.bDepthWrite                = false;
        PsoDesc.CullMode                   = Maho::ERHICullMode::None;
        PsoDesc.DebugName                  = "MahoUIRenderFeaturePSO";
        return RDG->GetOrCreateGraphicsPipeline(PsoDesc);
    }

    void ReleaseGpuResourcesLocked(Maho::IRHI* RHI) noexcept
    {
        if (RHI != nullptr && RHI->IsInitialized())
        {
            for (FSlotBufferPair& Pair : SlotBuffers)
            {
                if (Pair.VertexBuffer.IsValid()) { RHI->DestroyBuffer(Pair.VertexBuffer); }
                if (Pair.IndexBuffer.IsValid())  { RHI->DestroyBuffer(Pair.IndexBuffer); }
            }
            if (AtlasTexture.IsValid()) { RHI->DestroyTexture(AtlasTexture); }
            if (WhiteTexture.IsValid()) { RHI->DestroyTexture(WhiteTexture); }
        }
        SlotBuffers.clear();
        AtlasTexture         = {};
        WhiteTexture         = {};
        AtlasWidth           = 0u;
        AtlasHeight          = 0u;
        Pipeline             = {};
        CachedPipelineFormat = Maho::ERHIFormat::Unknown;
        bAtlasDirty          = true;
    }

    static void FlattenNodesPreOrder(const std::vector<Maho::FUINode>& Nodes,
        std::vector<const Maho::FUINode*>& Out)
    {
        for (const Maho::FUINode& Node : Nodes)
        {
            Out.push_back(&Node);
            if (!Node.Children.empty())
            {
                FlattenNodesPreOrder(Node.Children, Out);
            }
        }
    }

    static void AppendQuad(std::vector<FUiVertex>& Vertices,
        std::vector<std::uint32_t>& Indices,
        std::vector<FUiDrawBatch>& Batches,
        EUiDrawMode Mode,
        Maho::FRHITextureHandle Texture,
        float ScreenPxRange,
        float X, float Y, float W, float H,
        float U0, float V0, float U1, float V1,
        const Maho::FUIVal4& Color)
    {
        if (!(W > 0.0f) || !(H > 0.0f)) { return; }
        if (Vertices.size() + 4u > KMaxVerticesPerFrame || Indices.size() + 6u > KMaxIndicesPerFrame)
        {
            return;
        }

        const std::uint32_t BaseV = static_cast<std::uint32_t>(Vertices.size());
        const std::uint32_t BaseI = static_cast<std::uint32_t>(Indices.size());

        Vertices.push_back(FUiVertex{ { X,     Y     }, { U0, V0 }, { Color.X, Color.Y, Color.Z, Color.W } });
        Vertices.push_back(FUiVertex{ { X + W, Y     }, { U1, V0 }, { Color.X, Color.Y, Color.Z, Color.W } });
        Vertices.push_back(FUiVertex{ { X + W, Y + H }, { U1, V1 }, { Color.X, Color.Y, Color.Z, Color.W } });
        Vertices.push_back(FUiVertex{ { X,     Y + H }, { U0, V1 }, { Color.X, Color.Y, Color.Z, Color.W } });

        Indices.push_back(BaseV + 0u);
        Indices.push_back(BaseV + 1u);
        Indices.push_back(BaseV + 2u);
        Indices.push_back(BaseV + 0u);
        Indices.push_back(BaseV + 2u);
        Indices.push_back(BaseV + 3u);

        if (!Batches.empty()
            && Batches.back().Mode == Mode
            && Batches.back().Texture == Texture
            && std::fabs(Batches.back().ScreenPxRange - ScreenPxRange) < 1e-3f
            && (Batches.back().FirstIndex + Batches.back().IndexCount == BaseI))
        {
            Batches.back().IndexCount += 6u;
        }
        else
        {
            Batches.push_back(FUiDrawBatch{ Mode, Texture, BaseI, 6u, ScreenPxRange });
        }
    }

    static void AppendBorder(std::vector<FUiVertex>& Vertices,
        std::vector<std::uint32_t>& Indices,
        std::vector<FUiDrawBatch>& Batches,
        Maho::FRHITextureHandle WhiteTex,
        float X, float Y, float W, float H, float Thickness,
        const Maho::FUIVal4& Color)
    {
        AppendQuad(Vertices, Indices, Batches, EUiDrawMode::Solid, WhiteTex, 4.0f,
            X, Y, W, Thickness, 0.0f, 0.0f, 1.0f, 1.0f, Color);
        AppendQuad(Vertices, Indices, Batches, EUiDrawMode::Solid, WhiteTex, 4.0f,
            X, Y + H - Thickness, W, Thickness, 0.0f, 0.0f, 1.0f, 1.0f, Color);
        AppendQuad(Vertices, Indices, Batches, EUiDrawMode::Solid, WhiteTex, 4.0f,
            X, Y, Thickness, H, 0.0f, 0.0f, 1.0f, 1.0f, Color);
        AppendQuad(Vertices, Indices, Batches, EUiDrawMode::Solid, WhiteTex, 4.0f,
            X + W - Thickness, Y, Thickness, H, 0.0f, 0.0f, 1.0f, 1.0f, Color);
    }

    std::uint32_t AppendTextLocked(std::vector<FUiVertex>& Vertices,
        std::vector<std::uint32_t>& Indices,
        std::vector<FUiDrawBatch>& Batches,
        std::string_view Utf8,
        float StartX, float StartY,
        float FontPixelSize,
        const Maho::FUIVal4& Color)
    {
        if (Utf8.empty() || !FontAtlas.IsBuilt() || !(FontPixelSize > 0.0f)) { return 0u; }

        const Maho::FUIFontAtlasMetrics& M = FontAtlas.GetMetrics();
        const float UnitsToPixels = FontPixelSize / static_cast<float>(Maho::KUIFontEmUnits);
        const float ScreenPxRange = (std::max)(1.0f, FontAtlas.GetScreenPxRange(FontPixelSize));
        float PenX = StartX;
        std::uint32_t Emitted = 0u;

        std::size_t Cursor = 0u;
        while (Cursor < Utf8.size())
        {
            const Maho::FUIUtf8Codepoint Dec = Maho::UIDecodeUtf8(Utf8, Cursor);
            if (Dec.ByteLength == 0u) { break; }
            Cursor += Dec.ByteLength;

            if (Dec.Codepoint == 0x20u)
            {
                PenX += static_cast<float>(Maho::UIGetGlyphAdvanceUnits(FontFaces, Dec.Codepoint)) * UnitsToPixels;
                continue;
            }

            const Maho::FUIGlyphMetrics* Glyph = FontAtlas.FindGlyph(Dec.Codepoint);
            if (Glyph == nullptr)
            {
                const std::uint32_t PrevCount = FontAtlas.GetMetrics().GlyphCount;
                Glyph = FontAtlas.EnsureGlyph(Dec.Codepoint);
                if (FontAtlas.GetMetrics().GlyphCount != PrevCount)
                {
                    bAtlasDirty = true;
                }
            }
            if (Glyph == nullptr)
            {
                PenX += FontPixelSize * 0.5f;
                continue;
            }

            Maho::FUIVal4 Uv{};
            if (Glyph->GetUvRect(static_cast<float>(M.Width), static_cast<float>(M.Height), Uv))
            {
                AppendQuad(Vertices, Indices, Batches, EUiDrawMode::Msdf, AtlasTexture, ScreenPxRange,
                    PenX, StartY, FontPixelSize, FontPixelSize,
                    Uv.X, Uv.Y, Uv.Z, Uv.W, Color);
                ++Emitted;
            }

            PenX += static_cast<float>(Glyph->AdvanceUnits) * UnitsToPixels;
        }
        return Emitted;
    }

    Maho::FServiceRegistry*             Services             = nullptr;
    std::atomic<bool>                   bStopping{ false };
    std::atomic<bool>                   bWantCaptureMouse{ false };
    std::atomic<bool>                   bWantCaptureKeyboard{ false };

    mutable std::mutex                  Mutex;
    Maho::FUIRenderFeatureConfig        Config{};
    std::string                         RenderScope          = "Default";
    Maho::EUIThemeType                  Theme                = Maho::EUIThemeType::MahoEditorDark;
    Maho::EUIFontRasterType             RasterType           = Maho::EUIFontRasterType::Msdf;
    Maho::FUIPointerInput               Pointer{};
    std::vector<Maho::FUIFontFaceDesc>  FontFaces;
    Maho::FUIFontAtlas                  FontAtlas;
    bool                                bAtlasDirty          = true;

    std::vector<std::uint32_t>          VertSpirv;
    std::vector<std::uint32_t>          FragSpirv;
    Maho::FRHITextureHandle             WhiteTexture{};
    Maho::FRHITextureHandle             AtlasTexture{};
    std::uint32_t                       AtlasWidth           = 0u;
    std::uint32_t                       AtlasHeight          = 0u;
    Maho::FRHIPipelineHandle            Pipeline{};
    Maho::ERHIFormat                    CachedPipelineFormat = Maho::ERHIFormat::Unknown;
    std::vector<FSlotBufferPair>        SlotBuffers;
    std::unordered_map<std::uint64_t, Maho::FRHITextureHandle> ImageTextures;
    Maho::FUIRenderStats                LastStats{};
};

class FUIRenderFeatureModule final : public Maho::IModule
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        Service = std::make_unique<FUIRenderFeatureServiceImpl>();
        Service->SetServiceRegistry(&Context.Services);

        if (!Context.Services.Register<Maho::IUIRenderFeatureProvider>(Service.get()))
        {
            Service.reset();
            return false;
        }
        if (!Context.Services.Register<Maho::IUIFeatureService>(Service.get()))
        {
            Context.Services.Unregister<Maho::IUIRenderFeatureProvider>(Service.get());
            Service.reset();
            return false;
        }
        return true;
    }

    void RequestStop(Maho::FModuleContext&) noexcept override
    {
        if (Service)
        {
            Service->MarkStopping();
        }
    }

    void Shutdown(Maho::FModuleContext& Context) override
    {
        if (Service)
        {
            Context.Services.Unregister<Maho::IUIFeatureService>(Service.get());
            Context.Services.Unregister<Maho::IUIRenderFeatureProvider>(Service.get());
            Service.reset();
        }
    }

private:
    std::unique_ptr<FUIRenderFeatureServiceImpl> Service;
};

constexpr const char* KUiRenderFeatureDeps[] = { "UI", "RHI", "RDG", "ShaderCompiler", nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FUIRenderFeatureModule, "UIRenderFeature", KUiRenderFeatureDeps)
