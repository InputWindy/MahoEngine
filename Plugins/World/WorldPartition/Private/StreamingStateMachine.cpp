// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include "StreamingStateMachine.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <set>

namespace Maho::WorldPartitionDetail
{
namespace
{

constexpr double KNoSourceDistance = std::numeric_limits<double>::infinity();
constexpr double KDegreesPerRadian = 57.295779513082320876798154814105;

[[nodiscard]] double AxisDistance(double Value, double MinV, double MaxV) noexcept
{
    if (Value < MinV) { return MinV - Value; }
    if (Value > MaxV) { return Value - MaxV; }
    return 0.0;
}

[[nodiscard]] double DistanceSqToCell(const FGridDesc& Grid, const FBox3d& Bounds, const FVec3d& Point) noexcept
{
    const double Dx = AxisDistance(Point.X, Bounds.Min.X, Bounds.Max.X);
    const double Dy = AxisDistance(Point.Y, Bounds.Min.Y, Bounds.Max.Y);
    const double Dz = AxisDistance(Point.Z, Bounds.Min.Z, Bounds.Max.Z);

    switch (Grid.AxisPlane)
    {
    case EPartitionAxisPlaneType::X_Strip:
        return Dx * Dx;
    case EPartitionAxisPlaneType::XY_2D:
    case EPartitionAxisPlaneType::XY_Horizontal:
        return Dx * Dx + Dy * Dy;
    case EPartitionAxisPlaneType::XZ_Horizontal:
        return Dx * Dx + Dz * Dz;
    case EPartitionAxisPlaneType::XY_Floor:
    case EPartitionAxisPlaneType::XYZ_Volume:
        return Dx * Dx + Dy * Dy + Dz * Dz;
    }
    return Dx * Dx + Dy * Dy + Dz * Dz;
}

[[nodiscard]] double NormalizeDegrees(double Degrees) noexcept
{
    double Wrapped = std::fmod(Degrees, 360.0);
    if (Wrapped > 180.0)       { Wrapped -= 360.0; }
    else if (Wrapped <= -180.0) { Wrapped += 360.0; }
    return Wrapped;
}

[[nodiscard]] bool SectorCoversCell(const FGridDesc& Grid, const FStreamingSourceDesc& Source,
    const FVec3d& EffectiveLoc, const FBox3d& Bounds, double DistanceSq) noexcept
{
    if (!(DistanceSq > 0.0) || !(Source.SectorAngleDegrees < 180.0))
    {
        return true;
    }
    const double HalfAngle = std::max(Source.SectorAngleDegrees, 0.0) * 0.5;
    const FVec3d Center    = Bounds.Center();

    double Du = 0.0;
    double Dv = 0.0;
    if (Grid.AxisPlane == EPartitionAxisPlaneType::XZ_Horizontal)
    {
        Du = Center.X - EffectiveLoc.X;
        Dv = Center.Z - EffectiveLoc.Z;
    }
    else
    {
        Du = Center.X - EffectiveLoc.X;
        Dv = Center.Y - EffectiveLoc.Y;
    }

    if (!(Du * Du + Dv * Dv > 0.0))
    {
        return true;
    }
    const double CellYaw = std::atan2(Dv, Du) * KDegreesPerRadian;
    const double Delta   = NormalizeDegrees(CellYaw - Source.FacingYawDegrees);
    return std::abs(Delta) <= HalfAngle;
}

[[nodiscard]] bool BoxOverlapsCell(const FGridDesc& Grid, const FBox3d& CellBounds,
    const FVec3d& Center, const FVec3d& HalfExtents, double ExtraMargin) noexcept
{
    const FVec3d E{
        std::max(0.0, HalfExtents.X) + ExtraMargin,
        std::max(0.0, HalfExtents.Y) + ExtraMargin,
        std::max(0.0, HalfExtents.Z) + ExtraMargin
    };
    const FBox3d QueryBox{ Center - E, Center + E };

    switch (Grid.AxisPlane)
    {
    case EPartitionAxisPlaneType::X_Strip:
        return CellBounds.Min.X <= QueryBox.Max.X && CellBounds.Max.X >= QueryBox.Min.X;
    case EPartitionAxisPlaneType::XY_2D:
    case EPartitionAxisPlaneType::XY_Horizontal:
        return CellBounds.Min.X <= QueryBox.Max.X && CellBounds.Max.X >= QueryBox.Min.X
            && CellBounds.Min.Y <= QueryBox.Max.Y && CellBounds.Max.Y >= QueryBox.Min.Y;
    case EPartitionAxisPlaneType::XZ_Horizontal:
        return CellBounds.Min.X <= QueryBox.Max.X && CellBounds.Max.X >= QueryBox.Min.X
            && CellBounds.Min.Z <= QueryBox.Max.Z && CellBounds.Max.Z >= QueryBox.Min.Z;
    case EPartitionAxisPlaneType::XY_Floor:
    case EPartitionAxisPlaneType::XYZ_Volume:
        return CellBounds.Intersects(QueryBox);
    }
    return CellBounds.Intersects(QueryBox);
}

struct FNearestSourceInfo
{
    double NearestSq        = KNoSourceDistance;
    double NearestInRangeSq = KNoSourceDistance;
    bool   bInUnloadBand    = false;
    bool   bWantsActivate   = true;

    [[nodiscard]] double OfficialDistance() const noexcept
    {
        if (std::isfinite(NearestInRangeSq)) { return std::sqrt(NearestInRangeSq); }
        return std::isfinite(NearestSq) ? std::sqrt(NearestSq) : KNoSourceDistance;
    }

    [[nodiscard]] bool HasAnySource() const noexcept { return std::isfinite(NearestSq); }
    [[nodiscard]] bool IsInRange() const noexcept { return std::isfinite(NearestInRangeSq); }
};

[[nodiscard]] FNearestSourceInfo QueryNearestSource(const FGridDesc& Grid, const FBox3d& Bounds,
    std::span<const FStreamingSourceDesc> Sources, double DefaultRange, double HysteresisRatio) noexcept
{
    FNearestSourceInfo Info;
    const double ExtraRatio = (HysteresisRatio > 0.0) ? HysteresisRatio : 0.0;

    for (const FStreamingSourceDesc& Source : Sources)
    {
        const double LookAhead = (Source.LookAheadSeconds > 0.0 && Source.Velocity.IsFinite())
            ? Source.LookAheadSeconds : 0.0;
        const FVec3d EffectiveLoc = Source.Location + Source.Velocity * LookAhead;

        const double DistSq = DistanceSqToCell(Grid, Bounds, EffectiveLoc);
        if (Source.ShapeType == EStreamingSourceShapeType::Sector
            && !SectorCoversCell(Grid, Source, EffectiveLoc, Bounds, DistSq))
        {
            continue;
        }

        Info.NearestSq = std::min(Info.NearestSq, DistSq);

        if (Source.ShapeType == EStreamingSourceShapeType::Box)
        {
            const bool bInLoad = BoxOverlapsCell(Grid, Bounds, EffectiveLoc, Source.BoxHalfExtents, 0.0);
            const double Margin = std::max({ Source.BoxHalfExtents.X, Source.BoxHalfExtents.Y,
                                             Source.BoxHalfExtents.Z, Grid.CellSize }) * ExtraRatio;
            const bool bInUnload = bInLoad
                || BoxOverlapsCell(Grid, Bounds, EffectiveLoc, Source.BoxHalfExtents, Margin);

            if (bInUnload)
            {
                Info.bInUnloadBand = true;
            }
            if (bInLoad && DistSq < Info.NearestInRangeSq)
            {
                Info.NearestInRangeSq = DistSq;
                Info.bWantsActivate   = Source.bActivate;
            }
            continue;
        }

        const double Range       = (Source.Radius > 0.0) ? Source.Radius : DefaultRange;
        const double UnloadRange = UnloadRangeOf(Range, HysteresisRatio);

        if (DistSq <= UnloadRange * UnloadRange)
        {
            Info.bInUnloadBand = true;
        }
        if (DistSq <= Range * Range && DistSq < Info.NearestInRangeSq)
        {
            Info.NearestInRangeSq = DistSq;
            Info.bWantsActivate   = Source.bActivate;
        }
    }

    return Info;
}

[[nodiscard]] ECellStateType CapByDataLayer(ECellStateType Desired, EDataLayerStateType Cap) noexcept
{
    switch (Cap)
    {
    case EDataLayerStateType::Unloaded:
        return ECellStateType::Unloaded;
    case EDataLayerStateType::Loaded:
        return (Desired == ECellStateType::Activated) ? ECellStateType::Loaded : Desired;
    case EDataLayerStateType::Activated:
        return Desired;
    }
    return Desired;
}

[[nodiscard]] ECellStateType ClampStateToDataLayer(ECellStateType Current, EDataLayerStateType Cap) noexcept
{
    return CapByDataLayer(Current, Cap);
}

} // namespace

void CStreamingStateMachine::Reset()
{
    Cells.clear();
    ProxiedCells.clear();
}

void CStreamingStateMachine::Clear()
{
    Cells.clear();
    ProxiedCells.clear();
}

void CStreamingStateMachine::DetachFromProxyIndex(const FCellDescriptor& Desc)
{
    if (Desc.ProxyCellKey == Desc.Key)
    {
        return;
    }
    const auto It = ProxiedCells.find(Desc.ProxyCellKey);
    if (It == ProxiedCells.end())
    {
        return;
    }
    auto& Vec = It->second;
    Vec.erase(std::remove(Vec.begin(), Vec.end(), Desc.Key), Vec.end());
    if (Vec.empty())
    {
        ProxiedCells.erase(It);
    }
}

void CStreamingStateMachine::AttachToProxyIndex(const FCellDescriptor& Desc)
{
    if (Desc.ProxyCellKey == Desc.Key)
    {
        return;
    }
    auto& Vec = ProxiedCells[Desc.ProxyCellKey];
    const auto Pos = std::lower_bound(Vec.begin(), Vec.end(), Desc.Key);
    if (Pos == Vec.end() || *Pos != Desc.Key)
    {
        Vec.insert(Pos, Desc.Key);
    }
}

bool CStreamingStateMachine::Register(const FCellDescriptor& Desc)
{
    if (Cells.find(Desc.Key) != Cells.end())
    {
        return false;
    }
    FCellRuntime Runtime;
    Runtime.Desc      = Desc;
    Runtime.StateType = ECellStateType::Unloaded;
    Runtime.Distance  = KNoSourceDistance;
    Cells.emplace(Desc.Key, std::move(Runtime));
    AttachToProxyIndex(Desc);
    return true;
}

bool CStreamingStateMachine::Unregister(const FCellKey& Key)
{
    const auto It = Cells.find(Key);
    if (It == Cells.end())
    {
        return false;
    }
    DetachFromProxyIndex(It->second.Desc);
    ProxiedCells.erase(Key);
    Cells.erase(It);
    return true;
}

bool CStreamingStateMachine::Contains(const FCellKey& Key) const
{
    return Cells.find(Key) != Cells.end();
}

const FCellDescriptor* CStreamingStateMachine::Find(const FCellKey& Key) const
{
    const auto It = Cells.find(Key);
    return (It != Cells.end()) ? &It->second.Desc : nullptr;
}

ECellStateType CStreamingStateMachine::GetState(const FCellKey& Key) const
{
    const auto It = Cells.find(Key);
    return (It != Cells.end()) ? It->second.StateType : ECellStateType::Unloaded;
}

bool CStreamingStateMachine::SetState(const FCellKey& Key, ECellStateType StateType)
{
    const auto It = Cells.find(Key);
    if (It == Cells.end())
    {
        return false;
    }
    It->second.StateType = StateType;
    return true;
}

bool CStreamingStateMachine::NotifyLoaded(const FCellKey& Key)
{
    const auto It = Cells.find(Key);
    if (It == Cells.end() || It->second.StateType != ECellStateType::Loading)
    {
        return false;
    }
    It->second.StateType = ECellStateType::Loaded;
    return true;
}

bool CStreamingStateMachine::IsHlodProxy(const FCellKey& Key) const
{
    const auto It = Cells.find(Key);
    return (It != Cells.end()) && It->second.Desc.bHlodProxy;
}

std::size_t CStreamingStateMachine::GetHlodProxyCount() const noexcept
{
    std::size_t Count = 0;
    for (const auto& [Key, Rt] : Cells)
    {
        if (Rt.Desc.bHlodProxy)
        {
            ++Count;
        }
    }
    return Count;
}

const std::vector<FCellKey>* CStreamingStateMachine::FindProxiedCells(const FCellKey& ProxyKey) const
{
    const auto It = ProxiedCells.find(ProxyKey);
    return (It != ProxiedCells.end()) ? &It->second : nullptr;
}

bool CStreamingStateMachine::MergeDataLayerMask(const FCellKey& Key, std::uint64_t Mask)
{
    const auto It = Cells.find(Key);
    if (It == Cells.end())
    {
        return false;
    }
    It->second.Desc.DataLayerMask |= Mask;
    return true;
}

bool CStreamingStateMachine::HasVisibleDescendant(const FCellKey& ProxyKey) const
{
    const auto It = ProxiedCells.find(ProxyKey);
    if (It == ProxiedCells.end())
    {
        return false;
    }
    for (const FCellKey& Child : It->second)
    {
        if (GetState(Child) == ECellStateType::Activated || HasVisibleDescendant(Child))
        {
            return true;
        }
    }
    return false;
}

void CStreamingStateMachine::Plan(const std::vector<FGridDesc>& Grids,
    std::span<const FStreamingSourceDesc> Sources, const CDataLayerEvaluator& Layers,
    std::span<const FHlodLayerDesc> HlodLayers, std::uint32_t MaxLoads,
    std::uint32_t MaxActivations, std::uint32_t MaxUnloads,
    double HysteresisRatio, FStreamingPlan& Out) const
{
    Out.Clear();

    std::vector<FActionCandidate> LoadCands;
    std::vector<FActionCandidate> ActivateCands;
    std::vector<FActionCandidate> DeactivateCands;
    std::vector<FActionCandidate> UnloadCands;

    // Track desired residency for HLOD proxy cells separately for Phase 2 visibility arbitration.
    struct FHlodWant
    {
        bool   bWantsVisible = false;
        double Distance      = KNoSourceDistance;
    };
    std::map<FCellKey, FHlodWant> HlodWants;

    for (const auto& [Key, Rt] : Cells)
    {
        if (Key.GridIndex >= Grids.size())
        {
            continue;
        }
        const FGridDesc& Grid = Grids[Key.GridIndex];
        const EDataLayerStateType LayerCap = Layers.GetEffectiveStateForMask(Rt.Desc.DataLayerMask);

        double EffectiveRange = Grid.LoadingRange;
        std::int32_t PriorityBias = Grid.Priority + Rt.Desc.Priority;
        if (Rt.Desc.bHlodProxy && Rt.Desc.HlodLayerIndex >= 0
            && static_cast<std::size_t>(Rt.Desc.HlodLayerIndex) < HlodLayers.size())
        {
            const FHlodLayerDesc& Hlod = HlodLayers[static_cast<std::size_t>(Rt.Desc.HlodLayerIndex)];
            EffectiveRange = Hlod.LoadingRange;
            PriorityBias  += Hlod.Priority;
        }

        ECellStateType Desired = ECellStateType::Unloaded;
        double Dist = 0.0;
        bool bInHysteresis = false;

        if (Rt.Desc.LoadType == ECellLoadType::AlwaysLoaded)
        {
            Desired = CapByDataLayer(ECellStateType::Activated, LayerCap);
        }
        else if (Rt.Desc.LoadType == ECellLoadType::NonSpatial)
        {
            Desired = CapByDataLayer(ECellStateType::Activated, LayerCap);
        }
        else
        {
            const FNearestSourceInfo Info = QueryNearestSource(Grid, Rt.Desc.Bounds, Sources,
                EffectiveRange, HysteresisRatio);
            Dist = Info.OfficialDistance();

            if (Info.IsInRange())
            {
                Desired = Info.bWantsActivate ? ECellStateType::Activated : ECellStateType::Loaded;
                Desired = CapByDataLayer(Desired, LayerCap);
            }
            else if (Info.bInUnloadBand && Rt.StateType != ECellStateType::Unloaded)
            {
                // Inside hysteresis band: retain current residency unless DataLayer caps it lower.
                Desired = ClampStateToDataLayer(Rt.StateType, LayerCap);
                bInHysteresis = true;
            }
            else
            {
                Desired = ECellStateType::Unloaded;
            }
        }

        if (bInHysteresis)
        {
            ++Out.HysteresisRetainedCount;
        }

        if (Rt.Desc.bHlodProxy)
        {
            HlodWants[Key] = FHlodWant{ Desired == ECellStateType::Activated, Dist };

            if (Desired == ECellStateType::Unloaded && Rt.StateType != ECellStateType::Unloaded)
            {
                UnloadCands.push_back({ Key, Dist, PriorityBias });
            }
            else if (Desired != ECellStateType::Unloaded && Rt.StateType == ECellStateType::Unloaded)
            {
                LoadCands.push_back({ Key, Dist, PriorityBias });
            }
            continue;
        }

        // Standard (source) cell transitions
        if (Desired == ECellStateType::Unloaded)
        {
            if (Rt.StateType == ECellStateType::Activated)
            {
                DeactivateCands.push_back({ Key, Dist, PriorityBias });
            }
            else if (Rt.StateType == ECellStateType::Loaded || Rt.StateType == ECellStateType::Loading)
            {
                UnloadCands.push_back({ Key, Dist, PriorityBias });
            }
        }
        else if (Desired == ECellStateType::Loaded)
        {
            if (Rt.StateType == ECellStateType::Unloaded)
            {
                LoadCands.push_back({ Key, Dist, PriorityBias });
            }
            else if (Rt.StateType == ECellStateType::Activated)
            {
                DeactivateCands.push_back({ Key, Dist, PriorityBias });
            }
        }
        else if (Desired == ECellStateType::Activated)
        {
            if (Rt.StateType == ECellStateType::Unloaded)
            {
                LoadCands.push_back({ Key, Dist, PriorityBias });
            }
            else if (Rt.StateType == ECellStateType::Loaded)
            {
                ActivateCands.push_back({ Key, Dist, PriorityBias });
            }
        }
    }

    const auto AscComparator = [](const FActionCandidate& A, const FActionCandidate& B) noexcept
    {
        if (A.Distance != B.Distance) { return A.Distance < B.Distance; }
        if (A.Priority != B.Priority) { return A.Priority < B.Priority; }
        return A.Key < B.Key;
    };

    const auto DescDistanceComparator = [](const FActionCandidate& A, const FActionCandidate& B) noexcept
    {
        if (A.Distance != B.Distance) { return A.Distance > B.Distance; }
        if (A.Priority != B.Priority) { return A.Priority > B.Priority; }
        return A.Key < B.Key;
    };

    std::sort(LoadCands.begin(), LoadCands.end(), AscComparator);
    std::sort(ActivateCands.begin(), ActivateCands.end(), AscComparator);
    std::sort(DeactivateCands.begin(), DeactivateCands.end(), DescDistanceComparator);
    std::sort(UnloadCands.begin(), UnloadCands.end(), DescDistanceComparator);

    const std::size_t LoadLimit = std::min<std::size_t>(LoadCands.size(), MaxLoads);
    const std::size_t UnloadLimit = std::min<std::size_t>(UnloadCands.size(), MaxUnloads);

    std::uint32_t RemainingVisBudget = MaxActivations;
    const std::size_t DeactLimit = std::min<std::size_t>(DeactivateCands.size(), RemainingVisBudget);
    RemainingVisBudget -= static_cast<std::uint32_t>(DeactLimit);
    const std::size_t ActLimit = std::min<std::size_t>(ActivateCands.size(), RemainingVisBudget);

    Out.PendingCount = static_cast<std::uint32_t>(
        (LoadCands.size() - LoadLimit)
        + (UnloadCands.size() - UnloadLimit)
        + (DeactivateCands.size() - DeactLimit)
        + (ActivateCands.size() - ActLimit));

    Out.ToLoad.reserve(LoadLimit);
    for (std::size_t I = 0; I < LoadLimit; ++I) { Out.ToLoad.push_back(LoadCands[I].Key); }

    Out.ToUnload.reserve(UnloadLimit);
    for (std::size_t I = 0; I < UnloadLimit; ++I) { Out.ToUnload.push_back(UnloadCands[I].Key); }

    Out.ToDeactivate.reserve(DeactLimit);
    std::set<FCellKey> PlannedDeactivate;
    for (std::size_t I = 0; I < DeactLimit; ++I)
    {
        Out.ToDeactivate.push_back(DeactivateCands[I].Key);
        PlannedDeactivate.insert(DeactivateCands[I].Key);
    }

    Out.ToActivate.reserve(ActLimit);
    std::set<FCellKey> PlannedActivate;
    for (std::size_t I = 0; I < ActLimit; ++I)
    {
        Out.ToActivate.push_back(ActivateCands[I].Key);
        PlannedActivate.insert(ActivateCands[I].Key);
    }

    // ── Phase 2: HLOD mutual-exclusion compensation (zero ghosting, zero holes) ──────────────
    if (!HlodWants.empty())
    {
        auto WillSourceBeVisible = [&](const FCellKey& Key) -> bool
        {
            if (PlannedActivate.count(Key) != 0)   { return true; }
            if (PlannedDeactivate.count(Key) != 0) { return false; }
            return GetState(Key) == ECellStateType::Activated;
        };

        std::function<bool(const FCellKey&)> WillHaveVisibleChild = [&](const FCellKey& ProxyKey) -> bool
        {
            const auto* Children = FindProxiedCells(ProxyKey);
            if (Children == nullptr)
            {
                return false;
            }
            for (const FCellKey& Child : *Children)
            {
                if (!IsHlodProxy(Child))
                {
                    if (WillSourceBeVisible(Child)) { return true; }
                }
                else
                {
                    const auto WantIt = HlodWants.find(Child);
                    const bool bChildLoaded = GetState(Child) == ECellStateType::Loaded
                        || GetState(Child) == ECellStateType::Activated;
                    if (WillHaveVisibleChild(Child)) { return true; }
                    if (WantIt != HlodWants.end() && WantIt->second.bWantsVisible && bChildLoaded)
                    {
                        return true;
                    }
                }
            }
            return false;
        };

        for (const auto& [ProxyKey, Want] : HlodWants)
        {
            const ECellStateType CurState = GetState(ProxyKey);
            const bool bChildVisible      = WillHaveVisibleChild(ProxyKey);
            const bool bShouldBeVisible   = Want.bWantsVisible && !bChildVisible;

            if (CurState == ECellStateType::Activated && !bShouldBeVisible)
            {
                Out.ToDeactivateHlod.push_back(ProxyKey);
            }
            else if (CurState == ECellStateType::Loaded && bShouldBeVisible)
            {
                Out.ToActivateHlod.push_back(ProxyKey);
            }
        }
    }
}

} // namespace Maho::WorldPartitionDetail
