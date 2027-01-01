// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RDG/IRDG.h>
#include <RDG/PassParameters.h>

#include <array>
#include <cstdint>
#include <vector>

namespace Maho
{
// RGB uses linear sRGB primaries until the final output encoding. Opaque RGB
// is independent of alpha. Premultiplied RGB includes fractional coverage.
// Preserve alpha as a linear value at every stage.
enum class ERenderAlpha : std::uint8_t { Opaque, Premultiplied };
enum class EOutputEncoding : std::uint8_t { Linear, SRGB };

// Single-sample, sampled scene light before exposure. Default producers use
// RGBA16F. No display transform or clamping of values above one.
struct FSceneColor
{
    FRDGTextureHandle Texture{};
    ERenderAlpha Alpha = ERenderAlpha::Opaque;
};

// Display-linear RGB after the scene transform, before screen-space UI.
// A canvas can produce this directly when scene effects are unnecessary.
struct FDisplayColor
{
    FRDGTextureHandle Texture{};
    ERenderAlpha Alpha = ERenderAlpha::Opaque;
};

struct FOutputColor
{
    FRDGTextureHandle Texture{};
    EOutputEncoding Encoding = EOutputEncoding::Linear;
    ERenderAlpha Alpha = ERenderAlpha::Opaque;
};

// Clip depth in [0,1]. ReverseZ has the near plane at 1. A depth-only view
// may write a sub-rectangle of an external atlas. Query usage before sampling.
struct FSceneDepth
{
    FRDGTextureHandle Texture{};
    bool ReverseZ = true;
};

// Optional sampled RGBA16F motion on the internal scene grid. XY is previous
// minus current stable UV (+Y down), including camera motion. Z is expected
// previous device depth. W > 0 supplies motion, W == 0 requests static depth
// reprojection, W < 0 rejects history. Jitter never enters velocity.
struct FSceneVelocity
{
    FRDGTextureHandle Texture{};
};

// Column-major clip transforms. A geometry pass uses RasterViewProjection
// for coverage. Its motion output uses the two stable transforms. When
// HasHistory is false PreviousViewProjection is the current stable transform.
struct FTemporalProjection
{
    FShaderMatrix4 StableViewProjection{}, RasterViewProjection{}, PreviousViewProjection{};
    FShaderFloat2 JitterUV{};
    bool HasHistory = false;
    std::uint64_t GraphId = 0;
    // Accepted source of PreviousViewProjection. Zero for no tracked view history.
    std::uint64_t PreviousGraphId = 0;
    // Raster phase of that same camera and graph. Never infer this from the
    // current capture index. An unjittered producer can leave both phases zero.
    FShaderFloat2 PreviousJitterUV{};
    [[nodiscard]] bool operator==(const FTemporalProjection&) const noexcept = default;
};

struct FTemporalViews
{
    FTemporalProjection Main{};
    std::vector<FTemporalProjection> Captures;
};

// Optional deferred attachments. See the producer's material encoding for
// the surface words. Never treat the base colour/metallic pair as lit RGB.
struct FGBuffer
{
    FRDGTextureHandle BaseColorMetallic{}, NormalRoughness{}, SurfaceData{};
    // Additional packed model attributes in RGBA16F. Unused entries are
    // invalid. The signature identifies the producer's complete model policy.
    static constexpr std::uint32_t MaxAttributes = KMaxRHIColorAttachments - 3;
    std::array<FRDGTextureHandle, MaxAttributes> Attributes{};
    std::array<std::uint64_t, 2> ShadingSignature{};
};

struct FRenderViewResources
{
    FSceneColor SceneColor{};
    FSceneDepth SceneDepth{};
    FGBuffer GBuffer{};
    FDisplayColor DisplayColor{};
    FOutputColor OutputColor{};
    bool bDepthOnly = false;
    FSceneVelocity Velocity{};
};

// One typed entry per graph. Captures use the producer's immutable view-list
// index, independent of the order in which their passes are declared. Handles
// never identify history. Missing optional inputs have invalid handles.
// OnRecord consumers copy handles into pass parameters, never capture a
// reference to the board. Publishing here does not mark an RDG output.
struct FRenderViews
{
    FRenderViewResources Main{};
    std::vector<FRenderViewResources> Captures;
};

// View shaders and UI always use logical pixels. The single output step
// converts these to the physical surface layout. The extent swap is its
// own inverse, including when a host requests a physical resize.
[[nodiscard]] constexpr FRHIExtent2D LogicalViewExtent(FRHIExtent2D Physical, ERHISurfaceTransform Transform) noexcept
{
    return Transform == ERHISurfaceTransform::Rotate90 || Transform == ERHISurfaceTransform::Rotate270
        ? FRHIExtent2D{Physical.Height, Physical.Width} : Physical;
}

// Obtain Desc through this graph's GetTextureDesc before validating a sampled
// color. Individual consumers still choose formats and any attachment usages.
[[nodiscard]] constexpr bool IsSampledViewColor(const FRHITextureDesc& Desc, FRHIExtent2D Size,
                                                ERenderAlpha Alpha) noexcept
{
    return (Alpha == ERenderAlpha::Opaque || Alpha == ERenderAlpha::Premultiplied)
        && Size.Width && Size.Height && Desc.Width == Size.Width && Desc.Height == Size.Height
        && Desc.Dimension == ERHITextureDimension::Texture2D && Desc.ArrayLayers == 1 && Desc.Depth == 1
        && Desc.SampleCount == ERHISampleCount::Count1 && Desc.HasValidUsage()
        && HasFlag(Desc.Usage, ERHITextureUsage::Sampled)
        && Desc.Format != ERHIFormat::Unknown && !IsDepthFormat(Desc.Format) && !IsIntegerColorFormat(Desc.Format);
}
} // namespace Maho
