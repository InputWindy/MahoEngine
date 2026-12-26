// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Reusable Graphics UI Render Feature contract (`IUIRenderFeatureProvider`).
///
/// Bridges `Plugins/App/UI` (`IUIService`, `FUILayoutDocument`, `FUIFontAtlas`) directly into
/// `TRenderFramework<Profile, TTraits>` via `IRenderFeature`:
///   - Implements and registers `IUIFeatureService` (`GetUIFeatureService()`).
///   - Exposes `IRenderFeature* GetRenderFeature()` for attaching into any `TRenderFramework`
///     via `Renderer.AttachExternalFeature(UiRender->GetRenderFeature())` (remember to detach
///     or shut down `TRenderFramework` before releasing the lease).
///   - Renders every visible UI view in the configured `RenderScope` onto the target texture
///     published in `FRenderBlackboard` (default `"SceneColor"`) or onto the imported swapchain.
///   - Supports pointer hover / click hit-testing (`UpdatePointer`) that translates clicks directly
///     into `IUIService::PushEvent(FUIEvent)` for `Button` / `Selectable` / `Checkbox` widgets.
///   - Build-time replaceable (`Maho::UIRenderFeature` interface target; logical module `"UIRenderFeature"`).
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <RenderFramework/IRenderFeature.h>
#include <UI/IUI.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace Maho
{

/// @brief Pointer state fed from Window/Input into `UIRenderFeature` for hit-testing & button clicks.
struct FUIPointerInput
{
    float X              = -1.0f; ///< Client X in pixels
    float Y              = -1.0f; ///< Client Y in pixels
    bool  bLeftDown      = false; ///< Current left mouse button state
    bool  bLeftPressed   = false; ///< True on the single frame left button transitioned up -> down
    bool  bLeftReleased  = false; ///< True on the single frame left button transitioned down -> up
};

/// @brief Configuration for `IUIRenderFeatureProvider`.
struct FUIRenderFeatureConfig
{
    std::string  TargetBlackboardKey = "SceneColor"; ///< RDG texture handle key in `FRenderBlackboard`
    std::int32_t RenderOrder         = 900;          ///< Deterministic `IRenderFeature::GetOrder()`
    float        FontPixelSize       = 15.0f;        ///< Default label pixel size
    bool         bFallbackToSwapchain = true;        ///< If blackboard key missing, import swapchain directly
};

/// @brief Read-only per-frame UI rendering diagnostics.
struct FUIRenderStats
{
    std::uint32_t ViewsRendered    = 0u;
    std::uint32_t WidgetsVisited   = 0u;
    std::uint32_t SolidQuadCount   = 0u;
    std::uint32_t GlyphQuadCount   = 0u;
    std::uint32_t TotalVertexCount = 0u;
    std::uint32_t TotalIndexCount  = 0u;
    bool          bAtlasUploaded   = false;
    bool          bPipelineReady   = false;
};

/// @brief Service interface for the Graphics UI render feature plugin (`UIRenderFeature` logical module).
class IUIRenderFeatureProvider
{
protected:
    virtual ~IUIRenderFeatureProvider() = default;

public:
    virtual void SetConfig(const FUIRenderFeatureConfig& Config) = 0;
    [[nodiscard]] virtual FUIRenderFeatureConfig GetConfig() const = 0;

    /// @brief Feeds pointer coordinates & click edges so the UI pass performs hover/click hit-testing
    ///        and pushes `FUIEvent` back into `IUIService`.
    virtual void UpdatePointer(const FUIPointerInput& Pointer) noexcept = 0;

    /// @brief Associates an image with a render blackboard key. The publisher creates or imports
    ///        a readable 2D texture in each frame before UI recording. The key is copied. No GPU
    ///        resource is retained. Invalid handles or empty keys are rejected. A visible image
    ///        without a valid current-frame binding aborts the frame.
    [[nodiscard]] virtual bool RegisterImageTexture(FUITextureHandle UiHandle, std::string_view Key) = 0;
    virtual void UnregisterImageTexture(FUITextureHandle UiHandle) noexcept = 0;

    /// @brief Returns the `IRenderFeature` instance to attach via `TRenderFramework::AttachExternalFeature`.
    [[nodiscard]] virtual IRenderFeature* GetRenderFeature() noexcept = 0;

    /// @brief Returns the companion `IUIFeatureService` control interface.
    [[nodiscard]] virtual IUIFeatureService* GetFeatureService() noexcept = 0;

    /// @brief Returns vertex/quad/view statistics from the most recent recorded frame.
    [[nodiscard]] virtual FUIRenderStats GetLastFrameStats() const noexcept = 0;
};

/// @brief Acquires a scoped lease to `IUIRenderFeatureProvider`.
[[nodiscard]] inline TServiceLease<IUIRenderFeatureProvider> GetUIRenderFeatureProvider(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<IUIRenderFeatureProvider>();
}

} // namespace Maho
