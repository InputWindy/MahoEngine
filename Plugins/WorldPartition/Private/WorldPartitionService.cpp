// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include "WorldPartitionService.h"

#include <WorldPartition/LevelInstancePacker.h>

#include <algorithm>
#include <cmath>
#include <set>

namespace Maho::WorldPartitionDetail
{

CWorldPartitionSession::CWorldPartitionSession(std::string InName)
    : Name(std::move(InName))
{
}

void CWorldPartitionSession::Reset()
{
    Grids.clear();
    HlodLayers.clear();
    Sources.clear();
    SpatialHash.Reset();
    DataLayers.Reset();
    StateMachine.Reset();
    OriginTracker.Reset();
    OriginRebaseRing.ClearRetainingSequence();
    LevelInstances.clear();
    UpdateCount             = 0;
    LastLoadCount           = 0;
    LastActivateCount       = 0;
    LastDeactivateCount     = 0;
    LastUnloadCount         = 0;
    LastHlodActivateCount   = 0;
    LastHlodDeactivateCount = 0;
    HlodFailoverCount       = 0;
    HlodRollbackCount       = 0;
    LastHysteresisRetained  = 0;
    LastPendingCount        = 0;
}

void CWorldPartitionSession::ConfigureLwc(ELwcPolicyType Policy, ERebaseAxisMaskType RebaseAxes,
    double TileSize, double RebaseThreshold, double SnapCellSize)
{
    OriginTracker.Configure(Policy, RebaseAxes, TileSize, RebaseThreshold, SnapCellSize);
}

std::int32_t CWorldPartitionSession::FindGridIndexByName(std::string_view GridName) const noexcept
{
    for (std::size_t I = 0; I < Grids.size(); ++I)
    {
        if (Grids[I].Name == GridName)
        {
            return static_cast<std::int32_t>(I);
        }
    }
    return -1;
}

bool CWorldPartitionSession::RegisterGrid(const FGridDesc& Desc)
{
    if (Desc.Name.empty() || !(Desc.CellSize > 0.0) || !std::isfinite(Desc.CellSize)
        || !(Desc.LoadingRange >= Desc.CellSize) || !std::isfinite(Desc.LoadingRange)
        || Desc.LevelCount < 1 || Desc.LevelCount > 32)
    {
        return false;
    }
    if (FindGridIndexByName(Desc.Name) >= 0)
    {
        return false;
    }
    Grids.push_back(Desc);
    return true;
}

bool CWorldPartitionSession::RegisterHlodLayer(const FHlodLayerDesc& Desc)
{
    if (Desc.Name.empty() || !(Desc.CellSize > 0.0) || !std::isfinite(Desc.CellSize)
        || !(Desc.LoadingRange > 0.0) || !std::isfinite(Desc.LoadingRange))
    {
        return false;
    }
    if (FindHlodLayer(Desc.Name) >= 0)
    {
        return false;
    }
    if (!Desc.ParentLayerName.empty())
    {
        if (Desc.ParentLayerName == Desc.Name || FindHlodLayer(Desc.ParentLayerName) < 0)
        {
            return false;
        }
    }
    HlodLayers.push_back(Desc);
    return true;
}

std::int32_t CWorldPartitionSession::FindHlodLayer(std::string_view LayerName) const
{
    for (std::size_t I = 0; I < HlodLayers.size(); ++I)
    {
        if (HlodLayers[I].Name == LayerName)
        {
            return static_cast<std::int32_t>(I);
        }
    }
    return -1;
}

FCellKey CWorldPartitionSession::ComputeHlodProxyCellKey(const FCellKey& SourceKey,
    std::int32_t HlodLayerIndex) const
{
    if (SourceKey.GridIndex >= Grids.size()
        || HlodLayerIndex < 0 || static_cast<std::size_t>(HlodLayerIndex) >= HlodLayers.size())
    {
        return SourceKey;
    }

    const FGridDesc& Grid      = Grids[SourceKey.GridIndex];
    const FHlodLayerDesc& Layer = HlodLayers[static_cast<std::size_t>(HlodLayerIndex)];

    std::int32_t TargetLevel = SourceKey.Level;
    while (TargetLevel + 1 < Grid.LevelCount && GridCellSizeAtLevel(Grid, TargetLevel) < Layer.CellSize)
    {
        ++TargetLevel;
    }
    if (TargetLevel <= SourceKey.Level)
    {
        return SourceKey;
    }

    const FBox3d SrcBounds = CellBoundsOf(Grid, SourceKey.Level, SourceKey.CoordX, SourceKey.CoordY, SourceKey.CoordZ);
    const FVec3d Center    = SrcBounds.Center();
    const FCellCoord3 C    = QuantizeToLevel(Grid, TargetLevel, Center);
    return FCellKey{ SourceKey.GridIndex, TargetLevel, C.X, C.Y, C.Z };
}

void CWorldPartitionSession::EnsureHlodProxyChainRegistered(const FCellKey& ProxyKey,
    std::int32_t HlodLayerIndex, std::uint64_t DataLayerMask)
{
    if (HlodLayerIndex < 0 || static_cast<std::size_t>(HlodLayerIndex) >= HlodLayers.size()
        || ProxyKey.GridIndex >= Grids.size())
    {
        return;
    }

    if (StateMachine.Contains(ProxyKey))
    {
        (void)StateMachine.MergeDataLayerMask(ProxyKey, DataLayerMask);
        const auto* Existing = StateMachine.Find(ProxyKey);
        if (Existing != nullptr && Existing->ProxyCellKey != ProxyKey)
        {
            const std::int32_t ParentIdx = FindHlodLayer(HlodLayers[static_cast<std::size_t>(HlodLayerIndex)].ParentLayerName);
            if (ParentIdx >= 0)
            {
                EnsureHlodProxyChainRegistered(Existing->ProxyCellKey, ParentIdx, DataLayerMask);
            }
        }
        return;
    }

    const FGridDesc& Grid = Grids[ProxyKey.GridIndex];
    const FHlodLayerDesc& Layer = HlodLayers[static_cast<std::size_t>(HlodLayerIndex)];

    FCellDescriptor ProxyDesc{};
    ProxyDesc.Key            = ProxyKey;
    ProxyDesc.Bounds         = CellBoundsOf(Grid, ProxyKey.Level, ProxyKey.CoordX, ProxyKey.CoordY, ProxyKey.CoordZ);
    ProxyDesc.DataLayerMask  = DataLayerMask;
    ProxyDesc.LoadType       = ECellLoadType::Spatial;
    ProxyDesc.HlodLayerIndex = HlodLayerIndex;
    ProxyDesc.bHlodProxy     = true;
    ProxyDesc.ProxyCellKey   = ProxyKey;

    const std::int32_t ParentIdx = Layer.ParentLayerName.empty() ? -1 : FindHlodLayer(Layer.ParentLayerName);
    if (ParentIdx >= 0)
    {
        const FCellKey ParentKey = ComputeHlodProxyCellKey(ProxyKey, ParentIdx);
        if (ParentKey != ProxyKey)
        {
            ProxyDesc.ProxyCellKey = ParentKey;
            EnsureHlodProxyChainRegistered(ParentKey, ParentIdx, DataLayerMask);
        }
    }

    if (SpatialHash.Insert(ProxyDesc.Key, ProxyDesc.Bounds))
    {
        (void)StateMachine.Register(ProxyDesc);
    }
}

bool CWorldPartitionSession::RegisterCell(const FCellDescriptor& InDesc)
{
    if (InDesc.Key.GridIndex >= Grids.size())
    {
        return false;
    }
    const FGridDesc& Grid = Grids[InDesc.Key.GridIndex];
    if (InDesc.Key.Level < 0 || InDesc.Key.Level >= Grid.LevelCount)
    {
        return false;
    }
    if (!InDesc.Bounds.IsValid() || StateMachine.Contains(InDesc.Key))
    {
        return false;
    }

    // Validate bounds center maps to the declared key coordinate.
    const FCellCoord3 Expected = QuantizeToLevel(Grid, InDesc.Key.Level, InDesc.Bounds.Center());
    if (Expected.X != InDesc.Key.CoordX || Expected.Y != InDesc.Key.CoordY || Expected.Z != InDesc.Key.CoordZ)
    {
        return false;
    }

    FCellDescriptor Desc = InDesc;
    Desc.ProxyCellKey    = Desc.Key;

    if (!Desc.bHlodProxy && Desc.LoadType == ECellLoadType::Spatial && Desc.HlodLayerIndex >= 0)
    {
        if (static_cast<std::size_t>(Desc.HlodLayerIndex) >= HlodLayers.size())
        {
            return false;
        }
        const FCellKey DerivedProxy = ComputeHlodProxyCellKey(Desc.Key, Desc.HlodLayerIndex);
        const bool bCallerSpecified = !(InDesc.ProxyCellKey == FCellKey{});
        if (bCallerSpecified && InDesc.ProxyCellKey != DerivedProxy && InDesc.ProxyCellKey != Desc.Key)
        {
            return false;
        }
        Desc.ProxyCellKey = DerivedProxy;
        if (DerivedProxy != Desc.Key)
        {
            EnsureHlodProxyChainRegistered(DerivedProxy, Desc.HlodLayerIndex, Desc.DataLayerMask);
        }
    }

    if (!SpatialHash.Insert(Desc.Key, Desc.Bounds))
    {
        return false;
    }
    if (!StateMachine.Register(Desc))
    {
        (void)SpatialHash.Remove(Desc.Key);
        return false;
    }
    return true;
}

bool CWorldPartitionSession::UnregisterCell(const FCellKey& Key)
{
    if (!StateMachine.Contains(Key))
    {
        return false;
    }
    const ECellStateType State = StateMachine.GetState(Key);
    if (Sink != nullptr)
    {
        if (State == ECellStateType::Activated)
        {
            Sink->OnCellDeactivateRequested(Key);
        }
        if (State == ECellStateType::Activated || State == ECellStateType::Loaded
            || State == ECellStateType::Loading)
        {
            (void)StateMachine.SetState(Key, ECellStateType::Unloading);
            Sink->OnCellUnloadRequested(Key);
        }
    }
    (void)SpatialHash.Remove(Key);
    return StateMachine.Unregister(Key);
}

void CWorldPartitionSession::ClearCells()
{
    SpatialHash.Reset();
    StateMachine.Clear();
    LevelInstances.clear();
}

std::uint32_t CWorldPartitionSession::GetCellCount() const noexcept
{
    return static_cast<std::uint32_t>(StateMachine.GetCellCount());
}

const FCellDescriptor* CWorldPartitionSession::FindCell(const FCellKey& Key) const noexcept
{
    return StateMachine.Find(Key);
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

std::uint32_t CWorldPartitionSession::GetDataLayerEpoch() const noexcept
{
    return DataLayers.GetEpoch();
}

void CWorldPartitionSession::SetStreamingSources(std::span<const FStreamingSourceDesc> InSources)
{
    Sources.assign(InSources.begin(), InSources.end());
}

void CWorldPartitionSession::SetActivationSink(ICellActivationSink* InSink)
{
    Sink = InSink;
}

std::size_t CWorldPartitionSession::UpdateStreaming(std::uint32_t MaxLoadsPerFrame,
    std::uint32_t MaxActivationsPerFrame, std::uint32_t MaxUnloadsPerFrame)
{
    ++UpdateCount;
    LastLoadCount           = 0;
    LastActivateCount       = 0;
    LastDeactivateCount     = 0;
    LastUnloadCount         = 0;
    LastHlodActivateCount   = 0;
    LastHlodDeactivateCount = 0;

    FStreamingPlan Plan;
    StateMachine.Plan(Grids, Sources, DataLayers, HlodLayers,
        MaxLoadsPerFrame, MaxActivationsPerFrame, MaxUnloadsPerFrame,
        KWorldPartitionUnloadHysteresisRatio, Plan);

    LastHysteresisRetained = Plan.HysteresisRetainedCount;
    LastPendingCount       = Plan.PendingCount;

    std::size_t Executed = 0;
    std::set<FCellKey> DeactivatedProxiesThisFrame;

    // Phase 1: Unload
    for (const FCellKey& Key : Plan.ToUnload)
    {
        (void)StateMachine.SetState(Key, ECellStateType::Unloading);
        if (Sink != nullptr)
        {
            Sink->OnCellUnloadRequested(Key);
        }
        (void)StateMachine.SetState(Key, ECellStateType::Unloaded);
        ++LastUnloadCount;
        ++Executed;
    }

    // Phase 2: Deactivate HLOD proxies BEFORE activating source cells (zero ghosting)
    for (const FCellKey& ProxyKey : Plan.ToDeactivateHlod)
    {
        if (Sink != nullptr)
        {
            Sink->OnCellDeactivateRequested(ProxyKey);
        }
        (void)StateMachine.SetState(ProxyKey, ECellStateType::Loaded);
        DeactivatedProxiesThisFrame.insert(ProxyKey);
        ++LastHlodDeactivateCount;
        ++HlodFailoverCount;
        ++Executed;
    }

    // Phase 3: Deactivate source cells
    for (const FCellKey& Key : Plan.ToDeactivate)
    {
        if (Sink != nullptr)
        {
            Sink->OnCellDeactivateRequested(Key);
        }
        (void)StateMachine.SetState(Key, ECellStateType::Loaded);
        ++LastDeactivateCount;
        ++Executed;
    }

    // Phase 4: Activate source cells (rollback deactivated proxy if sink refuses -> zero holes)
    for (const FCellKey& Key : Plan.ToActivate)
    {
        const FCellDescriptor* Desc = StateMachine.Find(Key);
        if (Desc == nullptr) { continue; }
        const bool bAccepted = (Sink == nullptr) || Sink->OnCellActivateRequested(Key, *Desc);
        if (bAccepted)
        {
            (void)StateMachine.SetState(Key, ECellStateType::Activated);
            ++LastActivateCount;
            ++Executed;
        }
        else if (Desc->ProxyCellKey != Key && DeactivatedProxiesThisFrame.count(Desc->ProxyCellKey) != 0)
        {
            if (!StateMachine.HasVisibleDescendant(Desc->ProxyCellKey))
            {
                const FCellDescriptor* ProxyDesc = StateMachine.Find(Desc->ProxyCellKey);
                if (ProxyDesc != nullptr && (Sink == nullptr || Sink->OnCellActivateRequested(Desc->ProxyCellKey, *ProxyDesc)))
                {
                    (void)StateMachine.SetState(Desc->ProxyCellKey, ECellStateType::Activated);
                    DeactivatedProxiesThisFrame.erase(Desc->ProxyCellKey);
                    ++HlodRollbackCount;
                }
            }
        }
    }

    // Phase 5: Activate HLOD proxies AFTER source deactivation (zero distant holes)
    for (const FCellKey& ProxyKey : Plan.ToActivateHlod)
    {
        const FCellDescriptor* Desc = StateMachine.Find(ProxyKey);
        if (Desc == nullptr) { continue; }
        if (StateMachine.HasVisibleDescendant(ProxyKey)) { continue; }
        const bool bAccepted = (Sink == nullptr) || Sink->OnCellActivateRequested(ProxyKey, *Desc);
        if (bAccepted)
        {
            (void)StateMachine.SetState(ProxyKey, ECellStateType::Activated);
            ++LastHlodActivateCount;
            ++HlodFailoverCount;
            ++Executed;
        }
    }

    // Phase 6: Load
    for (const FCellKey& Key : Plan.ToLoad)
    {
        const FCellDescriptor* Desc = StateMachine.Find(Key);
        if (Desc == nullptr) { continue; }
        const bool bAccepted = (Sink == nullptr) || Sink->OnCellLoadRequested(Key, *Desc);
        if (bAccepted)
        {
            (void)StateMachine.SetState(Key, ECellStateType::Loading);
            ++LastLoadCount;
            ++Executed;
        }
    }

    return Executed;
}

bool CWorldPartitionSession::NotifyCellLoaded(const FCellKey& Key)
{
    return StateMachine.NotifyLoaded(Key);
}

ECellStateType CWorldPartitionSession::GetCellState(const FCellKey& Key) const
{
    return StateMachine.GetState(Key);
}

void CWorldPartitionSession::QueryIntersectingCells(const FBox3d& Region,
    std::vector<FCellKey>& OutCells) const
{
    OutCells.clear();
    SpatialHash.Query(Region, Grids, OutCells);
    std::sort(OutCells.begin(), OutCells.end());
    OutCells.erase(std::unique(OutCells.begin(), OutCells.end()), OutCells.end());
}

void CWorldPartitionSession::QueryCellsAt(const FVec3d& Position, std::vector<FCellKey>& OutCells) const
{
    OutCells.clear();
    SpatialHash.QueryCoordsAt(Position, Grids, OutCells);
    std::sort(OutCells.begin(), OutCells.end());
    OutCells.erase(std::unique(OutCells.begin(), OutCells.end()), OutCells.end());
}

void CWorldPartitionSession::UpdateWorldOrigin(const FVec3d& FocusWorldPos)
{
    const FWorldOriginState OldState = OriginTracker.GetState();
    if (OriginTracker.Update(FocusWorldPos))
    {
        const FWorldOriginState NewState = OriginTracker.GetState();
        (void)OriginRebaseRing.Push(OldState.Origin, NewState.Origin, FocusWorldPos, NewState.RebaseCount);
    }
}

FWorldOriginState CWorldPartitionSession::GetWorldOriginState() const
{
    return OriginTracker.GetState();
}

FVec3 CWorldPartitionSession::ToRelative(const FVec3d& Absolute) const
{
    return OriginTracker.GetState().ToRelativeFloat(Absolute);
}

FVec3d CWorldPartitionSession::ToAbsolute(const FVec3& Relative) const
{
    return OriginTracker.GetState().ToAbsoluteDouble(Relative);
}

std::size_t CWorldPartitionSession::ReadOriginRebaseEvents(std::uint64_t& InOutCursor,
    std::vector<FWorldOriginRebaseEvent>& OutEvents) const
{
    return OriginRebaseRing.ReadSince(InOutCursor, OutEvents);
}

std::uint64_t CWorldPartitionSession::GetOriginRebaseEventSequence() const noexcept
{
    return OriginRebaseRing.GetLatestSequence();
}

std::uint32_t CWorldPartitionSession::GetOriginRebaseEventCount() const noexcept
{
    return OriginRebaseRing.GetEventCount();
}

std::uint32_t CWorldPartitionSession::GetHlodProxyCellCount() const noexcept
{
    return static_cast<std::uint32_t>(StateMachine.GetHlodProxyCount());
}

bool CWorldPartitionSession::IsHlodProxyCell(const FCellKey& Key) const
{
    return StateMachine.IsHlodProxy(Key);
}

bool CWorldPartitionSession::IsHlodProxyActive(const FCellKey& Key) const
{
    return StateMachine.IsHlodProxy(Key) && StateMachine.GetState(Key) == ECellStateType::Activated;
}

bool CWorldPartitionSession::RegisterLevelInstance(const FLevelInstanceDesc& Desc)
{
    if (!Desc.InstanceGuid.IsValid() || Desc.Clusters.empty()
        || LevelInstances.find(Desc.InstanceGuid) != LevelInstances.end())
    {
        return false;
    }
    for (const FPackedInstanceCluster& Cluster : Desc.Clusters)
    {
        if (!Cluster.IsValid())
        {
            return false;
        }
    }

    const std::int32_t GridIdx = FindGridIndexByName(Desc.GridName);
    if (GridIdx < 0)
    {
        return false;
    }

    const FGridDesc& Grid = Grids[static_cast<std::size_t>(GridIdx)];
    const FVec3d Anchor   = Desc.Bounds.IsValid() ? Desc.Bounds.Center() : Desc.Translation;
    const FCellCoord3 C   = QuantizeToLevel(Grid, 0, Anchor);
    const FCellKey Key{ static_cast<std::uint32_t>(GridIdx), 0, C.X, C.Y, C.Z };

    if (!StateMachine.Contains(Key))
    {
        FCellDescriptor Cell{};
        Cell.Key           = Key;
        Cell.Bounds        = CellBoundsOf(Grid, 0, C.X, C.Y, C.Z);
        Cell.DataLayerMask = Desc.DataLayerMask;
        Cell.InstanceCount = Desc.SourceInstanceCount;
        Cell.LoadType      = ECellLoadType::Spatial;
        if (!RegisterCell(Cell))
        {
            return false;
        }
    }

    LevelInstances.emplace(Desc.InstanceGuid, FRegisteredLevelInstance{ Desc, Key });
    return true;
}

std::uint32_t CWorldPartitionSession::GetLevelInstanceCount() const noexcept
{
    return static_cast<std::uint32_t>(LevelInstances.size());
}

std::span<const FPackedInstanceCluster> CWorldPartitionSession::GetLevelInstanceClusters(
    const FEntityGuid& InstanceGuid) const
{
    const auto It = LevelInstances.find(InstanceGuid);
    return (It != LevelInstances.end()) ? std::span<const FPackedInstanceCluster>(It->second.Desc.Clusters)
                                        : std::span<const FPackedInstanceCluster>{};
}

FLevelInstancePackStats CWorldPartitionSession::GetLevelInstanceStats() const noexcept
{
    FLevelInstancePackStats Total{};
    for (const auto& [Guid, Entry] : LevelInstances)
    {
        const FLevelInstancePackStats S = EvaluateLevelInstancePackStats(Entry.Desc);
        Total.SourceInstanceCount += S.SourceInstanceCount;
        Total.ClusterCount        += S.ClusterCount;
        Total.PackedInstanceCount += S.PackedInstanceCount;
        Total.DroppedInstanceCount += S.DroppedInstanceCount;
    }
    Total.CompressionRatio = LevelInstanceCompressionRatio(Total.PackedInstanceCount, Total.ClusterCount);
    return Total;
}

FCellKey CWorldPartitionSession::GetLevelInstanceCellKey(const FEntityGuid& InstanceGuid) const
{
    const auto It = LevelInstances.find(InstanceGuid);
    return (It != LevelInstances.end()) ? It->second.CellKey : FCellKey{};
}

FWorldPartitionStats CWorldPartitionSession::GetStats() const
{
    FWorldPartitionStats S{};
    S.GridCount = static_cast<std::uint32_t>(Grids.size());
    S.CellCount = static_cast<std::uint32_t>(StateMachine.GetCellCount());

    for (const auto& [Key, Rt] : StateMachine.GetCells())
    {
        switch (Rt.StateType)
        {
        case ECellStateType::Unloaded:  ++S.UnloadedCount;  break;
        case ECellStateType::Loading:   ++S.LoadingCount;   break;
        case ECellStateType::Loaded:    ++S.LoadedCount;    break;
        case ECellStateType::Activated: ++S.ActivatedCount; break;
        case ECellStateType::Unloading: ++S.UnloadingCount; break;
        }
        if (Rt.Desc.bHlodProxy)
        {
            ++S.HlodProxyCellCount;
            if (Rt.StateType == ECellStateType::Activated) { ++S.HlodProxyActivatedCount; }
            else if (Rt.StateType == ECellStateType::Loaded) { ++S.HlodProxyLoadedCount; }
        }
    }

    S.LastLoadCount           = LastLoadCount;
    S.LastActivateCount       = LastActivateCount;
    S.LastDeactivateCount     = LastDeactivateCount;
    S.LastUnloadCount         = LastUnloadCount;
    S.HysteresisRetainedCount = LastHysteresisRetained;
    S.PendingCount            = LastPendingCount;
    S.DataLayerEpoch          = DataLayers.GetEpoch();
    S.UpdateCount             = UpdateCount;

    const FWorldOriginState Origin = OriginTracker.GetState();
    S.WorldOriginX = Origin.Origin.X;
    S.WorldOriginY = Origin.Origin.Y;
    S.WorldOriginZ = Origin.Origin.Z;
    S.TileSize     = Origin.TileSize;
    S.RebaseCount  = Origin.RebaseCount;

    S.HlodLayerCount          = static_cast<std::uint32_t>(HlodLayers.size());
    S.LastHlodActivateCount   = LastHlodActivateCount;
    S.LastHlodDeactivateCount = LastHlodDeactivateCount;
    S.HlodFailoverCount       = HlodFailoverCount;
    S.HlodRollbackCount       = HlodRollbackCount;

    const FLevelInstancePackStats PackStats = GetLevelInstanceStats();
    S.LevelInstanceCount  = static_cast<std::uint32_t>(LevelInstances.size());
    S.PackedClusterCount  = PackStats.ClusterCount;
    S.PackedInstanceCount = PackStats.PackedInstanceCount;
    S.PackedDroppedCount  = PackStats.DroppedInstanceCount;

    S.OriginRebaseEventSequence = OriginRebaseRing.GetLatestSequence();
    S.OriginRebaseEventCount    = OriginRebaseRing.GetEventCount();
    return S;
}

} // namespace Maho::WorldPartitionDetail
