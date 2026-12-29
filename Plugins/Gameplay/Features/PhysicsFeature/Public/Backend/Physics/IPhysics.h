// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Independent rigid-body worlds for the GameplayFramework fixed-step loop.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Physics/PhysicsTypes.h>
#include <Math/IMath.h>
#include <Math/SpaceTraits.h>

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
inline constexpr std::uint32_t KDefaultOverlapEventCapacity = 4096;

struct FPhysicsWorldDesc
{
    ESpaceDimType    Dimension = ESpaceDimType::Space3D;
    FVec3            Gravity{ 0.0f, -9.81f, 0.0f };
    double           FixedDeltaTime = 1.0 / 60.0;
    std::string_view Name;
    std::uint32_t    SubSteps = 2;         ///< 1..32 per Step. Smaller steps reduce tunneling.
    std::uint32_t    SolverIterations = 6; ///< 1..64 per substep.
    std::uint32_t    OverlapEventCapacity = KDefaultOverlapEventCapacity; ///< Nonzero. Per world, shared by readers.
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
    std::uint8_t      UserTag = 0; ///< Opaque discriminator for UserData. Leave zero for direct bodies in Feature worlds.
};

/// Copied at contact time. The body may be gone by delivery, including on End.
struct FPhysicsOverlapBody
{
    FPhysicsBodyHandle Handle{};
    std::uint64_t UserData = 0;
    std::uint8_t UserTag = 0;
    bool bSensor = false;
    bool operator==(const FPhysicsOverlapBody&) const noexcept = default;
};

/// One entry per pair, including sensor vs sensor. A has the smaller body index.
struct FPhysicsOverlapPair
{
    FPhysicsOverlapBody A{}, B{};
    bool operator==(const FPhysicsOverlapPair&) const noexcept = default;

    [[nodiscard]] const FPhysicsOverlapBody* Other(FPhysicsBodyHandle Body) const noexcept
    {
        if (Body == A.Handle) return &B;
        if (Body == B.Handle) return &A;
        return nullptr;
    }
};

enum class EPhysicsOverlap : std::uint8_t { Begin, Stay, End };

struct FPhysicsOverlapEvent
{
    FPhysicsOverlapPair Pair{};
    std::uint64_t Sequence = 0; ///< Starts at 1, consecutive within a world.
    std::uint64_t Step = 0;     ///< Number of successful fixed steps including this one.
    std::uint32_t SubStep = 0;  ///< 1..SubSteps. Zero denotes destruction between steps.
    EPhysicsOverlap Phase = EPhysicsOverlap::Begin;
    bool operator==(const FPhysicsOverlapEvent&) const noexcept = default;
};

struct FPhysicsOverlapCursor
{
    std::uint64_t World = 0;
    std::uint64_t Sequence = 0;
    bool operator==(const FPhysicsOverlapCursor&) const noexcept = default;
};

enum class EPhysicsOverlapRead : std::uint8_t { Complete, More, Overflow, InvalidCursor };

struct FPhysicsOverlapRead
{
    EPhysicsOverlapRead Status = EPhysicsOverlapRead::Complete;
    std::size_t Count = 0;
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

    /// Last sampled sensor pairs, minus destroyed bodies. Sorted by (A.Index, B.Index).
    /// Borrow valid until the next successful world mutation or destruction.
    [[nodiscard]] virtual std::span<const FPhysicsOverlapPair> GetOverlaps() const noexcept = 0;
    [[nodiscard]] virtual FPhysicsOverlapCursor GetOverlapCursor() const noexcept = 0;
    /// Independent readers start at {} or the current cursor. Begin/End per substep,
    /// Stay for pairs surviving the first substep, in pair order. Destruction ends
    /// remaining pairs immediately. Failed steps publish nothing. More means read again.
    /// On Overflow or InvalidCursor, nothing is written or advanced. Restore membership
    /// from GetOverlaps() and resume at GetOverlapCursor() before further mutation.
    [[nodiscard]] virtual FPhysicsOverlapRead ReadOverlapEvents(FPhysicsOverlapCursor& Cursor,
        std::span<FPhysicsOverlapEvent> Output) const noexcept = 0;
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
