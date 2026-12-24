// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Multi-dimensional dynamic Fat-AABB BVH spatial index contract (`SpatialAccel` logical module):
///        supports 2D, 2.5D, and 3D relative-space broadphase, raycast, AABB overlap, radius query,
///        self/cross-tree pair overlap, and LWC origin-rebase offset shifting with zero RHI/ECS coupling.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>
#include <Math/SpaceTraits.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace Maho
{

inline constexpr std::uint32_t KSpatialInvalidHandle = 0xFFFFFFFFu;

struct FSpatialFatAabbConfig
{
    float FatMargin           = 0.25f; ///< Margin added around exact AABB to avoid tree churn
    float DisplacementScale   = 2.0f;  ///< Velocity/displacement look-ahead factor on updates
};

struct FSpatialHit
{
    std::uint32_t ProxyId  = KSpatialInvalidHandle;
    std::uint64_t UserData = 0;
    float         Distance = 0.0f;
};

struct FSpatialTreeStats
{
    std::uint32_t LiveCount          = 0;
    std::uint32_t NodeCount          = 0;
    std::uint32_t MaxDepth           = 0;
    std::uint64_t UpdatesSkippedByFat = 0;
    std::uint64_t StructuralUpdates  = 0;
    std::uint64_t OriginShifts       = 0;
};

/// @brief One independent dynamic Fat-AABB BVH tree (2D / 2.5D / 3D).
///        All queries return results in deterministic order (sorted by distance or ProxyId).
class ISpatialTree
{
public:
    virtual ~ISpatialTree() = default;

    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;
    [[nodiscard]] virtual ESpaceDimType    GetDimension() const noexcept = 0;

    /// @brief Inserts a primitive with 3D AABB (2D trees use X/Y and ignore Z).
    /// @return Stable `ProxyId` or `KSpatialInvalidHandle` on invalid bounds.
    virtual std::uint32_t Insert(const FAabb3& ExactBounds, std::uint64_t UserData) = 0;

    /// @brief Updates exact bounds; returns `false` when still inside fat box (zero structural churn).
    virtual bool Update(std::uint32_t ProxyId, const FAabb3& NewExactBounds) = 0;

    virtual bool Remove(std::uint32_t ProxyId) = 0;
    virtual void Clear() = 0;

    /// @brief Shifts all exact & fat AABBs by `-Delta` when LWC world origin rebases.
    virtual void ShiftOrigin(const FVec3& OriginDelta) = 0;

    /// @brief Exact AABB overlap query (outputs UserData values, sorted ascending for determinism).
    virtual void QueryAabb(const FAabb3& QueryBox, std::vector<std::uint64_t>& OutUserData) const = 0;

    /// @brief Exact sphere/circle overlap query (2D trees test XY distance only).
    virtual void QuerySphere(const FVec3& Center, float Radius, std::vector<std::uint64_t>& OutUserData) const = 0;

    /// @brief Nearest-hit ray query against exact primitive AABBs (parallel-axis safe slab test).
    virtual bool QueryRay(const FRay3& Ray, FSpatialHit& OutHit) const = 0;

    /// @brief Overlapping pairs of live primitives `(min(a,b), max(a,b))` sorted & deduplicated.
    virtual void QuerySelfPairs(std::vector<std::pair<std::uint64_t, std::uint64_t>>& OutPairs) const = 0;

    [[nodiscard]] virtual FSpatialTreeStats GetStats() const noexcept = 0;

    // ── Inline 2D conveniences ────────────────────────────────────────────────────────────────

    std::uint32_t Insert2D(const FAabb2& Bounds, std::uint64_t UserData)
    {
        return Insert(FAabb3{ { Bounds.Min.X, Bounds.Min.Y, 0.0f }, { Bounds.Max.X, Bounds.Max.Y, 0.0f } }, UserData);
    }

    bool Update2D(std::uint32_t ProxyId, const FAabb2& Bounds)
    {
        return Update(ProxyId, FAabb3{ { Bounds.Min.X, Bounds.Min.Y, 0.0f }, { Bounds.Max.X, Bounds.Max.Y, 0.0f } });
    }

    void QueryAabb2D(const FAabb2& QueryBox, std::vector<std::uint64_t>& OutUserData) const
    {
        QueryAabb(FAabb3{ { QueryBox.Min.X, QueryBox.Min.Y, -1e9f }, { QueryBox.Max.X, QueryBox.Max.Y, 1e9f } }, OutUserData);
    }

    bool QueryRay2D(const FRay2& Ray, FSpatialHit& OutHit) const
    {
        return QueryRay(FRay3{ { Ray.Origin.X, Ray.Origin.Y, 0.0f }, { Ray.Direction.X, Ray.Direction.Y, 0.0f }, Ray.TMin, Ray.TMax }, OutHit);
    }
};

/// @brief Multi-instance factory for spatial acceleration trees (logical module `"SpatialAccel"`).
class ISpatialAccelService
{
public:
    virtual ~ISpatialAccelService() = default;

    [[nodiscard]] virtual ISpatialTree* CreateTree(ESpaceDimType Dimension,
        const FSpatialFatAabbConfig& Config = {}, std::string_view Name = {}) = 0;
    virtual bool DestroyTree(ISpatialTree* Tree) = 0;
    [[nodiscard]] virtual std::size_t GetTreeCount() const noexcept = 0;
};

[[nodiscard]] inline TServiceLease<ISpatialAccelService> GetSpatialAccelService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<ISpatialAccelService>();
}

} // namespace Maho
