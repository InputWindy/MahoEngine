// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Independent rigid-body worlds for the GameplayFramework fixed-step loop.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>
#include <Math/SpaceTraits.h>
#include <WorldTypes/WorldTypes.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace Maho
{

struct FPhysicsBodyHandle
{
    std::uint32_t Index      = 0;
    std::uint32_t Generation = 0;
    std::uint64_t World      = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0 && World != 0; }
    [[nodiscard]] constexpr bool operator==(const FPhysicsBodyHandle&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FPhysicsBodyHandle&) const noexcept = default;
};

inline constexpr FPhysicsBodyHandle KInvalidPhysicsBody{};

struct FPhysicsWorldDesc
{
    ESpaceDimType    Dimension = ESpaceDimType::Space3D;
    FVec3            Gravity{ 0.0f, -9.81f, 0.0f };
    double           FixedDeltaTime = 1.0 / 60.0;
    std::string_view Name;
    std::uint32_t    SubSteps = 2;         ///< 1..32 per Step. Smaller steps reduce tunneling.
    std::uint32_t    SolverIterations = 6; ///< 1..64 per substep.
};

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

/// Units are meters, seconds, kilograms and radians. The pose origin is the center of mass.
/// 2D uses XY and rotation about Z. In 2D the box's Z extent is ignored. 2.5D is volumetric.
struct FPhysicsBodyState
{
    FVec3 Position{};
    FQuat Rotation{};
    FVec3 LinearVelocity{};
    FVec3 AngularVelocity{};
};

struct FPhysicsBodyDesc
{
    FPhysicsBodyState State{};
    EPhysicsMotion    Motion = EPhysicsMotion::Dynamic;
    EPhysicsShape     Shape = EPhysicsShape::Sphere;
    float             Radius = 0.5f;
    FVec3             HalfExtent{ 0.5f, 0.5f, 0.5f };
    float             Mass = 1.0f;
    float             GravityScale = 1.0f;
    float             LinearDamping = 0.0f;
    float             AngularDamping = 0.0f;
    float             Restitution = 0.0f; ///< 0..1. The pair uses the larger coefficient.
    float             Friction = 0.5f;    ///< Nonnegative. The pair uses the geometric mean.
    bool              bLockRotation = false;
    bool              bSensor = false;    ///< Reports overlaps without applying impulses.
    std::uint64_t     Layer = 1;          ///< Nonzero set of query/collision bits.
    std::uint64_t     CollidesWith = ~std::uint64_t{ 0 }; ///< Both directions must match.
    std::uint64_t     UserData = 0;
};

struct FPhysicsContact
{
    FPhysicsBodyHandle A{};
    FPhysicsBodyHandle B{};
    FVec3              Point{};
    FVec3              Normal{}; ///< A towards B.
    float              Penetration = 0.0f;
    float              NormalImpulse = 0.0f;
    bool               bSensor = false;
};

struct FPhysicsRaycastHit
{
    FPhysicsBodyHandle Body{};
    std::uint64_t      UserData = 0;
    FVec3              Point{};
    FVec3              Normal{};
    float              Distance = 0.0f;
};

/// @brief A world is owned by the service. Serialize all access to one world, including
/// destruction, and hold its service lease throughout. Separate worlds may run concurrently.
/// Handles are local to one live world and may not be persisted across module reloads.
/// Invalid requests return false or an invalid handle. Failed reads leave outputs untouched.
class IPhysicsWorld
{
public:
    virtual ~IPhysicsWorld() = default;

    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;
    [[nodiscard]] virtual ESpaceDimType    GetDimension() const noexcept = 0;

    [[nodiscard]] virtual double GetFixedDeltaTime() const noexcept = 0;
    [[nodiscard]] virtual std::size_t GetBodyCount() const noexcept = 0;

    [[nodiscard]] virtual FPhysicsBodyHandle CreateBody(const FPhysicsBodyDesc& Desc) noexcept = 0;
    virtual bool DestroyBody(FPhysicsBodyHandle Body) noexcept = 0;
    virtual bool GetBodyState(FPhysicsBodyHandle Body, FPhysicsBodyState& Out) const noexcept = 0;
    virtual bool SetBodyState(FPhysicsBodyHandle Body, const FPhysicsBodyState& State) noexcept = 0;
    virtual bool ApplyImpulse(FPhysicsBodyHandle Body, const FVec3& Impulse) noexcept = 0;
    virtual bool ApplyImpulseAtPoint(FPhysicsBodyHandle Body, const FVec3& Impulse,
        const FVec3& WorldPoint) noexcept = 0;

    /// Advance exactly one caller-scheduled tick (0 < dt <= 1 s). Failure rolls back the tick.
    virtual bool Step(double FixedDeltaTime) noexcept = 0;
    /// Subtract a double-precision origin delta. A 2D world ignores Z.
    virtual bool ShiftOrigin(const FVec3d& OriginDelta) noexcept = 0;
    /// Closest hit in [TMin,TMax] measured in meters. Direction is normalized internally.
    /// Includes sensors. A start inside a shape hits at TMin with normal opposite to travel.
    virtual bool Raycast(const FRay3& Ray, FPhysicsRaycastHit& OutHit,
        std::uint64_t LayerMask = ~std::uint64_t{ 0 }) const noexcept = 0;
    /// Last substep, before separation. Pairs need a dynamic body or a sensor.
    /// Borrow valid until the next successful world mutation or destruction.
    [[nodiscard]] virtual std::span<const FPhysicsContact> GetContacts() const noexcept = 0;
};

/// @brief Thread-safe world ownership. Stop rejects new worlds. Existing leases may
/// finish using and destroy worlds. Remaining worlds are released at module shutdown.
class IPhysicsService
{
public:
    virtual ~IPhysicsService() = default;

    [[nodiscard]] virtual IPhysicsWorld* CreateWorld(const FPhysicsWorldDesc& Desc) noexcept = 0;
    virtual bool DestroyWorld(IPhysicsWorld* World) noexcept = 0;
    [[nodiscard]] virtual std::size_t GetWorldCount() const noexcept = 0;
};

[[nodiscard]] inline TServiceLease<IPhysicsService> GetPhysicsService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<IPhysicsService>();
}

} // namespace Maho
