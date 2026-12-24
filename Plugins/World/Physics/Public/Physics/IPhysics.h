// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Parallel Physics mechanism contract (`Physics` logical module — interface reservation).
///        Zero coupling to Scene, SpatialAccel, WorldPartition, or Rendering; operates on pure math
///        & `WorldTypes` and integrates with `TGameplayFramework<Dim, GameType>` via its fixed-step loop.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>
#include <Math/SpaceTraits.h>
#include <WorldTypes/WorldTypes.h>

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace Maho
{

struct FPhysicsBodyHandle
{
    std::uint32_t Index      = 0;
    std::uint32_t Generation = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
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
};

struct FPhysicsRaycastHit
{
    FPhysicsBodyHandle Body{};
    std::uint64_t      UserData = 0;
    FVec3              Point{};
    FVec3              Normal{};
    float              Distance = 0.0f;
};

class IPhysicsWorld
{
public:
    virtual ~IPhysicsWorld() = default;

    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;
    [[nodiscard]] virtual ESpaceDimType    GetDimension() const noexcept = 0;

    virtual void Step(double FixedDeltaTime) = 0;
    virtual bool ShiftOrigin(const FVec3d& OriginDelta) = 0;
    virtual bool Raycast(const FRay3& Ray, FPhysicsRaycastHit& OutHit,
        std::uint64_t LayerMask = ~std::uint64_t{ 0 }) const = 0;
};

class IPhysicsService
{
public:
    virtual ~IPhysicsService() = default;

    [[nodiscard]] virtual IPhysicsWorld* CreateWorld(const FPhysicsWorldDesc& Desc) = 0;
    virtual bool DestroyWorld(IPhysicsWorld* World) = 0;
    [[nodiscard]] virtual std::size_t GetWorldCount() const noexcept = 0;
};

[[nodiscard]] inline TServiceLease<IPhysicsService> GetPhysicsService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<IPhysicsService>();
}

} // namespace Maho
