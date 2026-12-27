// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Algorithm-agnostic, multi-dimensional Spatial Acceleration contract (`SpatialAccel`
///        logical module) supporting 2D, 2.5D, and 3D broadphase, raycast (nearest & all),
///        AABB/Sphere/Frustum overlap, self-pair overlap, Category/LayerMask filtering,
///        generational proxy handles (ABA-safe), and LWC origin-rebase shifting.
///
/// Red lines:
///   - ZERO ECS, Scene, WorldPartition, Physics, or RHI dependency.
///   - Public contract is algorithm-agnostic (`FSpatialIndexDesc`): projects may swap the default
///     Dynamic Fat-AABB BVH for Uniform Grid, Quadtree, Octree, or SAP at build time (R1-4 / R1-7).
///   - Thread safety: `ISpatialAccelService` factory methods are thread-safe. Individual `ISpatialIndex`
///     instances support concurrent read-only queries (`Query*`, `IsValid`, `GetBounds`, `GetUserData`,
///     `GetStats`) when no mutating call (`Insert`, `Update`, `Remove`, `Clear`, `ShiftOrigin`) is in flight.
///   - During `RequestStop`, `CreateIndex` returns `nullptr` while existing instances stay valid until
///     callers release their `TServiceLease<ISpatialAccelService>`.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>
#include <Math/SpaceTraits.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief Generational spatial proxy handle (`Generation == 0` is invalid; ABA-safe across reuse).
struct FSpatialProxyHandle
{
    std::uint32_t Index      = 0;
    std::uint32_t Generation = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
    [[nodiscard]] constexpr bool operator==(const FSpatialProxyHandle&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FSpatialProxyHandle&) const noexcept = default;
    [[nodiscard]] constexpr bool operator<(const FSpatialProxyHandle& Rhs) const noexcept
    {
        return (Index != Rhs.Index) ? (Index < Rhs.Index) : (Generation < Rhs.Generation);
    }
};

inline constexpr FSpatialProxyHandle KInvalidSpatialProxy{};
inline constexpr std::uint64_t       KSpatialAllLayersMask = ~std::uint64_t{ 0 };

/// @brief Algorithm-agnostic creation description for a spatial index.
///        Implementations may read optional tuning hints (`LooseMarginHint`, `LookAheadHint`) or
///        ignore hints that do not apply to their backing data structure (e.g., Grid/Quadtree).
struct FSpatialIndexDesc
{
    ESpaceDimType Dimension        = ESpaceDimType::Space3D;
    std::uint32_t InitialCapacity  = 256;
    float         LooseMarginHint  = 0.25f; ///< Optional fat/loose margin hint (>= 0)
    float         LookAheadHint    = 2.0f;  ///< Optional displacement look-ahead hint (>= 0)
    std::string_view Name;
};

/// @brief Explicit result status for `ISpatialIndex::Update` (unambiguous error vs fast-path skip).
enum class ESpatialUpdateResult : std::uint8_t
{
    InvalidHandleOrBounds = 0, ///< Rejected: stale/invalid handle or non-finite/empty bounds
    SkippedNoReinsert     = 1, ///< Updated exact bounds; remained inside loose bounds (zero churn)
    Reinserted            = 2, ///< Updated exact bounds and structurally reinserted into index
};

struct FSpatialHit
{
    FSpatialProxyHandle Handle{};
    std::uint64_t       UserData   = 0;
    std::uint64_t       LayerBits  = 1;
    float               ParamT     = 0.0f; ///< Parametric ray parameter `t` along `Ray.Origin + t * Ray.Direction`
    float               Distance   = 0.0f; ///< Euclidean world distance (`ParamT * |Ray.Direction|`)
};

// Immutable value copy in depth-first order. A leaf has a valid proxy
// and exact bounds. An internal node conservatively bounds its two children
// at I + 1 and Nodes[I + 1].End. End skips the subtree (one past the last
// node), so readers never need the source tree, a stack or a live handle.
struct FSpatialBvhNode
{
    FAabb3 Bounds{};
    std::uint32_t End = 0;
    FSpatialProxyHandle Proxy{};
    std::uint64_t UserData = 0;
    std::uint64_t LayerBits = 0;
};

struct FSpatialIndexStats
{
    std::uint32_t LiveCount             = 0;
    std::uint32_t InternalNodeCount     = 0;
    std::uint32_t MaxDepth              = 0;
    std::uint64_t UpdatesSkippedByLoose = 0;
    std::uint64_t StructuralUpdates     = 0;
    std::uint64_t OriginShifts          = 0;
    /// Increment on successful Remove and on Clear, even when the live count is restored.
    std::uint64_t RemovalVersion        = 0;
};

/// @brief One independent multi-dimensional spatial acceleration index (2D / 2.5D / 3D).
///        All queries return results in deterministic order (sorted by UserData or ParamT).
class ISpatialIndex
{
public:
    virtual ~ISpatialIndex() = default;

    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;
    [[nodiscard]] virtual ESpaceDimType    GetDimension() const noexcept = 0;

    /// @brief Inserts a primitive with exact bounds, opaque `UserData`, and 64-bit `LayerBits` (default bit 0).
    /// @return Valid generational `FSpatialProxyHandle`, or `KInvalidSpatialProxy` if bounds are invalid.
    virtual FSpatialProxyHandle Insert(const FAabb3& ExactBounds, std::uint64_t UserData,
        std::uint64_t LayerBits = 1ull) = 0;

    /// @brief Updates exact bounds (and optionally `LayerBits` if non-zero) of a live proxy.
    virtual ESpatialUpdateResult Update(FSpatialProxyHandle Handle, const FAabb3& NewExactBounds) = 0;
    virtual bool SetLayerBits(FSpatialProxyHandle Handle, std::uint64_t LayerBits) = 0;

    virtual bool Remove(FSpatialProxyHandle Handle) = 0;
    virtual void Clear() = 0;

    [[nodiscard]] virtual bool IsValid(FSpatialProxyHandle Handle) const noexcept = 0;
    [[nodiscard]] virtual bool GetBounds(FSpatialProxyHandle Handle, FAabb3& OutBounds) const noexcept = 0;
    [[nodiscard]] virtual bool GetUserData(FSpatialProxyHandle Handle, std::uint64_t& OutUserData) const noexcept = 0;

    /// @brief Shifts all stored exact & internal bounds by `-OriginDelta` (double precision subtraction
    ///        before narrowing to float to avoid drift/overflow; non-finite deltas are rejected).
    virtual bool ShiftOrigin(const FVec3d& OriginDelta) = 0;

    /// @brief Exact AABB overlap query filtered by `(Proxy.LayerBits & LayerMask) != 0`.
    virtual void QueryAabb(const FAabb3& QueryBox, std::vector<std::uint64_t>& OutUserData,
        std::uint64_t LayerMask = KSpatialAllLayersMask) const = 0;

    /// @brief Exact sphere/circle overlap query (2D indices test XY distance only).
    virtual void QuerySphere(const FVec3& Center, float Radius, std::vector<std::uint64_t>& OutUserData,
        std::uint64_t LayerMask = KSpatialAllLayersMask) const = 0;

    /// @brief 6-plane viewing frustum overlap query against exact primitive AABBs.
    virtual void QueryFrustum(const FFrustum& Frustum, std::vector<std::uint64_t>& OutUserData,
        std::uint64_t LayerMask = KSpatialAllLayersMask) const = 0;

    /// @brief Nearest-hit ray query against exact primitive AABBs (supports negative TMin, rejects NaN & zero dir).
    virtual bool QueryRay(const FRay3& Ray, FSpatialHit& OutHit,
        std::uint64_t LayerMask = KSpatialAllLayersMask) const = 0;

    /// @brief All-hit ray query sorted ascending by `(ParamT, Handle)` for narrowphase filtering.
    virtual void QueryRayAll(const FRay3& Ray, std::vector<FSpatialHit>& OutHits,
        std::uint64_t LayerMask = KSpatialAllLayersMask) const = 0;

    /// @brief Overlapping pairs of distinct live proxies `(min(u1,u2), max(u1,u2))` sorted & deduplicated;
    ///        never emits self-pair `(u, u)` unless two distinct proxies share UserData (skipped if `u1 == u2`).
    virtual void QuerySelfPairs(std::vector<std::pair<std::uint64_t, std::uint64_t>>& OutPairs,
        std::uint64_t LayerMask = KSpatialAllLayersMask) const = 0;

    [[nodiscard]] virtual FSpatialIndexStats GetStats() const noexcept = 0;

    // Same concurrent reader contract as QueryAabb. No mutation during export.
    // Replaces caller-owned values on success (empty tree -> empty vector).
    // Failure, including allocation failure, preserves the previous snapshot.
    [[nodiscard]] virtual bool ExportHierarchy(std::vector<FSpatialBvhNode>& Out) const noexcept = 0;

    // ── Inline 2D conveniences ────────────────────────────────────────────────────────────────

    FSpatialProxyHandle Insert2D(const FAabb2& Bounds, std::uint64_t UserData, std::uint64_t LayerBits = 1ull)
    {
        return Insert(FAabb3{ { Bounds.Min.X, Bounds.Min.Y, 0.0f }, { Bounds.Max.X, Bounds.Max.Y, 0.0f } },
            UserData, LayerBits);
    }

    ESpatialUpdateResult Update2D(FSpatialProxyHandle Handle, const FAabb2& Bounds)
    {
        return Update(Handle, FAabb3{ { Bounds.Min.X, Bounds.Min.Y, 0.0f }, { Bounds.Max.X, Bounds.Max.Y, 0.0f } });
    }

    void QueryAabb2D(const FAabb2& QueryBox, std::vector<std::uint64_t>& OutUserData,
        std::uint64_t LayerMask = KSpatialAllLayersMask) const
    {
        QueryAabb(FAabb3{ { QueryBox.Min.X, QueryBox.Min.Y, 0.0f }, { QueryBox.Max.X, QueryBox.Max.Y, 0.0f } },
            OutUserData, LayerMask);
    }

    bool QueryRay2D(const FRay2& Ray, FSpatialHit& OutHit,
        std::uint64_t LayerMask = KSpatialAllLayersMask) const
    {
        return QueryRay(FRay3{ { Ray.Origin.X, Ray.Origin.Y, 0.0f },
            { Ray.Direction.X, Ray.Direction.Y, 0.0f }, Ray.TMin, Ray.TMax }, OutHit, LayerMask);
    }
};

/// @brief Multi-instance factory for spatial acceleration indices (logical module `"SpatialAccel"`).
class ISpatialAccelService
{
public:
    virtual ~ISpatialAccelService() = default;

    [[nodiscard]] virtual ISpatialIndex* CreateIndex(const FSpatialIndexDesc& Desc) = 0;
    virtual bool DestroyIndex(ISpatialIndex* Index) = 0;
    [[nodiscard]] virtual std::size_t GetIndexCount() const noexcept = 0;
};

[[nodiscard]] inline TServiceLease<ISpatialAccelService> GetSpatialAccelService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<ISpatialAccelService>();
}

static_assert(std::is_trivially_copyable_v<FSpatialProxyHandle> && sizeof(FSpatialProxyHandle) == 8,
    "FSpatialProxyHandle must stay an 8-byte POD");

} // namespace Maho
