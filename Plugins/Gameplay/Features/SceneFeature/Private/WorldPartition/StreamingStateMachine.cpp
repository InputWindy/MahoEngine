// Copyright (c) 2026 Maho Engine contributors.
#include "StreamingStateMachine.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace Maho::WorldPartitionDetail
{
namespace
{

[[nodiscard]] double DistanceSqToCell(const FGridDesc& Grid, const FBox3d& Bounds, const FVec3d& Pos) noexcept
{
    switch (Grid.AxisPlane)
    {
    case EPartitionAxisPlaneType::X_Strip:
    {
        const double Dx = (Pos.X < Bounds.Min.X) ? (Bounds.Min.X - Pos.X)
            : ((Pos.X > Bounds.Max.X) ? (Pos.X - Bounds.Max.X) : 0.0);
        return Dx * Dx;
    }
    case EPartitionAxisPlaneType::XY_2D:
    case EPartitionAxisPlaneType::XY_Horizontal:
    {
        const double Dx = (Pos.X < Bounds.Min.X) ? (Bounds.Min.X - Pos.X)
            : ((Pos.X > Bounds.Max.X) ? (Pos.X - Bounds.Max.X) : 0.0);
        const double Dy = (Pos.Y < Bounds.Min.Y) ? (Bounds.Min.Y - Pos.Y)
            : ((Pos.Y > Bounds.Max.Y) ? (Pos.Y - Bounds.Max.Y) : 0.0);
        return Dx * Dx + Dy * Dy;
    }
    case EPartitionAxisPlaneType::XZ_Horizontal:
    {
        const double Dx = (Pos.X < Bounds.Min.X) ? (Bounds.Min.X - Pos.X)
            : ((Pos.X > Bounds.Max.X) ? (Pos.X - Bounds.Max.X) : 0.0);
        const double Dz = (Pos.Z < Bounds.Min.Z) ? (Bounds.Min.Z - Pos.Z)
            : ((Pos.Z > Bounds.Max.Z) ? (Pos.Z - Bounds.Max.Z) : 0.0);
        return Dx * Dx + Dz * Dz;
    }
    case EPartitionAxisPlaneType::XY_Floor:
    case EPartitionAxisPlaneType::XYZ_Volume:
        return Bounds.DistanceSqTo(Pos);
    }
    return Bounds.DistanceSqTo(Pos);
}

[[nodiscard]] bool SectorCoversCell(const FGridDesc& Grid, const FBox3d& Bounds,
    const FVec3d& SourceLoc, double SectorAngleDeg, double FacingYawDeg) noexcept
{
    if (!std::isfinite(SectorAngleDeg) || SectorAngleDeg >= 360.0)
    {
        return true;
    }
    if (SectorAngleDeg <= 0.0)
    {
        return false;
    }

    // Closest point on cell bounds to source (never culls large cells overlapping the sector).
    const FVec3d Closest{
        std::clamp(SourceLoc.X, Bounds.Min.X, Bounds.Max.X),
        std::clamp(SourceLoc.Y, Bounds.Min.Y, Bounds.Max.Y),
        std::clamp(SourceLoc.Z, Bounds.Min.Z, Bounds.Max.Z)
    };

    double Dx = Closest.X - SourceLoc.X;
    double Dy = 0.0;
    if (Grid.AxisPlane == EPartitionAxisPlaneType::XZ_Horizontal)
    {
        Dy = Closest.Z - SourceLoc.Z;
    }
    else if (Grid.AxisPlane == EPartitionAxisPlaneType::X_Strip)
    {
        Dy = 0.0;
    }
    else
    {
        Dy = Closest.Y - SourceLoc.Y;
    }

    const double LenSq = Dx * Dx + Dy * Dy;
    if (LenSq <= 1e-12)
    {
        return true; // Source is inside/touching the cell.
    }

    const double YawRad    = FacingYawDeg * KDegToRadDouble;
    const double FwdX      = std::cos(YawRad);
    const double FwdY      = std::sin(YawRad);
    const double InvLen    = 1.0 / std::sqrt(LenSq);
    const double CosAngle  = (Dx * FwdX + Dy * FwdY) * InvLen;
    const double HalfAngle = (SectorAngleDeg * 0.5) * KDegToRadDouble;
    return CosAngle >= std::cos(HalfAngle) - 1e-9;
}

[[nodiscard]] FBox3d SourceQueryBounds(const FGridDesc& Grid, const FStreamingSourceDesc& Source) noexcept
{
    const FVec3d Loc = Source.Location + Source.Velocity * std::max(0.0, Source.LookAheadSeconds);
    const double BaseRange = (Source.Radius > 0.0) ? Source.Radius : Grid.LoadingRange;
    const double UnloadRange = UnloadRangeOf(BaseRange, Grid.UnloadHysteresisRatio);

    if (Source.ShapeType == EStreamingSourceShapeType::Box)
    {
        const double Extra = std::max(0.0, Grid.UnloadHysteresisRatio);
        const double MarginX = std::max(std::abs(Source.BoxHalfExtents.X), Grid.CellSize) * Extra;
        const double MarginY = std::max(std::abs(Source.BoxHalfExtents.Y), Grid.CellSize) * Extra;
        const double BaseZ   = (Grid.CellSizeZ > 0.0) ? Grid.CellSizeZ : Grid.CellSize;
        const double MarginZ = std::max(std::abs(Source.BoxHalfExtents.Z), BaseZ) * Extra;
        const FVec3d Half{
            std::abs(Source.BoxHalfExtents.X) + MarginX,
            std::abs(Source.BoxHalfExtents.Y) + MarginY,
            std::abs(Source.BoxHalfExtents.Z) + MarginZ
        };
        return FBox3d::FromCenterExtent(Loc, Half);
    }

    return FBox3d::FromCenterExtent(Loc, { UnloadRange, UnloadRange, UnloadRange });
}

} // namespace

void CStreamingStateMachine::Reset()
{
    Runtimes.clear();
    NonUnloadedCells.clear();
    AlwaysOrNonSpatialCells.clear();
    ProxyToChildren.clear();
    // Keep the sequence across Reset. Completions from the previous world can still arrive.
}

void CStreamingStateMachine::ClearCells()
{
    Runtimes.clear();
    NonUnloadedCells.clear();
    AlwaysOrNonSpatialCells.clear();
    ProxyToChildren.clear();
}

void CStreamingStateMachine::RegisterCell(const FCellDescriptor& Desc)
{
    FCellRuntime Rt{};
    Rt.StateType    = ECellStateType::Unloaded;
    Rt.Priority     = Desc.Priority;
    Rt.bHlodProxy   = Desc.bHlodProxy;
    Rt.ProxyCellKey = Desc.ProxyCellKey;
    Runtimes[Desc.Key] = Rt;

    if (Desc.LoadType != ECellLoadType::Spatial)
    {
        AlwaysOrNonSpatialCells.push_back(Desc.Key);
    }
    if (Desc.HlodLayerIndex >= 0)
    {
        auto& Kids = ProxyToChildren[Desc.ProxyCellKey];
        if (std::find(Kids.begin(), Kids.end(), Desc.Key) == Kids.end())
        {
            Kids.push_back(Desc.Key);
        }
    }
}

void CStreamingStateMachine::UnregisterCell(const FCellKey& Key)
{
    auto It = Runtimes.find(Key);
    if (It != Runtimes.end())
    {
        const FCellKey ProxyKey = It->second.ProxyCellKey;
        auto PIt = ProxyToChildren.find(ProxyKey);
        if (PIt != ProxyToChildren.end())
        {
            auto& Kids = PIt->second;
            Kids.erase(std::remove(Kids.begin(), Kids.end(), Key), Kids.end());
            if (Kids.empty()) { ProxyToChildren.erase(PIt); }
        }
        Runtimes.erase(It);
    }
    NonUnloadedCells.erase(Key);
    ProxyToChildren.erase(Key);
    AlwaysOrNonSpatialCells.erase(
        std::remove(AlwaysOrNonSpatialCells.begin(), AlwaysOrNonSpatialCells.end(), Key),
        AlwaysOrNonSpatialCells.end());
}

ECellStateType CStreamingStateMachine::GetState(const FCellKey& Key) const noexcept
{
    const auto It = Runtimes.find(Key);
    return (It != Runtimes.end()) ? It->second.StateType : ECellStateType::Unloaded;
}

std::uint64_t CStreamingStateMachine::GetLoadGeneration(const FCellKey& Key) const noexcept
{
    const auto It = Runtimes.find(Key);
    return (It != Runtimes.end()) ? It->second.LoadGeneration : 0u;
}

std::uint64_t CStreamingStateMachine::BeginLoad(const FCellKey& Key)
{
    auto It = Runtimes.find(Key);
    if (It == Runtimes.end() || NextLoadGen == 0) { return 0; }
    NonUnloadedCells.insert(Key);
    It->second.StateType      = ECellStateType::Loading;
    It->second.LoadGeneration = NextLoadGen++;
    return It->second.LoadGeneration;
}

void CStreamingStateMachine::SetState(const FCellKey& Key, ECellStateType State)
{
    auto It = Runtimes.find(Key);
    if (It == Runtimes.end()) { return; }
    if (State == ECellStateType::Unloaded)
    {
        It->second.LoadGeneration = 0;
        NonUnloadedCells.erase(Key);
    }
    else if (It->second.StateType == ECellStateType::Unloaded)
    {
        NonUnloadedCells.insert(Key);
    }
    It->second.StateType = State;
}

bool CStreamingStateMachine::NotifyLoaded(const FCellKey& Key, std::uint64_t LoadGen)
{
    auto It = Runtimes.find(Key);
    if (It == Runtimes.end() || It->second.StateType != ECellStateType::Loading)
    {
        return false;
    }
    if (LoadGen == 0 || It->second.LoadGeneration != LoadGen)
    {
        return false;
    }
    It->second.StateType = ECellStateType::Loaded;
    return true;
}

bool CStreamingStateMachine::NotifyLoadFailed(const FCellKey& Key, std::uint64_t LoadGen)
{
    auto It = Runtimes.find(Key);
    if (It == Runtimes.end() || It->second.StateType != ECellStateType::Loading)
    {
        return false;
    }
    if (LoadGen == 0 || It->second.LoadGeneration != LoadGen)
    {
        return false;
    }
    It->second.StateType = ECellStateType::Unloaded;
    It->second.LoadGeneration = 0;
    NonUnloadedCells.erase(Key);
    return true;
}

bool CStreamingStateMachine::HasActivatedSourceChild(const FCellKey& ProxyKey, const CSpatialHash&) const noexcept
{
    const auto PIt = ProxyToChildren.find(ProxyKey);
    if (PIt == ProxyToChildren.end()) { return false; }
    for (const FCellKey& ChildKey : PIt->second)
    {
        if (GetState(ChildKey) == ECellStateType::Activated)
        {
            return true;
        }
    }
    return false;
}

bool CStreamingStateMachine::AllSourceChildrenActivated(const FCellKey& ProxyKey, const CSpatialHash&) const noexcept
{
    const auto PIt = ProxyToChildren.find(ProxyKey);
    if (PIt == ProxyToChildren.end() || PIt->second.empty()) { return false; }
    for (const FCellKey& ChildKey : PIt->second)
    {
        if (GetState(ChildKey) != ECellStateType::Activated)
        {
            return false;
        }
    }
    return true;
}

CStreamingStateMachine::FSourceEval CStreamingStateMachine::EvaluateCellAgainstSources(
    const FCellDescriptor& Desc, const FGridDesc& Grid,
    std::span<const FStreamingSourceDesc> Sources) const noexcept
{
    FSourceEval Out{};
    if (Desc.LoadType != ECellLoadType::Spatial)
    {
        Out.bInLoadRange   = true;
        Out.bInUnloadBand  = true;
        Out.bWantsActivate = true;
        Out.NearestDistSq  = 0.0;
        return Out;
    }

    const double ExtraRatio = std::max(0.0, Grid.UnloadHysteresisRatio);

    for (const FStreamingSourceDesc& Src : Sources)
    {
        const FVec3d EffLoc = Src.Location + Src.Velocity * std::max(0.0, Src.LookAheadSeconds);
        const double DistSq = DistanceSqToCell(Grid, Desc.Bounds, EffLoc);
        if (DistSq < Out.NearestDistSq) { Out.NearestDistSq = DistSq; }

        bool bInLoad   = false;
        bool bInUnload = false;

        if (Src.ShapeType == EStreamingSourceShapeType::Box)
        {
            const FVec3d LoadHalf{
                std::abs(Src.BoxHalfExtents.X),
                std::abs(Src.BoxHalfExtents.Y),
                std::abs(Src.BoxHalfExtents.Z)
            };
            const FBox3d LoadBox = FBox3d::FromCenterExtent(EffLoc, LoadHalf);
            bInLoad = Desc.Bounds.Intersects(LoadBox);

            // Per-axis hysteresis margin (uses CellSizeZ on Z so 2.5D XY_Floor floors stay crisp).
            const double BaseZ = (Grid.CellSizeZ > 0.0) ? Grid.CellSizeZ : Grid.CellSize;
            const FVec3d UnloadHalf{
                LoadHalf.X + std::max(LoadHalf.X, Grid.CellSize) * ExtraRatio,
                LoadHalf.Y + std::max(LoadHalf.Y, Grid.CellSize) * ExtraRatio,
                LoadHalf.Z + std::max(LoadHalf.Z, BaseZ) * ExtraRatio
            };
            const FBox3d UnloadBox = FBox3d::FromCenterExtent(EffLoc, UnloadHalf);
            bInUnload = Desc.Bounds.Intersects(UnloadBox);
        }
        else
        {
            const double LoadRange   = (Src.Radius > 0.0) ? Src.Radius : Grid.LoadingRange;
            const double UnloadRange = UnloadRangeOf(LoadRange, ExtraRatio);
            const bool bRadiusLoad   = DistSq <= (LoadRange * LoadRange);
            const bool bRadiusUnload = DistSq <= (UnloadRange * UnloadRange);

            if (Src.ShapeType == EStreamingSourceShapeType::Sector)
            {
                const bool bSectorLoad = SectorCoversCell(Grid, Desc.Bounds, EffLoc,
                    Src.SectorAngleDegrees, Src.FacingYawDegrees);
                const bool bSectorUnload = SectorCoversCell(Grid, Desc.Bounds, EffLoc,
                    std::min(360.0, Src.SectorAngleDegrees * (1.0 + ExtraRatio)), Src.FacingYawDegrees);
                bInLoad   = bRadiusLoad && bSectorLoad;
                bInUnload = bRadiusUnload && bSectorUnload;
            }
            else
            {
                bInLoad   = bRadiusLoad;
                bInUnload = bRadiusUnload;
            }
        }

        if (bInLoad)
        {
            Out.bInLoadRange   = true;
            Out.bInUnloadBand  = true;
            // Logical OR across all in-range sources so a closer preload-only source never deactivates
            // a cell needed by an active player camera.
            Out.bWantsActivate = Out.bWantsActivate || Src.bActivate;
        }
        else if (bInUnload)
        {
            Out.bInUnloadBand  = true;
            Out.bWantsActivate = Out.bWantsActivate || Src.bActivate;
        }
    }
    return Out;
}

FStreamingPlan CStreamingStateMachine::Plan(const CSpatialHash& Hash,
    const CDataLayerEvaluator& DataLayers,
    std::span<const FStreamingSourceDesc> Sources,
    std::uint32_t MaxLoadsPerFrame,
    std::uint32_t MaxActivationsPerFrame,
    std::uint32_t MaxUnloadsPerFrame) const
{
    FStreamingPlan Out{};
    const auto Grids = Hash.GetGrids();

    // 1. Gather ONLY candidate cells: active/loaded/loading cells + AlwaysLoaded/NonSpatial + SpatialHash hits.
    std::unordered_set<FCellKey, FCellKeyHasher> Candidates;
    Candidates.reserve(NonUnloadedCells.size() + AlwaysOrNonSpatialCells.size() + 64u);

    for (const FCellKey& K : NonUnloadedCells)        { Candidates.insert(K); }
    for (const FCellKey& K : AlwaysOrNonSpatialCells) { Candidates.insert(K); }

    std::vector<FCellKey> SpatialHits;
    for (std::uint32_t GIdx = 0; GIdx < Grids.size(); ++GIdx)
    {
        for (const FStreamingSourceDesc& Src : Sources)
        {
            SpatialHits.clear();
            const FBox3d QBox = SourceQueryBounds(Grids[GIdx], Src);
            Hash.QueryGridRegion(GIdx, QBox, SpatialHits);
            for (const FCellKey& K : SpatialHits)
            {
                Candidates.insert(K);
            }
        }
    }

    struct FCandidate
    {
        FCellKey     Key{};
        std::int32_t GridPriority = 0;
        std::int32_t CellPriority = 0;
        double       DistSq       = 0.0;
    };

    std::vector<FCandidate> LoadCands;
    std::vector<FCandidate> ActivateCands;
    std::vector<FCandidate> DeactivateCands;
    std::vector<FCandidate> UnloadCands;
    std::vector<FCandidate> HlodActivateCands;
    std::vector<FCandidate> HlodDeactivateCands;

    std::unordered_set<FCellKey, FCellKeyHasher> ScheduledForUnload;

    for (const FCellKey& Key : Candidates)
    {
        const FCellDescriptor* Desc = Hash.FindCell(Key);
        const auto RtIt             = Runtimes.find(Key);
        if (Desc == nullptr || RtIt == Runtimes.end() || Key.GridIndex >= Grids.size())
        {
            continue;
        }

        const FGridDesc&    Grid = Grids[Key.GridIndex];
        const FCellRuntime& Rt   = RtIt->second;

        const EDataLayerStateType LayerState = DataLayers.EvaluateMask(Desc->DataLayerMask);
        const FSourceEval         Eval       = EvaluateCellAgainstSources(*Desc, Grid, Sources);

        ECellStateType Desired = ECellStateType::Unloaded;
        if (LayerState != EDataLayerStateType::Unloaded)
        {
            const bool bCurrentlyLoaded = (Rt.StateType == ECellStateType::Loaded
                || Rt.StateType == ECellStateType::Activated
                || Rt.StateType == ECellStateType::Loading);

            if (Eval.bInLoadRange)
            {
                if (LayerState == EDataLayerStateType::Activated && Eval.bWantsActivate)
                {
                    Desired = ECellStateType::Activated;
                }
                else
                {
                    Desired = ECellStateType::Loaded;
                }
            }
            else if (bCurrentlyLoaded && Eval.bInUnloadBand)
            {
                ++Out.HysteresisRetained;
                if (Rt.StateType == ECellStateType::Activated
                    && LayerState == EDataLayerStateType::Activated
                    && Eval.bWantsActivate)
                {
                    Desired = ECellStateType::Activated;
                }
                else
                {
                    Desired = ECellStateType::Loaded;
                }
            }
        }

        // HLOD proxy visibility: hidden when any source child is Activated.
        const bool bProxyCoveredBySource = Desc->bHlodProxy && HasActivatedSourceChild(Key, Hash);

        const FCandidate Cand{ Key, Grid.Priority, Desc->Priority, Eval.NearestDistSq };

        if (Desired == ECellStateType::Unloaded)
        {
            if (Rt.StateType == ECellStateType::Activated)
            {
                // Properly deactivate BEFORE unload — never resurrect into Loaded afterward!
                DeactivateCands.push_back(Cand);
                UnloadCands.push_back(Cand);
                ScheduledForUnload.insert(Key);
            }
            else if (Rt.StateType == ECellStateType::Loaded || Rt.StateType == ECellStateType::Loading)
            {
                UnloadCands.push_back(Cand);
                ScheduledForUnload.insert(Key);
            }
        }
        else if (Desired == ECellStateType::Loaded)
        {
            if (Rt.StateType == ECellStateType::Unloaded)
            {
                LoadCands.push_back(Cand);
            }
            else if (Rt.StateType == ECellStateType::Activated)
            {
                DeactivateCands.push_back(Cand);
            }
        }
        else if (Desired == ECellStateType::Activated)
        {
            if (Rt.StateType == ECellStateType::Unloaded)
            {
                LoadCands.push_back(Cand);
            }
            else if (Rt.StateType == ECellStateType::Loaded)
            {
                if (Desc->bHlodProxy)
                {
                    if (!bProxyCoveredBySource)
                    {
                        HlodActivateCands.push_back(Cand);
                    }
                }
                else
                {
                    ActivateCands.push_back(Cand);
                }
            }
            else if (Rt.StateType == ECellStateType::Activated && bProxyCoveredBySource)
            {
                HlodDeactivateCands.push_back(Cand);
            }
        }
    }

    const auto SortNearestFirst = [](const FCandidate& A, const FCandidate& B) noexcept
    {
        if (A.GridPriority != B.GridPriority) { return A.GridPriority < B.GridPriority; }
        if (A.CellPriority != B.CellPriority) { return A.CellPriority < B.CellPriority; }
        if (A.DistSq != B.DistSq)             { return A.DistSq < B.DistSq; }
        return A.Key < B.Key;
    };

    const auto SortFarthestFirst = [](const FCandidate& A, const FCandidate& B) noexcept
    {
        if (A.DistSq != B.DistSq) { return A.DistSq > B.DistSq; }
        return A.Key < B.Key;
    };

    std::sort(LoadCands.begin(), LoadCands.end(), SortNearestFirst);
    std::sort(ActivateCands.begin(), ActivateCands.end(), SortNearestFirst);
    std::sort(HlodActivateCands.begin(), HlodActivateCands.end(), SortNearestFirst);
    std::sort(DeactivateCands.begin(), DeactivateCands.end(), SortFarthestFirst);
    std::sort(HlodDeactivateCands.begin(), HlodDeactivateCands.end(), SortFarthestFirst);
    std::sort(UnloadCands.begin(), UnloadCands.end(), SortFarthestFirst);

    const std::uint32_t LoadCap   = (MaxLoadsPerFrame == 0) ? 0xFFFFFFFFu : MaxLoadsPerFrame;
    const std::uint32_t ActCap    = (MaxActivationsPerFrame == 0) ? 0xFFFFFFFFu : MaxActivationsPerFrame;
    const std::uint32_t UnloadCap = (MaxUnloadsPerFrame == 0) ? 0xFFFFFFFFu : MaxUnloadsPerFrame;

    // Apply unload budget first; keep deactivate coupled for cells actually chosen to unload.
    std::unordered_set<FCellKey, FCellKeyHasher> ChosenUnloads;
    for (std::size_t I = 0; I < UnloadCands.size(); ++I)
    {
        if (I < UnloadCap)
        {
            Out.ToUnload.push_back(UnloadCands[I].Key);
            ChosenUnloads.insert(UnloadCands[I].Key);
        }
        else
        {
            ++Out.PendingCount;
        }
    }

    for (const FCandidate& C : DeactivateCands)
    {
        if (ScheduledForUnload.count(C.Key) == 0 || ChosenUnloads.count(C.Key) > 0)
        {
            Out.ToDeactivate.push_back(C.Key);
        }
    }

    for (const FCandidate& C : HlodDeactivateCands)
    {
        if (ChosenUnloads.count(C.Key) == 0)
        {
            Out.ToDeactivateHlod.push_back(C.Key);
        }
    }

    for (std::size_t I = 0; I < LoadCands.size(); ++I)
    {
        if (I < LoadCap) { Out.ToLoad.push_back(LoadCands[I].Key); }
        else             { ++Out.PendingCount; }
    }

    // Separate activation budget from deactivation so deactivations never starve activations.
    std::uint32_t ActUsed = 0;
    for (const FCandidate& C : ActivateCands)
    {
        if (ActUsed < ActCap) { Out.ToActivate.push_back(C.Key); ++ActUsed; }
        else                  { ++Out.PendingCount; }
    }
    for (const FCandidate& C : HlodActivateCands)
    {
        if (ActUsed < ActCap) { Out.ToActivateHlod.push_back(C.Key); ++ActUsed; }
        else                  { ++Out.PendingCount; }
    }

    return Out;
}

void CStreamingStateMachine::AccumulateStateCounts(FWorldPartitionStats& Stats) const noexcept
{
    for (const auto& [Key, Rt] : Runtimes)
    {
        switch (Rt.StateType)
        {
        case ECellStateType::Unloaded:  ++Stats.UnloadedCount;  break;
        case ECellStateType::Loading:   ++Stats.LoadingCount;   break;
        case ECellStateType::Loaded:    ++Stats.LoadedCount;    break;
        case ECellStateType::Activated: ++Stats.ActivatedCount; break;
        case ECellStateType::Unloading: ++Stats.UnloadingCount; break;
        }
        if (Rt.bHlodProxy)
        {
            ++Stats.HlodProxyCellCount;
            if (Rt.StateType == ECellStateType::Activated) { ++Stats.HlodProxyActivatedCount; }
            else if (Rt.StateType == ECellStateType::Loaded) { ++Stats.HlodProxyLoadedCount; }
        }
    }
}

void CStreamingStateMachine::EnumerateCells(const CSpatialHash& Hash,
    std::vector<FCellInspectInfo>& OutCells, bool bNonUnloadedOnly) const
{
    OutCells.clear();
    OutCells.reserve(bNonUnloadedOnly ? NonUnloadedCells.size() : Runtimes.size());
    for (const auto& [Key, Rt] : Runtimes)
    {
        if (bNonUnloadedOnly && Rt.StateType == ECellStateType::Unloaded)
        {
            continue;
        }
        FCellInspectInfo Info{};
        Info.Key            = Key;
        Info.StateType      = Rt.StateType;
        Info.LoadGeneration = Rt.LoadGeneration;
        Info.Priority       = Rt.Priority;
        Info.bHlodProxy     = Rt.bHlodProxy;
        if (const FCellDescriptor* Desc = Hash.FindCell(Key))
        {
            Info.DataLayerMask    = Desc->DataLayerMask;
            Info.bAlwaysLoaded    = (Desc->LoadType == ECellLoadType::AlwaysLoaded);
            Info.bSpatiallyLoaded = (Desc->LoadType == ECellLoadType::Spatial);
        }
        OutCells.push_back(Info);
    }
}

} // namespace Maho::WorldPartitionDetail
