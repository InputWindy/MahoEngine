// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/IGameplayFeature.h>
#include <SceneFeature/SceneSpatialBridge.h>
#include <SceneFeature/WorldOriginTracker.h>
#include <SceneFeature/PartitionStreamingBridge.h>
#include <SpatialLease/ISpatialLease.h>
#include <SceneComponent/SceneComponents.h>

#include <cstdint>
#include <memory>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Maho
{

/// @brief Read-only render/audio/physics extraction entry (D2 relative space, zero RHI coupling).
struct FSceneSnapshotItem
{
    FEntity      Entity{};
    FEntityGuid  Guid{};
    FVec3        RelativePosition{};
    FQuat        Rotation = FQuat::Identity();
    FVec3        Scale{ 1.0f, 1.0f, 1.0f };
    FAabb3       RelativeWorldAabb{};
    std::int32_t FloorLayer = 0;
};

/// @brief Policy when a parent entity is destroyed via `TSceneFeature::DestroyNode`.
enum class EParentDestroyPolicy : std::uint8_t
{
    DetachChildren  = 0, ///< Children become roots (Depth = 0)
    DestroySubtree  = 1, ///< Recursively destroys all descendants
};

struct FSceneGraphStats
{
    std::size_t   TrackedNodeCount     = 0;
    std::size_t   TrackedGuidCount     = 0;
    std::uint32_t MaxHierarchyDepth    = 0;
    std::uint64_t PropagationCount     = 0;
    std::uint64_t LastUpdatedNodeCount = 0;
};

/// Independent opt-ins. A transform-only world needs no spatial or streaming plugins.
struct FSceneFeatureDesc
{
    bool bSpatialIndex = false;
    bool bWorldPartition = false;
    bool bEditingLeases = false;
    EParentDestroyPolicy ParentDestroyPolicy = EParentDestroyPolicy::DetachChildren;
    ELwcPolicyType OriginPolicy = ELwcPolicyType::Disabled;
    double LwcTileSize = KDefaultLwcTileSize;
    double LwcRebaseThreshold = KDefaultLwcMaxRelativeOffset * 0.5;
    double LwcSnapCellSize = 256.0;
    std::uint32_t SpatialInitialCapacity = 256;
    float SpatialLooseMargin = 0.25f;
    float SpatialLookAhead = 2.0f;
    std::uint32_t MaxLoadsPerFrame = 8;
    std::uint32_t MaxActivationsPerFrame = 8;
    std::uint32_t MaxUnloadsPerFrame = 8;
    FCellCompletionBudget CompletionBudget{};
};

/// Optional, world-local scene management. All public operations are on the gameplay driver.
/// Attach before spawning. Only the feature changes identity and hierarchy. Edit local transforms
/// and local extents via ECS. Do not perform structural edits while ECS tasks hold chunk views.
/// OnTick completes propagation and spatial synchronization before later features run.
/// Detach removes this feature's proxies and caches. Entities remain owned by the registry.
template <ESpaceDimType Dim>
class TSceneFeature final : public IGameplayFeature
{
    using FSpace = TSpaceTraits<Dim>;
    using FLocal = TLocalTransformComponent<Dim>;
    using FWorld = TWorldTransformComponent<Dim>;
    using FExtents = typename FSpace::FRelPos;

public:
    explicit TSceneFeature(FSceneFeatureDesc InDesc = {}) : Desc(InDesc) {}
    TSceneFeature(const TSceneFeature&) = delete;
    TSceneFeature& operator=(const TSceneFeature&) = delete;

    std::string_view GetName() const noexcept override { return "Scene"; }
    const void* GetExclusiveKey() const noexcept override { return TypeToken<TSceneFeature>(); }
    bool CanDetachExternal() const noexcept override
    {
        return !Assembling && (!Placements || Placements->empty());
    }
    std::int32_t GetOrder() const noexcept override { return 10; }
    bool SupportsReplay() const noexcept override { return !Desc.bWorldPartition && !Desc.bEditingLeases; }
    bool OnAttach(const FGameplayContext& Context) override;
    bool ResolveOrigin(const FVec3d& Focus, FGameplayOriginUpdate& Update) override;
    bool OnOriginShift(const FVec3d& Delta) override;
    void OnBeginFrame(const FGameplayTickContext& Context) override;
    void OnTick(const FGameplayTickContext& Context) override;

    // Driver-only views valid until detach, or null for a backend not selected.
    [[nodiscard]] ISpatialIndex* GetSpatialIndex() const noexcept { return Index; }
    [[nodiscard]] IWorldPartitionSession* GetPartition() const noexcept { return Partition; }
    [[nodiscard]] ISpatialLeaseSession* GetLeaseSession() const noexcept { return Editing; }
    [[nodiscard]] FPartitionStreamingBridge* GetStreamingBridge() const noexcept { return Streaming.get(); }
    [[nodiscard]] FWorldOriginTracker& GetOriginTracker() noexcept { return Tracker; }
    void OnDetach(const FGameplayContext& Context) noexcept override;

    [[nodiscard]] FEntity SpawnNode(const FEntityGuid& Guid, const typename FSpace::FTransform& Local,
        FExtents HalfExtents = DefaultHalfExtents(), FChunkGroupId Group = KGlobalChunkGroup);
    /// Adopt a root created directly by ECS with local/world transforms and a hierarchy component.
    bool TrackExistingEntity(FEntity Entity);
    bool DestroyNode(FEntity Entity);
    std::size_t ReconcileDeletedEntities();
    [[nodiscard]] FEntity FindEntityByGuid(const FEntityGuid& Guid) const noexcept;

    bool SetParent(FEntity Child, FEntity Parent);
    [[nodiscard]] FEntity GetParent(FEntity Entity) const noexcept;
    void GetChildren(FEntity Parent, std::vector<FEntity>& OutChildren) const;

    /// Snapshots own all values. Entity is an identifier only, never a retained component reference.
    void ExtractSnapshotInBox(const FAabb3& RelativeQueryBox, std::vector<FSceneSnapshotItem>& OutItems) const;
    void ExtractSnapshotForEntities(std::span<const FEntity> Candidates, std::vector<FSceneSnapshotItem>& OutItems) const;
    [[nodiscard]] FSceneGraphStats GetStats() const noexcept;

private:
    template <ESpaceDimType> friend class TSceneAssembly;
    static constexpr std::uint32_t KMaxDepth = 128;
    static constexpr FExtents DefaultHalfExtents() noexcept
    {
        if constexpr (Dim == ESpaceDimType::Space2D) { return {0.5f, 0.5f}; }
        else { return {0.5f, 0.5f, 0.5f}; }
    }

    // Reverse links survive external destruction long enough to remove stale GUIDs and edges.
    struct FLinks
    {
        FEntityGuid Guid{};
        FEntity Parent = KInvalidEntity;
        std::vector<FEntity> Children;
        std::uint64_t QueuedPass = 0;
    };

    bool IsNode(FEntity Entity) const noexcept;
    void Prune(FEntity Entity);
    void Unlink(FEntity Child, FEntity Parent);
    void UpdateDepth(FEntity Root, std::uint32_t Depth);
    std::uint32_t Height(FEntity Root) const;
    void Propagate(const FWorldOriginState& Origin, FTaskSystem* Tasks, bool Full);
    FSceneSnapshotItem Snapshot(FEntity Entity, const FWorld& World, const FSceneBoundsComponent& Bounds) const;

    bool OpenBackends(const FGameplayContext& Context);
    void CloseBackends() noexcept;
    FSceneFeatureDesc Desc;
    FWorldOriginTracker Tracker;
    std::uint64_t OriginCursor = 0;
    TServiceLease<ISpatialAccelService> SpatialService;
    TServiceLease<IWorldPartitionFactory> PartitionService;
    TServiceLease<ISpatialLeaseService> EditingService;
    TServiceLease<IAsyncRuntime> Async;
    ISpatialIndex* Index = nullptr;
    IWorldPartitionSession* Partition = nullptr;
    ISpatialLeaseSession* Editing = nullptr;
    std::unique_ptr<FPartitionStreamingBridge> Streaming;
    IECSRegistry* Registry = nullptr;
    // One root namespace per live instance in this attachment. A streamed
    // controller may release its reservation after scene teardown.
    using FPlacements = std::unordered_set<FEntityGuid, FEntityGuidHasher>;
    std::shared_ptr<FPlacements> Placements;
    bool Assembling = false;
    TSpatialSyncBridge<FSceneBoundsComponent> Spatial;
    std::unordered_map<FEntityGuid, FEntity, FEntityGuidHasher> ByGuid;
    std::unordered_map<FEntity, FLinks, FEntityHasher> Nodes;
    std::uint64_t LifecycleCursor = 0;
    std::uint64_t LastPropagationVersion = 0;
    FSceneGraphStats Stats{};
};

template <typename TGame>
using TSceneFeatureFor = TSceneFeature<TGame::Dimension>;

} // namespace Maho
