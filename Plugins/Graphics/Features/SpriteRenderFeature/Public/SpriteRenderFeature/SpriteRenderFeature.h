// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderResources.h>
#include <RenderScene/RenderIntent.h>

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <vector>

namespace Maho::Sprite
{
inline constexpr std::string_view FactoryName = "Sprite.Quad";
inline constexpr std::string_view PassName = "Sprite.Batch";

struct FSprite
{
    FMaterialInstanceHandle Material;
    FVec4 Rect; // Top-left x, y, width, height in pixels.
    FVec4 UV{0, 0, 1, 1}; // Atlas UV corners. Swap min/max to mirror.
    float Radians = 0; // Clockwise about center.
    std::uint32_t BaseAtlas = 0;
    std::uint32_t OverlayAtlas = 0;
    Gameplay::FRenderIntent Intent{};
    std::uint32_t VisibilityMask = ~0u;
};

// Only the authored specialization extends the CPU and GPU instance.
// Program is 1-based. Zero uses the original atlas crossfade and tint.
struct FProgramSprite : FSprite
{
    std::uint32_t Program = 0;
    FShaderFloat4 Custom0{}, Custom1{};
};

struct FDefaultSurfaces
{
    static constexpr std::array<std::string_view, 0> Programs{};
};

// Put a typed request on the graph blackboard. Its span is only borrowed
// during declaration. Later entries cover earlier ones. FSceneColor receives
// scene light before post processing. FDisplayColor bypasses that transform.
template<class TColor, class TItem = FSprite>
struct TCanvasRequest
{
    static constexpr bool bDeclarationOnly = true;
    std::span<const TItem> Sprites;
    FRHIClearColor Clear{0, 0, 0, 0}; // Linear premultiplied RGBA.
    std::uint32_t VisibilityMask = ~0u;
    bool bCapture = false; // Purpose of this canvas, independent of its color space.
};

template<class TItem>
struct TSceneOverlayRequest
{
    static constexpr bool bDeclarationOnly = true;
    std::span<const TItem> Sprites;
    std::uint32_t VisibilityMask = ~0u;
    bool bCapture = false; // Filter sprites for the selected graph's SceneColor.
};

using FSceneOverlayRequest = TSceneOverlayRequest<FSprite>;

struct FBatchStats
{
    std::size_t Visible = 0;
    std::size_t Culled = 0;
    std::size_t Draws = 0;
};

// All operations run on the render driver. Populate between frames, after attach
// and after prior CPU submissions. The feature owns its textures, master and
// instances. Atlas indices and material handles are valid for this attachment
// only. Edit straight-alpha "Tint" (float4) and "Overlay" (float) between
// RenderFrame calls through IMaterialService. Each slot receives its own values.
// Pump until IsPermutationReady before drawing. A missing exact PSO, invalid
// packet or stale instance cancels the graph. Retry with fresh inputs.
struct FNoPlane {};

template<class TPlane, bool Authored = false>
class TBatchBackend
{
public:
    using FItem = std::conditional_t<Authored, FProgramSprite, FSprite>;
    TBatchBackend() = default;
    TBatchBackend(const TBatchBackend&) = delete;
    TBatchBackend& operator=(const TBatchBackend&) = delete;

    [[nodiscard]] bool Initialize(const FRenderContext& Ctx, std::span<const std::string_view> Programs = {});
    [[nodiscard]] bool Record(const FRenderFrameContext& Ctx, std::span<const FItem> Sprites,
                              FRDGRenderTargetBinding Target, const TPlane& Plane,
                              std::uint32_t VisibilityMask = ~0u, bool bCapture = false);
    void Shutdown(const FRenderContext& Ctx) noexcept;
    void DeviceFault() noexcept;

    // Straight-alpha, tightly packed RGBA8. Upload is synchronous.
    [[nodiscard]] std::optional<std::uint32_t> AddAtlas(FRHIExtent2D Size, std::span<const std::byte> Pixels);
    [[nodiscard]] FMaterialInstanceHandle CreateInstance(FVec4 Tint = {1, 1, 1, 1}, float Overlay = 0);
    [[nodiscard]] bool DestroyInstance(FMaterialInstanceHandle Handle);
    // Driver-only. Valid until the next Initialize attempt or destruction.
    [[nodiscard]] std::string_view GetAttachError() const noexcept { return AttachError; }
    [[nodiscard]] FBatchStats GetStats() const noexcept { return Stats; }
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
    FBatchStats Stats{};
    std::uint32_t ProgramCount = 0;
    std::string AttachError;
    void Reset() noexcept;
};

using FBatchBackend = TBatchBackend<FNoPlane>;

struct FBatchTraits
{
    [[nodiscard]] static bool Draw(const FRenderFrameContext& Ctx, auto& Batch, const auto& Request,
                                   FRDGRenderTargetBinding Target)
    {
        return Batch.Record(Ctx, Request.Sprites, Target, FNoPlane{}, Request.VisibilityMask, Request.bCapture);
    }

    using Backend = FBatchBackend;
    static constexpr std::string_view Name = "Sprite.Batch";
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

// A transparent canvas is a producer, a scene overlay is a single Load
// attachment pass. They never share an untyped frame pointer with 3D geometry.
template<class TColor, class TSurfaces = FDefaultSurfaces>
    requires (std::same_as<TColor, FSceneColor> || std::same_as<TColor, FDisplayColor>)
struct TCanvasTraits : FBatchTraits
{
    using Surfaces = TSurfaces;
    using Backend = TBatchBackend<FNoPlane, !Surfaces::Programs.empty()>;
    using FInput = TCanvasRequest<TColor, typename Backend::FItem>;
    using FOutput = TColor;
    using FProduces = std::tuple<FOutput>;
    static constexpr std::int32_t Order = 0;
    static constexpr bool Scene = std::same_as<TColor, FSceneColor>;

    [[nodiscard]] static bool Bind(const FRenderFrameContext& Ctx, const FInput& In,
                                   FRDGRenderTargetBinding& Target, FOutput& Out)
    {
        if (Ctx.Blackboard->Contains<FRenderViews>()) return false;
        const auto C = In.Clear;
        if (!(C.A >= 0 && C.A <= 1)) return false;
        for (float V : {C.R, C.G, C.B})
            if (!(V >= 0 && V <= (Scene && C.A > 0 ? 65504.f : C.A))) return false;
        const auto Grid = Scene ? Ctx.TargetExtent : Ctx.GetDisplayExtent();
        const auto Handle = Ctx.Builder.CreateTransientTexture({Grid.Width, Grid.Height, 1,
            ERHIFormat::R16G16B16A16_SFloat, ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled,
            Scene ? "Sprite.SceneColor" : "Sprite.DisplayColor"});
        if (!Handle.IsValid()) return false;
        Target = {Handle, ERHILoadOp::Clear, ERHIStoreOp::Store, C};
        Out = {Handle, ERenderAlpha::Premultiplied};
        return true;
    }

    static void Publish(const FRenderFrameContext& Ctx, FOutput Out)
    {
        auto& Main = Ctx.Blackboard->Emplace<FRenderViews>().Main;
        if constexpr (Scene) Main.SceneColor = Out;
        else Main.DisplayColor = Out;
    }
};

template<class TSurfaces = FDefaultSurfaces>
struct TSceneOverlayTraits : FBatchTraits
{
    using Surfaces = TSurfaces;
    using Backend = TBatchBackend<FNoPlane, !Surfaces::Programs.empty()>;
    using FInput = TSceneOverlayRequest<typename Backend::FItem>;
    using FConsumes = std::tuple<FSceneColor>;
    using FOutput = FSceneColor;
    static constexpr std::int32_t Order = 500;

    [[nodiscard]] static bool Bind(const FRenderFrameContext& Ctx, const FInput&,
                                   FRDGRenderTargetBinding& Target, FOutput& Out)
    {
        const auto* Views = Ctx.Blackboard->Find<FRenderViews>();
        if (!Views || Views->Main.bDepthOnly || Views->Main.DisplayColor.Texture.IsValid()
            || Views->Main.OutputColor.Texture.IsValid()) return false;
        const auto Color = Views->Main.SceneColor;
        const auto Desc = Ctx.Builder.GetTextureDesc(Color.Texture);
        if (!Desc || !IsSampledViewColor(*Desc, Ctx.TargetExtent, Color.Alpha)
            || Desc->Format != ERHIFormat::R16G16B16A16_SFloat
            || !HasFlag(Desc->Usage, ERHITextureUsage::ColorAttachment)
            || HasFlag(Desc->Usage, ERHITextureUsage::Transient)) return false;
        Target = {Color.Texture, ERHILoadOp::Load, ERHIStoreOp::Store};
        Out = Color;
        return true;
    }

    // The previous producer already published this color.
    static void Publish(const FRenderFrameContext&, FOutput) noexcept {}
};

using FSceneOverlayTraits = TSceneOverlayTraits<>;

template<class TTraits>
class TSpriteRenderFeature final : public TRenderFeatureBase<TTraits>
{
    typename TTraits::Backend Backend;
public:
    using FInput = typename TTraits::FInput;
    using FOutput = typename TTraits::FOutput;

    [[nodiscard]] auto& GetBackend() noexcept { return Backend; }
    [[nodiscard]] const auto& GetBackend() const noexcept { return Backend; }

    bool OnAttach(const FRenderContext& Ctx) override
    {
        if constexpr (requires { requires (!TTraits::Surfaces::Programs.empty()); })
            return Backend.Initialize(Ctx, TTraits::Surfaces::Programs);
        else return Backend.Initialize(Ctx);
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override { Backend.Shutdown(Ctx); }
    void OnDeviceFault() noexcept override { Backend.DeviceFault(); }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const auto* Request = Ctx.Blackboard ? Ctx.Blackboard->Find<FInput>() : nullptr;
        FRDGRenderTargetBinding Target{};
        FOutput Result{};
        if (!Request || !Ctx.Builder || !Ctx.TargetExtent.Width || !Ctx.TargetExtent.Height
            || !TTraits::Bind(Ctx, *Request, Target, Result)
            || !TTraits::Draw(Ctx, Backend, *Request, Target)) return Ctx.RequestAbort();
        TTraits::Publish(Ctx, Result);
    }
};
} // namespace Maho::Sprite
