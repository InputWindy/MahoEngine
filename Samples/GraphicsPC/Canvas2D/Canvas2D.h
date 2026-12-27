// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/RenderFramework.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace Maho::PCCanvas
{
struct FTraits : TExtendRenderPolicy<TRenderTraits<ERenderProfile::Canvas2D>,
    RenderPolicyMixins::THeadlessSurface, RenderPolicyMixins::TEnableShaderCompiler>
{
    static constexpr bool bPreferTileTransient = false;
    static constexpr bool bUseGpuTimings = true;
};
using FRenderer = TRenderFramework<ERenderProfile::Canvas2D, FTraits>;

inline constexpr std::string_view FactoryName = "PCCanvas.Quad";
inline constexpr std::string_view PassName = "PCCanvas.Sprites";

struct FSprite
{
    FMaterialInstanceHandle Material;
    FVec4 Rect; // Top-left x, y, width, height in pixels.
    FVec4 UV{0, 0, 1, 1}; // Atlas UV corners. Swap min/max to mirror.
    float Radians = 0; // Clockwise about center.
    std::uint32_t BaseAtlas = 0;
    std::uint32_t OverlayAtlas = 0;
};

// Choose scene-linear HDR for world effects or display-linear for a canvas
// whose artwork should bypass exposure and tone mapping.
enum class ECanvasSpace : std::uint8_t { SceneLinear, DisplayLinear };

// Pass via FRenderFrameParams::UserFrameData. The span is consumed synchronously.
// Later entries cover earlier entries. Empty lists still clear and publish a color.
// Both the clear value and the output use premultiplied alpha.
struct FFrame
{
    std::span<const FSprite> Sprites;
    FRHIClearColor Clear{0, 0, 0, 0};
    ECanvasSpace Space = ECanvasSpace::SceneLinear;
};

struct FCanvasTraits
{
    static constexpr std::string_view Name = "PCCanvas";
    static constexpr std::int32_t Order = 0;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements = []
    {
        FRenderRequirements R{};
        R.Material = true;
        R.SampleCount = ERHISampleCount::Count1;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinColorAttachments = 1;
        R.MinPushConstantBytes = sizeof(FShaderFloat2);
        R.MinUniformBufferRange = sizeof(FMaterialGlobalConstants);
        return R;
    }();
};

// All operations run on the render driver. Populate between frames, after attach
// and after prior CPU submissions. The feature owns its textures, master and
// instances. Atlas indices and material handles are valid for this attachment
// only. Edit straight-alpha "Tint" (float4) and "Overlay" (float) between
// RenderFrame calls through IMaterialService. Each slot receives its own values.
// Pump until IsPermutationReady before drawing. A missing exact PSO, invalid
// packet or stale instance cancels the graph. Retry with fresh inputs.
class FCanvasFeature final : public TRenderFeatureBase<FCanvasTraits>
{
public:
    FCanvasFeature() = default;
    FCanvasFeature(const FCanvasFeature&) = delete;
    FCanvasFeature& operator=(const FCanvasFeature&) = delete;

    bool OnAttach(const FRenderContext& Ctx) override;
    void OnRecord(const FRenderFrameContext& Ctx) override;
    void OnDetach(const FRenderContext& Ctx) noexcept override;
    void OnDeviceFault() noexcept override;

    // Straight-alpha, tightly packed RGBA8. Upload is synchronous.
    [[nodiscard]] std::optional<std::uint32_t> AddAtlas(FRHIExtent2D Size, std::span<const std::byte> Pixels);
    [[nodiscard]] FMaterialInstanceHandle CreateInstance(FVec4 Tint = {1, 1, 1, 1}, float Overlay = 0);
    [[nodiscard]] bool DestroyInstance(FMaterialInstanceHandle Handle);
    [[nodiscard]] std::size_t GetDrawCount() const noexcept { return DrawCount; }
    [[nodiscard]] bool WasCleanupSuccessful() const noexcept { return bClean; }

private:
    struct FAtlas
    {
        FRHITextureHandle Texture;
        FRHITextureDesc Desc;
    };

    IRHIResources* RHI = nullptr;
    IMaterialService* Material = nullptr;
    FMaterialHandle Master{};
    std::vector<FMaterialInstanceHandle> Instances;
    std::vector<FAtlas> Atlases;
    FMaterialPassBindingLayout Bindings;
    bool bFactory = false, bPass = false, bClean = true;
    std::size_t DrawCount = 0;

    bool Record(const FRenderFrameContext& Ctx, const FFrame& Frame);
    void Reset() noexcept;
};
} // namespace Maho::PCCanvas
