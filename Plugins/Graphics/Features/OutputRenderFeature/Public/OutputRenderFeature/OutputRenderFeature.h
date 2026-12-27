// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderResources.h>

#include <concepts>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace Maho
{
struct FOutputConfig
{
    // Offscreen only. Owns one RGBA8_UNorm target per graph slot until detach.
    std::string TargetName = "Output.Color";
    EOutputEncoding Encoding = EOutputEncoding::Linear;
};

struct FPresentOutputConfig
{
    // Hardware sRGB conversion, or a single explicit encoding on UNorm.
    static constexpr EOutputEncoding Encoding = EOutputEncoding::SRGB;
};

// The backend owns named targets from Initialize through Shutdown. Its
// result is published only after the entire terminal pass has been declared.
template<class TConfig>
class TSDROutputBackend
{
public:
    explicit TSDROutputBackend(TConfig Settings);
    ~TSDROutputBackend();
    [[nodiscard]] const TConfig& GetConfig() const noexcept { return Config; }
    [[nodiscard]] bool Initialize(const FRenderContext&);
    void Resize(const FRenderContext&, FRHIExtent2D);
    [[nodiscard]] bool Record(const FRenderFrameContext&, FDisplayColor, FOutputColor&);
    void Shutdown(const FRenderContext&) noexcept;
    void DeviceFault() noexcept;

private:
    struct FState;
    const TConfig Config;
    std::unique_ptr<FState> State;
};

template<class TConfig>
struct TSDROutputTraits
{
    static constexpr bool Present = std::same_as<TConfig, FPresentOutputConfig>;
    using Backend = TSDROutputBackend<TConfig>;
    using FConfig = TConfig;
    using FInput = FDisplayColor;
    using FOutput = FOutputColor;
    using FConsumes = std::tuple<FInput>;
    using FProduces = std::tuple<FOutput>;

    [[nodiscard]] static FInput Read(const FRenderViewResources& Main) noexcept
    {
        if (Main.SceneColor.Texture == Main.DisplayColor.Texture) return {};
        return Main.DisplayColor;
    }
    static bool Publish(const FRenderFrameContext& Ctx, FRenderViewResources& Main, FOutput Out,
                        const FConfig& Config)
    {
        if (!Out.Texture.IsValid() || Out.Texture == Main.DisplayColor.Texture
            || Out.Texture == Main.SceneColor.Texture || !Ctx.Builder.GetTextureDesc(Out.Texture)) return false;
        if constexpr (!Present) Ctx.Blackboard->SetTexture(Config.TargetName, Out.Texture);
        Main.OutputColor = Out;
        return true;
    }

    static constexpr std::string_view Name = "Output";
    static constexpr std::int32_t Order = 1000;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements = []
    {
        FRenderRequirements R{};
        R.ShaderCompiler = true;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinColorAttachments = 1;
        R.WindowSurface = Present;
        R.DirectSwapchain = Present;
        R.MinPushConstantBytes = (Present ? sizeof(FShaderFloat4) : 0) + sizeof(std::uint32_t);
        return R;
    }();
};

using FOutputTraits = TSDROutputTraits<FOutputConfig>;
using FPresentOutputTraits = TSDROutputTraits<FPresentOutputConfig>;

// One terminal writer per graph. Consumes Main.DisplayColor after UI and writes
// Main.OutputColor. Captures are left untouched. Device display encoding occurs
// on RGB only, after linear coverage multiplication, including for premultiplied
// canvas content. Sampling encoded bytes as sRGB recovers the linear result.
// Attach, resize and record on the framework driver. Bad inputs abort the graph.
// On resize, allocation failure rejects the resize through the framework.
template<class TTraits>
class TOutputRenderFeature final : public TRenderFeatureBase<TTraits>
{
    using FConfig = typename TTraits::FConfig;
    typename TTraits::Backend Backend;
public:
    using FInput = typename TTraits::FInput;
    using FOutput = typename TTraits::FOutput;
    explicit TOutputRenderFeature(FConfig Settings = {}) : Backend(std::move(Settings)) {}
    TOutputRenderFeature(const TOutputRenderFeature&) = delete;
    TOutputRenderFeature& operator=(const TOutputRenderFeature&) = delete;

    bool OnAttach(const FRenderContext& Context) override { return Backend.Initialize(Context); }
    void OnResize(const FRenderContext& Ctx, FRHIExtent2D NewExtent) override { Backend.Resize(Ctx, NewExtent); }
    void OnDetach(const FRenderContext& Ctx) noexcept override { Backend.Shutdown(Ctx); }
    void OnDeviceFault() noexcept override { Backend.DeviceFault(); }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        auto* Views = Ctx.Blackboard ? Ctx.Blackboard->Find<FRenderViews>() : nullptr;
        if (!Views || !Ctx.Builder || Ctx.Builder.GetPresentSource().IsValid()) return Ctx.RequestAbort();
        auto& Main = Views->Main;
        if (Main.OutputColor.Texture.IsValid()) return Ctx.RequestAbort();
        if (Main.bDepthOnly)
        {
            const auto Depth = Ctx.Builder.GetTextureDesc(Main.SceneDepth.Texture);
            if (!Depth || !IsDepthFormat(Depth->Format)
                || Main.SceneColor.Texture.IsValid() || Main.DisplayColor.Texture.IsValid()) Ctx.RequestAbort();
            return;
        }
        const FInput Input = TTraits::Read(Main);
        FOutput Out{};
        if (!Backend.Record(Ctx, Input, Out) || !TTraits::Publish(Ctx, Main, Out, Backend.GetConfig())) Ctx.RequestAbort();
    }
};
} // namespace Maho
