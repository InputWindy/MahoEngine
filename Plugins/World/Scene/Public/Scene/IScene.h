// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Pure Scene Graph, Persistent Entity Identity, and Multi-Dimensional Transform Propagation
///        mechanism (`Scene` logical module).
///
/// v2 Parallel-Mechanism Red Lines:
///   - Depends ONLY on `ECS` (+ `Core`, `Runtime`, `Math`, `WorldTypes`).
///   - ZERO dependency on `WorldPartition`, `SpatialAccel`, `Physics`, `Navigation`, or `Graphics`.
///   - `ISceneGraph` operates on an externally owned `IECSRegistry&` supplied by `FGameplayFramework`
///     (or host), never creating its own hidden ECS/Spatial/Partition silos or holding permanent
///     cross-module `TServiceLease`s (compliant with R1-10).
///   - Dimensional transform components are parameterized by `ESpaceDimType` (`TLocalTransformComponent<Dim>`,
///     `TWorldTransformComponent<Dim>`) with typed aliases for 2D / 2.5D / 3D.
///   - Hierarchy reparenting maintains exact subtree depths and prevents cycles; destroying a parent
///     applies configurable `EParentDestroyPolicy`.
///   - Parallel transform propagation uses strictly const parent lookups (`GetComponentConst<T>`),
///     eliminating write-frame data races, and computes exact rotated/scaled OBB -> FAabb3 bounds.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <ECS/IECS.h>
#include <Math/IMath.h>
#include <Math/SpaceTraits.h>
#include <Runtime/Async/TaskSystem.h>
#include <WorldTypes/WorldTypes.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Standard Scene ECS Components (all trivially copyable PODs)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Stable 128-bit persistent identity component.
struct FEntityGuidComponent
{
    FEntityGuid Guid{};
};

/// @brief Scene graph parent-child topology link.
struct FHierarchyComponent
{
    FEntity       Parent = KInvalidEntity;
    std::uint32_t Depth  = 0; ///< 0 = root; maintained by `ISceneGraph::SetParent`
};

/// @brief Dimensional local transform component template.
template <ESpaceDimType Dim>
struct TLocalTransformComponent
{
    typename TSpaceTraits<Dim>::FTransform Value{};
};

/// @brief Dimensional world transform component template (D1 absolute + D2 relative f32).
template <ESpaceDimType Dim>
struct TWorldTransformComponent
{
    typename TSpaceTraits<Dim>::FTransform Absolute{};
    typename TSpaceTraits<Dim>::FRelPos    RelativePosition{};
};

using FLocalTransform2DComponent   = TLocalTransformComponent<ESpaceDimType::Space2D>;
using FWorldTransform2DComponent   = TWorldTransformComponent<ESpaceDimType::Space2D>;
using FLocalTransform2_5DComponent = TLocalTransformComponent<ESpaceDimType::Space2_5D>;
using FWorldTransform2_5DComponent = TWorldTransformComponent<ESpaceDimType::Space2_5D>;
using FLocalTransform3DComponent   = TLocalTransformComponent<ESpaceDimType::Space3D>;
using FWorldTransform3DComponent   = TWorldTransformComponent<ESpaceDimType::Space3D>;

/// @brief Local bounding half-extents + computed D2 relative world AABB (mechanism-neutral:
///        SpatialAccel, Physics, and Render Extraction consume this component without coupling Scene).
struct FSceneBoundsComponent
{
    FVec3  LocalHalfExtents{ 0.5f, 0.5f, 0.5f };
    FAabb3 RelativeWorldAabb{};
};

/// @brief Read-only render/audio/physics extraction entry (D2 relative space, zero RHI coupling).
struct FSceneSnapshotItem
{
    FEntity      Entity{};
    FEntityGuid  Guid{};
    FVec3        RelativePosition{};
    FQuat        Rotation = FQuat::Identity();
    FVec3        Scale{ 1.0f, 1.0f, 1.0f };
    FAabb3       RelativeWorldAabb{};
    std::int32_t SortingLayer = 0;
    std::int32_t OrderInLayer = 0;
};

/// @brief Policy when a parent entity is destroyed via `ISceneGraph::DestroyNode`.
enum class EParentDestroyPolicy : std::uint8_t
{
    DetachChildren  = 0, ///< Children become roots (Depth = 0)
    DestroySubtree  = 1, ///< Recursively destroys all descendants
};

struct FSceneGraphDesc
{
    std::string          Name;
    ESpaceDimType        Dimension           = ESpaceDimType::Space3D;
    EParentDestroyPolicy ParentDestroyPolicy = EParentDestroyPolicy::DetachChildren;
};

struct FSceneGraphStats
{
    std::size_t   TrackedNodeCount     = 0;
    std::size_t   TrackedGuidCount     = 0;
    std::uint32_t MaxHierarchyDepth    = 0;
    std::uint64_t PropagationCount     = 0;
    std::uint64_t LastUpdatedNodeCount = 0;
};

/// @brief Pure Scene Graph mechanism bound to a host/framework-owned `IECSRegistry`.
///
/// Thread safety: single-threaded game-thread frame-boundary API. `PropagateTransforms` may dispatch
/// chunk-parallel work onto the caller-supplied `FTaskSystem*` and waits for completion before returning.
class ISceneGraph
{
public:
    virtual ~ISceneGraph() = default;

    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;
    [[nodiscard]] virtual ESpaceDimType    GetDimension() const noexcept = 0;
    [[nodiscard]] virtual IECSRegistry&    GetRegistry() noexcept = 0;
    [[nodiscard]] virtual const IECSRegistry& GetRegistry() const noexcept = 0;

    // ── Node creation, identity & destruction ─────────────────────────────────────────────────

    [[nodiscard]] virtual FEntity SpawnNode2D(const FEntityGuid& Guid, const FTransform2D& Local,
        const FVec2& HalfExtents = { 0.5f, 0.5f },
        FChunkGroupId ChunkGroup = KGlobalChunkGroup) = 0;

    [[nodiscard]] virtual FEntity SpawnNode2_5D(const FEntityGuid& Guid, const FTransform2_5D& Local,
        const FVec3& HalfExtents = { 0.5f, 0.5f, 0.5f },
        FChunkGroupId ChunkGroup = KGlobalChunkGroup) = 0;

    [[nodiscard]] virtual FEntity SpawnNode3D(const FEntityGuid& Guid, const FTransform3D& Local,
        const FVec3& HalfExtents = { 0.5f, 0.5f, 0.5f },
        FChunkGroupId ChunkGroup = KGlobalChunkGroup) = 0;

    /// @brief Registers an already-created ECS entity's GUID / hierarchy link into Scene indexes.
    virtual bool TrackExistingEntity(FEntity Entity, const FEntityGuid& Guid = {}) = 0;

    /// @brief Destroys `Entity` according to `ParentDestroyPolicy` and cleans GUID/parent indexes.
    virtual bool DestroyNode(FEntity Entity) = 0;

    /// @brief Drains ECS lifecycle tombstones (e.g. from `DestroyPartitionGroup` or direct `ECS::DestroyEntity`)
    ///        to prune stale GUID and child adjacency entries automatically.
    virtual std::size_t ReconcileDeletedEntities() = 0;

    [[nodiscard]] virtual FEntity FindEntityByGuid(const FEntityGuid& Guid) const noexcept = 0;

    // ── Hierarchy management (cycle-checked, maintains full subtree depths) ───────────────────

    virtual bool SetParent(FEntity Child, FEntity Parent) = 0;
    [[nodiscard]] virtual FEntity GetParent(FEntity Entity) const noexcept = 0;
    virtual void GetChildren(FEntity Parent, std::vector<FEntity>& OutChildren) const = 0;

    // ── Transform propagation & read-only snapshot extraction ─────────────────────────────────

    /// @brief Propagates Local -> World transforms by hierarchy depth (optionally parallel via `Tasks`),
    ///        computes D2 relative positions against `Origin` (or `FWorldOriginState` singleton if omitted),
    ///        and updates exact rotated/scaled `FSceneBoundsComponent::RelativeWorldAabb`.
    virtual void PropagateTransforms(const FWorldOriginState& Origin, FTaskSystem* Tasks = nullptr) = 0;

    /// @brief Convenience overload that reads `FWorldOriginState` from `Registry` singleton (or identity).
    virtual void PropagateTransforms(FTaskSystem* Tasks = nullptr) = 0;

    /// @brief Extracts all active scene nodes whose `RelativeWorldAabb` intersects `RelativeQueryBox`
    ///        (works without SpatialAccel; deterministic order by Entity).
    virtual void ExtractSnapshotInBox(const FAabb3& RelativeQueryBox,
        std::vector<FSceneSnapshotItem>& OutItems) const = 0;

    /// @brief Extracts snapshot entries for an explicit candidate set (e.g. returned by `ISpatialTree`).
    virtual void ExtractSnapshotForEntities(std::span<const FEntity> Candidates,
        std::vector<FSceneSnapshotItem>& OutItems) const = 0;

    [[nodiscard]] virtual FSceneGraphStats GetStats() const noexcept = 0;

    // ── Dimensional template spawn helper ─────────────────────────────────────────────────────

    template <ESpaceDimType Dim>
    [[nodiscard]] FEntity SpawnNode(const FEntityGuid& Guid,
        const typename TSpaceTraits<Dim>::FTransform& Local,
        const FVec3& HalfExtents = { 0.5f, 0.5f, 0.5f },
        FChunkGroupId ChunkGroup = KGlobalChunkGroup)
    {
        if constexpr (Dim == ESpaceDimType::Space2D)
        {
            return SpawnNode2D(Guid, Local, HalfExtents.XY(), ChunkGroup);
        }
        else if constexpr (Dim == ESpaceDimType::Space2_5D)
        {
            return SpawnNode2_5D(Guid, Local, HalfExtents, ChunkGroup);
        }
        else
        {
            return SpawnNode3D(Guid, Local, HalfExtents, ChunkGroup);
        }
    }
};

/// @brief Multi-instance Scene Graph factory service (logical module `"Scene"`).
///
/// Thread safety: `CreateGraph` / `DestroyGraph` / `GetGraphCount` are thread-safe.
/// Returned `ISceneGraph*` requires caller to keep both `TServiceLease<ISceneService>` AND the
/// referenced `IECSRegistry` alive until `DestroyGraph` is called.
/// During module stop (`RequestStop`), `CreateGraph` returns `nullptr`.
class ISceneService
{
public:
    virtual ~ISceneService() = default;

    [[nodiscard]] virtual ISceneGraph* CreateGraph(IECSRegistry& Registry, const FSceneGraphDesc& Desc) = 0;
    virtual bool DestroyGraph(ISceneGraph* Graph) = 0;
    [[nodiscard]] virtual std::size_t GetGraphCount() const noexcept = 0;
};

[[nodiscard]] inline TServiceLease<ISceneService> GetSceneService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<ISceneService>();
}

static_assert(std::is_trivially_copyable_v<FEntityGuidComponent>
        && std::is_trivially_copyable_v<FHierarchyComponent>
        && std::is_trivially_copyable_v<FLocalTransform2DComponent>
        && std::is_trivially_copyable_v<FWorldTransform2DComponent>
        && std::is_trivially_copyable_v<FLocalTransform2_5DComponent>
        && std::is_trivially_copyable_v<FWorldTransform2_5DComponent>
        && std::is_trivially_copyable_v<FLocalTransform3DComponent>
        && std::is_trivially_copyable_v<FWorldTransform3DComponent>
        && std::is_trivially_copyable_v<FSceneBoundsComponent>,
    "All Scene ECS components must stay trivially copyable PODs");

} // namespace Maho
