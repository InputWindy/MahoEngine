// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <NavigationFeature/NavigationFeature.h>
#include <PhysicsFeature/PhysicsFeature.h>
#include <Runtime/EngineBase.h>
#include <SceneComponent/SceneComponents.h>

#include <chrono>
#include <cmath>
#include <cstdio>

namespace
{
using namespace Maho;
constexpr auto D2 = ESpaceDimType::Space2D;
constexpr auto D25 = ESpaceDimType::Space2_5D;
constexpr auto D3 = ESpaceDimType::Space3D;
using EResult = EGameplayTickResult;

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::fprintf(stderr, "MotionFeatureTests line %d: %s\n", __LINE__, #__VA_ARGS__); return false; \
} } while (false)

template <ESpaceDimType Dim>
bool RunWorld()
{
    using FLocal = TLocalTransformComponent<Dim>;
    TGameplayFramework<Dim> Game;
    auto* Physics = Game.template AddFeature<FPhysicsFeature>();
    auto* Nav = Game.template AddFeature<FNavigationFeature>();
    CHECK(Physics && Nav && Game.Initialize({"Motion"}));
    CHECK(!Game.template AddFeature<FPhysicsFeature>() && !Game.template AddFeature<FNavigationFeature>());
    auto* P = Physics->GetWorld();
    auto* N = Nav->GetWorld();
    CHECK(P && N && P->GetDimension() == Dim && N->GetDimension() == Dim);
    CHECK(P->GetName() == "Motion.Physics" && N->GetName() == "Motion.Navigation");
    const auto Point = [](double X, double Y) -> FVec3d
    {
        if constexpr (Dim == D3) { return {X, 0, Y}; }
        else { return {X, Y, Dim == D25 ? 3.0 : 0.0}; }
    };
    const FNavAreaTriangle Floor[] = {{Point(0, 0), Point(16, 0), Point(0, 16)}};
    CHECK(N->ReplaceSurface(Floor) == ENavResult::Success);
    const auto Version = N->GetRevision();

    IECSRegistry& Reg = Game.GetRegistry();
    FLocal Local{};
    if constexpr (Dim == D3) { Local.Value.Position = Point(1, 1); }
    else if constexpr (Dim == D25)
    {
        Local.Value.PlanarPosition = {1, 1};
        Local.Value.Elevation = 3;
        Local.Value.FloorLayer = 7;
    }
    else { Local.Value.Position = {1, 1}; }
    FRigidBodyComponent Rigid{};
    Rigid.GravityScale = 0;
    FNavAgentComponent Agent{};
    Agent.Goal = Point(6, 3);
    const auto Entity = Reg.CreateEntityInPartition(2, Local, Rigid, FColliderComponent{}, Agent);
    CHECK(Entity.IsValid());
    FGameplayFrameParams Step{};
    Step.DeltaTime = 0;
    auto Tick = [&]() { ++Step.FrameNumber; return Game.Tick(Step) == EResult::Success; };
    CHECK(Tick() && P->GetBodyCount() == 1 && Nav->GetLastQueryCount() == 1);
    const auto Original = Physics->GetBody(Entity);
    FPhysicsBodyState State{};
    CHECK(P->GetBodyState(Original, State) && State.Position == Point(1, 1).ToFloat());
    const auto* Route = Nav->GetPath(Entity);
    CHECK(Route && Route->bComplete && Route->Revision == Version && Route->Waypoints.back() == Agent.Goal);
    CHECK(Tick() && Nav->GetLastQueryCount() == 0 && Physics->GetBody(Entity) == Original);
    CHECK(P->ApplyImpulse(Original, {60, 0, 0}));
    Step.DeltaTime = P->GetFixedDeltaTime();
    CHECK(Tick() && Nav->GetLastQueryCount() == 1);
    CHECK(Physics->GetBody(Entity) == Original);
    CHECK(Reg.GetComponentConst<FRigidBodyComponent>(Entity)->LinearVelocity.X == 60);
    const auto& Updated = Reg.GetComponentConst<FLocal>(Entity)->Value;
    if constexpr (Dim == D25)
    {
        CHECK(Updated.FloorLayer == 7 && Updated.Elevation == 3 && Updated.PlanarPosition.X > 1);
    }
    else { CHECK(Updated.Position.X > 1); }
    CHECK(Nav->GetPath(Entity)->Waypoints.front().X > 1);

    Step.DeltaTime = 0;
    Reg.GetComponent<FRigidBodyComponent>(Entity)->LinearVelocity = {};
    CHECK(Reg.AddComponent(Entity, Local));
    CHECK(Tick() && P->GetBodyState(Original, State) && State.Position.X == 1 && State.LinearVelocity.X == 0);
    CHECK(Nav->GetPath(Entity)->Waypoints.front() == Point(1, 1));
    Reg.GetComponent<FColliderComponent>(Entity)->Shape = EPhysicsShape::Box;
    CHECK(Tick() && P->GetBodyCount() == 1 && Physics->GetBody(Entity) != Original && !P->GetBodyState(Original, State));

    // A failed publication preserves the previous route. A successful edit invalidates it.
    const FBox3d Invalid[] = {FBox3d{}};
    CHECK(N->ReplaceObstacles(Invalid) == ENavResult::InvalidInput && N->GetRevision() == Version);
    CHECK(Tick() && Nav->GetLastQueryCount() == 0);
    const FBox3d Obstacle[] = {{{0, 0, 0}, {2, 2, 4}}};
    CHECK(N->ReplaceObstacles(Obstacle) == ENavResult::Success && !Nav->GetPath(Entity));
    CHECK(Tick() && Nav->GetLastQueryCount() == 1);
    CHECK(Reg.GetComponentConst<FNavAgentComponent>(Entity)->Status == ENavResult::StartBlocked);
    CHECK(Nav->GetPath(Entity)->Waypoints.empty());
    CHECK(N->ReplaceObstacles({}) == ENavResult::Success);
    CHECK(Tick() && Nav->GetPath(Entity)->bComplete);
    ++Reg.GetComponent<FNavAgentComponent>(Entity)->RequestId;
    CHECK(Tick() && Nav->GetLastQueryCount() == 1 && Nav->GetPath(Entity)->bComplete);
    Reg.GetComponent<FNavAgentComponent>(Entity)->AreaMask = 0;
    CHECK(Tick() && Reg.GetComponentConst<FNavAgentComponent>(Entity)->Status == ENavResult::StartBlocked);
    Reg.GetComponent<FNavAgentComponent>(Entity)->AreaMask = 1;
    Reg.GetComponent<FNavAgentComponent>(Entity)->Goal = Point(20, 20);
    CHECK(Tick() && Reg.GetComponentConst<FNavAgentComponent>(Entity)->Status == ENavResult::GoalOutside);
    CHECK(Reg.GetComponentConst<FNavAgentComponent>(Entity)->WaypointCount == 0);

    CHECK(Reg.RemoveComponent<FLocal>(Entity));
    CHECK(!Physics->GetBody(Entity).IsValid() && !Nav->GetPath(Entity));
    CHECK(Tick() && P->GetBodyCount() == 0);
    CHECK(Reg.AddComponent(Entity, Local) && Tick() && P->GetBodyCount() == 1 && Nav->GetPath(Entity));
    Reg.SetPartitionGroupActive(2, false);
    CHECK(!Physics->GetBody(Entity).IsValid() && !Nav->GetPath(Entity));
    CHECK(Tick() && !Nav->GetPath(Entity) && P->GetBodyCount() == 0);
    Reg.SetPartitionGroupActive(2, true);
    CHECK(Tick() && Nav->GetPath(Entity) && P->GetBodyCount() == 1);
    CHECK(Reg.RemoveComponent<FColliderComponent>(Entity) && Reg.RemoveComponent<FNavAgentComponent>(Entity));
    CHECK(Tick() && !Nav->GetPath(Entity) && !Physics->GetBody(Entity).IsValid() && P->GetBodyCount() == 0);
    CHECK(Reg.AddComponent(Entity, FColliderComponent{}) && Reg.AddComponent(Entity, Agent));
    CHECK(Tick() && Nav->GetPath(Entity)->bComplete && P->GetBodyCount() == 1);
    const auto Retired = Physics->GetBody(Entity);
    CHECK(Reg.DestroyPartitionGroup(2) == 1);
    const auto Replacement = Reg.CreateEntity(Local, Rigid, FColliderComponent{}, Agent);
    CHECK(Replacement.IsValid() && Replacement != Entity && Tick());
    CHECK(!P->GetBodyState(Retired, State) && P->GetBodyCount() == 1);
    CHECK(!Nav->GetPath(Entity) && Nav->GetPath(Replacement)->bComplete);
    Reg.Clear();
    CHECK(Tick() && P->GetBodyCount() == 0 && !Nav->GetPath(Replacement));
    return true;
}


class FRejectAttach final : public IGameplayFeature
{
public:
    std::string_view GetName() const noexcept override { return "Reject"; }
    bool OnAttach(const FGameplayContext&) override { return false; }
};

bool RunWorldLifetime()
{
    auto P = GetPhysicsService();
    auto N = GetNavigationService();
    CHECK(P && N);
    auto Counts = [&](std::size_t Count) { return P->GetWorldCount() == Count && N->GetWorldCount() == Count; };
    CHECK(Counts(0));
    FPhysicsFeature Physics;
    FNavigationFeature Navigation;
    {
        TGameplayFramework<D3> Rejected;
        CHECK(Rejected.AttachExternalFeature(&Physics) && Rejected.AttachExternalFeature(&Navigation));
        CHECK(Rejected.AddFeature<FRejectAttach>() && !Rejected.Initialize({"Rejected"}));
        CHECK(Counts(0) && !Physics.GetWorld() && !Navigation.GetWorld());
    }
    TGameplayFramework<D3> A;
    CHECK(A.AttachExternalFeature(&Physics) && A.AttachExternalFeature(&Navigation));
    CHECK(A.Initialize({"A"}) && Counts(1));
    {
        TGameplayFramework<D3> Duplicate;
        CHECK(Duplicate.AttachExternalFeature(&Physics));
        CHECK(!Duplicate.Initialize({"Duplicate"}) && Counts(1));
        CHECK(Physics.GetWorld() && Physics.GetWorld()->GetName() == "A.Physics");
    }
    TGameplayFramework<D3> B;
    auto* PhysicsB = B.AddFeature<FPhysicsFeature>();
    auto* NavB = B.AddFeature<FNavigationFeature>();
    CHECK(PhysicsB && NavB && B.Initialize({"B"}) && Counts(2));
    CHECK(PhysicsB->GetWorld() != Physics.GetWorld() && NavB->GetWorld() != Navigation.GetWorld());

    FColliderComponent Error{};
    Error.Radius = -1;
    const auto Invalid = A.GetRegistry().CreateEntity(FLocalTransform3DComponent{}, FRigidBodyComponent{}, Error);
    const auto Valid = B.GetRegistry().CreateEntity(FLocalTransform3DComponent{}, FRigidBodyComponent{}, FColliderComponent{});
    CHECK(Invalid.IsValid() && Valid.IsValid());
    CHECK(A.Tick({}) == EResult::FixedStepFailed && B.Tick({}) == EResult::Success);
    CHECK(A.GetFailedFeatureName() == "Physics");
    CHECK(A.GetRegistry().DestroyEntity(Invalid));
    CHECK(A.Tick({}) != EResult::Success && PhysicsB->GetBody(Valid).IsValid());
    A.Shutdown();
    CHECK(Counts(1) && !Physics.GetWorld() && !Navigation.GetWorld());
    B.Shutdown();
    return Counts(0);
}

class FTestOrigin final : public IGameplayFeature
{
public:
    FVec3d Next{};
    std::string_view GetName() const noexcept override { return "Origin"; }
    bool ResolveOrigin(const FVec3d&, FGameplayOriginUpdate& Update) override
    {
        Update.bChanged = Next != Update.Position;
        Update.Position = Next;
        return true;
    }
};

bool RunOrigin()
{
    TGameplayFramework<D3> Game;
    auto* Origin = Game.AddFeature<FTestOrigin>();
    CHECK(Origin && Game.Initialize({"Rebase"}));
    FGameplayFrameParams Step{};
    Step.DeltaTime = 0;
    auto Tick = [&]() { ++Step.FrameNumber; return Game.Tick(Step) == EResult::Success; };
    Origin->Next = {200000, 0, 0};
    CHECK(Tick());
    auto* Physics = Game.AddFeature<FPhysicsFeature>();
    auto* Nav = Game.AddFeature<FNavigationFeature>();
    CHECK(Physics && Nav);
    const FNavAreaTriangle Floor[] = {{{0, 0, 0}, {16, 0, 0}, {0, 0, 16}}};
    CHECK(Nav->GetWorld()->ReplaceSurface(Floor) == ENavResult::Success);
    FLocalTransform3DComponent Local{};
    Local.Value.Position = {200002, 0, 1};
    FNavAgentComponent Agent{};
    Agent.Goal = {200004, 0, 2};
    const auto E = Game.GetRegistry().CreateEntity(Local, Agent, FRigidBodyComponent{}, FColliderComponent{});
    CHECK(E.IsValid() && Tick());
    const auto Handle = Physics->GetBody(E);
    FPhysicsBodyState State{};
    CHECK(Physics->GetWorld()->GetBodyState(Handle, State) && State.Position == FVec3{2, 0, 1});
    CHECK(Nav->GetPath(E) && Nav->GetPath(E)->bComplete && Nav->GetPath(E)->Waypoints.back() == Agent.Goal);
    CHECK(Physics->GetWorld()->ApplyImpulse(Handle, {4, 0, 0}));
    Origin->Next.X -= 1000;
    CHECK(Tick() && Nav->GetLastQueryCount() == 1);
    CHECK(Physics->GetWorld()->GetBodyState(Handle, State) && State.Position == FVec3{1002, 0, 1});
    CHECK(State.LinearVelocity.X == 4);
    CHECK(Nav->GetPath(E) && Nav->GetPath(E)->bComplete && Nav->GetPath(E)->Waypoints.front() == Local.Value.Position);
    CHECK(Nav->GetPath(E)->Waypoints.back() == Agent.Goal);
    CHECK(Game.GetRegistry().GetComponentConst<FLocalTransform3DComponent>(E)->Value.Position == Local.Value.Position);

    // Equal deltas leave the relative ECS coordinate unchanged, but ShiftOrigin has already
    // moved the backend body. Reapply the edited absolute pose without losing the impulse.
    ++Origin->Next.X;
    ++Local.Value.Position.X;
    CHECK(Game.GetRegistry().AddComponent(E, Local) && Tick());
    CHECK(Physics->GetWorld()->GetBodyState(Handle, State) && State.Position == FVec3{1002, 0, 1});
    CHECK(State.LinearVelocity.X == 4);
    CHECK(Nav->GetPath(E) && Nav->GetPath(E)->bComplete && Nav->GetPath(E)->Waypoints.front() == Local.Value.Position);
    Step.DeltaTime = Physics->GetWorld()->GetFixedDeltaTime();
    CHECK(Tick() && Game.GetRegistry().GetComponentConst<FLocalTransform3DComponent>(E)->Value.Position.X > Local.Value.Position.X);
    return true;
}

bool RunLoad(FTaskSystem& Tasks)
{
    constexpr std::size_t Count = 1024;
    constexpr std::size_t Rounds = 16;
    TGameplayFramework<D3> Game;
    auto* Physics = Game.AddFeature<FPhysicsFeature>();
    auto* Nav = Game.AddFeature<FNavigationFeature>();
    CHECK(Physics && Nav && Game.Initialize({"Load"}));
    auto& Reg = Game.GetRegistry();
    const FNavAreaTriangle Floor[] = {{{0, 0, 0}, {256, 0, 0}, {0, 0, 256}}};
    CHECK(Nav->GetWorld()->ReplaceSurface(Floor) == ENavResult::Success);
    FNavAgentComponent Agent{};
    Agent.Goal = {80, 0, 3};
    FRigidBodyComponent Rigid{};
    Rigid.GravityScale = 0;
    Rigid.LinearVelocity = {1.5f, 0, 0};
    FEntity First{};
    for (std::size_t I = 0; I < Count; ++I)
    {
        FLocalTransform3DComponent Local{};
        Local.Value.Position = {1.0 + 2.0 * (I % 32), 0, 1.0 + 2.0 * (I / 32)};
        const auto E = Reg.CreateEntityInPartition(2, Local, Agent, Rigid, FColliderComponent{});
        CHECK(E.IsValid());
        if (!I) { First = E; }
    }
    FGameplayFrameParams Step{};
    Step.DeltaTime = 0;
    auto Tick = [&]() { ++Step.FrameNumber; return Game.Tick(Step) == EResult::Success; };
    CHECK(Tick() && Nav->GetLastQueryCount() == Count && Physics->GetWorld()->GetBodyCount() == Count);
    const auto Body = Physics->GetBody(First);
    CHECK(Body.IsValid() && Nav->GetPath(First) && Nav->GetPath(First)->bComplete);
    using FClock = std::chrono::steady_clock;
    const auto Begin = FClock::now();
    for (std::size_t I = 0; I < Rounds; ++I)
    {
        CHECK(Tick() && Nav->GetLastQueryCount() == 0);
    }
    const auto Active = FClock::now();
    Step.DeltaTime = Physics->GetWorld()->GetFixedDeltaTime();
    for (std::size_t I = 0; I < Rounds; ++I)
    {
        Reg.Query().ForEach([](FLocalTransform3DComponent& Local) { Local.Value.Position.X += 0.01; });
        CHECK(Tick() && Nav->GetLastQueryCount() == Count && Physics->GetBody(First) == Body);
    }
    const auto End = FClock::now();
    using FMicroseconds = std::chrono::duration<double, std::micro>;
    std::printf("motion entities=%zu rounds=%zu idle_us_per_tick=%.1f edit_step_routes_us_per_tick=%.1f\n",
                Count, Rounds, FMicroseconds(Active - Begin).count() / Rounds, FMicroseconds(End - Active).count() / Rounds);
    CHECK(Physics->GetWorld()->GetBodyCount() == Count);
    // Schedule independent producers. The features must wait for the relevant column
    // writes even when the application leaves its frame tasks in flight.
    Step.Tasks = &Tasks;
    Step.DeltaTime = 0;
    Step.bWaitTasksAtFrameEnd = false;
    Tasks.Advance(Step.FrameNumber + 1);
    CHECK(Reg.Query().ScheduleParallel(Tasks, "MoveBodies",
        [](FLocalTransform3DComponent& Local) { Local.Value.Position.X += 1; }).IsValid());
    CHECK(Reg.Query().ScheduleParallel(Tasks, "MoveGoals",
        [](FNavAgentComponent& Request) { Request.Goal.X += 5; }).IsValid());
    CHECK(Tick() && Nav->GetLastQueryCount() == Count);
    const auto* Path = Nav->GetPath(First);
    const auto Expected = Reg.GetComponentConst<FLocalTransform3DComponent>(First)->Value.Position;
    FPhysicsBodyState State{};
    CHECK(Physics->GetWorld()->GetBodyState(Body, State) && State.Position == Expected.ToFloat());
    CHECK(Path && Path->bComplete && Path->Waypoints.front() == Expected && Path->Waypoints.back().X == 85);
    Tasks.Wait();
    Step.Tasks = nullptr;
    Reg.SetPartitionGroupActive(2, false);
    Reg.SetPartitionGroupActive(3, false);
    Rigid.Motion = EPhysicsMotion::Static;
    Rigid.LinearVelocity = {};
    for (std::size_t I = 0; I < Count; ++I)
    {
        FLocalTransform3DComponent Local{};
        Local.Value.Position = {1.0 + 2.0 * (I % 32), 0, 1.0 + 2.0 * (I / 32)};
        CHECK(Reg.CreateEntityInPartition(3, Local, Agent, Rigid, FColliderComponent{}).IsValid());
    }
    Reg.SetPartitionGroupActive(3, true);
    CHECK(Tick() && Physics->GetWorld()->GetBodyCount() == Count && Nav->GetLastQueryCount() == Count);
    CHECK(!Physics->GetWorld()->GetBodyState(Body, State) && !Nav->GetPath(First));
    CHECK(Reg.DestroyPartitionGroup(3) == Count && Reg.DestroyPartitionGroup(2) == Count && Tick());
    CHECK(!Nav->GetPath(First) && Physics->GetWorld()->GetBodyCount() == 0);
    return true;
}

class FMotionFeatureTestApp final : public FEngineBase
{
    int OnRun() override
    {
        return RunWorld<D2>() && RunWorld<D25>() && RunWorld<D3>() && RunWorldLifetime()
            && RunOrigin() && RunLoad(TaskSystem()) ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FMotionFeatureTestApp)
