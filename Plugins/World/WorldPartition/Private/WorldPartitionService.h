// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <WorldPartition/IWorldPartition.h>

#include "DataLayerEvaluator.h"
#include "OriginRebaseEventRing.h"
#include "SpatialHash.h"
#include "StreamingStateMachine.h"
#include "WorldOriginTracker.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace Maho::WorldPartitionDetail
{

class CWorldPartitionSession final : public IWorldPartitionSession
{
public:
    explicit CWorldPartitionSession(std::string InName);

    [[nodiscard]] std::string_view GetName() const noexcept override { return Name; }

    void Reset() override;
    void ConfigureLwc(ELwcPolicyType Policy, ERebaseAxisMaskType RebaseAxes,
        double TileSize, double RebaseThreshold, double SnapCellSize = 256.0) override;

    bool RegisterGrid(const FGridDesc& Desc) override;
    [[nodiscard]] std::span<const FGridDesc> GetGrids() const noexcept override { return Grids; }

    bool RegisterCell(const FCellDescriptor& Desc) override;
    bool UnregisterCell(const FCellKey& Key) override;
    void ClearCells() override;
    [[nodiscard]] std::uint32_t GetCellCount() const noexcept override;
    [[nodiscard]] const FCellDescriptor* FindCell(const FCellKey& Key) const noexcept override;

    bool RegisterDataLayer(const FDataLayerDesc& Desc) override;
    bool SetDataLayerState(std::string_view LayerName, EDataLayerStateType StateType) override;
    [[nodiscard]] EDataLayerStateType GetEffectiveDataLayerState(std::string_view LayerName) const override;
    [[nodiscard]] std::uint32_t GetDataLayerEpoch() const noexcept override;

    void SetStreamingSources(std::span<const FStreamingSourceDesc> Sources) override;
    void SetActivationSink(ICellActivationSink* Sink) override;
    std::size_t UpdateStreaming(std::uint32_t MaxLoadsPerFrame,
        std::uint32_t MaxActivationsPerFrame, std::uint32_t MaxUnloadsPerFrame) override;
    bool NotifyCellLoaded(const FCellKey& Key) override;
    [[nodiscard]] ECellStateType GetCellState(const FCellKey& Key) const override;

    void QueryIntersectingCells(const FBox3d& Region, std::vector<FCellKey>& OutCells) const override;
    void QueryCellsAt(const FVec3d& Position, std::vector<FCellKey>& OutCells) const override;

    void UpdateWorldOrigin(const FVec3d& FocusWorldPos) override;
    [[nodiscard]] FWorldOriginState GetWorldOriginState() const override;
    [[nodiscard]] FVec3 ToRelative(const FVec3d& Absolute) const override;
    [[nodiscard]] FVec3d ToAbsolute(const FVec3& Relative) const override;

    [[nodiscard]] std::size_t ReadOriginRebaseEvents(std::uint64_t& InOutCursor,
        std::vector<FWorldOriginRebaseEvent>& OutEvents) const override;
    [[nodiscard]] std::uint64_t GetOriginRebaseEventSequence() const noexcept override;
    [[nodiscard]] std::uint32_t GetOriginRebaseEventCount() const noexcept override;

    bool RegisterHlodLayer(const FHlodLayerDesc& Desc) override;
    [[nodiscard]] std::span<const FHlodLayerDesc> GetHlodLayers() const noexcept override { return HlodLayers; }
    [[nodiscard]] std::int32_t FindHlodLayer(std::string_view LayerName) const override;
    [[nodiscard]] FCellKey ComputeHlodProxyCellKey(const FCellKey& SourceKey,
        std::int32_t HlodLayerIndex) const override;
    [[nodiscard]] std::uint32_t GetHlodProxyCellCount() const noexcept override;
    [[nodiscard]] bool IsHlodProxyCell(const FCellKey& Key) const override;
    [[nodiscard]] bool IsHlodProxyActive(const FCellKey& Key) const override;

    bool RegisterLevelInstance(const FLevelInstanceDesc& Desc) override;
    [[nodiscard]] std::uint32_t GetLevelInstanceCount() const noexcept override;
    [[nodiscard]] std::span<const FPackedInstanceCluster> GetLevelInstanceClusters(
        const FEntityGuid& InstanceGuid) const override;
    [[nodiscard]] FLevelInstancePackStats GetLevelInstanceStats() const noexcept override;
    [[nodiscard]] FCellKey GetLevelInstanceCellKey(const FEntityGuid& InstanceGuid) const override;

    [[nodiscard]] FWorldPartitionStats GetStats() const override;

private:
    struct FRegisteredLevelInstance
    {
        FLevelInstanceDesc Desc;
        FCellKey           CellKey{};
    };

    void EnsureHlodProxyChainRegistered(const FCellKey& ProxyKey, std::int32_t HlodLayerIndex,
        std::uint64_t DataLayerMask);
    [[nodiscard]] std::int32_t FindGridIndexByName(std::string_view GridName) const noexcept;

    std::string                          Name;
    std::vector<FGridDesc>               Grids;
    std::vector<FHlodLayerDesc>          HlodLayers;
    std::vector<FStreamingSourceDesc>    Sources;
    CSpatialHash                         SpatialHash;
    CDataLayerEvaluator                  DataLayers;
    CStreamingStateMachine               StateMachine;
    CWorldOriginTracker                  OriginTracker;
    COriginRebaseEventRing               OriginRebaseRing;
    ICellActivationSink*                 Sink = nullptr;

    std::map<FEntityGuid, FRegisteredLevelInstance> LevelInstances;

    std::uint64_t UpdateCount             = 0;
    std::uint32_t LastLoadCount           = 0;
    std::uint32_t LastActivateCount       = 0;
    std::uint32_t LastDeactivateCount     = 0;
    std::uint32_t LastUnloadCount         = 0;
    std::uint32_t LastHlodActivateCount   = 0;
    std::uint32_t LastHlodDeactivateCount = 0;
    std::uint32_t HlodFailoverCount       = 0;
    std::uint32_t HlodRollbackCount       = 0;
    std::uint32_t LastHysteresisRetained  = 0;
    std::uint32_t LastPendingCount        = 0;
};

} // namespace Maho::WorldPartitionDetail
