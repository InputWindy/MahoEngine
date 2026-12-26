// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Math/IMath.h>
#include <Physics/PhysicsTypes.h>

#include <cstdint>
#include <type_traits>

namespace Maho
{

/// The root's TLocalTransformComponent<Dim> supplies the pose. Units are metres, kg and seconds.
/// Velocity is both an input (initial velocity or gameplay edits) and the last fixed step's output.
struct FRigidBodyComponent
{
    EPhysicsMotion Motion = EPhysicsMotion::Dynamic;
    float Mass = 1.0f;
    float GravityScale = 1.0f;
    float LinearDamping = 0.0f;
    float AngularDamping = 0.0f;
    bool bLockRotation = false;
    FVec3 LinearVelocity{};
    FVec3 AngularVelocity{};

    bool operator==(const FRigidBodyComponent&) const noexcept = default;
};

/// One collider centred on the body. Dimensions are in physical units, independent of visual scale.
struct FColliderComponent
{
    EPhysicsShape Shape = EPhysicsShape::Sphere;
    float Radius = 0.5f;
    FVec3 HalfExtent{0.5f, 0.5f, 0.5f};
    float Restitution = 0.0f;
    float Friction = 0.5f;
    bool bSensor = false;
    std::uint64_t Layer = 1;
    std::uint64_t CollidesWith = ~std::uint64_t{0};

    bool operator==(const FColliderComponent&) const noexcept = default;
};

static_assert(std::is_trivially_copyable_v<FRigidBodyComponent> && std::is_trivially_copyable_v<FColliderComponent>);

} // namespace Maho
