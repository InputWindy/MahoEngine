// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace Maho::ComputeField
{
// One metre per cell, 60 steps per second. Row-major, y * Width + x.
// The compute implementation also uses two consecutive binary32 words.
struct FCell
{
    float Height{};   // metres
    float Velocity{}; // metres per step
    bool operator==(const FCell&) const = default;
};

struct FImpulse
{
    std::uint32_t Step{}, X{}, Y{};
    float Strength{}; // velocity increment on entering Step
};
static_assert(sizeof(FCell) == 8 && sizeof(FImpulse) == 16);

struct FField
{
    std::uint32_t Width{}, Height{}, Step{};
    std::vector<FCell> Cells;
    bool operator==(const FField&) const = default;
};

inline constexpr std::uint32_t MaxCells = 16u * 1024u * 1024u;
inline constexpr std::uint32_t SolverRevision = 1;
inline constexpr float SampleTolerance = 1.e-5f;

[[nodiscard]] FField MakeField(std::uint32_t Width, std::uint32_t Height);
[[nodiscard]] bool IsValid(const FField& Field) noexcept;
[[nodiscard]] bool IsValid(const FImpulse& Impulse, const FField& Field) noexcept;

// Accept the entire event log, including later steps. Same-cell contributions
// are applied in log order. Failure leaves Next unchanged.
[[nodiscard]] bool Advance(const FField& Previous, std::span<const FImpulse> Impulses, FField& Next);
}
