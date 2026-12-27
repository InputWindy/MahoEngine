// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderResources.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace Maho
{
// Component-wise curves in linear sRGB primaries. ACES denotes the fitted
// filmic curve, not a full color management transform.
enum class EToneMapping : std::uint8_t { Clamp, Reinhard, ACES };

struct FPostProcessConfig
{
    EToneMapping ToneMapping = EToneMapping::ACES;
    float ExposureEV = 0;     // Scene exposure multiplier 2^EV, finite [-24,24].
    float BloomStrength = 0;  // Zero removes the bloom chain. Finite [0,65504].
    float BloomThreshold = 1; // Peak channel threshold before exposure. Finite, nonnegative.
};

struct FPostProcessTraits
{
    static constexpr std::string_view Name = "PostProcess";
    static constexpr std::int32_t Order = 800;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements = []
    {
        FRenderRequirements R{};
        R.ShaderCompiler = true;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinColorAttachments = 1;
        R.MinPushConstantBytes = sizeof(float) + 2 * sizeof(std::uint32_t);
        return R;
    }();

    [[nodiscard]] static constexpr FRenderRequirements ForConfig(const FPostProcessConfig& Config) noexcept
    {
        auto R = Requirements;
        if (Config.BloomStrength > 0) R.MinPushConstantBytes += sizeof(float);
        return R;
    }
};

// Attach once per framework. On the driver, read only Main.SceneColor and
// publish a new Main.DisplayColor after all passes have been declared.
// Explicit depth-only views and views already authored in display light
// need no scene transform. Scene captures keep their original color space.
// No output encoding, presentation, history, material or scene dependency.
class FPostProcessRenderFeature final : public TRenderFeatureBase<FPostProcessTraits>
{
public:
    explicit FPostProcessRenderFeature(FPostProcessConfig Config = {});
    ~FPostProcessRenderFeature() override;
    FPostProcessRenderFeature(const FPostProcessRenderFeature&) = delete;
    FPostProcessRenderFeature& operator=(const FPostProcessRenderFeature&) = delete;

    [[nodiscard]] FRenderRequirements GetRequirements() const noexcept override
    {
        return FPostProcessTraits::ForConfig(Config);
    }
    [[nodiscard]] std::string_view GetAttachError() const noexcept { return Error; }
    bool OnAttach(const FRenderContext&) override;
    void OnRecord(const FRenderFrameContext&) override;
    void OnDetach(const FRenderContext&) noexcept override;
    void OnDeviceFault() noexcept override;

private:
    struct FPrograms;
    const FPostProcessConfig Config;
    std::unique_ptr<FPrograms> Programs;
    std::string Error;
};
} // namespace Maho
