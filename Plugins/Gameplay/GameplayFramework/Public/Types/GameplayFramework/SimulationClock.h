// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <cstdint>
#include <type_traits>

namespace Maho
{

/// Per-world clock, also published as an ECS singleton. FrameNumber is a host label.
/// ElapsedTime follows admitted variable deltas. Fixed counters advance only after
/// every callback and task for the step has succeeded. Within OnFixedTick they
/// describe the start of that step. A zero-delta tick may still repay old debt.
struct FSimulationClock
{
    std::uint64_t FrameNumber    = 0;
    double        DeltaTime      = 0.0;
    double        FixedDeltaTime = 1.0 / 60.0;
    double        ElapsedTime    = 0.0;
    std::uint32_t FixedStepCount = 0;
    std::uint64_t CompletedFixedSteps = 0;
    double        PendingFixedTime = 0.0; // Includes the fractional remainder.

    [[nodiscard]] double FixedTime() const noexcept
    {
        return static_cast<double>(CompletedFixedSteps) * FixedDeltaTime;
    }
};

static_assert(std::is_trivially_copyable_v<FSimulationClock>,
    "FSimulationClock must stay trivially copyable");

} // namespace Maho
