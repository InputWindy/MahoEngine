// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Runtime/Async/EventChannel.h>
#include <Runtime/Async/ThreadedServer.h>
#include <Scene/IScene.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace Maho::SceneDetail
{

class CSceneWorld final : public ISceneWorld, public ICellActivationSink
{
public:
    CSceneWorld(const FSceneWorldDesc& InDesc,
        IECSRegistry* InRegistry,
        IWorldPartitionSession* InPartition,
        ISpatialTree* InSpatialTree,
        bool bUseAsyncLoader);
    ~CSceneWorld() override;

    void BeginStop() noexcept;
    [[nodiscard]] bool IsStopReady() const noexcept;

    // ── ISceneWorld ───────────────────────────────────────────────────────────────────────────

    [[nodiscard]] std::string_view GetName() const noexcept override { return Desc.Name; }
    [[nodiscard]] ESpaceDimType    GetDimension() const noexcept override { return Desc.Dimension; }

    [[nodiscard]] IECSRegistry&                 GetRegistry() noexcept override { return *Registry; }
    [[nodiscard]] const IECSRegistry&           GetRegistry() const noexcept override { return *Registry; }
    [[nodiscard]] IWorldPartitionSession*       GetPartition() noexcept override { return Partition; }
    [[nodiscard]] const IWorldPartitionSession* GetPartition() const noexcept override { return Partition; }
    [[nodiscard]] ISpatialTree*                 GetSpatialTree() noexcept override { return SpatialTree; }
    [[nodiscard]] const ISpatialTree*           GetSpatialTree() const noexcept override { return SpatialTree; }

    void SetCellContentLoader(FCellContentLoaderFn Loader) override;
    std::size_t PumpAsyncCellLoads() override;
    void FlushAsyncCellLoads() override;

    [[nodiscard]] FEntity SpawnEntity2D(const FEntityGuid& Guid, const FTransform2D& Local,
        const FVec2& HalfExtents, EEntityStreamingRoleType Role,
        FPartitionGroupId PartitionGroup) override;

    [[nodiscard]] FEntity SpawnEntity2_5D(const FEntityGuid& Guid, const FTransform2_5D& Local,
        const FVec3& HalfExtents, EEntityStreamingRoleType Role,
        FPartitionGroupId PartitionGroup) override;

    [[nodiscard]] FEntity SpawnEntity3D(const FEntityGuid& Guid, const FTransform3D& Local,
        const FVec3& HalfExtents, EEntityStreamingRoleType Role,
        FPartitionGroupId PartitionGroup) override;

    bool DestroyEntity(FEntity Entity) override;
    [[nodiscard]] FEntity FindEntityByGuid(const FEntityGuid& Guid) const noexcept override;
    bool SetParent(FEntity Child, FEntity Parent) override;
    bool PromoteToGlobalRoaming(FEntity Entity) override;
    bool MarkEntityStateDirty(FEntity Entity, std::uint64_t NewStateWord) override;

    [[nodiscard]] const FSceneCellDelta* FindCellDelta(const FCellKey& Key) const noexcept override;
    void SetCellDelta(const FSceneCellDelta& Delta) override;
    void ClearCellDeltas() override;

    void StepFrame(std::uint64_t FrameNumber, const FVec3d& FocusWorldPos,
        std::span<const FStreamingSourceDesc> Sources,
        const FSceneFrameBudgets& Budgets,
        FTaskSystem* Tasks) override;

    void ExtractSnapshotInBox(const FAabb3& RelativeQueryBox,
        std::vector<FSceneRenderableSnapshotItem>& OutItems) const override;

    [[nodiscard]] FSceneWorldStats GetStats() const noexcept override;

    // ── ICellActivationSink ───────────────────────────────────────────────────────────────────

    bool OnCellLoadRequested(const FCellKey& Key, const FCellDescriptor& CellDesc) override;
    bool OnCellActivateRequested(const FCellKey& Key, const FCellDescriptor& CellDesc) override;
    void OnCellDeactivateRequested(const FCellKey& Key) override;
    void OnCellUnloadRequested(const FCellKey& Key) override;

    [[nodiscard]] IECSRegistry*           RawRegistry() const noexcept { return Registry; }
    [[nodiscard]] IWorldPartitionSession* RawPartition() const noexcept { return Partition; }
    [[nodiscard]] ISpatialTree*           RawSpatialTree() const noexcept { return SpatialTree; }

private:
    struct FCompletedCellLoad
    {
        FCellKey            Key{};
        FCellContentPayload Payload;
        bool                bSucceeded = false;
    };

    struct FCellBinding
    {
        FPartitionGroupId                   GroupId = KGlobalPartitionGroup;
        bool                                bMaterialized = false;
        bool                                bActive       = false;
        std::vector<FPackedInstanceCluster> Clusters;
    };

    [[nodiscard]] static std::uint64_t PackEntityKey(FEntity Entity) noexcept
    {
        return (static_cast<std::uint64_t>(Entity.Generation) << 32) | static_cast<std::uint64_t>(Entity.Index);
    }

    [[nodiscard]] static FEntity UnpackEntityKey(std::uint64_t Key) noexcept
    {
        return FEntity{ static_cast<std::uint32_t>(Key & 0xFFFFFFFFull),
                        static_cast<std::uint32_t>(Key >> 32) };
    }

    [[nodiscard]] FPartitionGroupId AllocatePartitionGroupForCell(const FCellKey& Key);
    void MaterializeCellPayload(const FCellKey& Key, const FCellContentPayload& Payload);
    void ApplyOriginRebaseEvents();
    void PropagateTransforms(FTaskSystem* Tasks);
    void SyncSpatialBounds();
    void RemoveEntityFromSpatialTree(FEntity Entity);

    FSceneWorldDesc         Desc;
    IECSRegistry*           Registry    = nullptr;
    IWorldPartitionSession* Partition   = nullptr;
    ISpatialTree*           SpatialTree = nullptr;

    std::atomic<bool>                   bStopping{ false };
    std::atomic<std::size_t>            InFlightLoads{ 0 };
    bool                                bHasAsyncServer = false;
    FThreadedServer                     LoaderServer;
    TMailbox<FCompletedCellLoad>        CompletedLoads;

    mutable std::mutex                  LoaderMutex;
    FCellContentLoaderFn                CellLoader;

    std::unordered_map<FEntityGuid, FEntity, FEntityGuidHasher> GuidToEntity;
    std::map<FCellKey, FCellBinding>                            CellBindings;
    std::map<FCellKey, FSceneCellDelta>                         CellDeltas;

    FPartitionGroupId NextPartitionGroupId = 1;
    std::uint64_t     OriginCursor         = 0;
    std::uint64_t     RebaseEventsApplied  = 0;
    std::uint64_t     LastFrameNumber      = 0;
    std::uint64_t     LastSpatialSyncFrame = 0;
};

} // namespace Maho::SceneDetail
