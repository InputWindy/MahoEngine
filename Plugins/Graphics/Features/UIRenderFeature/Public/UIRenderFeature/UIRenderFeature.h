// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderResources.h>
#include <UIDrawTypes/UIDrawTypes.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

namespace Maho
{

struct FUIRenderTraits
{
    static constexpr std::string_view Name = "UIRenderFeature";
    static constexpr std::int32_t Order = 900;
    static constexpr bool Required = false;
    static constexpr FRenderRequirements Requirements = []
    {
        FRenderRequirements R{};
        R.ShaderCompiler = true;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinColorAttachments = 1;
        R.MinPushConstantBytes = sizeof(FShaderFloat2) + sizeof(std::uint32_t);
        return R;
    }();
};

struct FUIRenderFeatureConfig
{
    /// Straight-alpha vertex tints. Linear is the default for numeric UI colors.
    /// SRGB decodes authored RGB before interpolation. Alpha and coverage stay linear.
    EOutputEncoding VertexEncoding = EOutputEncoding::Linear;
    std::int32_t RenderOrder = FUIRenderTraits::Order;
    /// UI-only. Start a new DisplayColor on the specified straight-alpha
    /// linear RGBA [0,1] background. A terminal output feature is still needed.
    /// Unset for an overlay on an existing DisplayColor.
    std::optional<FRHIClearColor> CanvasClear;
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
/// For an overlay, first publish a written, loadable FRenderViews::Main.DisplayColor.
/// Blend in display-linear light before the terminal encoding and screen transform.
/// Missing or empty snapshots skip an overlay, or only clear a UI-only canvas.
/// Invalid geometry, conflicting producers, missing outputs or unbound visible
/// images abort this graph. Callers can reuse a snapshot across
/// graphs without advancing UI. Neither input nor a UI service is consulted.
class FUIRenderFeature final : public TRenderFeatureBase<FUIRenderTraits>
{
public:
    explicit FUIRenderFeature(FUIRenderFeatureConfig Config = {});
    ~FUIRenderFeature() override;
    FUIRenderFeature(const FUIRenderFeature&) = delete;
    FUIRenderFeature& operator=(const FUIRenderFeature&) = delete;

    /// Copy a blackboard key for this image generation. Each consuming graph
    /// must publish its own single-sample, linearly filterable 2D sampled image.
    /// Its sampled RGB must be linear (sRGB images use sRGB views), alpha straight.
    /// Atlas bytes are linear RGBA. Registration can throw on allocation failure.
    /// Bindings survive detach.
    [[nodiscard]] bool RegisterImageTexture(FUITextureHandle Image, std::string_view Key);
    void UnregisterImageTexture(FUITextureHandle Image) noexcept;
    [[nodiscard]] FUIRenderStats GetLastFrameStats() const noexcept;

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
