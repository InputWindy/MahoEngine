// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderResources.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace Maho
{
// Component-wise curves in linear sRGB primaries. ACES denotes the fitted
// filmic curve, not a full color management transform.
enum class EToneMapping : std::uint8_t { Clamp, Reinhard, ACES, LogLattice };

// Perspective lens, specified in metres. Focus is measured along the optical
// axis. This optional gather requires a same-resolution reverse-Z depth image.
struct FDepthOfField
{
    float Lens = 0, SensorWidth = 0, FNumber = 0, FocusDistance = 0;
    float Near = 0, Far = 0;
    // Optional reconstruction footprint in render pixels, in quadrature with defocus.
    float FilterRadius = 0;
};

// A camera may override the configured distance on the current frame's
// blackboard. A missing row keeps a fixed-focus lens.
struct FLensFocus
{
    float Distance = 0;
};

struct FPostProcessConfig
{
    EToneMapping ToneMapping = EToneMapping::ACES;
    float ExposureEV = 0;     // Scene exposure multiplier 2^EV, finite [-24,24].
    float BloomStrength = 0;  // Zero removes the bloom chain. Finite [0,65504].
    float BloomThreshold = 1; // Peak channel threshold before exposure. Finite, nonnegative.
    // Optional RGB display transform, supplied only for LogLattice. Upload
    // linear display RGB to a sampled RGBA16F strip of N blue slices, red
    // horizontal and green vertical. Each axis spans log2(1+256*x) in [0,16].
    // Owner retains the ShaderRead texture through graph retirement.
    FRHITextureHandle Lattice{};
    FRHITextureDesc LatticeDesc{};
    std::optional<FDepthOfField> DepthOfField{};
};

// Compact variants have no configurable curve or bloom. They use independent
// shader layouts and compile in separate translation units.
struct FLightweightPostProcessConfig {};
struct FMobilePostProcessConfig { float ExposureEV = 0; };

namespace PostProcess
{
template<class TConfig>
class TBackend
{
public:
    explicit TBackend(TConfig Settings);
    ~TBackend();
    [[nodiscard]] const TConfig& GetConfig() const noexcept { return Config; }
    [[nodiscard]] bool Initialize(const FRenderContext&, std::string& Error);
    [[nodiscard]] bool Record(const FRenderFrameContext&, FSceneColor, FDisplayColor&);
    void Reset() noexcept;
private:
    struct FPrograms;
    const TConfig Config;
    std::unique_ptr<FPrograms> Programs;
};

template<class TConfig, std::uint32_t PushBytes>
struct TColorTransform
{
    using FConfig = TConfig;
    using FInput = FSceneColor;
    using FOutput = FDisplayColor;
    using FConsumes = std::tuple<FInput>;
    using FProduces = std::tuple<FOutput>;
    using Backend = TBackend<FConfig>;

    [[nodiscard]] static FInput Read(const FRenderViewResources& View) noexcept { return View.SceneColor; }
    [[nodiscard]] static bool Publish(const FRenderFrameContext& Ctx, FRenderViewResources& View, FOutput Display)
    {
        const auto Desc = Ctx.Builder.GetTextureDesc(Display.Texture);
        if (!Desc || Display.Texture == View.SceneColor.Texture || Display.Alpha != View.SceneColor.Alpha
            || !IsSampledViewColor(*Desc, Ctx.GetDisplayExtent(), Display.Alpha)) return false;
        View.DisplayColor = Display;
        return true;
    }

    static constexpr std::string_view Name = "PostProcess";
    static constexpr std::int32_t Order = 800;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements = []
    {
        FRenderRequirements R{};
        R.ShaderCompiler = true;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinColorAttachments = 1;
        R.MinPushConstantBytes = PushBytes;
        return R;
    }();

    [[nodiscard]] static constexpr FRenderRequirements ForConfig(const FConfig&) noexcept { return Requirements; }
};
} // namespace PostProcess

struct FLightweightPostProcessTraits : PostProcess::TColorTransform<FLightweightPostProcessConfig,
    sizeof(std::uint32_t)> {};

struct FMobilePostProcessTraits : PostProcess::TColorTransform<FMobilePostProcessConfig,
    sizeof(float) + sizeof(std::uint32_t)> {};

struct FDesktopPostProcessTraits : PostProcess::TColorTransform<FPostProcessConfig,
    sizeof(float) + 2 * sizeof(std::uint32_t)>
{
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
template<class TTraits>
class TPostProcessRenderFeature final : public TRenderFeatureBase<TTraits>
{
    typename TTraits::Backend Backend;
    std::string Error;

public:
    using FInput = typename TTraits::FInput;
    using FOutput = typename TTraits::FOutput;

    explicit TPostProcessRenderFeature(typename TTraits::FConfig Settings = {}) : Backend(std::move(Settings)) {}
    TPostProcessRenderFeature(const TPostProcessRenderFeature&) = delete;
    TPostProcessRenderFeature& operator=(const TPostProcessRenderFeature&) = delete;

    [[nodiscard]] FRenderRequirements GetRequirements() const noexcept override { return TTraits::ForConfig(Backend.GetConfig()); }
    [[nodiscard]] std::string_view GetAttachError() const noexcept { return Error; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        Error.clear();
        return Backend.Initialize(Ctx, Error);
    }
    void OnDetach(const FRenderContext&) noexcept override { Backend.Reset(); }
    void OnDeviceFault() noexcept override { Backend.Reset(); }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        auto* Views = Ctx.Blackboard ? Ctx.Blackboard->Find<FRenderViews>() : nullptr;
        if (!Ctx.Builder || !Views) return Ctx.RequestAbort();
        auto& View = Views->Main;
        if (View.OutputColor.Texture.IsValid()) return Ctx.RequestAbort();
        if (View.bDepthOnly)
        {
            const auto Depth = Ctx.Builder.GetTextureDesc(View.SceneDepth.Texture);
            if (!Depth || !IsDepthFormat(Depth->Format) || View.SceneColor.Texture.IsValid()
                || View.DisplayColor.Texture.IsValid()) Ctx.RequestAbort();
            return;
        }
        if (View.DisplayColor.Texture.IsValid())
        {
            // Skip a canvas authored in display light, reject double transforms.
            const auto Desc = Ctx.Builder.GetTextureDesc(View.DisplayColor.Texture);
            if (View.SceneColor.Texture.IsValid() || !Desc
                || !IsSampledViewColor(*Desc, Ctx.GetDisplayExtent(), View.DisplayColor.Alpha)) Ctx.RequestAbort();
            return;
        }
        const FInput Input = TTraits::Read(View);
        FOutput Out{};
        if (!Backend.Record(Ctx, Input, Out) || !TTraits::Publish(Ctx, View, Out)) Ctx.RequestAbort();
    }
};
} // namespace Maho
