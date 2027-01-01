// Copyright (c) 2026 Maho Engine contributors.
#include <Core/Diagnostics/Fatal.h>
#include <Core/Module/Module.h>
#include <Navigation/INavigation.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <set>
#include <shared_mutex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace
{
using namespace Maho;

constexpr std::uint32_t NoIndex = UINT32_MAX;
constexpr double CoordinateLimit = 1.0e12;

bool ValidPoint(const FVec3d& P)
{
    return P.IsFinite() && std::abs(P.X) <= CoordinateLimit &&
           std::abs(P.Y) <= CoordinateLimit && std::abs(P.Z) <= CoordinateLimit;
}

bool ValidDimension(ESpaceDimType Dim)
{
    return Dim == ESpaceDimType::Space2D || Dim == ESpaceDimType::Space2_5D ||
           Dim == ESpaceDimType::Space3D;
}

bool Allowed(const FNavQueryFilter& Filter, std::uint8_t Area)
{
    return (Filter.AreaMask & (std::uint64_t{1} << Area)) != 0;
}

struct FFace
{
    FNavAreaTriangle Triangle;
    FBox3d Bounds;
    FVec3d Normal;
    std::vector<std::uint32_t> Outgoing;

    // The plane test uses a world-space tolerance. The edge tests are in the
    // triangle's own plane, so stacked surfaces retain distinct identities.
    bool Contains(const FVec3d& P, double Tolerance) const
    {
        const auto& A = Triangle.A;
        const auto& B = Triangle.B;
        const auto& C = Triangle.C;
        return std::abs(Normal.Dot(P - A)) <= Tolerance &&
               Normal.Dot((B - A).Cross(P - A)) >= -1e-12 &&
               Normal.Dot((C - B).Cross(P - B)) >= -1e-12 &&
               Normal.Dot((A - C).Cross(P - C)) >= -1e-12;
    }
};

struct FPortal
{
    std::uint32_t To;
    FVec3d Entry;
    FVec3d Exit;
    std::uint32_t LinkId = 0;
    std::uint8_t Area = 0;
};

struct FSurface
{
    std::vector<FFace> Faces;
    std::vector<FPortal> Portals;
    std::vector<std::uint8_t> Blocked;
    std::vector<std::uint32_t> ByMinX;
    std::vector<double> PrefixMaxX;

    // A sorted interval index prunes distant faces for endpoint and obstacle
    // queries. Charge individual candidates even when they miss on Y or Z.
    template<class FVisit>
    bool Visit(double MinX, double MaxX, std::uint32_t& Remaining, FVisit&& VisitFace) const
    {
        auto End = std::upper_bound(ByMinX.begin(), ByMinX.end(), MaxX,
            [&](double X, std::uint32_t Id) { return X < Faces[Id].Bounds.Min.X; });
        while (End != ByMinX.begin())
        {
            --End;
            if (PrefixMaxX[static_cast<std::size_t>(End - ByMinX.begin())] < MinX) break;
            if (!Remaining) return false;
            --Remaining;
            VisitFace(*End);
        }
        return true;
    }

    bool AddPortal(std::uint32_t From, FPortal Portal)
    {
        auto& Edges = Faces[From].Outgoing;
        if (Edges.size() >= 32) return false;
        Edges.push_back(static_cast<std::uint32_t>(Portals.size()));
        Portals.push_back(Portal);
        return true;
    }

    ENavResult Build(std::span<const FNavAreaTriangle> Triangles,
        std::span<const FNavOffMeshLinkDesc> Links, ESpaceDimType Dim, double Tolerance)
    {
        // Weld only exact, undirected 3D edges. A vertex or a shared projection
        // is insufficient. A third incident face makes the edge ambiguous.
        struct FEdgeOwner { std::uint32_t Id; FVec3d Opposite; };
        std::map<std::array<double, 6>, FEdgeOwner> Edges;
        Faces.reserve(Triangles.size());
        for (const auto& T : Triangles)
        {
            if (!ValidPoint(T.A) || !ValidPoint(T.B) || !ValidPoint(T.C) || T.Area >= 64 ||
                (Dim == ESpaceDimType::Space2D && (T.A.Z != 0 || T.B.Z != 0 || T.C.Z != 0)) ||
                (Dim == ESpaceDimType::Space2_5D && (T.A.Z != T.B.Z || T.A.Z != T.C.Z)))
            {
                return ENavResult::InvalidSurface;
            }
            const auto N = (T.B - T.A).Cross(T.C - T.A);
            const double Len = N.Length();
            if (Len <= 1e-10) return ENavResult::InvalidSurface;
            const auto Id = static_cast<std::uint32_t>(Faces.size());
            auto& Face = Faces.emplace_back();
            Face.Triangle = T;
            Face.Normal = N / Len;
            const std::array Points{T.A, T.B, T.C};
            for (std::size_t I = 0; I < 3; ++I)
            {
                auto A = Points[I];
                auto B = Points[(I + 1) % 3];
                Face.Bounds.Encapsulate(A);
                if (std::tie(A.X, A.Y, A.Z) > std::tie(B.X, B.Y, B.Z)) std::swap(A, B);
                auto [It, Inserted] = Edges.emplace(std::array{A.X, A.Y, A.Z, B.X, B.Y, B.Z},
                    FEdgeOwner{Id, Points[(I + 2) % 3]});
                if (!Inserted)
                {
                    auto& Other = It->second;
                    if (Other.Id == NoIndex || Other.Opposite == Points[(I + 2) % 3])
                        return ENavResult::InvalidSurface;
                    const auto Mid = (A + B) * 0.5;
                    if (!AddPortal(Id, { Other.Id, Mid, Mid }) || !AddPortal(Other.Id, { Id, Mid, Mid }))
                        return ENavResult::CapacityExceeded;
                    Other.Id = NoIndex;
                }
            }
        }

        std::set<std::uint32_t> LinkIds;
        for (const auto& L : Links)
        {
            if (!L.LinkId || L.Area >= 64 || !LinkIds.insert(L.LinkId).second ||
                L.FromTriangle >= Faces.size() || L.ToTriangle >= Faces.size() ||
                L.FromTriangle == L.ToTriangle || !ValidPoint(L.Start) || !ValidPoint(L.End) ||
                (Dim == ESpaceDimType::Space2D && (L.Start.Z != 0 || L.End.Z != 0)) ||
                !Faces[L.FromTriangle].Contains(L.Start, Tolerance) ||
                !Faces[L.ToTriangle].Contains(L.End, Tolerance))
            {
                return ENavResult::InvalidLink;
            }
            if (!AddPortal(L.FromTriangle, {L.ToTriangle, L.Start, L.End, L.LinkId, L.Area}) ||
                (L.bBidirectional && !AddPortal(L.ToTriangle, {L.FromTriangle, L.End, L.Start, L.LinkId, L.Area})))
                return ENavResult::CapacityExceeded;
        }

        ByMinX.resize(Faces.size());
        std::iota(ByMinX.begin(), ByMinX.end(), 0u);
        std::sort(ByMinX.begin(), ByMinX.end(), [&](auto A, auto B)
        {
            return std::tie(Faces[A].Bounds.Min.X, A) < std::tie(Faces[B].Bounds.Min.X, B);
        });
        PrefixMaxX.reserve(Faces.size());
        double Right = -CoordinateLimit;
        for (auto Id : ByMinX)
        {
            Right = std::max(Right, Faces[Id].Bounds.Max.X);
            PrefixMaxX.push_back(Right);
        }
        Blocked.resize(Faces.size());
        return ENavResult::Success;
    }

    ENavResult Locate(const FVec3d& P, double Tolerance, const FNavQueryFilter& Filter,
        std::uint32_t& Remaining, bool IsStart, std::uint32_t& Out) const
    {
        Out = NoIndex;
        double Best = std::numeric_limits<double>::infinity();
        bool bBlocked = false;
        if (!Visit(P.X - Tolerance, P.X + Tolerance, Remaining, [&](std::uint32_t Id)
        {
            const auto& Face = Faces[Id];
            if (!Face.Contains(P, Tolerance)) return;
            const double Distance = std::abs(Face.Normal.Dot(P - Face.Triangle.A));
            const bool Disabled = Blocked[Id] || !Allowed(Filter, Face.Triangle.Area);
            if (std::tie(Distance, Disabled, Id) < std::tie(Best, bBlocked, Out))
            {
                Best = Distance;
                bBlocked = Disabled;
                Out = Id;
            }
        })) return ENavResult::LocationBudgetExceeded;
        if (Out == NoIndex) return IsStart ? ENavResult::StartOutside : ENavResult::GoalOutside;
        if (bBlocked) return IsStart ? ENavResult::StartBlocked : ENavResult::GoalBlocked;
        return ENavResult::Success;
    }
};

// Each arrival portal is a distinct state. Merging all arrivals at one
// triangle would discard alternatives with different continuation costs.
struct FSearch
{
    const FSurface& Surface;
    const FNavQueryFilter& Filter;
    const FVec3d Start;
    const FVec3d Goal;
    const FVec3d Origin;
    FNavPathResult& Result;

    struct FLabel
    {
        double Cost = std::numeric_limits<double>::infinity();
        std::uint32_t Previous = NoIndex;
        bool bClosed = false;
    };
    std::unordered_map<std::uint32_t, FLabel> Labels{};
    std::set<std::pair<double, std::uint32_t>> Open{};

    double Estimate(const FVec3d& P) const
    {
#if defined(MAHO_NAVIGATION_UNIFORM_COST)
        (void)P;
        return 0.0;
#else
        // Area and link multipliers are at least one.
        return (P - Goal).Length();
#endif
    }

    ENavResult Finish(std::uint32_t Last, double Cost, ENavResult Reason)
    {
        if (Reason != ENavResult::Success && (!Filter.bAllowPartial || Last == NoIndex)) return Reason;
        std::vector<std::uint32_t> Reverse;
        for (auto Id = Last; Id != NoIndex; Id = Labels.at(Id).Previous)
        {
            Reverse.push_back(Id);
        }

        std::vector<FVec3d> Points;
        std::vector<FNavLinkStep> Steps;
        auto Append = [&](const FVec3d& Point, bool Force = false)
        {
            const auto Local = Point - Origin;
            if (!Force && !Points.empty() && Points.back() == Local) return true;
            if (Points.size() >= Filter.MaxWaypoints) return false;
            Points.push_back(Local);
            return true;
        };
        if (!Append(Start)) return ENavResult::WaypointBudgetExceeded;
        for (auto It = Reverse.rbegin(); It != Reverse.rend(); ++It)
        {
            const auto& Gate = Surface.Portals[*It];
            if (!Append(Gate.Entry)) return ENavResult::WaypointBudgetExceeded;
            if (Gate.LinkId)
            {
                const auto Index = static_cast<std::uint32_t>(Points.size());
                if (!Append(Gate.Exit, true)) return ENavResult::WaypointBudgetExceeded;
                Steps.push_back({ Gate.LinkId, Index - 1, Index });
            }
        }
        if (Reason == ENavResult::Success && !Append(Goal)) return ENavResult::WaypointBudgetExceeded;
        if (Reason != ENavResult::Success && Points.size() < 2) return Reason;
        Result.Waypoints = std::move(Points);
        Result.Links = std::move(Steps);
        Result.Cost = Cost;
        Result.bComplete = Reason == ENavResult::Success;
        Result.bPartial = !Result.bComplete;
        return Reason;
    }

    ENavResult Run(std::uint32_t From, std::uint32_t To)
    {
        // NoIndex identifies the start state and terminates predecessor chains.
        Labels.emplace(NoIndex, FLabel{0.0});
        Open.emplace(Estimate(Start), NoIndex);
        std::uint32_t Nearest = NoIndex;
        std::uint32_t End = NoIndex;
        double Distance = (Start - Goal).Length();
        double EndCost = std::numeric_limits<double>::infinity();
        while (!Open.empty())
        {
            const auto [LowerBound, Id] = *Open.begin();
            if (LowerBound >= EndCost) break;
            Open.erase(Open.begin());
            auto& Label = Labels.at(Id);
            Label.bClosed = true;
            ++Result.VisitedNodes;
            const auto FaceId = Id == NoIndex ? From : Surface.Portals[Id].To;
            const auto Point = Id == NoIndex ? Start : Surface.Portals[Id].Exit;
            const auto& Face = Surface.Faces[FaceId];
            const double Factor = Filter.AreaCost[Face.Triangle.Area];
            const double Remaining = (Point - Goal).Length();
            if (Remaining < Distance)
            {
                Nearest = Id;
                Distance = Remaining;
            }
            if (FaceId == To)
            {
                const double Total = Label.Cost + Remaining * Factor;
                if (Total < EndCost)
                {
                    EndCost = Total;
                    End = Id;
                }
                // A direct unit-cost segment in one convex face attains the
                // global lower bound, also for the uniform-cost provider.
                if (EndCost <= LowerBound || (Id == NoIndex && Factor == 1.0)) break;
            }
            for (auto Next : Face.Outgoing)
            {
                const auto& Gate = Surface.Portals[Next];
                if (Surface.Blocked[Gate.To] || !Allowed(Filter, Surface.Faces[Gate.To].Triangle.Area) ||
                    (Gate.LinkId && !Allowed(Filter, Gate.Area))) continue;
                const double Cost = Label.Cost + (Point - Gate.Entry).Length() * Factor +
                    (Gate.Entry - Gate.Exit).Length() * Filter.AreaCost[Gate.Area];
                if (Cost + Estimate(Gate.Exit) >= EndCost) continue;
                if (!Labels.contains(Next) && Labels.size() >= Filter.MaxNodes)
                    return Finish(Nearest, Labels.at(Nearest).Cost, ENavResult::SearchBudgetExceeded);

                auto& Target = Labels[Next];
                if (Target.bClosed || Target.Cost <= Cost) continue;
                const double H = Estimate(Gate.Exit);
                if (std::isfinite(Target.Cost)) Open.erase({Target.Cost + H, Next});
                Target.Cost = Cost;
                Target.Previous = Id;
                Open.emplace(Cost + H, Next);
            }
        }
        if (std::isfinite(EndCost)) return Finish(End, EndCost, ENavResult::Success);
        return Finish(Nearest, Labels.at(Nearest).Cost, ENavResult::Unreachable);
    }
};

class FNavigationWorld final : public INavWorld
{
    const std::string Name;
    const ESpaceDimType Dim;
    const std::uint32_t MaxTriangles;
    const std::uint32_t MaxLinks;
    const double Tolerance;
    mutable std::shared_mutex Mutex;
    FSurface Surface;
    FVec3d Origin;
    std::uint64_t Revision = 0;

    ENavResult Search(FVec3d Start, FVec3d Goal, const FNavQueryFilter& Filter, FNavPathResult& Out) const
    {
        Out.Revision = Revision;
        if (!ValidPoint(Start) || !ValidPoint(Goal) ||
            (Dim == ESpaceDimType::Space2D && (Start.Z != 0 || Goal.Z != 0))) return ENavResult::InvalidInput;
        for (double Cost : Filter.AreaCost)
        {
            if (!std::isfinite(Cost) || Cost < 1.0 || Cost > 1.0e9) return ENavResult::InvalidInput;
        }
        if (Surface.Faces.empty()) return ENavResult::EmptySurface;
        Start += Origin;
        Goal += Origin;
        std::uint32_t From = NoIndex, To = NoIndex;
        auto Remaining = Filter.MaxLocationTests;
        auto Status = Surface.Locate(Start, Tolerance, Filter, Remaining, true, From);
        if (Status == ENavResult::Success)
            Status = Surface.Locate(Goal, Tolerance, Filter, Remaining, false, To);
        Out.LocationTests = Filter.MaxLocationTests - Remaining;
        if (Status != ENavResult::Success) return Status;
        if (!Filter.MaxNodes) return ENavResult::SearchBudgetExceeded;
        if (!Filter.MaxWaypoints) return ENavResult::WaypointBudgetExceeded;
        return FSearch{Surface, Filter, Start, Goal, Origin, Out}.Run(From, To);
    }

public:
    explicit FNavigationWorld(const FNavWorldDesc& Desc)
        : Name(Desc.Name), Dim(Desc.Dimension), MaxTriangles(Desc.MaxTriangles),
          MaxLinks(Desc.MaxLinks), Tolerance(Desc.SurfaceTolerance)
    {
    }

    std::string_view GetName() const noexcept override { return Name; }
    ESpaceDimType GetDimension() const noexcept override { return Dim; }
    std::uint64_t GetRevision() const override
    {
        std::shared_lock Lock(Mutex);
        return Revision;
    }

    void Update(double) noexcept override {} // All published changes are immediately queryable.

    ENavResult ReplaceSurface(std::span<const FNavAreaTriangle> Triangles,
        std::span<const FNavOffMeshLinkDesc> Links) noexcept override
    {
        if (Triangles.size() > MaxTriangles || Links.size() > MaxLinks) return ENavResult::CapacityExceeded;
        try
        {
            FSurface Replacement;
            const auto Status = Replacement.Build(Triangles, Links, Dim, Tolerance);
            if (Status != ENavResult::Success) return Status;
            std::unique_lock Lock(Mutex);
            std::swap(Surface, Replacement);
            Origin = {};
            ++Revision;
            return ENavResult::Success;
        }
        catch (...) { return ENavResult::ResourceFailure; }
    }

    ENavResult ReplaceObstacles(std::span<const FBox3d> Boxes, std::uint32_t Remaining) noexcept override
    {
        return PublishObstacles(Boxes, Remaining, true);
    }

    ENavResult SyncObstacles(std::span<const FBox3d> Boxes, std::uint32_t Remaining) noexcept override
    {
        return PublishObstacles(Boxes, Remaining, false);
    }

private:
    ENavResult PublishObstacles(std::span<const FBox3d> Boxes, std::uint32_t Remaining, bool Force) noexcept
    {
        if (Boxes.size() > 65536) return ENavResult::CapacityExceeded;
        try
        {
            std::unique_lock Lock(Mutex);
            std::vector<std::uint8_t> Blocked(Surface.Faces.size());
            for (const auto& Box : Boxes)
            {
                if (!Box.IsValid() || !ValidPoint(Box.Min) || !ValidPoint(Box.Max)) return ENavResult::InvalidInput;
                const FBox3d Local{Box.Min + Origin, Box.Max + Origin};
                if (!Surface.Visit(Local.Min.X, Local.Max.X, Remaining, [&](std::uint32_t Id)
                {
                    if (Surface.Faces[Id].Bounds.Intersects(Local)) Blocked[Id] = 1;
                })) return ENavResult::LocationBudgetExceeded;
            }
            // Compare exactly what the locator and search consume. An unchanged
            // batch must still pay its full candidate budget and validation.
            if (!Force && Blocked == Surface.Blocked) return ENavResult::Success;
            Surface.Blocked.swap(Blocked);
            ++Revision;
            return ENavResult::Success;
        }
        catch (...) { return ENavResult::ResourceFailure; }
    }

public:
    ENavResult FindPathFiltered(const FVec3d& Start, const FVec3d& Goal,
        const FNavQueryFilter& Filter, FNavPathResult& Out) const noexcept override
    {
        // Inputs may alias waypoints in the caller's previous output.
        FNavPathResult Next;
        try
        {
            std::shared_lock Lock(Mutex);
            Next.Status = Search(Start, Goal, Filter, Next);
        }
        catch (...) { Next.Status = ENavResult::ResourceFailure; }
        Out = std::move(Next);
        return Out.Status;
    }

    bool FindPath(const FVec3d& Start, const FVec3d& Goal,
        std::uint64_t AreaMask, FNavPathResult& Out) const noexcept override
    {
        FNavQueryFilter Filter;
        Filter.AreaMask = AreaMask;
        return FindPathFiltered(Start, Goal, Filter, Out) == ENavResult::Success;
    }

    bool ShiftOrigin(const FVec3d& Delta) noexcept override
    {
        if (!ValidPoint(Delta)) return false;
        try
        {
            std::unique_lock Lock(Mutex);
            const auto Shift = Dim == ESpaceDimType::Space2D ? FVec3d{Delta.X, Delta.Y, 0} : Delta;
            if (!ValidPoint(Origin + Shift)) return false;
            Origin += Shift;
            ++Revision;
            return true;
        }
        catch (...) { return false; }
    }
};

class FNavigationModule final : public IModule, public INavigationService
{
    std::mutex Mutex;
    std::vector<std::unique_ptr<FNavigationWorld>> Worlds;
    std::atomic<std::size_t> Count{0};
    std::atomic<bool> Accepting{false};

public:
    bool Startup(FModuleContext& Context) override
    {
        Accepting.store(true);
        if (Context.Services.Register<INavigationService>(this)) return true;
        Accepting.store(false);
        return false;
    }

    void RequestStop(FModuleContext&) noexcept override { Accepting.store(false); }

    void Shutdown(FModuleContext& Context) noexcept override
    {
        Accepting.store(false);
        try
        {
            Context.Services.Unregister<INavigationService>(this);
            Worlds.clear(); // All service leases and their dependent world users have drained.
            Count.store(0);
        }
        catch (...) { ReportError("Navigation service shutdown failed"); }
    }

    INavWorld* CreateWorld(const FNavWorldDesc& Desc) noexcept override
    {
        if (!Accepting.load() || !ValidDimension(Desc.Dimension) || !Desc.MaxTriangles ||
            Desc.MaxTriangles > 1048576 || Desc.MaxLinks > 1048576 ||
            !std::isfinite(Desc.SurfaceTolerance) || Desc.SurfaceTolerance < 0 || Desc.SurfaceTolerance > 0.01)
            return nullptr;
        try
        {
            auto World = std::make_unique<FNavigationWorld>(Desc);
            std::lock_guard Lock(Mutex);
            if (!Accepting.load()) return nullptr;
            Worlds.push_back(std::move(World));
            Count.store(Worlds.size());
            return Worlds.back().get();
        }
        catch (...) { return nullptr; }
    }

    bool DestroyWorld(INavWorld* World) noexcept override
    {
        if (!World) return false;
        try
        {
            std::lock_guard Lock(Mutex);
            const auto It = std::find_if(Worlds.begin(), Worlds.end(),
                [World](const auto& Candidate) { return Candidate.get() == World; });
            if (It == Worlds.end()) return false;
            Worlds.erase(It);
            Count.store(Worlds.size());
            return true;
        }
        catch (...) { return false; }
    }

    std::size_t GetWorldCount() const noexcept override { return Count.load(); }
};
} // namespace

MAHO_IMPLEMENT_MODULE(FNavigationModule, "Navigation", nullptr)
