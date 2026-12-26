// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <cstdint>

namespace Maho
{

enum class ENavResult : std::uint8_t
{
    Success, InvalidInput, InvalidSurface, InvalidLink, CapacityExceeded, EmptySurface,
    StartOutside, GoalOutside, StartBlocked, GoalBlocked, Unreachable,
    LocationBudgetExceeded, SearchBudgetExceeded, WaypointBudgetExceeded, ResourceFailure
};

} // namespace Maho
