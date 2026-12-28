// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <tuple>

#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderResources.h>
#include <UIDrawTypes/UIDrawTypes.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

namespace Maho
{

class FUIDrawBackend;
struct FUIRenderFeatureConfig;

struct FUIRenderTraits
{
    using Backend = FUIDrawBackend;
    using FConfig = FUIRenderFeatureConfig;
    using FInput = FUIDrawSnapshot;
    using FOutput = FDisplayColor;
    using FConsumes = std::tuple<FDisplayColor>;

    // Empty packets are permitted. A canvas still clears, overlays do no work.
    static bool Publish(const FRenderFrameContext& Ctx, FOutput Color)
    {
        if (!Color.Texture.IsValid()) return true;
        auto* Views = Ctx.Blackboard->Find<FRenderViews>();
        auto& Main = (Views ? *Views : Ctx.Blackboard->Emplace<FRenderViews>()).Main;
        if (Main.bDepthOnly || Main.OutputColor.Texture.IsValid() || Color.Texture == Main.SceneColor.Texture
            || (Main.DisplayColor.Texture.IsValid() && Main.DisplayColor.Texture != Color.Texture)) return false;
        Main.DisplayColor = Color;
        return true;
    }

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
};

struct FUICanvasConfig
{
    EOutputEncoding VertexEncoding = EOutputEncoding::Linear;
    /// Straight-alpha linear RGBA [0,1] background, even for an empty packet.
    FRHIClearColor CanvasClear{};
};

struct FUICanvasTraits : FUIRenderTraits
{
    using FConfig = FUICanvasConfig;
    using FConsumes = std::tuple<>;
    using FProduces = std::tuple<FDisplayColor>;
    static constexpr std::string_view Name = "UI.Canvas";
    static constexpr bool Required = true;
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

class FUIDrawBackend
{
public:
    explicit FUIDrawBackend(FUIRenderFeatureConfig Config);
    explicit FUIDrawBackend(FUICanvasConfig Config);
    ~FUIDrawBackend();
    [[nodiscard]] bool Initialize(const FRenderContext&);
    [[nodiscard]] bool Record(const FRenderFrameContext&, const FUIDrawSnapshot&, FDisplayColor&);
    void Shutdown(const FRenderContext&) noexcept;
    void DeviceFault() noexcept;
    [[nodiscard]] bool RegisterImageTexture(FUITextureHandle, std::string_view);
    void UnregisterImageTexture(FUITextureHandle) noexcept;
    [[nodiscard]] FUIRenderStats GetLastFrameStats() const noexcept;
private:
    struct FImpl;
    std::unique_ptr<FImpl> Impl;
};

/// Attach to one TRenderFramework. All methods run serially on its driver.
/// Budget work units are upload bytes (geometry and changed visible atlas pages).
/// The hard byte limit covers rounded buffer capacities, visible pages counted
/// once per index, and the optional UI-owned canvas. No visible work is dropped.
/// Publish an immutable FUIDrawSnapshot in this graph's blackboard before OnRecord.
/// For an overlay, first publish a written, loadable FRenderViews::Main.DisplayColor.
/// Blend in display-linear light before the terminal encoding and screen transform.
/// Missing or empty snapshots skip an overlay, or only clear a UI-only canvas.
/// Invalid geometry, conflicting producers, missing outputs or unbound visible
/// images abort this graph. Callers can reuse a snapshot across
/// graphs without advancing UI. Neither input nor a UI service is consulted.
template<class TTraits>
class TUIRenderFeature final : public TRenderFeatureBase<TTraits>
{
    typename TTraits::Backend Backend;
public:
    using FInput = typename TTraits::FInput;
    using FOutput = typename TTraits::FOutput;
    explicit TUIRenderFeature(typename TTraits::FConfig Config = {}) : Backend(std::move(Config)) {}
    TUIRenderFeature(const TUIRenderFeature&) = delete;
    TUIRenderFeature& operator=(const TUIRenderFeature&) = delete;

    /// Each consuming graph supplies a single-sample linearly filterable
    /// sampled image with straight alpha. Registrations survive detach.
    [[nodiscard]] bool RegisterImageTexture(FUITextureHandle Image, std::string_view Key)
    {
        return Backend.RegisterImageTexture(Image, Key);
    }
    void UnregisterImageTexture(FUITextureHandle Image) noexcept { Backend.UnregisterImageTexture(Image); }
    [[nodiscard]] FUIRenderStats GetLastFrameStats() const noexcept { return Backend.GetLastFrameStats(); }

    bool OnAttach(const FRenderContext& Ctx) override { return Backend.Initialize(Ctx); }
    void OnDetach(const FRenderContext& Ctx) noexcept override { Backend.Shutdown(Ctx); }
    void OnDeviceFault() noexcept override { Backend.DeviceFault(); }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        if (!Ctx.Blackboard || !Ctx.Builder) return Ctx.RequestAbort();
        const auto* Source = Ctx.Blackboard->Find<FInput>();
        const FInput Empty{};
        FOutput Out{};
        if (!Backend.Record(Ctx, Source ? *Source : Empty, Out) || !TTraits::Publish(Ctx, Out)) Ctx.RequestAbort();
    }
};
} // namespace Maho
