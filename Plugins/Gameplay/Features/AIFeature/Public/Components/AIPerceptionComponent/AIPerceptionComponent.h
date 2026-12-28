// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ECS/Entity.h>
#include <ECS/EntityGuid.h>

#include <cstdint>
#include <type_traits>

namespace Maho
{
/// A perceivable entity must also have a world transform and a unique, stable entity GUID.
struct FAIPerceptionTargetComponent
{
    std::uint64_t FactionBits = 1;
    std::uint64_t LayerBits = 1;
};

/// Range <= 0 disables sensing. A half-angle cosine of -1 means omnidirectional.
/// Both masks must intersect the corresponding target bits. +X is local forward.
struct FAIPerceptionSensorComponent
{
    float Range = 0;
    float CosHalfAngle = -1;
    std::uint64_t FactionMask = ~std::uint64_t{0};
    std::uint64_t LayerMask = ~std::uint64_t{0};
    std::uint64_t TargetFacts = 0;

    // Last published result. Recheck the handle before use after structural changes.
    FEntity Target{};
    FEntityGuid TargetGuid{};
    double DistanceSquared = 0;
};

static_assert(std::is_trivially_copyable_v<FAIPerceptionTargetComponent>
    && std::is_trivially_copyable_v<FAIPerceptionSensorComponent>);
} // namespace Maho
