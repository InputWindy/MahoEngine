// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <Navigation/INavigation.h>
#include <Runtime/EngineBase.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>

namespace
{
using namespace Maho;
using E = ENavResult;

#define EXPECT(Expr) do { if (!(Expr)) { \
    std::fprintf(stderr, "NavigationTests line %d: %s\n", __LINE__, #Expr); return false; \
} } while (false)

void AddCell(std::vector<FNavAreaTriangle>& Faces, double X, double Y, std::uint8_t Area = 0)
{
    const FVec3d A{X, Y, 0}, B{X + 1, Y, 0}, C{X, Y + 1, 0}, D{X + 1, Y + 1, 0};
    Faces.push_back({ A, B, C, Area });
    Faces.push_back({ B, D, C, Area });
}

bool TestSurface(INavigationService& Nav)
{
    FNavWorldDesc Desc;
    Desc.Dimension = ESpaceDimType::Space2D;
    Desc.MaxTriangles = 12;
    std::string Name = "Square";
    Desc.Name = Name;
    auto* World = Nav.CreateWorld(Desc);
    Name[0] = 'X';
    EXPECT(World && World->GetName() == "Square" && World->GetDimension() == Desc.Dimension);
    EXPECT(Nav.GetWorldCount() == 1);
    const FVec3d Start{.25, .25, 0}, Goal{2.75, .75, 0};
    FNavPathResult Path;
    FNavQueryFilter Query;
    auto Find = [&] { return World->FindPathFiltered(Start, Goal, Query, Path); };
    EXPECT(Find() == E::EmptySurface);

    std::vector<FNavAreaTriangle> Faces;
    AddCell(Faces, 0, 0);
    AddCell(Faces, 1, 0, 1);
    AddCell(Faces, 2, 0);
    EXPECT(World->ReplaceSurface(Faces) == E::Success);
    EXPECT(World->FindPath(Start, Goal, 3, Path));
    EXPECT(Path.bComplete && !Path.bPartial && Path.Waypoints.front() == Start && Path.Waypoints.back() == Goal);
    const double BaseCost = Path.Cost;
    const auto Revision = Path.Revision;
    EXPECT(World->FindPath(Path.Waypoints.back(), Path.Waypoints.front(), 3, Path));
    EXPECT(std::abs(Path.Cost - BaseCost) < 1e-9);

    const auto NaN = std::numeric_limits<double>::quiet_NaN();
    {
        auto Bad = Faces;
        Bad[0].A.X = NaN;
        EXPECT(World->ReplaceSurface(Bad) == E::InvalidSurface);
        Bad[0].A = Bad[0].B;
        EXPECT(World->ReplaceSurface(Bad) == E::InvalidSurface);
        Bad[0] = Faces[0];
        Bad[0].C.Z = 1;
        EXPECT(World->ReplaceSurface(Bad) == E::InvalidSurface);
        Bad[0] = Faces[0];
        Bad.push_back(Faces[1]);
        EXPECT(World->ReplaceSurface(Bad) == E::InvalidSurface);
        Bad.back() = {Faces[0].B, Faces[0].C, {3, 4, 0}};
        EXPECT(World->ReplaceSurface(Bad) == E::InvalidSurface);
        Bad.resize(13);
        EXPECT(World->ReplaceSurface(Bad) == E::CapacityExceeded);
        EXPECT(Find() == E::Success && Path.Revision == Revision);
    }

    Query.AreaMask = 1;
    EXPECT(Find() == E::Unreachable && !Path.bComplete && Path.Waypoints.empty() && Path.Cost == 0);
    Query.bAllowPartial = true;
    EXPECT(Find() == E::Unreachable && Path.bPartial && !Path.bComplete);
    EXPECT(Path.Waypoints.front() == Start && Path.Waypoints.back() != Goal);
    Query.AreaMask = 0;
    EXPECT(Find() == E::StartBlocked && Path.Waypoints.empty());
    Query = {};
    Query.MaxLocationTests = 1;
    EXPECT(Find() == E::LocationBudgetExceeded && Path.LocationTests == 1);
    Query = {};
    Query.MaxNodes = 1;
    EXPECT(Find() == E::SearchBudgetExceeded && Path.VisitedNodes == 1 && Path.Waypoints.empty());
    Query = {};
    Query.MaxNodes = 2;
    Query.bAllowPartial = true;
    EXPECT(Find() == E::SearchBudgetExceeded && Path.bPartial && Path.Waypoints.back() != Goal);
    Query = {};
    Query.MaxWaypoints = 2;
    EXPECT(Find() == E::WaypointBudgetExceeded && Path.Waypoints.empty());
    Query = {};
    Query.AreaCost[1] = NaN;
    EXPECT(Find() == E::InvalidInput && Path.Waypoints.empty());
    Query.AreaCost[1] = 0;
    EXPECT(Find() == E::InvalidInput);
    Query = {};
    EXPECT(World->FindPathFiltered({-1, 0, 0}, Goal, Query, Path) == E::StartOutside);
    EXPECT(World->FindPathFiltered(Start, {4, 0, 0}, Query, Path) == E::GoalOutside);
    EXPECT(World->FindPathFiltered(Start, {NaN, 0, 0}, Query, Path) == E::InvalidInput);
    EXPECT(World->FindPath(Start, Start, 1, Path) && Path.Waypoints.size() == 1 && Path.Cost == 0);

    for (int X = 0; X < 3; ++X) AddCell(Faces, X, 1);
    EXPECT(World->ReplaceSurface(Faces) == E::Success);
    Query.AreaCost[1] = 50;
    EXPECT(Find() == E::Success && Path.Cost > BaseCost && Path.Cost < 10);
    EXPECT(std::any_of(Path.Waypoints.begin(), Path.Waypoints.end(), [](auto P) { return P.Y > 1; }));
    const auto Detour = Path.Cost;
    Query = {};
    const std::array BlockMiddle{ FBox3d{ {1.1, .1, -1}, {1.9, .9, 1} } };
    EXPECT(World->ReplaceObstacles(BlockMiddle) == E::Success);
    EXPECT(Find() == E::Success && std::abs(Path.Cost - Detour) < 1e-9);
    const auto BlockedRevision = Path.Revision;
    const std::array BlockGoal{ FBox3d{ {2.1, .1, -1}, {2.9, .9, 1} } };
    // Moving/duplicating a box within the same two blocked faces changes no route.
    // Off-surface boxes and input order must not affect this equivalence either.
    const FBox3d ChangedBox{{1.3, .2, -1}, {1.4, .25, 1}};
    const FBox3d Outside{{4, 0, 0}, {5, 1, 1}};
    EXPECT(World->SyncObstacles(std::array{Outside, ChangedBox, ChangedBox}) == E::Success);
    EXPECT(World->SyncObstacles(std::array{ChangedBox, Outside}) == E::Success);
    EXPECT(World->GetRevision() == BlockedRevision);
    EXPECT(Find() == E::Success && Path.Revision == BlockedRevision && std::abs(Path.Cost - Detour) < 1e-9);
    // Validate the entire batch before publishing, even for a repeated prefix.
    EXPECT(World->SyncObstacles(std::array{ChangedBox, FBox3d{}}) == E::InvalidInput);
    EXPECT(World->SyncObstacles(BlockMiddle, 0) == E::LocationBudgetExceeded);
    EXPECT(World->SyncObstacles(BlockGoal, 0) == E::LocationBudgetExceeded);
    EXPECT(World->ReplaceObstacles(BlockGoal, 0) == E::LocationBudgetExceeded);
    EXPECT(World->ReplaceObstacles(std::array{FBox3d{}}) == E::InvalidInput);
    EXPECT(Find() == E::Success && Path.Revision == BlockedRevision);
    // The same number of faces can block the goal instead of the detour.
    EXPECT(World->SyncObstacles(BlockGoal) == E::Success && World->GetRevision() == BlockedRevision + 1);
    EXPECT(Find() == E::GoalBlocked);
    EXPECT(World->ReplaceObstacles(BlockGoal) == E::Success && World->GetRevision() == BlockedRevision + 2);
    EXPECT(World->SyncObstacles({}) == E::Success && World->GetRevision() == BlockedRevision + 3);
    EXPECT(World->SyncObstacles({}) == E::Success && World->GetRevision() == BlockedRevision + 3);
    EXPECT(World->ReplaceObstacles({}) == E::Success && World->GetRevision() == BlockedRevision + 4);
    EXPECT(Find() == E::Success && std::abs(Path.Cost - BaseCost) < 1e-9);
    EXPECT(World->ReplaceSurface({}) == E::Success && Find() == E::EmptySurface);
    Faces.clear();
    AddCell(Faces, 0, 0);
    AddCell(Faces, 1, 1);
    EXPECT(World->ReplaceSurface(Faces) == E::Success);
    EXPECT(!World->FindPath(Start, {1.5, 1.5, 0}, 1, Path) && Path.Status == E::Unreachable);
    Query.MaxNodes = 1;
    EXPECT(World->FindPathFiltered(Start, {.4, .4, 0}, Query, Path) == E::Success && Path.VisitedNodes == 1);
    EXPECT(Nav.DestroyWorld(World) && Nav.GetWorldCount() == 0);
    return true;
}

bool TestFloors(INavigationService& Nav, ESpaceDimType Dim)
{
    FNavWorldDesc Desc;
    Desc.Dimension = Dim;
    auto* World = Nav.CreateWorld(Desc);
    EXPECT(World);
    auto Project = [Dim](double X, double Y, double Height)
    {
        return Dim == ESpaceDimType::Space3D ? FVec3d{X, Height, Y} : FVec3d{X, Y, Height};
    };
    const std::array Floors{
        FNavAreaTriangle{Project(0, 0, 0), Project(4, 0, 0), Project(0, 4, 0)},
        FNavAreaTriangle{Project(0, 0, 3), Project(4, 0, 3), Project(0, 4, 3)}
    };
    EXPECT(World->ReplaceSurface(Floors) == E::Success);
    const auto Start = Project(.5, .5, 0);
    const auto Goal = Project(.5, .5, 3);
    FNavPathResult Path;
    EXPECT(!World->FindPath(Start, Goal, UINT64_MAX, Path) && Path.Status == E::Unreachable);
    EXPECT(!World->FindPath(Start, Project(.5, .5, 1.5), UINT64_MAX, Path) && Path.Status == E::GoalOutside);
    std::array Links{FNavOffMeshLinkDesc{7, 0, 1, Project(1, 1, 0), Project(1, 1, 3), 63, false}};
    EXPECT(World->ReplaceSurface(Floors, Links) == E::Success);
    EXPECT(!World->FindPath(Start, Goal, 1, Path) && Path.Status == E::Unreachable);
    EXPECT(World->FindPath(Start, Goal, UINT64_MAX, Path));
    EXPECT(Path.Links.size() == 1 && Path.Links.front().LinkId == 7);
    EXPECT(Path.Waypoints[Path.Links.front().FromWaypoint] == Links[0].Start);
    EXPECT(Path.Waypoints[Path.Links.front().ToWaypoint] == Links[0].End);
    EXPECT(!World->FindPath(Goal, Start, UINT64_MAX, Path) && Path.Links.empty());
    Links[0].bBidirectional = true;
    EXPECT(World->ReplaceSurface(Floors, Links) == E::Success);
    EXPECT(World->FindPath(Goal, Start, UINT64_MAX, Path));
    const auto Cost = Path.Cost;
    EXPECT(std::abs(Cost - (3.0 + std::sqrt(2.0))) < 1e-9);
    EXPECT(World->ReplaceSurface(Floors, std::array{Links[0], Links[0]}) == E::InvalidLink);
    Links[0].Start = Goal;
    EXPECT(World->ReplaceSurface(Floors, Links) == E::InvalidLink);

    const FVec3d Delta{1e8, 0, -1e7};
    EXPECT(World->ShiftOrigin(Delta));
    EXPECT(!World->ShiftOrigin({1e30, 0, 0}));
    World->Update(1.0 / 60.0);
    EXPECT(World->FindPath(Start - Delta, Goal - Delta, UINT64_MAX, Path));
    EXPECT(Path.Cost == Cost && Path.Waypoints.front() == Start - Delta && Path.Waypoints.back() == Goal - Delta);
    const auto Block = FBox3d::FromCenterExtent(Goal - Delta, {.1, .1, .1});
    EXPECT(World->ReplaceObstacles(std::array{Block}) == E::Success);
    const auto Blocked = World->GetRevision();
    EXPECT(World->SyncObstacles(std::array{Block}) == E::Success && World->GetRevision() == Blocked);
    EXPECT(!World->FindPath(Start - Delta, Goal - Delta, UINT64_MAX, Path) && Path.Status == E::GoalBlocked);

    const std::array Ramp{ Floors[0], FNavAreaTriangle{Project(4, 0, 0), Project(0, 4, 0), Project(4, 4, 2)} };
    if (Dim == ESpaceDimType::Space3D)
    {
        EXPECT(World->ReplaceSurface(Ramp) == E::Success);
        EXPECT(World->FindPath(Start, Project(3, 3, 1), 1, Path));
        EXPECT(Path.Waypoints.size() == 3 && Path.Waypoints[1] == Project(2, 2, 0));
    }
    else EXPECT(World->ReplaceSurface(Ramp) == E::InvalidSurface);
    EXPECT(Nav.DestroyWorld(World));
    return true;
}

bool TestConcurrentQueries(INavigationService& Nav, FTaskSystem& Tasks)
{
    FNavWorldDesc Desc;
    Desc.Dimension = ESpaceDimType::Space2D;
    auto* World = Nav.CreateWorld(Desc);
    EXPECT(World);
    std::vector<FNavAreaTriangle> Faces;
    for (int Y = 0; Y < 24; ++Y)
        for (int X = 0; X < 24; ++X) AddCell(Faces, X, Y);
    const auto Begin = std::chrono::steady_clock::now();
    EXPECT(World->ReplaceSurface(Faces) == E::Success);
    const auto Built = std::chrono::steady_clock::now();
    const FVec3d Start{.25, .25, 0}, Goal{23.75, 23.75, 0};
    FNavPathResult Reference;
    EXPECT(World->FindPath(Start, Goal, 1, Reference));
    constexpr std::size_t Queries = 128;
    std::vector<unsigned> Counts(Queries);
    Tasks.Advance(1);
    const auto T0 = std::chrono::steady_clock::now();
    const auto Batch = Tasks.ParallelFor("Navigation.Readers", Queries, 4, [&](FTaskBuilder& Builder)
    {
        auto Out = Builder.WriteSpan(Counts);
        return [Out, World, &Reference, Start, Goal](std::size_t First, std::size_t Last)
        {
            for (auto I = First; I < Last; ++I)
            {
                FNavPathResult Path;
                if (World->FindPath(Start, Goal, 1, Path) && Path.Waypoints == Reference.Waypoints &&
                    Path.Cost == Reference.Cost && Path.Revision == Reference.Revision)
                    Out[I] = Path.VisitedNodes;
            }
        };
    });
    EXPECT(Batch.IsValid());
    Tasks.Wait(Batch);
    const auto T1 = std::chrono::steady_clock::now();
    for (auto Count : Counts) EXPECT(Count && Count == Reference.VisitedNodes);
    std::printf("Nav bench: %zu triangles, build %.3f ms, %zu queries %.3f ms, %u visits/query, cost %.8f\n",
        Faces.size(), std::chrono::duration<double, std::milli>(Built - Begin).count(),
        Queries, std::chrono::duration<double, std::milli>(T1 - T0).count(), Reference.VisitedNodes, Reference.Cost);

    // Even revisions block the destination, odd revisions must expose the complete route.
    Tasks.Advance(2);
    std::atomic<bool> Valid{true};
    const auto Readers = Tasks.ParallelFor("Navigation.Revisions", 32, 2, [&](FTaskBuilder&)
    {
        return [World, Start, Goal, &Valid](std::size_t First, std::size_t Last)
        {
            for (auto I = First; I < Last; ++I)
            {
                FNavPathResult Path;
                const bool Complete = World->FindPath(Start, Goal, 1, Path);
                if (Complete != (Path.Revision % 2 == 1) || (!Complete && Path.Status != E::GoalBlocked))
                    Valid = false;
            }
        };
    });
    EXPECT(Readers.IsValid());
    const std::array Block{FBox3d::FromCenterExtent(Goal, {.1, .1, .1})};
    for (int I = 0; I < 16; ++I)
    {
        if (World->SyncObstacles(Block) != E::Success || World->SyncObstacles(Block) != E::Success ||
            World->SyncObstacles({}) != E::Success || World->SyncObstacles({}) != E::Success)
            Valid = false;
    }
    Tasks.Wait(Readers);
    EXPECT(Valid.load() && World->GetRevision() == Reference.Revision + 32);
    EXPECT(Nav.DestroyWorld(World));
    return true;
}

class FNavigationTests final : public FEngineBase
{
    int OnRun() override
    {
        auto Nav = GetNavigationService();
        if (!Nav || Nav->GetWorldCount() != 0 || Nav->DestroyWorld(nullptr)) return 1;
        FNavWorldDesc Invalid;
        Invalid.MaxTriangles = 0;
        if (Nav->CreateWorld(Invalid)) return 1;
        if (!TestSurface(*Nav) || !TestFloors(*Nav, ESpaceDimType::Space3D) ||
            !TestFloors(*Nav, ESpaceDimType::Space2_5D) || !TestConcurrentQueries(*Nav, TaskSystem())) return 1;
        if (Nav->GetWorldCount() != 0) return 1;
        // Exercise lease-protected shutdown with a remaining service-owned world.
        return Nav->CreateWorld({}) ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FNavigationTests)
