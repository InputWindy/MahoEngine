// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Parallel Navigation / Pathfinding mechanism contract (`Navigation` logical module — interface reservation).
///        Supports 2D grid/navpoly, 2.5D multi-floor nav, and 3D tiled navmesh with LWC origin shift.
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

struct FNavAgentHandle
{
    std::uint32_t Index      = 0;
    std::uint32_t Generation = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
    [[nodiscard]] constexpr bool operator==(const FNavAgentHandle&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FNavAgentHandle&) const noexcept = default;
};

inline constexpr FNavAgentHandle KInvalidNavAgent{};

struct FNavWorldDesc
{
    ESpaceDimType    Dimension = ESpaceDimType::Space3D;
    std::uint32_t    MaxAgents = 1024;
    std::string_view Name;
};

struct FNavPathResult
{
    bool                bComplete = false;
    std::vector<FVec3d> Waypoints;
};

class INavWorld
{
public:
    virtual ~INavWorld() = default;

    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;
    [[nodiscard]] virtual ESpaceDimType    GetDimension() const noexcept = 0;

    virtual void Update(double DeltaTime) = 0;
    virtual bool FindPath(const FVec3d& Start, const FVec3d& Goal,
        std::uint64_t AreaMask, FNavPathResult& OutPath) const = 0;
    virtual bool ShiftOrigin(const FVec3d& OriginDelta) = 0;
};

class INavigationService
{
public:
    virtual ~INavigationService() = default;

    [[nodiscard]] virtual INavWorld* CreateWorld(const FNavWorldDesc& Desc) = 0;
    virtual bool DestroyWorld(INavWorld* World) = 0;
    [[nodiscard]] virtual std::size_t GetWorldCount() const noexcept = 0;
};

[[nodiscard]] inline TServiceLease<INavigationService> GetNavigationService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<INavigationService>();
}

} // namespace Maho
