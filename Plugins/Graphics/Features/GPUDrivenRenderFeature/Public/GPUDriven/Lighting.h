// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <RDG/PassParameters.h>
#include <SurfaceCache/CardTypes.h>
#include <VirtualShadowMap/Types.h>

#include <array>
#include <cstdint>
#include <span>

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
};

using FLightingImage = VirtualShadow::FImage;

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
};

using VirtualShadow::FShadowProjection;
using VirtualShadow::FVirtualShadows;

// Directional PCF receiver. One to four light clip matrices, ordered from
// finest to coarsest, address a 2x2 atlas in row-major order. Unlike camera
// and virtual shadow depth, this conventional depth increases from 0 to 1.
// The first projected cascade covering the receiver wins.
struct FSunCascades
{
    FLightingImage Atlas{};
    std::span<const FShaderMatrix4> WorldToClip;
    float Strength = 1, AmbientLift = 0;
    float DepthBias = .0002f, NormalOffset = .015f, OffsetPerLevel = .025f;
    float MinimumVisibility = 0; // set .2 for the original Maho2 art direction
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
    // Select at most one shadow source. Only the virtual map supports
    // local shadow projections.
    const FVirtualShadows* Shadows = nullptr;
    const FSunCascades* Cascades = nullptr;
    // Maho2 exponential height fog, evaluated after emission in linear light.
    // Height is relative world Y. Distances are metres, density and falloff
    // are inverse metres. All fields are finite and only base height may be
    // negative. Zero density disables scattering, including the sun lobe.
    FShaderFloat3 FogColor{.50f,.54f,.56f};
    float FogDensity = 0;
    float FogHeightFalloff = .2f, FogStartDistance = 20, FogBaseHeight = 0;
};

struct FLightingOutput
{
    FRDGTextureHandle Color{};
    FRDGBufferHandle LightGrid{}; // 16 x 9 x 24 (offset, count) pairs + 32 light masks (1024 bits) per cell
    FRDGBufferHandle Reservoirs{}; // final selected light, M, weight, target, 4 words per pixel
    // [0..4] lights, occupied cells, assigned indices, assignments beyond 32, max occupancy.
    // [5..8] shaded pixels, evaluated candidates, valid reservoirs across both passes, spatial merges.
    FRDGBufferHandle Counters{};
};
} // namespace Maho::GPUDriven
