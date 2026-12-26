// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <cstdint>

namespace Maho
{

enum class EPhysicsMotion : std::uint8_t
{
    Static,     ///< Fixed pose, no velocity.
    Kinematic,  ///< Driven by velocity. No response to impulses.
    Dynamic
};

enum class EPhysicsShape : std::uint8_t
{
    Sphere, ///< Circle in 2D.
    Box     ///< Oriented rectangle in 2D.
};

} // namespace Maho
