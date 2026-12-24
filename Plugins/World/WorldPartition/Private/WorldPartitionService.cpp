// Copyright (c) 2026 Maho Engine contributors.
#include "WorldPartitionService.h"

#include <WorldPartition/LevelInstancePacker.h>

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace Maho::WorldPartitionDetail
{

CWorldPartitionSession::CWorldPartitionSession(std::string InName)
    : Name(std::move(InName))
{
}

CWorldPartitionSession::~CWorldPartitionSession()
{
    NotifySinkUnloadAll();
    Sink = nullptr;
}

void CWorldPartitionSession::NotifySinkUnloadAll()
{
    if (Sink == nullptr) { return; }
    std::vector<FCellKey> AllKeys;
    AllKeys.reserve(Hash.GetCellCount());
    for (const auto& [K, _] : Hash.GetAllCells()) { AllKeys.push_back(K); }
    std::sort(AllKeys.begin(), AllKeys.end());

    for (const FCellKey& Key : AllKeys)
    {
        const ECellStateType St = StateMachine.GetState(Key);
        if (St == ECellStateType::Activated)
        {
            Sink->OnCellDeactivateRequested(Key);
            StateMachine.SetState(Key, ECellStateType::Loaded);
        }
        if (St == ECellStateType::Activated || St == ECellStateType::Loaded || St == ECellStateType::Loading)
        {
            Sink->OnCellUnloadRequested(Key);
            StateMachine.SetState(Key, ECellStateType::Unloaded);
        }
    }
}

void CWorldPartitionSession::Reset()
{
    NotifySinkUnloadAll();
    Sink = nullptr;
    Hash.Reset();
    DataLayers.Reset();
    StateMachine.Reset();
    Sources.clear();
    HlodLayers.clear();
    HlodGridIndices.clear();
    LevelInstances.clear();
    UpdateCount             = 0;
    LastLoadCount           = 0;
    LastActivateCount       = 0;
    LastDeactivateCount     = 0;
    LastUnloadCount         = 0;
    LastLoadFailureCount    = 0;
    LastHlodActivateCount   = 0;
    LastHlodDeactivateCount = 0;
    HlodRollbackCount       = 0;
    LastHysteresisRetained  = 0;
    LastPendingCount        = 0;
}

bool CWorldPartitionSession::RegisterGrid(const FGridDesc& Desc)
{
    return Hash.AddGrid(Desc);
}

void CWorldPartitionSession::EnsureHlodProxyForSource(const FCellDescriptor& SourceDesc, FCellKey& OutProxyKey)
{
    OutProxyKey = ComputeHlodProxyCellKey(SourceDesc.Key, SourceDesc.HlodLayerIndex);
    if (Hash.FindCell(OutProxyKey) != nullptr)
    {
        return;
    }

    FCellDescriptor Proxy{};
    Proxy.Key            = OutProxyKey;
    Proxy.Bounds         = Hash.CellBoundsOf(OutProxyKey);
    // Keep proxy in base layer (mask = 0) so optional quest layers never hide base-world HLOD.
    Proxy.DataLayerMask  = 0;
    Proxy.Priority       = HlodLayers[static_cast<std::size_t>(SourceDesc.HlodLayerIndex)].Priority;
    Proxy.LoadType       = ECellLoadType::Spatial;
    Proxy.HlodLayerIndex = -1;
    Proxy.bHlodProxy     = true;

    if (Hash.InsertCell(Proxy))
    {
        StateMachine.RegisterCell(Proxy);
    }
}

bool CWorldPartitionSession::RegisterCell(const FCellDescriptor& InDesc)
{
    if (InDesc.Key.GridIndex >= Hash.GetGrids().size())
    {
        return false;
    }
    if (InDesc.HlodLayerIndex >= static_cast<std::int32_t>(HlodLayers.size()))
    {
        return false;
    }

    FCellDescriptor Desc = InDesc;
    if (Desc.LoadType == ECellLoadType::Spatial && !Desc.Bounds.IsValid())
    {
        Desc.Bounds = Hash.CellBoundsOf(Desc.Key);
    }
    if (Desc.HlodLayerIndex >= 0 && !Desc.bHlodProxy)
    {
        EnsureHlodProxyForSource(Desc, Desc.ProxyCellKey);
    }

    if (!Hash.InsertCell(Desc))
    {
        return false;
    }
    StateMachine.RegisterCell(Desc);
    return true;
}

bool CWorldPartitionSession::UnregisterCell(const FCellKey& Key)
{
    if (Hash.FindCell(Key) == nullptr)
    {
        return false;
    }
    const ECellStateType St = StateMachine.GetState(Key);
    if (Sink != nullptr)
    {
        if (St == ECellStateType::Activated)
        {
            Sink->OnCellDeactivateRequested(Key);
        }
        if (St == ECellStateType::Activated || St == ECellStateType::Loaded || St == ECellStateType::Loading)
        {
            Sink->OnCellUnloadRequested(Key);
        }
    }
    StateMachine.UnregisterCell(Key);
    (void)Hash.RemoveCell(Key);

    // Prune any LevelInstances bound to this cell so no stale cell linkage remains.
    for (auto It = LevelInstances.begin(); It != LevelInstances.end(); )
    {
        if (It->second.CellKey == Key) { It = LevelInstances.erase(It); }
        else                           { ++It; }
    }
    return true;
}

void CWorldPartitionSession::ClearCells()
{
    NotifySinkUnloadAll();
    StateMachine.ClearCells();
    Hash.ClearCells();
    LevelInstances.clear();
}

bool CWorldPartitionSession::RegisterDataLayer(const FDataLayerDesc& Desc)
{
    return DataLayers.Register(Desc);
}

bool CWorldPartitionSession::SetDataLayerState(std::string_view LayerName, EDataLayerStateType StateType)
{
    return DataLayers.SetState(LayerName, StateType);
}

EDataLayerStateType CWorldPartitionSession::GetEffectiveDataLayerState(std::string_view LayerName) const
{
    return DataLayers.GetEffectiveState(LayerName);
}

void CWorldPartitionSession::SetStreamingSources(std::span<const FStreamingSourceDesc> InSources)
{
    Sources.assign(InSources.begin(), InSources.end());
}

std::size_t CWorldPartitionSession::UpdateStreaming(std::uint32_t MaxLoadsPerFrame,
    std::uint32_t MaxActivationsPerFrame, std::uint32_t MaxUnloadsPerFrame)
{
    const FStreamingPlan Plan = StateMachine.Plan(Hash, DataLayers, Sources,
        MaxLoadsPerFrame, MaxActivationsPerFrame, MaxUnloadsPerFrame);

    LastLoadCount           = 0;
    LastActivateCount       = 0;
    LastDeactivateCount     = 0;
    LastUnloadCount         = 0;
    LastHlodActivateCount   = 0;
    LastHlodDeactivateCount = 0;
    LastHysteresisRetained  = Plan.HysteresisRetained;
    LastPendingCount        = Plan.PendingCount;

    std::size_t Ops = 0;

    // Phase 1: Deactivate cells leaving activation (ALWAYS before Phase 2 unload — prevents zombie proxy!).
    for (const FCellKey& Key : Plan.ToDeactivate)
    {
        if (StateMachine.GetState(Key) != ECellStateType::Activated) { continue; }
        if (Sink != nullptr) { Sink->OnCellDeactivateRequested(Key); }
        StateMachine.SetState(Key, ECellStateType::Loaded);
        ++LastDeactivateCount;
        ++Ops;
    }

    // Phase 2: Unload cells leaving range (safe because Phase 1 already deactivated any Activated cells).
    for (const FCellKey& Key : Plan.ToUnload)
    {
        const ECellStateType St = StateMachine.GetState(Key);
        if (St == ECellStateType::Unloaded) { continue; }
        if (Sink != nullptr) { Sink->OnCellUnloadRequested(Key); }
        StateMachine.SetState(Key, ECellStateType::Unloaded);
        ++LastUnloadCount;
        ++Ops;
    }

    // Phase 3: Hide HLOD proxies whose source children are already activated.
    for (const FCellKey& Key : Plan.ToDeactivateHlod)
    {
        if (StateMachine.GetState(Key) != ECellStateType::Activated) { continue; }
        if (Sink != nullptr) { Sink->OnCellDeactivateRequested(Key); }
        StateMachine.SetState(Key, ECellStateType::Loaded);
        ++LastHlodDeactivateCount;
        ++Ops;
    }

    // Phase 4: Activate normal cells (copy FCellDescriptor by value for re-entrancy safety!).
    std::vector<FCellKey> ProxiesToVerifyRollback;
    for (const FCellKey& Key : Plan.ToActivate)
    {
        const FCellDescriptor* DescPtr = Hash.FindCell(Key);
        if (DescPtr == nullptr || StateMachine.GetState(Key) != ECellStateType::Loaded) { continue; }
        const FCellDescriptor DescCopy = *DescPtr;

        // Hide its HLOD proxy first if active.
        if (DescCopy.HlodLayerIndex >= 0 && StateMachine.GetState(DescCopy.ProxyCellKey) == ECellStateType::Activated)
        {
            if (Sink != nullptr) { Sink->OnCellDeactivateRequested(DescCopy.ProxyCellKey); }
            StateMachine.SetState(DescCopy.ProxyCellKey, ECellStateType::Loaded);
            ++LastHlodDeactivateCount;
        }

        const bool bActivated = (Sink == nullptr) ? true : Sink->OnCellActivateRequested(Key, DescCopy);
        if (bActivated)
        {
            StateMachine.SetState(Key, ECellStateType::Activated);
            ++LastActivateCount;
            ++Ops;
        }
        else if (DescCopy.HlodLayerIndex >= 0)
        {
            // Defer proxy rollback check until after all sibling activations complete (eliminates ghosting!).
            ProxiesToVerifyRollback.push_back(DescCopy.ProxyCellKey);
        }
    }

    // Deferred HLOD rollback: only reactivate proxy if NO sibling source cell is currently Activated.
    for (const FCellKey& ProxyKey : ProxiesToVerifyRollback)
    {
        if (StateMachine.GetState(ProxyKey) != ECellStateType::Loaded) { continue; }
        if (StateMachine.HasActivatedSourceChild(ProxyKey, Hash)) { continue; }
        const FCellDescriptor* ProxyPtr = Hash.FindCell(ProxyKey);
        if (ProxyPtr == nullptr) { continue; }
        const FCellDescriptor ProxyCopy = *ProxyPtr;
        if (Sink == nullptr || Sink->OnCellActivateRequested(ProxyKey, ProxyCopy))
        {
            StateMachine.SetState(ProxyKey, ECellStateType::Activated);
            ++HlodRollbackCount;
        }
    }

    // Phase 5: Activate HLOD proxies when not covered by source children.
    for (const FCellKey& Key : Plan.ToActivateHlod)
    {
        const FCellDescriptor* DescPtr = Hash.FindCell(Key);
        if (DescPtr == nullptr || StateMachine.GetState(Key) != ECellStateType::Loaded) { continue; }
        if (StateMachine.HasActivatedSourceChild(Key, Hash)) { continue; }
        const FCellDescriptor DescCopy = *DescPtr;

        if (Sink == nullptr || Sink->OnCellActivateRequested(Key, DescCopy))
        {
            StateMachine.SetState(Key, ECellStateType::Activated);
            ++LastHlodActivateCount;
            ++Ops;
        }
    }

    // Phase 6: Issue new Loads — set state to Loading BEFORE calling Sink so synchronous NotifyCellLoaded works!
    for (const FCellKey& Key : Plan.ToLoad)
    {
        const FCellDescriptor* DescPtr = Hash.FindCell(Key);
        if (DescPtr == nullptr || StateMachine.GetState(Key) != ECellStateType::Unloaded) { continue; }
        const FCellDescriptor DescCopy = *DescPtr;
        const std::uint64_t   LoadGen  = StateMachine.BeginLoad(Key);

        if (Sink == nullptr)
        {
            (void)StateMachine.NotifyLoaded(Key, LoadGen);
            ++LastLoadCount;
            ++Ops;
        }
        else if (Sink->OnCellLoadRequested(Key, DescCopy, LoadGen))
        {
            ++LastLoadCount;
            ++Ops;
        }
        else
        {
            (void)StateMachine.NotifyLoadFailed(Key, LoadGen);
            ++LastLoadFailureCount;
        }
    }

    ++UpdateCount;
    return Ops;
}

bool CWorldPartitionSession::NotifyCellLoaded(const FCellKey& Key, std::uint64_t LoadGen)
{
    return StateMachine.NotifyLoaded(Key, LoadGen);
}

bool CWorldPartitionSession::NotifyCellLoadFailed(const FCellKey& Key, std::uint64_t LoadGen)
{
    const bool bOk = StateMachine.NotifyLoadFailed(Key, LoadGen);
    if (bOk) { ++LastLoadFailureCount; }
    return bOk;
}

void CWorldPartitionSession::QueryIntersectingCells(const FBox3d& Region, std::vector<FCellKey>& OutCells) const
{
    Hash.QueryRegion(Region, OutCells);
}

void CWorldPartitionSession::QueryCellsAt(const FVec3d& Position, std::vector<FCellKey>& OutCells) const
{
    Hash.QueryAt(Position, OutCells);
}

bool CWorldPartitionSession::RegisterHlodLayer(const FHlodLayerDesc& Desc)
{
    if (Desc.Name.empty() || !std::isfinite(Desc.CellSize) || !(Desc.CellSize > 0.0)
        || !std::isfinite(Desc.LoadingRange) || !(Desc.LoadingRange > 0.0))
    {
        return false;
    }
    if (FindHlodLayer(Desc.Name) >= 0) { return false; }

    // Validate GridName if specified (inherit its AxisPlane).
    EPartitionAxisPlaneType AxisPlane = EPartitionAxisPlaneType::XZ_Horizontal;
    if (!Desc.GridName.empty())
    {
        const std::int32_t BaseIdx = Hash.FindGridIndex(Desc.GridName);
        if (BaseIdx < 0) { return false; }
        AxisPlane = Hash.GetGrids()[static_cast<std::size_t>(BaseIdx)].AxisPlane;
    }
    else if (!Hash.GetGrids().empty())
    {
        AxisPlane = Hash.GetGrids()[0].AxisPlane;
    }

    FGridDesc ProxyGrid{};
    ProxyGrid.Name         = "__HLOD_" + Desc.Name;
    ProxyGrid.GridType     = EGridType::Landmark;
    ProxyGrid.AxisPlane    = AxisPlane;
    ProxyGrid.CellSize     = Desc.CellSize;
    ProxyGrid.LoadingRange = Desc.LoadingRange;
    ProxyGrid.Priority     = Desc.Priority;
    if (!Hash.AddGrid(ProxyGrid))
    {
        return false;
    }

    const std::uint32_t ProxyGridIdx = static_cast<std::uint32_t>(Hash.GetGrids().size() - 1u);
    HlodLayers.push_back(Desc);
    HlodGridIndices.push_back(ProxyGridIdx);
    return true;
}

std::int32_t CWorldPartitionSession::FindHlodLayer(std::string_view LayerName) const
{
    for (std::size_t I = 0; I < HlodLayers.size(); ++I)
    {
        if (HlodLayers[I].Name == LayerName) { return static_cast<std::int32_t>(I); }
    }
    return -1;
}

FCellKey CWorldPartitionSession::ComputeHlodProxyCellKey(const FCellKey& SourceKey, std::int32_t HlodLayerIndex) const
{
    if (HlodLayerIndex < 0 || static_cast<std::size_t>(HlodLayerIndex) >= HlodGridIndices.size())
    {
        return {};
    }
    const FBox3d SourceBounds = Hash.CellBoundsOf(SourceKey);
    const FVec3d Center       = SourceBounds.IsValid() ? SourceBounds.Center() : FVec3d{};
    return Hash.Quantize(HlodGridIndices[static_cast<std::size_t>(HlodLayerIndex)], 0, Center);
}

std::uint32_t CWorldPartitionSession::GetHlodProxyCellCount() const noexcept
{
    FWorldPartitionStats S{};
    StateMachine.AccumulateStateCounts(S);
    return S.HlodProxyCellCount;
}

bool CWorldPartitionSession::IsHlodProxyCell(const FCellKey& Key) const
{
    const FCellDescriptor* D = Hash.FindCell(Key);
    return D != nullptr && D->bHlodProxy;
}

bool CWorldPartitionSession::IsHlodProxyActive(const FCellKey& Key) const
{
    return IsHlodProxyCell(Key) && StateMachine.GetState(Key) == ECellStateType::Activated;
}

bool CWorldPartitionSession::RegisterLevelInstance(const FLevelInstanceDesc& Desc)
{
    if (!Desc.InstanceGuid.IsValid() || Desc.Clusters.empty() || !Desc.Bounds.IsValid())
    {
        return false;
    }
    if (LevelInstances.find(Desc.InstanceGuid) != LevelInstances.end())
    {
        return false;
    }

    std::int32_t GridIdx = -1;
    if (!Desc.GridName.empty())
    {
        GridIdx = Hash.FindGridIndex(Desc.GridName);
    }
    else if (!Hash.GetGrids().empty())
    {
        GridIdx = 0;
    }
    if (GridIdx < 0)
    {
        return false;
    }

    const FCellKey CellKey = Hash.Quantize(static_cast<std::uint32_t>(GridIdx), 0, Desc.Bounds.Center());
    if (Hash.FindCell(CellKey) == nullptr)
    {
        FCellDescriptor Cell{};
        Cell.Key           = CellKey;
        Cell.Bounds        = Hash.CellBoundsOf(CellKey);
        Cell.DataLayerMask = Desc.DataLayerMask;
        Cell.LoadType      = ECellLoadType::Spatial;
        if (!RegisterCell(Cell))
        {
            return false;
        }
    }

    LevelInstances.emplace(Desc.InstanceGuid, FRegisteredLevelInstance{ Desc, CellKey });
    return true;
}

std::span<const FPackedInstanceCluster> CWorldPartitionSession::GetLevelInstanceClusters(
    const FEntityGuid& InstanceGuid) const
{
    const auto It = LevelInstances.find(InstanceGuid);
    if (It == LevelInstances.end()) { return {}; }
    return It->second.Desc.Clusters;
}

FLevelInstancePackStats CWorldPartitionSession::GetLevelInstanceStats() const noexcept
{
    FLevelInstancePackStats Total{};
    try
    {
        std::unordered_set<FInstanceAssetKey, FInstanceAssetKeyHasher> Meshes;
        std::unordered_set<FInstanceAssetKey, FInstanceAssetKeyHasher> Materials;
        for (const auto& [_, Reg] : LevelInstances)
        {
            Total.SourceInstanceCount += Reg.Desc.SourceInstanceCount;
            Total.ClusterCount        += static_cast<std::uint32_t>(Reg.Desc.Clusters.size());
            for (const FPackedInstanceCluster& C : Reg.Desc.Clusters)
            {
                Total.PackedInstanceCount += C.InstanceCount();
                Meshes.insert(C.MeshKey);
                Materials.insert(C.MaterialKey);
            }
        }
        Total.DistinctMeshCount     = static_cast<std::uint32_t>(Meshes.size());
        Total.DistinctMaterialCount = static_cast<std::uint32_t>(Materials.size());
        Total.DroppedInstanceCount  = (Total.SourceInstanceCount > Total.PackedInstanceCount)
            ? (Total.SourceInstanceCount - Total.PackedInstanceCount) : 0u;
        Total.CompressionRatio      = LevelInstanceCompressionRatio(Total.PackedInstanceCount, Total.ClusterCount);
    }
    catch (...)
    {
    }
    return Total;
}

bool CWorldPartitionSession::TryGetLevelInstanceCellKey(const FEntityGuid& InstanceGuid,
    FCellKey& OutKey) const noexcept
{
    const auto It = LevelInstances.find(InstanceGuid);
    if (It == LevelInstances.end()) { return false; }
    OutKey = It->second.CellKey;
    return true;
}

FWorldPartitionStats CWorldPartitionSession::GetStats() const
{
    FWorldPartitionStats S{};
    S.GridCount               = static_cast<std::uint32_t>(Hash.GetGrids().size());
    S.CellCount               = Hash.GetCellCount();
    StateMachine.AccumulateStateCounts(S);
    S.LastLoadCount           = LastLoadCount;
    S.LastActivateCount       = LastActivateCount;
    S.LastDeactivateCount     = LastDeactivateCount;
    S.LastUnloadCount         = LastUnloadCount;
    S.LastLoadFailureCount    = LastLoadFailureCount;
    S.HysteresisRetainedCount = LastHysteresisRetained;
    S.PendingCount            = LastPendingCount;
    S.DataLayerEpoch          = DataLayers.GetEpoch();
    S.UpdateCount             = UpdateCount;
    S.HlodLayerCount          = static_cast<std::uint32_t>(HlodLayers.size());
    S.LastHlodActivateCount   = LastHlodActivateCount;
    S.LastHlodDeactivateCount = LastHlodDeactivateCount;
    S.HlodRollbackCount       = HlodRollbackCount;

    const FLevelInstancePackStats Li = GetLevelInstanceStats();
    S.LevelInstanceCount  = static_cast<std::uint32_t>(LevelInstances.size());
    S.PackedClusterCount  = Li.ClusterCount;
    S.PackedInstanceCount = Li.PackedInstanceCount;
    S.PackedDroppedCount  = Li.DroppedInstanceCount;
    return S;
}

} // namespace Maho::WorldPartitionDetail
