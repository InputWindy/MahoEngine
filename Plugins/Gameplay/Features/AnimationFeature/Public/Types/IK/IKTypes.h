// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Math/IMath.h>
#include <cstdint>

namespace Maho
{
enum class EIKMethod : std::uint8_t { TwoBone, Chain };

/// One root-to-tip positional goal in skeleton model space. Pole is a point
/// on the desired bend side for TwoBone, or a hint for a straight chain.
struct FIKGoal
{
    std::uint32_t Root = 0;
    std::uint32_t Tip = 2;
    FVec3 Target{};
    FVec3 Pole{0, 1, 0};
    float Weight = 1;
    EIKMethod Method = EIKMethod::TwoBone;
    bool operator==(const FIKGoal&) const noexcept = default;
};

enum class EIKStatus : std::uint8_t { Reached, Clamped, Weighted, Skipped };

struct FIKResult
{
    EIKStatus Status = EIKStatus::Skipped;
    float Error = 0; // Actual model-space distance to the requested point after blending.
};
} // namespace Maho
