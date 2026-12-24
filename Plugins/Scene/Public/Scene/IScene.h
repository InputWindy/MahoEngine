// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Universal Scene World orchestration contract (`Scene` logical module) unifying 2D, 2.5D,
///        and 3D AAA open-world games:
///          - Composes independent `IECSRegistry` + optional `IWorldPartitionSession` + `ISpatialTree`
///          - Manages stable `FEntityGuid <-> FEntity` identity and 3-tier entity streaming ownership
///            (Static / CellScoped with delta save-restore / GlobalRoaming)
///          - Provides depth-layered parallel hierarchy transform propagation (2D / 2.5D / 3D)
///          - Consumes LWC `FWorldOriginRebaseEvent` via cursor and updates relative D2 transforms & BVH
///          - Implements `ICellActivationSink` with async cell loading over `Runtime/Async` (`FThreadedServer`
///            + `TMailbox`) and O(Chunk) bulk activation/deactivation/unloading
///          - Exports renderer/physics-agnostic read-only spatial snapshots (zero RHI/RDG coupling)
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <ECS/IECS.h>
#include <Math/IMath.h>
#include <Math/SpaceTraits.h>
#include <Runtime/Async/TaskSystem.h>
#include <Runtime/Async/UniqueFunction.h>
#include <SpatialAccel/ISpatialAccel.h>
#include <WorldPartition/IWorldPartition.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Standard Scene ECS Components (all trivially copyable PODs)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Stable 128-bit persistent identity component on an ECS entity.
struct FEntityGuidComponent
{
    FEntityGuid Guid{};
};

/// @brief Streaming lifecycle ownership tier of an entity.
enum class EEntityStreamingRoleType : std::uint8_t
{
    Static        = 0, ///< Bound to a static cell; bulk-unloaded with cell (zero delta)
    CellScoped    = 1, ///< Bound to a cell; dirty state exported to CellDelta on unload & restored on reload
    GlobalRoaming = 2, ///< Lives in KGlobalPartitionGroup; survives cell unloads (player, roaming NPC, vehicle)
};

/// @brief Streaming ownership metadata component.
struct FStreamingRoleComponent
{
    EEntityStreamingRoleType Role      = EEntityStreamingRoleType::GlobalRoaming;
    bool                     bDirty    = false; ///< CellScoped entities with bDirty export a delta on cell unload
    std::uint64_t            StateWord = 0;     ///< Built-in lightweight state payload (e.g. chest opened bit/hp)
};

/// @brief Hierarchy link component for deterministic depth-layered transform propagation.
struct FHierarchyComponent
{
    FEntity       Parent = KInvalidEntity;
    std::uint32_t Depth  = 0; ///< 0 = root; maintained by `ISceneWorld::SetParent`
};

/// @brief Local-space 2D transform component (relative to Parent if attached, else absolute D1).
struct FLocalTransform2DComponent
{
    FTransform2D Value{};
};

/// @brief World-space 2D transform component (D1 absolute + D2 relative f32).
struct FWorldTransform2DComponent
{
    FTransform2D Absolute{};
    FVec2        RelativePosition{};
};

/// @brief Local-space 2.5D transform component.
struct FLocalTransform2_5DComponent
{
    FTransform2_5D Value{};
};

/// @brief World-space 2.5D transform component (D1 absolute + D2 relative f32).
struct FWorldTransform2_5DComponent
{
    FTransform2_5D Absolute{};
    FVec3          RelativePosition{};
};

/// @brief Local-space 3D transform component.
struct FLocalTransform3DComponent
{
    FTransform3D Value{};
};

/// @brief World-space 3D transform component (D1 absolute + D2 relative f32).
struct FWorldTransform3DComponent
{
    FTransform3D Absolute{};
    FVec3        RelativePosition{};
};

/// @brief Local bounding half-extents + computed D2 relative world AABB & spatial tree proxy handle.
struct FSpatialBoundsComponent
{
    FVec3         LocalHalfExtents{ 0.5f, 0.5f, 0.5f };
    FAabb3        RelativeWorldAabb{};
    std::uint32_t SpatialProxyId = KSpatialInvalidHandle;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Cell content payload & delta persistence (renderer/storage-format agnostic)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One authored entity blueprint inside a streamed cell.
struct FCellEntityBlueprint
{
    FEntityGuid              Guid{};
    EEntityStreamingRoleType Role = EEntityStreamingRoleType::Static;
    FTransform2D             Transform2D{};
    FTransform2_5D           Transform2_5D{};
    FTransform3D             Transform3D{};
    FVec3                    LocalHalfExtents{ 0.5f, 0.5f, 0.5f };
    std::uint64_t            InitialStateWord = 0;
};

/// @brief Decoded content of one streaming cell (produced asynchronously off the game thread).
struct FCellContentPayload
{
    FCellKey                         Key{};
    std::vector<FCellEntityBlueprint> Entities;
    std::vector<FPackedInstanceCluster> PackedClusters;
};

/// @brief Per-entity delta saved when a `CellScoped` entity is dirty upon cell unload.
struct FEntityStateDelta
{
    FEntityGuid   Guid{};
    std::uint64_t StateWord = 0;
    FVec3d        Position{};
};

/// @brief Accumulated deltas for one cell (multi-dimensional `FCellKey`).
struct FSceneCellDelta
{
    FCellKey                       Key{};
    std::uint32_t                  Revision = 0;
    std::vector<FEntityStateDelta> EntityDeltas;
};

/// @brief Provider callback invoked on the Scene async loader thread to load/decode a cell's payload.
///        Must be thread-safe and must not touch the game-thread ECS registry directly.
using FCellContentLoaderFn = TUniqueFunction<bool(const FCellKey& Key, const FCellDescriptor& Desc,
    FCellContentPayload& OutPayload)>;

/// @brief Read-only render/audio/physics extraction entry (D2 relative space, zero RHI/RDG dependency).
struct FSceneRenderableSnapshotItem
{
    FEntity       Entity{};
    FEntityGuid   Guid{};
    FVec3         RelativePosition{};
    FQuat         Rotation = FQuat::Identity();
    FVec3         Scale{ 1.0f, 1.0f, 1.0f };
    FAabb3        RelativeWorldAabb{};
    std::int32_t  SortingLayer = 0;
    std::int32_t  OrderInLayer = 0;
};

struct FSceneWorldDesc
{
    std::string          Name;
    ESpaceDimType        Dimension         = ESpaceDimType::Space3D;
    ELwcPolicyType       LwcPolicy         = ELwcPolicyType::TileRebase;
    ERebaseAxisMaskType  RebaseAxes        = ERebaseAxisMaskType::XYZ;
    double               TileSize          = KWorldPartitionTileSize;
    double               RebaseThreshold   = KWorldPartitionMaxRelativeOffset * 0.5;
    double               SnapCellSize      = 256.0;
    bool                 bEnablePartition  = true; ///< False for small single-screen 2D/indoor levels
    bool                 bEnableSpatial    = true;
    FSpatialFatAabbConfig SpatialConfig{};
};

struct FSceneFrameBudgets
{
    std::uint32_t MaxLoadsPerFrame       = 8;
    std::uint32_t MaxActivationsPerFrame = 8;
    std::uint32_t MaxUnloadsPerFrame     = 8;
};

struct FSceneWorldStats
{
    std::uint64_t FrameNumber          = 0;
    std::size_t   LiveEntityCount      = 0;
    std::size_t   TrackedGuidCount     = 0;
    std::size_t   ActiveCellCount      = 0;
    std::size_t   LoadedCellCount      = 0;
    std::size_t   PendingAsyncLoads    = 0;
    std::size_t   SavedCellDeltaCount  = 0;
    std::size_t   ActiveClusterCount   = 0;
    std::uint64_t RebaseEventsApplied  = 0;
};

/// @brief Universal Scene World coordinating ECS, WorldPartition, SpatialAccel, LWC, Hierarchy & Streaming.
class ISceneWorld
{
public:
    virtual ~ISceneWorld() = default;

    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;
    [[nodiscard]] virtual ESpaceDimType    GetDimension() const noexcept = 0;

    [[nodiscard]] virtual IECSRegistry&            GetRegistry() noexcept = 0;
    [[nodiscard]] virtual const IECSRegistry&      GetRegistry() const noexcept = 0;
    [[nodiscard]] virtual IWorldPartitionSession*  GetPartition() noexcept = 0;
    [[nodiscard]] virtual const IWorldPartitionSession* GetPartition() const noexcept = 0;
    [[nodiscard]] virtual ISpatialTree*            GetSpatialTree() noexcept = 0;
    [[nodiscard]] virtual const ISpatialTree*      GetSpatialTree() const noexcept = 0;

    // ── Async streaming cell loader hook ──────────────────────────────────────────────────────

    virtual void SetCellContentLoader(FCellContentLoaderFn Loader) = 0;

    /// @brief Drains completed async cell loads from the background mailbox and notifies WorldPartition.
    virtual std::size_t PumpAsyncCellLoads() = 0;

    /// @brief Waits for currently queued background cell loads to finish (tests / loading screens).
    virtual void FlushAsyncCellLoads() = 0;

    // ── Entity creation, identity & hierarchy ─────────────────────────────────────────────────

    [[nodiscard]] virtual FEntity SpawnEntity2D(const FEntityGuid& Guid, const FTransform2D& Local,
        const FVec2& HalfExtents = { 0.5f, 0.5f },
        EEntityStreamingRoleType Role = EEntityStreamingRoleType::GlobalRoaming,
        FPartitionGroupId PartitionGroup = KGlobalPartitionGroup) = 0;

    [[nodiscard]] virtual FEntity SpawnEntity2_5D(const FEntityGuid& Guid, const FTransform2_5D& Local,
        const FVec3& HalfExtents = { 0.5f, 0.5f, 0.5f },
        EEntityStreamingRoleType Role = EEntityStreamingRoleType::GlobalRoaming,
        FPartitionGroupId PartitionGroup = KGlobalPartitionGroup) = 0;

    [[nodiscard]] virtual FEntity SpawnEntity3D(const FEntityGuid& Guid, const FTransform3D& Local,
        const FVec3& HalfExtents = { 0.5f, 0.5f, 0.5f },
        EEntityStreamingRoleType Role = EEntityStreamingRoleType::GlobalRoaming,
        FPartitionGroupId PartitionGroup = KGlobalPartitionGroup) = 0;

    virtual bool DestroyEntity(FEntity Entity) = 0;
    [[nodiscard]] virtual FEntity FindEntityByGuid(const FEntityGuid& Guid) const noexcept = 0;
    virtual bool SetParent(FEntity Child, FEntity Parent) = 0;

    /// @brief Promotes a CellScoped entity to GlobalRoaming so it survives its birth cell unloading.
    virtual bool PromoteToGlobalRoaming(FEntity Entity) = 0;

    /// @brief Marks a CellScoped entity dirty with updated state so it persists across unload/reload.
    virtual bool MarkEntityStateDirty(FEntity Entity, std::uint64_t NewStateWord) = 0;

    // ── Cell Delta inspection & injection (for save/load integration) ─────────────────────────

    [[nodiscard]] virtual const FSceneCellDelta* FindCellDelta(const FCellKey& Key) const noexcept = 0;
    virtual void SetCellDelta(const FSceneCellDelta& Delta) = 0;
    virtual void ClearCellDeltas() = 0;

    // ── Frame execution (boundary + parallel task-graph stages) ───────────────────────────────

    /// @brief Advances one complete frame:
    ///        1. Updates LWC origin & applies any rebase events to spatial index
    ///        2. Drains async cell loads & steps WorldPartition streaming with frame budgets
    ///        3. Propagates local->world transforms by hierarchy depth (in parallel when `Tasks != nullptr`)
    ///        4. Incrementally syncs dirty world bounds into the SpatialTree
    virtual void StepFrame(std::uint64_t FrameNumber, const FVec3d& FocusWorldPos,
        std::span<const FStreamingSourceDesc> Sources,
        const FSceneFrameBudgets& Budgets = {},
        FTaskSystem* Tasks = nullptr) = 0;

    /// @brief Extracts visible/active entities intersecting `RelativeQueryBox` in D2 relative space.
    virtual void ExtractSnapshotInBox(const FAabb3& RelativeQueryBox,
        std::vector<FSceneRenderableSnapshotItem>& OutItems) const = 0;

    [[nodiscard]] virtual FSceneWorldStats GetStats() const noexcept = 0;
};

/// @brief Multi-instance Scene World factory (logical module `"Scene"`).
class ISceneService
{
public:
    virtual ~ISceneService() = default;

    [[nodiscard]] virtual ISceneWorld* CreateWorld(const FSceneWorldDesc& Desc) = 0;
    virtual bool DestroyWorld(ISceneWorld* World) = 0;
    [[nodiscard]] virtual std::size_t GetWorldCount() const noexcept = 0;
};

[[nodiscard]] inline TServiceLease<ISceneService> GetSceneService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<ISceneService>();
}

static_assert(std::is_trivially_copyable_v<FEntityGuidComponent>
        && std::is_trivially_copyable_v<FStreamingRoleComponent>
        && std::is_trivially_copyable_v<FHierarchyComponent>
        && std::is_trivially_copyable_v<FLocalTransform2DComponent>
        && std::is_trivially_copyable_v<FWorldTransform2DComponent>
        && std::is_trivially_copyable_v<FLocalTransform2_5DComponent>
        && std::is_trivially_copyable_v<FWorldTransform2_5DComponent>
        && std::is_trivially_copyable_v<FLocalTransform3DComponent>
        && std::is_trivially_copyable_v<FWorldTransform3DComponent>
        && std::is_trivially_copyable_v<FSpatialBoundsComponent>,
    "All Scene ECS components must stay trivially copyable PODs");

} // namespace Maho
