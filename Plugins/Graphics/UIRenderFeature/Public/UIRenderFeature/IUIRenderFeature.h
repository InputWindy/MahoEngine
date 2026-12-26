// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <RenderFramework/IRenderFeature.h>
#include <UI/IUI.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace Maho
{

struct FUIRenderFeatureConfig
{
    /// A previously written, loadable 2D color attachment. Its extent and sample
    /// count are taken from this graph, independently of the renderer profile.
    std::string  TargetBlackboardKey = "SceneColor";
    std::int32_t RenderOrder = 900; ///< Set before attachment.
    /// If no target was published, clear and draw directly to the swapchain when available.
    bool bFallbackToSwapchain = true;
};

/// Last recorded graph. Counts describe declaration, not GPU completion.
/// AtlasUploads counts actual successful uploads during slot preparation.
struct FUIRenderStats
{
    std::uint64_t PacketRevision   = 0;
    std::uint32_t ViewsRendered    = 0;
    std::uint32_t WidgetsVisited   = 0;
    std::uint32_t TotalVertexCount = 0;
    std::uint32_t TotalIndexCount  = 0;
    std::uint32_t DrawCalls        = 0;
    std::uint32_t ImageDrawCalls   = 0;
    std::uint32_t AtlasUploads     = 0;
};

/// The UI service owns updates. Each record samples its last immutable packet.
/// An empty packet or unavailable optional output records no pass. Invalid inputs,
/// missing visible image bindings and resource failures reject the current graph.
///
/// Drive one TRenderFramework serially, completing declaration and handoff of each
/// graph before recording the next. Hold the provider lease from attachment until
/// detach or framework shutdown, including all callbacks. Configuration, image
/// bindings and stats are synchronized. String copies may propagate allocation
/// failures. Once stopping, detach remains available and new recording is refused.
class IUIRenderFeatureProvider
{
protected:
    virtual ~IUIRenderFeatureProvider() = default;

public:
    virtual void SetConfig(const FUIRenderFeatureConfig& Config) = 0;
    [[nodiscard]] virtual FUIRenderFeatureConfig GetConfig() const = 0;

    /// Associate an image generation with a copied blackboard key. Publish a
    /// single-sample, linearly filterable 2D color texture with Sampled usage
    /// in every graph that draws this image. No external GPU handles are retained.
    [[nodiscard]] virtual bool RegisterImageTexture(FUITextureHandle UiHandle, std::string_view Key) = 0;
    virtual void UnregisterImageTexture(FUITextureHandle UiHandle) noexcept = 0;

    [[nodiscard]] virtual IRenderFeature* GetRenderFeature() noexcept = 0;
    [[nodiscard]] virtual FUIRenderStats GetLastFrameStats() const noexcept = 0;
};

[[nodiscard]] inline TServiceLease<IUIRenderFeatureProvider> GetUIRenderFeatureProvider(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<IUIRenderFeatureProvider>();
}

} // namespace Maho
