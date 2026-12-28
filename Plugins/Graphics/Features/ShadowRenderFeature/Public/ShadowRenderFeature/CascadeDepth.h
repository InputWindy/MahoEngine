// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RDG/PassParameters.h>
#include <ShadowRenderFeature/SilhouetteInputs.h>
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
// already transformed for a static mask. Draws with a silhouette program
// use the unmodified mesh UV and transform only the texture lookup.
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

// Draw a nonempty triangle list. A static draw without a mask is opaque.
// For an animated draw, pass opacity times the optional linear-clamp mask
// through the same coverage program as the camera before testing Cutoff.
struct FCascadeDraw
{
    std::uint32_t FirstIndex = 0, IndexCount = 0;
    FRDGTextureHandle Alpha{};
    float Cutoff = .5f, Opacity = 1;
    std::uint32_t Levels = 0xf; // bit i selects cascade i
    std::uint32_t Program = 0; // one-based in Geometry.Silhouettes
    FShaderFloat4 UVScaleOffset{1,1,0,0};
    std::uint32_t InputRow = 0; // material row in Geometry.ProgramInputs
    bool bVertexDisplacement = true; // disabling WPO keeps programmed coverage
};

// This graph's Vertex and Index buffers. The producer guarantees finite
// vertices and in-range absolute uint32 indices, including GPU-produced
// streams. An empty packet (no handles or draws) requests a clear atlas.
struct FCascadeGeometry
{
    FRDGBufferHandle Vertices{}, Indices{};
    std::span<const FCascadeDraw> Draws;
    const FMaterialSilhouettes* Silhouettes = nullptr; // borrowed during declaration
    // Store selected attribute rows only for the leading programmable
    // vertices. Follow with all material rows (slots, then float4 values).
    // With attributes every index used by a program must be in this prefix.
    // With no extra vertex channels ProgramVertexCount is zero.
    // Keep the declared textures and bindless slots live through retirement.
    FRDGBufferHandle ProgramInputs{};
    std::span<const FRDGTextureHandle> Textures{};
    std::uint32_t ProgramVertexCount = 0;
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
    // Program id, time, cutoff, opacity, texture transform and input offset.
    static constexpr std::uint32_t SilhouettePushBytes =
        2 * sizeof(std::uint32_t) + sizeof(float) + sizeof(FShaderFloat2) + sizeof(FShaderFloat4);
    FCascadeDepthPasses();
    ~FCascadeDepthPasses();
    FCascadeDepthPasses(const FCascadeDepthPasses&) = delete;
    FCascadeDepthPasses& operator=(const FCascadeDepthPasses&) = delete;
    [[nodiscard]] bool Initialize(const FRenderContext&, std::string& Error, const FMaterialSilhouettes& = {});

    // One to four column-major light projections, finest first. Positive
    // viewport height, forward depth [0,1]. The result is a sampleable D32
    // compact atlas of 1x1, 2x1 or 2x2 square tiles. Unused tiles remain at depth one.
    [[nodiscard]] bool Record(const FRenderFrameContext&, std::span<const FShaderMatrix4> WorldToClip,
        std::uint32_t TileResolution, const FCascadeGeometry&, FRDGTextureHandle& Out, float MaterialTime = 0) const;

private:
    struct FState;
    std::unique_ptr<FState> State;
};
} // namespace Maho::Shadow
