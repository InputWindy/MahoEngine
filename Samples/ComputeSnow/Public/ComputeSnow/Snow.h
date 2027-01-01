#pragma once

#include <cstdint>
#include <vector>

namespace Maho::ComputeSnow
{
// All positions and depths are in metres. A node at (X,Y) has local
// coordinates (X*Spacing,Y*Spacing). Depth zero means bare ground.
struct FCell
{
    float Depth{}, Compaction{};
    bool operator==(const FCell&) const = default;
};

struct FField
{
    std::uint32_t Width{}, Height{};
    float Spacing{};
    std::uint64_t Step{}, LastFoot{}, LastFlake{};
    std::vector<FCell> Cells;
    bool operator==(const FField&) const = default;
};

inline constexpr std::uint32_t MaxCells = 65536;
inline constexpr std::uint32_t MaxBatch = 256;

// IDs advance monotonically per source and survive frame cancellation.
struct FFoot
{
    std::uint64_t Id{};
    float X{}, Y{}, RadiusX{}, RadiusY{}, Pressure{};
};

struct FTracks
{
    std::uint64_t Step{};
    float Snowfall{}; // new loose snow over this step
    std::vector<FFoot> Feet;
};

struct FFlake
{
    std::uint64_t Id{};
    float X{}, Y{}, FromZ{}, ToZ{}, Radius{}, Pressure{};
};

struct FParticles
{
    std::uint64_t Step{};
    std::vector<FFlake> Flakes;
};

// Contacts are a subset of the incoming vertical segments. LastFlake
// advances over all tested segments, including misses and upward motion.
struct FHits
{
    std::uint64_t Step{}, LastFlake{};
    std::vector<FFoot> Contacts;
};

struct FProbe { std::uint32_t X{}, Y{}; };
struct FView { float RightX{1.f}, RightY{}; };
struct FVertex { float X{}, Y{}, Z{}, NX{}, NY{}, NZ{}; };
struct FMaterialInput { float Coverage{}, Compaction{}, Roughness{}; };
struct FProjected { float X{}, Y{}, Depth{}; };

using FSurface = std::vector<FVertex>;
using FMaterial = std::vector<FMaterialInput>;
using FProjection = std::vector<FProjected>;

// A failed call never updates the caller's output. Allocation failure may throw.
[[nodiscard]] FField MakeField(std::uint32_t Width, std::uint32_t Height, float Spacing, FCell Initial);
[[nodiscard]] bool HitTest(const FField& Previous, const FParticles& Particles, FHits& Hits);
[[nodiscard]] bool Advance(const FField& Previous, const FTracks& Tracks, const FHits& Hits, FField& Next);
[[nodiscard]] bool Probe(const FField& Field, FProbe Point, FCell& Out) noexcept;
[[nodiscard]] bool Displace(const FField& Field, FSurface& Out);
[[nodiscard]] bool Shade(const FField& Field, FMaterial& Out);
[[nodiscard]] bool Project(const FSurface& Surface, FView Camera, FProjection& Out);
}
