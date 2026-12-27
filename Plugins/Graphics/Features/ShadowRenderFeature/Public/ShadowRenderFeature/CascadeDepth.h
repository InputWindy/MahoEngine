// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RDG/PassParameters.h>
#include <ShadowRenderFeature/ShadowView.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace Maho
{
struct FRenderContext;
struct FRenderFrameContext;
}

namespace Maho::Shadow
{
// Position is relative to the same world origin as WorldToClip. UV is
// already transformed for the mask. A packed vertex stream has stride 20.
struct FCascadeVertex
{
    FShaderFloat3 Position{};
    FShaderFloat2 UV{};
};

namespace Detail
{
inline bool IsCascadeMask(const FRHITextureDesc& Desc) noexcept
{
    if (!Desc.HasValidUsage() || !HasFlag(Desc.Usage, ERHITextureUsage::Sampled)
        || Desc.Dimension != ERHITextureDimension::Texture2D || Desc.SampleCount != ERHISampleCount::Count1
        || Desc.Depth != 1 || Desc.ArrayLayers != 1 || !Desc.Width || !Desc.Height || !Desc.MipLevels)
        return false;
    switch (Desc.Format)
    {
    case ERHIFormat::R8G8B8A8_UNorm:
    case ERHIFormat::R8G8B8A8_SRGB:
    case ERHIFormat::B8G8R8A8_UNorm:
    case ERHIFormat::B8G8R8A8_SRGB:
    case ERHIFormat::R16G16B16A16_SFloat:
    case ERHIFormat::BC1_UNorm:
    case ERHIFormat::BC1_SRGB:
    case ERHIFormat::BC7_UNorm:
    case ERHIFormat::ETC2_R8G8B8A8_UNorm:
    case ERHIFormat::ETC2_R8G8B8A8_SRGB:
    case ERHIFormat::ASTC_4x4_UNorm:
    case ERHIFormat::ASTC_4x4_SRGB:
    case ERHIFormat::ASTC_6x6_UNorm:
    case ERHIFormat::ASTC_6x6_SRGB:
        return true;
    default:
        return false;
    }
}
} // namespace Detail

// Draw a nonempty triangle list. With no Alpha texture the draw is opaque.
// Otherwise keep texture(Alpha, UV).a * Opacity >= Cutoff (linear clamp).
struct FCascadeDraw
{
    std::uint32_t FirstIndex = 0, IndexCount = 0;
    FRDGTextureHandle Alpha{};
    float Cutoff = .5f, Opacity = 1;
    std::uint32_t Levels = 0xf; // bit i selects cascade i
};

// This graph's Vertex and Index buffers. The producer guarantees finite
// vertices and in-range absolute uint32 indices, including GPU-produced
// streams. An empty packet (no handles or draws) requests a clear atlas.
struct FCascadeGeometry
{
    FRDGBufferHandle Vertices{}, Indices{};
    std::span<const FCascadeDraw> Draws;
};

class ICascadeCasters : public IShadowCasters
{
public:
    // Import on the declaration driver. Select authored LODs against each
    // projection. Empty selection yields an empty geometry. Leave Out unchanged
    // on failure and abandon this graph. Handles and spans last for this graph.
    [[nodiscard]] virtual bool Import(FRDGGraphView&, std::span<const FShaderMatrix4> WorldToClip,
        std::uint32_t TileResolution, FCascadeGeometry& Out) const = 0;
};

// Driver-thread only, one instance per render framework attachment.
// Initialize during attach, destroy during detach or device-fault cleanup.
// Record borrows its spans only during declaration. Keep external resources
// alive through retirement. On failure Out is untouched. Abort the graph if
// Record fails or throws. Allocation exceptions may propagate.
class FCascadeDepthPasses final
{
public:
    FCascadeDepthPasses();
    ~FCascadeDepthPasses();
    FCascadeDepthPasses(const FCascadeDepthPasses&) = delete;
    FCascadeDepthPasses& operator=(const FCascadeDepthPasses&) = delete;
    [[nodiscard]] bool Initialize(const FRenderContext&, std::string& Error);

    // One to four column-major light projections, finest first. Positive
    // viewport height, forward depth [0,1]. The result is a sampleable D32
    // compact atlas of 1x1, 2x1 or 2x2 square tiles. Unused tiles remain at depth one.
    [[nodiscard]] bool Record(const FRenderFrameContext&, std::span<const FShaderMatrix4> WorldToClip,
        std::uint32_t TileResolution, const FCascadeGeometry&, FRDGTextureHandle& Out) const;

private:
    struct FState;
    std::unique_ptr<FState> State;
};
} // namespace Maho::Shadow
