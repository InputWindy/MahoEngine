// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <NavigationFeature/NavigationFeature.h>
#include <PhysicsFeature/PhysicsFeature.h>
#include <Runtime/EngineBase.h>
#include <SceneComponent/SceneComponents.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <vector>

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
    TGameplayWorld<Dim> Game;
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
    Rigid.Config.GravityScale = 0;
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
    CHECK(Reg.GetComponentConst<FRigidBodyComponent>(Entity)->GetLinearVelocity().X == 60);
    const auto& Updated = Reg.GetComponentConst<FLocal>(Entity)->Value;
    if constexpr (Dim == D25)
    {
        CHECK(Updated.FloorLayer == 7 && Updated.Elevation == 3 && Updated.PlanarPosition.X > 1);
    }
    else { CHECK(Updated.Position.X > 1); }
    CHECK(Nav->GetPath(Entity)->Waypoints.front().X > 1);

    Step.DeltaTime = 0;
    FRigidBodyInputComponent Reset{};
    Reset.LinearVelocity = FVec3{};
    Reset.Teleport = FRigidBodyPose{Point(1, 1)};
    CHECK(Reg.AddComponent(Entity, Reset));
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


template <ESpaceDimType Dim>
bool RunAuthority()
{
    using FLocal = TLocalTransformComponent<Dim>;
    TGameplayWorld<Dim> Game;
    auto* Physics = Game.template AddFeature<FPhysicsFeature>();
    CHECK(Physics && Game.Initialize({"Authority"}));
    auto& R = Game.GetRegistry();
    auto* P = Physics->GetWorld();
    FLocal Local{};
    Local.Value.Scale.X = 2;
    if constexpr (Dim == D25) { Local.Value.FloorLayer = 21; }
    FRigidBodyComponent Body{};
    Body.Config.GravityScale = 0;
    const auto E = R.CreateEntityInPartition(7, Local, Body, FColliderComponent{}, FRigidBodyInputComponent{});
    FGameplayFrameParams Frame{};
    auto Tick = [&](unsigned Steps)
    {
        ++Frame.FrameNumber;
        Frame.DeltaTime = Steps * P->GetFixedDeltaTime();
        return Game.Tick(Frame) == EResult::Success;
    };
    const auto Pending = [&]() { return R.template GetComponentConst<FRigidBodyInputComponent>(E)->IsPending(); };
    const auto Input = [&]() { return R.template GetComponent<FRigidBodyInputComponent>(E); };
    const auto Published = [&]() { return R.template GetComponentConst<FRigidBodyComponent>(E); };
    CHECK(E.IsValid() && Tick(0));
    const auto First = Physics->GetBody(E);
    CHECK(P->ApplyImpulseAtPoint(First, {1, 0, 0}, {0, 1, 0}));
    CHECK(P->ApplyImpulse(First, {2, 0, 0}));
    FPhysicsBodyState Before{}, State{};
    CHECK(P->GetBodyState(First, Before) && Before.LinearVelocity.X == 3 && Before.AngularVelocity.Z != 0);
    CHECK(Published()->GetLinearVelocity() == FVec3{} && Published()->GetAngularVelocity() == FVec3{});

    // A same-value brake on one axis of control must beat the pending impulse. A collider
    // replacement in the same sync must carry over the other, uncommanded velocity.
    R.template GetComponent<FColliderComponent>(E)->Shape = EPhysicsShape::Box;
    Input()->LinearVelocity = FVec3{7, 0, 0};
    Input()->LinearVelocity = FVec3{};
    CHECK(Pending() && Tick(0) && !Pending());
    const auto Second = Physics->GetBody(E);
    CHECK(Second != First && P->GetBodyState(Second, State));
    CHECK(State.LinearVelocity == FVec3{} && State.AngularVelocity == Before.AngularVelocity);
    CHECK(Published()->GetAngularVelocity() == Before.AngularVelocity);
    Input()->AngularVelocity = FVec3{};
    CHECK(Tick(0) && !Pending() && Published()->GetAngularVelocity() == FVec3{});
    CHECK(P->ApplyImpulseAtPoint(Second, {1, 0, 0}, {0, 1, 0}));
    Input()->AngularVelocity = FVec3{};
    CHECK(Tick(0) && !Pending() && P->GetBodyState(Second, State));
    CHECK(State.LinearVelocity.X == 1 && State.AngularVelocity == FVec3{});

    // A consumed request never replays on subsequent steps or reactivation. Preserve
    // the absolute pose's low bits while no step is executed.
    const FVec3d Position{3.000000001, 0, Dim == D2 ? 0.0 : 2.0};
    Input()->Teleport = FRigidBodyPose{Position, FQuat::FromAxisAngle({0, 0, 1}, 0.5f)};
    Input()->LinearVelocity = FVec3{60, 0, 0};
    CHECK(Tick(0) && !Pending());
    const auto* Pose = R.template GetComponentConst<FLocal>(E);
    CHECK(TSpaceTraits<Dim>::GetAbsolutePosition3d(Pose->Value) == Position && Pose->Value.Scale.X == 2);
    if constexpr (Dim == D25) { CHECK(Pose->Value.FloorLayer == 21); }
    CHECK(P->GetBodyState(Second, State) && State.Rotation.Z > 0.2f);
    CHECK(P->ApplyImpulse(Second, {60, 0, 0}) && Tick(3) && P->GetBodyState(Second, State));
    CHECK(std::abs(State.Position.X - 9.0f) < 1e-4f && Published()->GetLinearVelocity().X == 120);
    R.SetPartitionGroupActive(7, false);
    CHECK(Tick(0) && !Physics->GetBody(E).IsValid());
    R.SetPartitionGroupActive(7, true);
    CHECK(Tick(0) && P->GetBodyState(Physics->GetBody(E), State));
    CHECK(std::abs(State.Position.X - 9.0f) < 1e-4f && State.LinearVelocity.X == 120);
    R.SetPartitionGroupActive(7, false);
    Input()->LinearVelocity = FVec3{};
    CHECK(Tick(0) && Pending());
    R.SetPartitionGroupActive(7, true);
    CHECK(Tick(0) && !Pending() && Published()->GetLinearVelocity() == FVec3{});

    // Direct edits to a managed pose must fail, including a double edit too small
    // to change the backend float. A rejected sync must leave pending inputs intact.
    auto& Edit = R.template GetComponent<FLocal>(E)->Value;
    if constexpr (Dim == D25) { Edit.PlanarPosition.X += 1e-9; }
    else { Edit.Position.X += 1e-9; }
    Input()->LinearVelocity = FVec3{1, 0, 0};
    CHECK(!Tick(0) && Game.GetFailedFeatureName() == "Physics" && Pending());
    CHECK(P->GetBodyState(Physics->GetBody(E), State) && State.LinearVelocity.X == 0);

    // Backend rejection must leave all fields unconsumed and the old body live.
    TGameplayWorld<Dim> Reject;
    auto* Other = Reject.template AddFeature<FPhysicsFeature>();
    CHECK(Other && Reject.Initialize({"InvalidOverride"}));
    auto& Fault = Reject.GetRegistry();
    const auto F = Fault.CreateEntity(Local, Body, FColliderComponent{}, FRigidBodyInputComponent{});
    CHECK(F.IsValid() && Reject.Tick(Frame) == EResult::Success);
    const auto Old = Other->GetBody(F);
    Fault.template GetComponent<FRigidBodyComponent>(F)->Config.bLockRotation = true;
    auto* Bad = Fault.template GetComponent<FRigidBodyInputComponent>(F);
    Bad->AngularVelocity = FVec3{0, 0, 1};
    Bad->Teleport = FRigidBodyPose{Position};
    CHECK(Reject.Tick(Frame) == EResult::FeatureFailed && Reject.GetFailedFeatureName() == "Physics");
    const auto* Kept = Fault.template GetComponentConst<FRigidBodyInputComponent>(F);
    CHECK(Kept->Teleport && Kept->AngularVelocity && Other->GetBody(F) == Old);
    CHECK(Other->GetWorld()->GetBodyState(Old, State) && State.Position == FVec3{});
    return true;
}

template <ESpaceDimType Dim>
bool RunProjectedWrites()
{
    using FLocal = TLocalTransformComponent<Dim>;
    TGameplayWorld<Dim> Game;
    auto* Physics = Game.template AddFeature<FPhysicsFeature>();
    CHECK(Physics && Game.Initialize({"ProjectedWrites"}));
    auto& R = Game.GetRegistry();
    auto* World = Physics->GetWorld();
    FRigidBodyComponent Rigid{};
    Rigid.Config.GravityScale = 0;
    FRigidBodyInputComponent Input{};
    if constexpr (Dim == D2) { Input.Teleport = FRigidBodyPose{{}, {0, 0, 0, -1}}; }
    else { Input.AngularVelocity = FVec3{1, 0, 0}; }
    const auto E = R.CreateEntity(FLocal{}, Rigid, FColliderComponent{}, Input);
    auto Tick = [&] { return Game.Tick({.DeltaTime = World->GetFixedDeltaTime()}) == EResult::Success; };
    CHECK(E.IsValid() && Tick());
    R.template GetComponent<FRigidBodyInputComponent>(E)->AngularVelocity = FVec3{};
    CHECK(Game.Tick({.DeltaTime = 0}) == EResult::Success);
    const auto Handle = Physics->GetBody(E);
    FPhysicsBodyState State{};
    CHECK(World->GetBodyState(Handle, State));
    if constexpr (Dim == D2) { CHECK(State.Rotation.W < 0); }
    else { CHECK(State.Rotation.X > 0); }
    const auto Before = R.GetWriteVersion();
    auto Changed = [&] { return R.Query().template WithChangedSinceVersion<FLocal>(Before).ChunkCount(); };
    for (unsigned I = 0; I < 16; ++I) { CHECK(Tick()); }
    CHECK(Changed() == 0);
    FPhysicsBodyState After{};
    CHECK(World->GetBodyState(Handle, After) && After.Rotation == State.Rotation);
    R.template GetComponent<FRigidBodyInputComponent>(E)->AngularVelocity = FVec3{0, 0, 1};
    CHECK(Tick() && Changed() == 1);
    const auto& Transform = R.template GetComponentConst<FLocal>(E)->Value;
    if constexpr (Dim == D2) { CHECK(Transform.RotationRad > 0); }
    else { CHECK(Transform.YawRad > 0); }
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
        TGameplayWorld<D3> Rejected;
        CHECK(Rejected.AttachExternalFeature(&Physics) && Rejected.AttachExternalFeature(&Navigation));
        CHECK(Rejected.AddFeature<FRejectAttach>() && !Rejected.Initialize({"Rejected"}));
        CHECK(Counts(0) && !Physics.GetWorld() && !Navigation.GetWorld());
    }
    TGameplayWorld<D3> A;
    CHECK(A.AttachExternalFeature(&Physics) && A.AttachExternalFeature(&Navigation));
    CHECK(A.Initialize({"A"}) && Counts(1));
    {
        TGameplayWorld<D3> Duplicate;
        CHECK(Duplicate.AttachExternalFeature(&Physics));
        CHECK(!Duplicate.Initialize({"Duplicate"}) && Counts(1));
        CHECK(Physics.GetWorld() && Physics.GetWorld()->GetName() == "A.Physics");
    }
    TGameplayWorld<D3> B;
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
    TGameplayWorld<D3> Game;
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
    FRigidBodyInputComponent Input{};
    Input.Teleport = FRigidBodyPose{Local.Value.Position};
    CHECK(Game.GetRegistry().AddComponent(E, Input) && Tick());
    CHECK(Physics->GetWorld()->GetBodyState(Handle, State) && State.Position == FVec3{1002, 0, 1});
    CHECK(State.LinearVelocity.X == 4);
    CHECK(Nav->GetPath(E) && Nav->GetPath(E)->bComplete && Nav->GetPath(E)->Waypoints.front() == Local.Value.Position);
    Step.DeltaTime = Physics->GetWorld()->GetFixedDeltaTime();
    CHECK(Tick() && Game.GetRegistry().GetComponentConst<FLocalTransform3DComponent>(E)->Value.Position.X > Local.Value.Position.X);
    return true;
}

bool RunSparse(std::size_t Count)
{
    using FClock = std::chrono::steady_clock;
    using FMicros = std::chrono::duration<double, std::micro>;
    TGameplayWorld<D3> Game;
    auto* Nav = Game.AddFeature<FNavigationFeature>();
    auto* Physics = Game.AddFeature<FPhysicsFeature>();
    CHECK(Nav && Physics && Game.Initialize({"SparseMotion"}));
    const auto Prereqs = Nav->GetPrerequisites();
    CHECK(Prereqs.size() == 1 && !Prereqs[0].Required && Prereqs[0].Key == Physics->GetExclusiveKey());
    auto* P = Physics->GetWorld();
    auto* N = Nav->GetWorld();
    const FNavAreaTriangle Floor[] = {{{0, 0, 0}, {4096, 0, 0}, {0, 0, 4096}}};
    CHECK(N->ReplaceSurface(Floor) == ENavResult::Success);
    FRigidBodyComponent Rigid{};
    Rigid.Config.Motion = EPhysicsMotion::Static;
    Rigid.Config.GravityScale = 0;
    FNavAgentComponent Agent{};
    Agent.Goal = {2048, 0, 4};
    auto& R = Game.GetRegistry();
    std::vector<FEntity> Actors;
    Actors.reserve(Count);
    for (std::size_t I = 0; I < Count; ++I)
    {
        FLocalTransform3DComponent Local{};
        Local.Value.Position = {2.0 + (I % 512) * 3.0, 0, 2.0 + (I / 512) * 3.0};
        Actors.push_back(R.CreateEntityInPartition(1, Local, Rigid, FColliderComponent{},
            FRigidBodyInputComponent{}, Agent));
        CHECK(Actors.back().IsValid());
    }
    auto Sync = [&] { return Game.Tick({.DeltaTime = 0}) == EResult::Success; };
    CHECK(Sync() && Nav->GetLastQueryCount() == Count && P->GetBodyCount() == Count);
    const auto Start = FClock::now();
    constexpr std::size_t Rounds = 128;
    for (std::size_t I = 0; I < Rounds; ++I)
    {
        CHECK(Sync() && !Nav->GetLastQueryCount() && !Physics->GetLastCandidateCount() && !Nav->GetLastCandidateCount());
    }
    const auto Idle = FMicros(FClock::now() - Start).count() / Rounds;
    R.SetPartitionGroupActive(56, false);
    CHECK(Sync() && !Physics->GetLastCandidateCount() && !Nav->GetLastCandidateCount());
    R.SetPartitionGroupActive(56, true);
    CHECK(Sync() && !Physics->GetLastCandidateCount() && !Nav->GetLastCandidateCount());
    std::array<double, Rounds> Times{};
    std::size_t PhysicsMax = 0, NavMax = 0;
    for (std::size_t I = 0; I < Rounds; ++I)
    {
        const auto E = Actors[(I * 7919) % Count];
        const auto Before = FClock::now();
        const auto Position = R.GetComponentConst<FLocalTransform3DComponent>(E)->Value.Position;
        R.GetComponent<FRigidBodyInputComponent>(E)->Teleport = FRigidBodyPose{Position + FVec3d{0.25, 0, 0}};
        ++R.GetComponent<FNavAgentComponent>(E)->RequestId;
        CHECK(Sync());
        Times[I] = FMicros(FClock::now() - Before).count();
        const auto* Path = Nav->GetLastPath(E);
        CHECK(Path && Path->Start.X == Position.X + 0.25 && Path->RequestId == 1);
        CHECK(Nav->GetLastQueryCount() == 1 && !Physics->GetLastReadbackCount());
        CHECK(Physics->GetLastCandidateCount() == Nav->GetLastCandidateCount());
        PhysicsMax = std::max(PhysicsMax, Physics->GetLastCandidateCount());
        NavMax = std::max(NavMax, Nav->GetLastCandidateCount());
    }
    CHECK(PhysicsMax > 0 && PhysicsMax < Count / 10 && NavMax < Count / 10);
    std::sort(Times.begin(), Times.end());
    // Disjoint column changes and a sparse deletion in the same tick.
    const auto Old = Physics->GetBody(Actors.back());
    CHECK(R.RemoveComponent<FColliderComponent>(Actors.back()));
    R.GetComponent<FColliderComponent>(Actors.front())->Radius = 0.25f;
    ++R.GetComponent<FNavAgentComponent>(Actors[Count / 2])->RequestId;
    R.GetComponent<FRigidBodyInputComponent>(Actors[Count / 4])->Teleport = FRigidBodyPose{{1, 0, 1}};
    CHECK(Sync() && Physics->GetLastCandidateCount() < Count / 10 && Nav->GetLastCandidateCount() < Count / 10);
    FPhysicsBodyState State{};
    CHECK(!P->GetBodyState(Old, State) && P->GetBodyCount() == Count - 1 && Nav->GetLastQueryCount() == 2);
    CHECK(R.AddComponent(Actors.back(), FColliderComponent{}) && Sync() && P->GetBodyCount() == Count);

    // Compare the sparse publications to a fresh query of every active entity.
    FNavPathResult Expected;
    for (const auto E : Actors)
    {
        const auto Position = R.GetComponentConst<FLocalTransform3DComponent>(E)->Value.Position;
        CHECK(P->GetBodyState(Physics->GetBody(E), State) && State.Position == Position.ToFloat());
        const auto* Current = Nav->GetPath(E);
        CHECK(Current && N->FindPath(Position, Agent.Goal, Agent.AreaMask, Expected));
        CHECK(Current->Cost == Expected.Cost && Current->Waypoints == Expected.Waypoints &&
            Current->Status == Expected.Status && Current->Revision == Expected.Revision);
    }
    const auto Dense = FClock::now();
    R.Query().ForEach([](FRigidBodyInputComponent& Input, FNavAgentComponent& Request)
    {
        Input.LinearVelocity = FVec3{};
        ++Request.RequestId;
    });
    CHECK(Sync() && Nav->GetLastQueryCount() == Count);
    CHECK(Physics->GetLastCandidateCount() == Count && Nav->GetLastCandidateCount() == Count);
    const auto All = FMicros(FClock::now() - Dense).count();
    std::printf("motion_sparse n=%zu rounds=%zu idle_us=%.3f p50_us=%.3f p99_us=%.3f "
        "physics_max=%zu nav_max=%zu dense_us=%.3f\n", Count, Rounds, Idle, Times[64], Times[126],
        PhysicsMax, NavMax, All);

    // The same obstacle moves above a walkable face, then settles and lifts.
    // Forced publication invalidates every request even when no face is blocked.
    const auto BoxAt = [](double X, double Y)
    {
        return std::array{FBox3d::FromCenterExtent({X, Y, 2}, {.1, .1, .1})};
    };
    const auto ForcedStart = FClock::now();
    CHECK(N->ReplaceObstacles(BoxAt(1, 1)) == ENavResult::Success);
    CHECK(!Nav->GetPath(Actors.front()) && Sync() && Nav->GetLastQueryCount() == Count);
    const auto ForcedUs = FMicros(FClock::now() - ForcedStart).count();
    const auto Open = N->GetRevision();
    const auto QuietStart = FClock::now();
    for (std::size_t I = 0; I < Rounds; ++I)
    {
        CHECK(N->SyncObstacles(BoxAt(1.0 + I, 1)) == ENavResult::Success && N->GetRevision() == Open);
        CHECK(Nav->GetPath(Actors.front()) && Sync() && !Nav->GetLastQueryCount() && !Nav->GetLastCandidateCount());
    }
    const auto QuietUs = FMicros(FClock::now() - QuietStart).count() / Rounds;
    CHECK(N->SyncObstacles(BoxAt(1, 0)) == ENavResult::Success && N->GetRevision() == Open + 1);
    CHECK(!Nav->GetLastPath(Actors.front()) && Sync() && Nav->GetLastQueryCount() == Count);
    for (const auto E : Actors)
    {
        const auto* Path = Nav->GetPath(E);
        CHECK(Path && Path->Status == ENavResult::StartBlocked && Path->Waypoints.empty());
    }
    CHECK(N->SyncObstacles(BoxAt(8, 0)) == ENavResult::Success && N->GetRevision() == Open + 1);
    CHECK(Sync() && !Nav->GetLastQueryCount() && !Nav->GetLastCandidateCount());
    CHECK(N->SyncObstacles(BoxAt(8, 1)) == ENavResult::Success && N->GetRevision() == Open + 2);
    CHECK(!Nav->GetPath(Actors.back()) && Sync() && Nav->GetLastQueryCount() == Count);
    for (const auto E : Actors)
    {
        const auto* Path = Nav->GetPath(E);
        CHECK(Path && Path->bComplete && Path->Revision == Open + 2 && Path->Waypoints.back() == Agent.Goal);
    }
    std::printf("motion_obstacles n=%zu forced_queries=%zu forced_us=%.3f unchanged_rounds=%zu "
        "unchanged_queries=0 unchanged_mean_us=%.3f changed_queries=%zu\n", Count, Count, ForcedUs,
        Rounds, QuietUs, Count*2);

    // Force lifecycle overflow. All surviving bindings must still be correct.
    constexpr std::size_t Removed = 1024;
    for (std::size_t I = 0; I < Removed; ++I) { CHECK(R.DestroyEntity(Actors[I])); }
    CHECK(Sync() && P->GetBodyCount() == Count - Removed && !Nav->GetLastQueryCount());
    CHECK(!Nav->GetPath(Actors.front()) && Nav->GetPath(Actors.back()));
    R.SetPartitionGroupActive(1, false);
    CHECK(Sync() && !P->GetBodyCount() && !Nav->GetPath(Actors.back()));
    FPhysicsBodyDesc Standalone{};
    Standalone.State.LinearVelocity.X = 1;
    const auto Direct = P->CreateBody(Standalone);
    CHECK(Direct.IsValid() && Game.Tick({}) == EResult::Success && !Physics->GetLastReadbackCount());
    CHECK(P->GetBodyState(Direct, State) && State.Position.X > 0);
    return true;
}

bool RunLoad(FTaskSystem& Tasks)
{
    constexpr std::size_t Count = 1024;
    constexpr std::size_t Rounds = 16;
    TGameplayWorld<D3> Game;
    auto* Physics = Game.AddFeature<FPhysicsFeature>();
    auto* Nav = Game.AddFeature<FNavigationFeature>();
    CHECK(Physics && Nav && Game.Initialize({"Load"}));
    auto& Reg = Game.GetRegistry();
    const FNavAreaTriangle Floor[] = {{{0, 0, 0}, {256, 0, 0}, {0, 0, 256}}};
    CHECK(Nav->GetWorld()->ReplaceSurface(Floor) == ENavResult::Success);
    FNavAgentComponent Agent{};
    Agent.Goal = {80, 0, 3};
    FRigidBodyComponent Rigid{};
    Rigid.Config.GravityScale = 0;
    FRigidBodyInputComponent Initial{};
    Initial.LinearVelocity = FVec3{1.5f, 0, 0};
    FEntity First{};
    for (std::size_t I = 0; I < Count; ++I)
    {
        FLocalTransform3DComponent Local{};
        Local.Value.Position = {1.0 + 2.0 * (I % 32), 0, 1.0 + 2.0 * (I / 32)};
        const auto E = Reg.CreateEntityInPartition(2, Local, Agent, Rigid, FColliderComponent{}, Initial);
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
    const auto Sparse = FClock::now();
    for (std::size_t I = 0; I < Rounds; ++I)
    {
        Reg.GetComponent<FRigidBodyInputComponent>(First)->LinearVelocity = FVec3{1.5f, 0, 0};
        CHECK(Tick() && Nav->GetLastQueryCount() == 0);
        CHECK(!Reg.GetComponentConst<FRigidBodyInputComponent>(First)->IsPending());
    }
    const auto DenseStart = FClock::now();
    Step.DeltaTime = Physics->GetWorld()->GetFixedDeltaTime();
    for (std::size_t I = 0; I < Rounds; ++I)
    {
        Reg.Query().ForEach([](const FLocalTransform3DComponent& Local, FRigidBodyInputComponent& Input)
        {
            Input.Teleport = FRigidBodyPose{Local.Value.Position + FVec3d{0.01, 0, 0}};
        });
        CHECK(Tick() && Nav->GetLastQueryCount() == Count && Physics->GetBody(First) == Body);
    }
    const auto End = FClock::now();
    using FMicroseconds = std::chrono::duration<double, std::micro>;
    std::printf("motion entities=%zu rounds=%zu idle_us_per_tick=%.1f single_override_us_per_tick=%.1f "
                "edit_step_routes_us_per_tick=%.1f input_bytes=%zu\n", Count, Rounds,
                FMicroseconds(Sparse - Begin).count() / Rounds, FMicroseconds(DenseStart - Sparse).count() / Rounds,
                FMicroseconds(End - DenseStart).count() / Rounds, sizeof(FRigidBodyInputComponent));
    CHECK(Physics->GetWorld()->GetBodyCount() == Count);
    // Schedule independent producers. The features must wait for the relevant column
    // writes even when the application leaves its frame tasks in flight.
    Step.Tasks = &Tasks;
    Step.DeltaTime = 0;
    Step.bWaitTasksAtFrameEnd = false;
    Tasks.Advance(Step.FrameNumber + 1);
    CHECK(Reg.Query().ScheduleParallel(Tasks, "MoveBodies",
        [](const FLocalTransform3DComponent& Local, FRigidBodyInputComponent& Input)
        {
            Input.Teleport = FRigidBodyPose{Local.Value.Position + FVec3d{1, 0, 0}};
        }).IsValid());
    CHECK(Reg.Query().ScheduleParallel(Tasks, "MoveGoals",
        [](FNavAgentComponent& Request) { Request.Goal.X += 5; }).IsValid());
    ++Step.FrameNumber;
    CHECK(Game.Tick(Step) == EResult::Pending && Game.FinishTick() == EResult::Success);
    CHECK(Nav->GetLastQueryCount() == Count);
    const auto* Path = Nav->GetPath(First);
    const auto Expected = Reg.GetComponentConst<FLocalTransform3DComponent>(First)->Value.Position;
    FPhysicsBodyState State{};
    CHECK(Physics->GetWorld()->GetBodyState(Body, State) && State.Position == Expected.ToFloat());
    CHECK(Path && Path->bComplete && Path->Waypoints.front() == Expected && Path->Waypoints.back().X == 85);
    Tasks.Wait();
    Step.Tasks = nullptr;
    Reg.SetPartitionGroupActive(2, false);
    Reg.SetPartitionGroupActive(3, false);
    Rigid.Config.Motion = EPhysicsMotion::Static;
    for (std::size_t I = 0; I < Count; ++I)
    {
        FLocalTransform3DComponent Local{};
        Local.Value.Position = {1.0 + 2.0 * (I % 32), 0, 1.0 + 2.0 * (I / 32)};
        CHECK(Reg.CreateEntityInPartition(3, Local, Agent, Rigid, FColliderComponent{}).IsValid());
    }
    Reg.SetPartitionGroupActive(3, true);
    CHECK(Tick() && Physics->GetWorld()->GetBodyCount() == Count && Nav->GetLastQueryCount() == Count);
    CHECK(!Physics->GetWorld()->GetBodyState(Body, State) && !Nav->GetPath(First));
    // Only non-static bindings participate in readback. Swap-remove a middle
    // member and retire another before the next fixed step.
    std::vector<FEntity> Active;
    Reg.Query().ForEach([&](FEntity E, const FRigidBodyComponent&) { Active.push_back(E); });
    CHECK(Active.size() == Count);
    for (std::size_t I = 0; I < 3; ++I)
    {
        Reg.GetComponent<FRigidBodyComponent>(Active[I])->Config.Motion = EPhysicsMotion::Dynamic;
    }
    Step.DeltaTime = Physics->GetWorld()->GetFixedDeltaTime();
    CHECK(Tick() && Physics->GetLastReadbackCount() == 3);
    Reg.GetComponent<FRigidBodyComponent>(Active[1])->Config.Motion = EPhysicsMotion::Static;
    CHECK(Reg.RemoveComponent<FRigidBodyComponent>(Active[0]));
    CHECK(Tick() && Physics->GetLastReadbackCount() == 1);
    CHECK(Physics->GetWorld()->ApplyImpulse(Physics->GetBody(Active[2]), {2, 0, 0}));
    CHECK(Tick() && Reg.GetComponentConst<FRigidBodyComponent>(Active[2])->GetLinearVelocity().X == 2);
    CHECK(Reg.DestroyPartitionGroup(3) == Count && Reg.DestroyPartitionGroup(2) == Count && Tick());
    CHECK(!Nav->GetPath(First) && Physics->GetWorld()->GetBodyCount() == 0);
    return true;
}

// Rebuilding a world gives the same entity indices different generations.
// Hash iteration order must not affect slot reuse or the order of contact solving.
bool RunRetirementOrder()
{
    constexpr std::size_t Count = 32;
    std::array<FVec3, Count> Expected{};
    for (int Round = 0; Round < 8; ++Round)
    {
        TGameplayWorld<D3> Game;
        auto* Physics = Game.AddFeature<FPhysicsFeature>();
        CHECK(Physics && Game.Initialize({"Retirement"}));
        auto& R = Game.GetRegistry();
        FRigidBodyComponent Dynamic{};
        Dynamic.Config.Motion = EPhysicsMotion::Dynamic;
        Dynamic.Config.GravityScale = 0;
        std::array<FEntity, Count> Old{}, Next{};
        for (auto& E : Old)
        {
            E = R.CreateEntityInPartition(1, FLocalTransform3DComponent{}, Dynamic, FColliderComponent{});
            CHECK(E.IsValid());
        }
        CHECK(Game.Tick({}) == EResult::Success);
        if (Round % 2) { R.SetPartitionGroupActive(1, false); }
        else
        {
            for (auto It = Old.rbegin(); It != Old.rend(); ++It) { CHECK(R.RemoveComponent<FRigidBodyComponent>(*It)); }
        }
        for (auto& E : Next)
        {
            E = R.CreateEntityInPartition(2, FLocalTransform3DComponent{}, Dynamic, FColliderComponent{});
            CHECK(E.IsValid());
        }
        CHECK(Game.Tick({.DeltaTime = Physics->GetWorld()->GetFixedDeltaTime()}) == EResult::Success);
        for (std::size_t I = 0; I < Count; ++I)
        {
            FPhysicsBodyState State{};
            CHECK(Physics->GetWorld()->GetBodyState(Physics->GetBody(Next[I]), State));
            if (!Round) { Expected[I] = State.Position; }
            else { CHECK(Expected[I] == State.Position); }
        }
        CHECK(Expected.front() != Expected.back());
    }
    return true;
}

#include "NavContinuityCases.h"

class FMotionFeatureTestApp final : public FEngineBase
{
    int OnRun() override
    {
        if (!TestNavContinuity() || !RunRetirementOrder()) { return 1; }
        if (!RunAuthority<D2>() || !RunAuthority<D25>() || !RunAuthority<D3>()) { return 1; }
        if (!RunProjectedWrites<D2>() || !RunProjectedWrites<D25>()) { return 1; }
        if (!RunSparse(10'000) || !RunSparse(100'000)) { return 1; }
        return RunWorld<D2>() && RunWorld<D25>() && RunWorld<D3>() && RunWorldLifetime()
            && RunOrigin() && RunLoad(TaskSystem()) ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FMotionFeatureTestApp)
