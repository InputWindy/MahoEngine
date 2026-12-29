// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderResources.h>
#include <RenderScene/RenderSceneTypes.h>

#include <memory>
#include <span>
#include <string>
#include <tuple>

namespace Maho::Billboard
{
// Eye and the raster transform share the snapshot's floating origin. Clip
// coordinates use +Y down and reverse Z in [0,w]. Forward points into the view.
struct FView
{
    FMat4 ViewProjection = FMat4::Identity();
    FVec3 Eye{}, Forward{0, 0, -1}, Up{0, 1, 0};
    // Only ordinary color captures participate. Set this to zero in Captures
    // for GPUDriven IndirectCapture (GI) or any excluded slot. Keep its index.
    // A disabled slot needs neither a camera nor billboard-compatible targets.
    std::uint32_t VisibilityMask = ~0u;
};

struct FAtlas
{
    FAssetGuid Id{};
    FRDGTextureHandle Texture{}; // Current graph, straight alpha, RGBA8 UNorm or SRGB.
};

// The caller owns both spans until declaration ends. Capture indices match
// FRenderViews, including depth-only slots (which do no billboard work).
struct FRequest
{
    static constexpr bool bDeclarationOnly = true;
    Gameplay::FRenderSceneSnapshot Scene;
    std::span<const FAtlas> Textures;
    FView Main{};
    std::span<const FView> Captures;
    bool bCapture = false; // A standalone capture in the main slot.
};

struct FStats
{
    std::size_t Scanned = 0; // Proxy rows examined while rebuilding the index.
    std::size_t Visible = 0, Culled = 0, Draws = 0, UploadBytes = 0;
};

struct FTraits
{
    using FInput = FRequest;
    using FConsumes = std::tuple<FSceneColor, FSceneDepth>;
    static constexpr std::string_view Name = "Billboard";
    static constexpr std::int32_t Order = 450;
    static constexpr bool Required = true;
    static constexpr auto Requirements = []
    {
        FRenderRequirements R{};
        R.ShaderCompiler = true;
        R.ReadOnlyDepthAttachment = true;
        R.ReverseZ = true;
        R.DepthFormat = ERHIFormat::D32_SFloat;
        R.SampleCount = ERHISampleCount::Count1;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinColorAttachments = 1;
        return R;
    }();
};

// Driver-thread only. No texture ownership or gameplay calls. Record after
// opaque lighting and transparent meshes, before post processing. Bad requests
// cancel the graph. Stats describe the last declaration, not GPU completion.
class FBillboardRenderFeature final : public TRenderFeatureBase<FTraits>
{
    struct FState;
    std::unique_ptr<FState> State;
    std::string Error;
    FStats Stats{};
public:
    FBillboardRenderFeature();
    ~FBillboardRenderFeature() override;
    [[nodiscard]] std::string_view GetAttachError() const noexcept { return Error; }
    [[nodiscard]] FStats GetStats() const noexcept { return Stats; }
    bool OnAttach(const FRenderContext&) override;
    void OnDetach(const FRenderContext&) noexcept override;
    void OnDeviceFault() noexcept override;
    void OnRecord(const FRenderFrameContext&) override;
};
} // namespace Maho::Billboard
