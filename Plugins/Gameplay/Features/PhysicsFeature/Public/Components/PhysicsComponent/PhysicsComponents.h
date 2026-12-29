// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Math/IMath.h>
#include <Physics/PhysicsTypes.h>

#include <cstdint>
#include <optional>
#include <type_traits>

namespace Maho
{

/// Units are metres, kilograms, seconds and radians.
struct FRigidBodyConfig
{
    EPhysicsMotion Motion = EPhysicsMotion::Dynamic;
    float Mass = 1.0f;
    float GravityScale = 1.0f;
    float LinearDamping = 0.0f;
    float AngularDamping = 0.0f;
    bool bLockRotation = false;
    bool operator==(const FRigidBodyConfig&) const noexcept = default;
};

/// Configuration belongs to the project. Physics alone publishes velocities and, once
/// bound, the root pose. Inactive partitions retain the last publication for reactivation.
struct FRigidBodyComponent
{
    FRigidBodyConfig Config{};
    [[nodiscard]] FVec3 GetLinearVelocity() const noexcept { return LinearVelocity; }
    [[nodiscard]] FVec3 GetAngularVelocity() const noexcept { return AngularVelocity; }

private:
    friend class FPhysicsFeature;
    FVec3 LinearVelocity{};
    FVec3 AngularVelocity{};
};

/// Absolute root pose. 2D requires Z = 0. In 2D and 2.5D the rotation must be about Z.
struct FRigidBodyPose
{
    FVec3d Position{};
    FQuat Rotation{};
    bool operator==(const FRigidBodyPose&) const noexcept = default;
};

/// Optional column for explicit overrides, including initial velocities. Last assignment
/// per field wins before the next active physics sync, even when equal to the last output.
/// Physics clears accepted fields once, including in a tick without a fixed step.
/// Use IPhysicsWorld::ApplyImpulse for additive inputs that must each be observed.
struct FRigidBodyInputComponent
{
    std::optional<FVec3> LinearVelocity;
    std::optional<FVec3> AngularVelocity;
    std::optional<FRigidBodyPose> Teleport;

    [[nodiscard]] bool IsPending() const noexcept { return LinearVelocity || AngularVelocity || Teleport; }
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

/// Creation recipe for a non-blocking volume. Add Body and Collider alongside the
/// root transform. Use Kinematic for a moving volume. No extra ECS column or body.
struct FPhysicsVolume
{
    explicit constexpr FPhysicsVolume(FColliderComponent Shape = {}) noexcept : Collider(Shape)
    {
        Body.Config.Motion = EPhysicsMotion::Static;
        Collider.bSensor = true;
    }

    FRigidBodyComponent Body{};
    FColliderComponent Collider{};
};

static_assert(std::is_trivially_copyable_v<FRigidBodyComponent>
    && std::is_trivially_copyable_v<FRigidBodyInputComponent>
    && std::is_trivially_copyable_v<FColliderComponent>);

} // namespace Maho
