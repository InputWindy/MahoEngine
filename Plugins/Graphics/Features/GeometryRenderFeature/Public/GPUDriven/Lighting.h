// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <RDG/PassParameters.h>
#include <SurfaceCache/CardTypes.h>
#include <ShadowRenderFeature/Image.h>

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace Maho::SurfaceCache { class FCardLookup; }

namespace Maho::GPUDriven
{
// All positions share the render snapshot's relative origin. Point and spot
// lights have a finite influence radius. The spot axis points away from it.
enum class ELocalLight : std::uint32_t { Point = 1, Spot = 2 };
enum class ELightPath : std::uint32_t { Clustered, MegaLights };

struct FLocalLight
{
    FShaderFloat3 Position{};
    float Radius = 1;
    FShaderFloat3 Radiance{1, 1, 1};
    ELocalLight Type = ELocalLight::Point;
    FShaderFloat3 Direction{0, 0, -1};
    float CosOuter = .5f;
    float CosInner = .8f;
    // One-based projection index. Zero explicitly disables local shadows.
    std::uint32_t ShadowProjection = 0;
};

struct FMegaLights
{
    std::uint32_t Candidates = 8;      // [1,64]
    std::uint32_t SpatialSamples = 5;  // [1,16], including the pixel itself
    std::uint32_t Radius = 1;          // [1,4096], in pixels
    std::uint32_t Seed = 0;
    // Logical bytes per lit view, before RDG aliasing or heap alignment. Zero
    // imposes no project cap. A lower cap rejects the request without changing
    // sample counts, shading resolution or rendering path.
    std::uint64_t MaxReservoirBytes = 0;
    // Zero keeps the configured candidate count mandatory. A project
    // may explicitly authorize a lower floor for a finite graph budget.
    std::uint32_t MinCandidates = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept
    {
        return Candidates && Candidates <= 64 && MinCandidates <= Candidates && SpatialSamples && SpatialSamples <= 16 && Radius && Radius <= 4096;
    }

    // The first reservoir is already final if no neighbours are requested.
    // Zero reports an unsupported extent or invalid search settings.
    [[nodiscard]] constexpr std::uint64_t ReservoirBytesFor(FRHIExtent2D Extent) const noexcept
    {
        const auto Pixels = std::uint64_t{Extent.Width} * Extent.Height;
        if (Pixels > UINT32_MAX/64 || !IsValid()) return 0;
        return Pixels * (SpatialSamples == 1 ? 8 : 16);
    }
};

using FLightingImage = Shadow::FImage;

using SurfaceCache::FSurfaceCard;
using SurfaceCache::FSurfaceCardSet;

struct FSurfaceCache
{
    std::span<const FSurfaceCard> Cards;
    std::span<const FSurfaceCardSet> Objects;
    FLightingImage Radiance{}, Depth{};
    float DepthTolerance = .1f;
    float Scale = 1;
    // Alternatively consume a complete same-graph provider output. It supplies
    // the card tables and sky (no other card images, spans or SkySH allowed).
    const SurfaceCache::FBinding* Provider = nullptr;
    float SpecularScale = 1;
    // Optional prebuilt CPU index for a raw table. Rebuild on changes.
    // Providers declare their own object layout through FBinding.
    const SurfaceCache::FCardLookup* Lookup = nullptr;
};

// Optional visible background in linear scene units. SkySH and reflection
// probes illuminate surfaces independently. Empty pixels stay transparent
// when a view does not request a background.
struct FHemisphereBackground
{
    FShaderFloat3 Upper{}, Lower{};
};

// Borrowed only during graph declaration. FView::Sun supplies the direction
// and weight. SkySH are real L2 radiance coefficients in Maho basis order.
struct FLighting
{
    FShaderFloat3 Camera{0, 0, 1};
    FShaderFloat3 SunRadiance{1, 1, 1};
    std::array<FShaderFloat3, 9> SkySH{};
    float SkyScale = 1, CosThetaAO = 0;
    // Append visible point/spot proxies and at most one directional light.
    // A scene sun and an explicit FView sun are mutually exclusive. Spot
    // and sun rays travel along rotated -Z. Spot inner cone is 80% of outer.
    bool IncludeSceneLights = true;
    std::span<const FLocalLight> Lights;
    ELightPath Path = ELightPath::Clustered;
    float Near = .1f, Far = 1000;
    FMegaLights Mega{};
    const FSurfaceCache* SurfaceCache = nullptr;
    // Maho2 exponential height fog, evaluated after emission in linear light.
    // Height is relative world Y. Distances are metres, density and falloff
    // are inverse metres. All fields are finite and only base height may be
    // negative. Zero density disables scattering, including the sun lobe.
    FShaderFloat3 FogColor{.50f,.54f,.56f};
    float FogDensity = 0;
    float FogHeightFalloff = .2f, FogStartDistance = 20, FogBaseHeight = 0;
    // Ambient response belongs to the receiver, independent of shadow technique.
    float AmbientLift = 0;
    bool bRequireShadows = false; // reject a missing sampling packet on this view
    std::optional<FHemisphereBackground> Background{};
};

struct FLightingOutput
{
    FRDGBufferHandle LightGrid{}; // 16 x 9 x 24 (offset, count) pairs + 32 light masks (1024 bits) per cell
    // One uint2 per pixel. Word 0 holds light ID in the low 16 bits (0xffff
    // for no light) and sample multiplicity in the high 16. Word 1 is the
    // unquantized FP32 estimator weight, reinterpreted as a uint.
    FRDGBufferHandle Reservoirs{};
    // [0..4] lights, occupied cells, assigned indices, assignments beyond 32, max occupancy.
    // [5..8] shaded pixels, evaluated candidates, valid reservoirs across executed passes, spatial merges.
    FRDGBufferHandle Counters{};
};
} // namespace Maho::GPUDriven
