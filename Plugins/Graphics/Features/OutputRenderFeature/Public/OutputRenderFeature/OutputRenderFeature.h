// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderResources.h>

#include <memory>
#include <string>
#include <string_view>

namespace Maho
{
struct FOutputConfig
{
    // Offscreen only. Owns one RGBA8_UNorm target per graph slot until detach.
    std::string TargetName = "Output.Color";
    EOutputEncoding Encoding = EOutputEncoding::Linear;
    // Explicit SDR presentation requires SRGB and a direct-renderable swapchain.
    // Its pre-transform applies to the entire image, including screen UI.
    bool bPresent = false;
};

struct FOutputTraits
{
    static constexpr std::string_view Name = "Output";
    static constexpr std::int32_t Order = 1000;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements = []
    {
        FRenderRequirements R{};
        R.ShaderCompiler = true;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinColorAttachments = 1;
        R.MinPushConstantBytes = sizeof(FShaderFloat4) + sizeof(std::uint32_t);
        return R;
    }();

    [[nodiscard]] static constexpr FRenderRequirements ForConfig(const FOutputConfig& Config) noexcept
    {
        auto R = Requirements;
        R.WindowSurface = Config.bPresent;
        R.DirectSwapchain = Config.bPresent;
        return R;
    }
};

// One terminal writer per graph. Consumes Main.DisplayColor after UI and writes
// Main.OutputColor. Captures are left untouched. Device display encoding occurs
// on RGB only, after linear coverage multiplication, including for premultiplied
// canvas content. Sampling encoded bytes as sRGB recovers the linear result.
// Attach, resize and record on the framework driver. Bad inputs abort the graph.
// On resize, allocation failure rejects the resize through the framework.
class FOutputRenderFeature final : public TRenderFeatureBase<FOutputTraits>
{
public:
    explicit FOutputRenderFeature(FOutputConfig Config = {});
    ~FOutputRenderFeature() override;
    FOutputRenderFeature(const FOutputRenderFeature&) = delete;
    FOutputRenderFeature& operator=(const FOutputRenderFeature&) = delete;

    [[nodiscard]] FRenderRequirements GetRequirements() const noexcept override
    {
        return FOutputTraits::ForConfig(Config);
    }
    bool OnAttach(const FRenderContext& Context) override;
    void OnResize(const FRenderContext& Context, FRHIExtent2D Extent) override;
    void OnRecord(const FRenderFrameContext& Context) override;
    void OnDetach(const FRenderContext& Context) noexcept override;
    void OnDeviceFault() noexcept override;

private:
    struct FState;
    const FOutputConfig Config;
    std::unique_ptr<FState> State;
};
} // namespace Maho
