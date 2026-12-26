// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Math/IMath.h>
#include <Navigation/NavigationTypes.h>

#include <cstdint>
#include <type_traits>

namespace Maho
{

/// Root position and goal are absolute. Change RequestId to retry an unchanged request.
/// This component requests a route. The entity's movement policy remains project-owned.
struct FNavAgentComponent
{
    FVec3d Goal{};
    std::uint64_t AreaMask = ~std::uint64_t{0};
    std::uint64_t RequestId = 0;

    // Last evaluation on an active entity. Full waypoints are available from FNavigationFeature.
    ENavResult Status = ENavResult::EmptySurface;
    std::uint32_t WaypointCount = 0;
    double Cost = 0.0;
};

static_assert(std::is_trivially_copyable_v<FNavAgentComponent>);

} // namespace Maho
