// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/IRenderFeature.h>
#include <UIDrawTypes/UIDrawTypes.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace Maho
{

struct FUIRenderFeatureConfig
{
    /// Publish a written, loadable color attachment at this key before UI.
    std::string TargetBlackboardKey = "SceneColor";
    std::int32_t RenderOrder = 900;
    /// Explicit direct output clears the swapchain. It cannot be combined with a present source.
    bool bDrawToSwapchain = false;
    FRHIClearColor SwapchainClear{};
};

/// Per-graph declaration counts, independent of GPU completion. AtlasUploads counts
/// actual successful uploads during slot preparation.
struct FUIRenderStats
{
    std::uint64_t PacketRevision   = 0;
    std::uint32_t TotalVertexCount = 0;
    std::uint32_t TotalIndexCount  = 0;
    std::uint32_t DrawCalls        = 0;
    std::uint32_t ImageDrawCalls   = 0;
    std::uint32_t AtlasUploads     = 0;
};

/// Attach to one TRenderFramework. All methods run serially on its driver.
/// Publish an immutable FUIDrawSnapshot in this graph's blackboard before OnRecord.
/// Missing or empty snapshots emit no pass. Invalid geometry, missing outputs or
/// unbound visible images abort this graph. Callers can reuse a snapshot across
/// graphs without advancing UI. Neither input nor a UI service is consulted.
class FUIRenderFeature final : public IRenderFeature
{
public:
    explicit FUIRenderFeature(FUIRenderFeatureConfig Config = {});
    ~FUIRenderFeature() override;
    FUIRenderFeature(const FUIRenderFeature&) = delete;
    FUIRenderFeature& operator=(const FUIRenderFeature&) = delete;

    /// Copy a blackboard key for this image generation. Each consuming graph
    /// must publish its own single-sample, linearly filterable 2D sampled image.
    /// Registration may throw on allocation failure. Bindings survive detach.
    [[nodiscard]] bool RegisterImageTexture(FUITextureHandle Image, std::string_view Key);
    void UnregisterImageTexture(FUITextureHandle Image) noexcept;
    [[nodiscard]] FUIRenderStats GetLastFrameStats() const noexcept;

    [[nodiscard]] std::string_view GetName() const noexcept override { return "UIRenderFeature"; }
    [[nodiscard]] std::int32_t GetOrder() const noexcept override;
    bool OnAttach(const FRenderContext& Context) override;
    void OnRecord(const FRenderFrameContext& Context) override;
    void OnDetach(const FRenderContext& Context) noexcept override;
    void OnDeviceFault() noexcept override;

private:
    struct FImpl;
    std::unique_ptr<FImpl> Impl;
};

} // namespace Maho
