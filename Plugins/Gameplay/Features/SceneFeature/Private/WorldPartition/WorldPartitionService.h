// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "DataLayerEvaluator.h"
#include "SpatialHash.h"
#include "StreamingStateMachine.h"

#include <WorldPartition/IWorldPartition.h>

#include <string>
#include <unordered_map>
#include <vector>

namespace Maho::WorldPartitionDetail
{

class CWorldPartitionSession final : public IWorldPartitionSession
{
public:
    explicit CWorldPartitionSession(std::string InName);
    ~CWorldPartitionSession() override;

    [[nodiscard]] std::string_view GetName() const noexcept override { return Name; }
    void Reset() override;

    bool RegisterGrid(const FGridDesc& Desc) override;
    [[nodiscard]] std::span<const FGridDesc> GetGrids() const noexcept override { return Hash.GetGrids(); }

    bool RegisterCell(const FCellDescriptor& Desc) override;
    bool UnregisterCell(const FCellKey& Key) override;
    void ClearCells() override;
    [[nodiscard]] std::uint32_t GetCellCount() const noexcept override { return Hash.GetCellCount(); }
    [[nodiscard]] const FCellDescriptor* FindCell(const FCellKey& Key) const noexcept override { return Hash.FindCell(Key); }

    bool RegisterDataLayer(const FDataLayerDesc& Desc) override;
    bool SetDataLayerState(std::string_view LayerName, EDataLayerStateType StateType) override;
    [[nodiscard]] EDataLayerStateType GetEffectiveDataLayerState(std::string_view LayerName) const override;
    [[nodiscard]] std::uint32_t GetDataLayerEpoch() const noexcept override { return DataLayers.GetEpoch(); }

    void SetStreamingSources(std::span<const FStreamingSourceDesc> Sources) override;
    void SetActivationSink(ICellActivationSink* InSink) noexcept override;
    std::size_t UpdateStreaming(std::uint32_t MaxLoadsPerFrame,
        std::uint32_t MaxActivationsPerFrame, std::uint32_t MaxUnloadsPerFrame) override;
    bool NotifyCellLoaded(const FCellKey& Key, std::uint64_t LoadGen) override;
    bool NotifyCellLoadFailed(const FCellKey& Key, std::uint64_t LoadGen) override;
    [[nodiscard]] ECellStateType GetCellState(const FCellKey& Key) const override { return StateMachine.GetState(Key); }
    [[nodiscard]] std::uint64_t GetCellLoadGeneration(const FCellKey& Key) const noexcept override
    {
        return StateMachine.GetLoadGeneration(Key);
    }

    void QueryIntersectingCells(const FBox3d& Region, std::vector<FCellKey>& OutCells) const override;
    void QueryCellsAt(const FVec3d& Position, std::vector<FCellKey>& OutCells) const override;

    bool RegisterHlodLayer(const FHlodLayerDesc& Desc) override;
    [[nodiscard]] std::span<const FHlodLayerDesc> GetHlodLayers() const noexcept override { return HlodLayers; }
    [[nodiscard]] std::int32_t FindHlodLayer(std::string_view LayerName) const override;
    [[nodiscard]] FCellKey ComputeHlodProxyCellKey(const FCellKey& SourceKey, std::int32_t HlodLayerIndex) const override;
    [[nodiscard]] std::uint32_t GetHlodProxyCellCount() const noexcept override;
    [[nodiscard]] bool IsHlodProxyCell(const FCellKey& Key) const override;
    [[nodiscard]] bool IsHlodProxyActive(const FCellKey& Key) const override;

    bool RegisterLevelInstance(const FLevelInstanceDesc& Desc) override;
    [[nodiscard]] std::uint32_t GetLevelInstanceCount() const noexcept override
    {
        return static_cast<std::uint32_t>(LevelInstances.size());
    }
    [[nodiscard]] std::span<const FPackedInstanceCluster> GetLevelInstanceClusters(
        const FEntityGuid& InstanceGuid) const override;
    [[nodiscard]] FLevelInstancePackStats GetLevelInstanceStats() const noexcept override;
    [[nodiscard]] bool TryGetLevelInstanceCellKey(const FEntityGuid& InstanceGuid,
        FCellKey& OutKey) const noexcept override;

    [[nodiscard]] FWorldPartitionStats GetStats() const override;
    void EnumerateDataLayers(std::vector<FDataLayerInspectInfo>& OutLayers) const override
    {
        DataLayers.Enumerate(OutLayers);
    }
    void EnumerateCells(std::vector<FCellInspectInfo>& OutCells, bool bNonUnloadedOnly) const override
    {
        StateMachine.EnumerateCells(Hash, OutCells, bNonUnloadedOnly);
    }
    [[nodiscard]] std::span<const FStreamingSourceDesc> GetStreamingSources() const noexcept override
    {
        return Sources;
    }

private:
    struct FRegisteredLevelInstance
    {
        FLevelInstanceDesc Desc;
        FCellKey           CellKey{};
    };

    void NotifySinkUnloadAll() noexcept;
    void Deactivate(const FCellKey& Key) noexcept;
    void Unload(const FCellKey& Key) noexcept;
    void EnsureHlodProxyForSource(const FCellDescriptor& SourceDesc, FCellKey& OutProxyKey);

    std::string                          Name;
    CSpatialHash                         Hash;
    CDataLayerEvaluator                  DataLayers;
    CStreamingStateMachine               StateMachine;
    std::vector<FStreamingSourceDesc>    Sources;
    ICellActivationSink*                 Sink = nullptr;

    std::vector<FHlodLayerDesc>          HlodLayers;
    std::vector<std::uint32_t>           HlodGridIndices;
    std::unordered_map<FEntityGuid, FRegisteredLevelInstance, FEntityGuidHasher> LevelInstances;

    std::uint64_t UpdateCount             = 0;
    std::uint32_t LastLoadCount           = 0;
    std::uint32_t LastActivateCount       = 0;
    std::uint32_t LastDeactivateCount     = 0;
    std::uint32_t LastUnloadCount         = 0;
    std::uint32_t LastLoadFailureCount    = 0;
    std::uint32_t LastHlodActivateCount   = 0;
    std::uint32_t LastHlodDeactivateCount = 0;
    std::uint32_t HlodRollbackCount       = 0;
    std::uint32_t LastHysteresisRetained  = 0;
    std::uint32_t LastPendingCount        = 0;
};

} // namespace Maho::WorldPartitionDetail
