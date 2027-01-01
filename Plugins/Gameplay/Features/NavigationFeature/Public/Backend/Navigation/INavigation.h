// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Navigation on authored, triangulated walkable surfaces.
///        See Docs/Navigation.md for limits, coordinates and ownership.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Navigation/NavigationTypes.h>
#include <Math/IMath.h>
#include <Math/SpaceTraits.h>

#include <array>
#include <cstddef>
#include <span>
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
    std::uint32_t    MaxAgents = 1024; // Reserved for agent simulation. Path queries allocate no agents.
    std::string_view Name;
    std::uint32_t    MaxTriangles = 262144;
    std::uint32_t    MaxLinks = 16384;
    double           SurfaceTolerance = 1e-5;
};

struct FNavAreaTriangle
{
    FVec3d A, B, C;
    std::uint8_t Area = 0; // Index into the query mask, in [0, 63].
};

struct FNavOffMeshLinkDesc
{
    std::uint32_t LinkId = 0; // Unique and nonzero in this surface.
    std::uint32_t FromTriangle = 0;
    std::uint32_t ToTriangle = 0;
    FVec3d Start, End;
    std::uint8_t Area = 0;
    bool bBidirectional = true;
};

struct FNavQueryFilter
{
    std::uint64_t AreaMask = UINT64_MAX;
    std::array<double, 64> AreaCost = []
    {
        std::array<double, 64> Weights{};
        Weights.fill(1.0);
        return Weights;
    }();
    std::uint32_t MaxLocationTests = 524288; // Total candidates across both endpoints.
    std::uint32_t MaxNodes = 65536; // Includes the start and all discovered directed portals.
    std::uint32_t MaxWaypoints = 4096;
    bool bAllowPartial = false;
};

struct FNavLinkStep
{
    std::uint32_t LinkId = 0;
    std::uint32_t FromWaypoint = 0;
    std::uint32_t ToWaypoint = 0;
};

struct FNavPathResult
{
    bool                bComplete = false;
    std::vector<FVec3d> Waypoints;
    std::vector<FNavLinkStep> Links;
    ENavResult Status = ENavResult::EmptySurface;
    bool bPartial = false;
    double Cost = 0;
    std::uint64_t Revision = 0;
    std::uint32_t LocationTests = 0;
    std::uint32_t VisitedNodes = 0;
};

/// Queries may run concurrently, each with an independent output. Mutations publish
/// atomically on success. The owner must exclude all users before destroying a world.
/// All positions use the current local origin. Surface and obstacle spans are copied.
class INavWorld
{
public:
    virtual ~INavWorld() = default;

    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;
    [[nodiscard]] virtual ESpaceDimType    GetDimension() const noexcept = 0;

    /// Revision of the currently published surface, obstacles and local origin.
    /// Every successful replacement, origin shift or effective obstruction change
    /// invalidates earlier path results. SyncObstacles can retain this revision.
    [[nodiscard]] virtual std::uint64_t GetRevision() const = 0;

    /// The default service is synchronous and has no agent simulation to tick.
    virtual void Update(double DeltaTime) = 0;
    /// Returns true only for a complete route. A failed query replaces any previous output.
    virtual bool FindPath(const FVec3d& Start, const FVec3d& Goal,
        std::uint64_t AreaMask, FNavPathResult& OutPath) const = 0;
    virtual bool ShiftOrigin(const FVec3d& OriginDelta) = 0;

    /// Empty spans clear the surface. Successful replacement also clears obstacles.
    [[nodiscard]] virtual ENavResult ReplaceSurface(std::span<const FNavAreaTriangle> Triangles,
        std::span<const FNavOffMeshLinkDesc> Links = {}) noexcept = 0;
    /// Conservatively blocks all triangles whose bounding boxes intersect an obstacle.
    /// Forces publication on success, even if the same faces are still blocked.
    [[nodiscard]] virtual ENavResult ReplaceObstacles(std::span<const FBox3d> Boxes,
        std::uint32_t MaxCandidateTests = 1048576) noexcept = 0;
    /// Partial output is opt-in and always retains its non-success status.
    [[nodiscard]] virtual ENavResult FindPathFiltered(const FVec3d& Start, const FVec3d& Goal,
        const FNavQueryFilter& Filter, FNavPathResult& OutPath) const noexcept = 0;

    /// Same complete batch, validation and budget as ReplaceObstacles. Publishes
    /// only if the set of blocked triangles changes, independent of box order.
    [[nodiscard]] virtual ENavResult SyncObstacles(std::span<const FBox3d> Boxes,
        std::uint32_t MaxCandidateTests = 1048576) noexcept = 0;
};

/// Service calls are thread-safe. Keep the service lease alive for all access to
/// its worlds, including tasks. DestroyWorld invalidates the pointer immediately.
/// Stop closes world creation. Existing leases may still use and destroy worlds.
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
