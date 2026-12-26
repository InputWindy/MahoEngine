// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <cstdint>
#include <type_traits>

namespace Maho
{

/// @brief Shared per-world simulation clock (stored as a world resource / ECS singleton).
struct FSimulationClock
{
    std::uint64_t FrameNumber    = 0;
    double        DeltaTime      = 0.0;
    double        FixedDeltaTime = 1.0 / 60.0;
    double        ElapsedTime    = 0.0;
    std::uint32_t FixedStepCount = 0;
};

static_assert(std::is_trivially_copyable_v<FSimulationClock>,
    "FSimulationClock must stay trivially copyable");

} // namespace Maho
