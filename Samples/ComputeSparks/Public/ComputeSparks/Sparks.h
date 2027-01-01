#pragma once

#include <ComputeParticles/DataSet.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Maho::ComputeSparks
{
struct FVector
{
    float X{}, Y{}, Z{};
    bool operator==(const FVector&) const = default;
};

struct FLight
{
    float R{}, G{}, B{}, A{};
    bool operator==(const FLight&) const = default;
};

struct FKey
{
    float Fraction{};
    FLight Light{};
};

// Independent laboratory preset. All distances in metres, time in fixed steps.
struct FRecipe
{
    std::uint32_t Frequency{90}, Steps{18}, SourcesPerStep{24}, RaysPerSource{8};
    std::uint32_t Capacity{3456};
    float LowSpeed{4.f}, HighSpeed{10.f}, ApertureDegrees{40.f};
    FVector Acceleration{0.3f, -0.2f, -9.8f};
    std::vector<FKey> Ramp{
        {0.f, {3.f, 7.f, 12.f, 1.f}},
        {.5f, {1.f, 2.f, 5.f, .6f}},
        {1.f, {.1f, .3f, .8f, 0.f}}
    };
};

struct FSource
{
    std::uint64_t Step{}, Sequence{}, Seed{};
    FVector Center{}, Axis{0.f, 0.f, 1.f};
    float Radiance{1.f};
    bool operator==(const FSource&) const = default;
};

struct FWindow
{
    std::uint64_t Now{};
    std::vector<FSource> Sources;
};

using FIdentity=ComputeParticles::FIdentity;
using FDataSet=ComputeParticles::TDataSet<FVector,FVector,FLight>;
inline constexpr std::size_t Centers=0, Velocities=1, Lights=2;

struct FCamera
{
    FVector Right{1.f, 0.f, 0.f}, Up{0.f, 1.f, 0.f};
};

struct FSize
{
    float Width{}, Height{};
};

struct FQuad
{
    FIdentity Key{};
    std::array<FVector, 4> Corners{};
    FLight Light{};
    bool operator==(const FQuad&) const = default;
};
using FBatch = std::vector<FQuad>;

inline constexpr std::size_t MaxRows = 65536;
inline constexpr std::uint32_t KernelRevision = 1;

// Validation failures leave the destination intact. Allocation errors propagate to the caller.
[[nodiscard]] bool CollectSources(const FRecipe& Recipe, const FWindow& Window,
                                  ComputeParticles::TEventHistory<FSource>& Out);
[[nodiscard]] bool Evaluate(const FRecipe& Recipe, const FWindow& Window, FDataSet& Out);
[[nodiscard]] bool FaceCamera(const FDataSet& Data, FCamera Camera, FSize Size, FBatch& Out);
[[nodiscard]] bool FollowVelocity(const FDataSet& Data, FCamera Camera, FSize Size, FBatch& Out);
}
