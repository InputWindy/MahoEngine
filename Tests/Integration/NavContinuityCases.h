// Copyright (c) 2026 Maho Engine contributors.
#pragma once

// Included by MotionFeatureTests, shared by both navigation implementations.
// The project owns the steering rule. A moving door invalidates a straight
// corridor, and an off-mesh action must never be taken by planar steering.
bool TestNavGate(bool CatchUp)
{
    TGameplayWorld<D25> Game;
    auto* Physics = Game.AddFeature<FPhysicsFeature>();
    auto* Nav = Game.AddFeature<FNavigationFeature>();
    CHECK(Physics && Nav && Game.Initialize());
    auto* N = Nav->GetWorld();
    std::vector<FNavAreaTriangle> Faces;
    for (double X = 0; X < 3; ++X)
    {
        const FVec3d A{X, 0, 3}, B{X+1, 0, 3}, C{X, 1, 3}, D{X+1, 1, 3};
        Faces.push_back({A, B, C});
        Faces.push_back({B, D, C});
    }
    Faces.push_back({{2, 0, 8}, {4, 0, 8}, {2, 2, 8}});
    const FNavOffMeshLinkDesc Lift{42, 5, 6, {2.75, .5, 3}, {2.75, .5, 8}, 0, false};
    CHECK(N->ReplaceSurface(Faces, std::array{Lift}) == ENavResult::Success);
    FLocalTransform2_5DComponent Local{};
    Local.Value.PlanarPosition = {.25, .5};
    Local.Value.Elevation = 3;
    FRigidBodyComponent Body{};
    Body.Config.Motion = EPhysicsMotion::Kinematic;
    auto& R = Game.GetRegistry();
    const auto Actor = R.CreateEntity(Local, Body, FColliderComponent{}, FRigidBodyInputComponent{},
        FNavAgentComponent{Lift.End});
    FGameplayFrameParams Frame{};
    const auto Tick = [&](unsigned Steps)
    {
        ++Frame.FrameNumber;
        Frame.DeltaTime = Steps * Physics->GetWorld()->GetFixedDeltaTime();
        return Game.Tick(Frame) == EResult::Success;
    };
    const auto Input = [&] { return R.GetComponent<FRigidBodyInputComponent>(Actor); };
    const auto Drive = [&](unsigned Steps)
    {
        do
        {
            const auto* Path = Nav->GetPath(Actor);
            FVec3 Velocity{};
            if (Path && Path->bComplete && Path->Waypoints.size() > 1 &&
                (Path->Links.empty() || Path->Links.front().FromWaypoint != 0))
            {
                const auto Segment = Path->Waypoints[1] - Path->Waypoints[0];
                Velocity = (Segment * (15.0 / Segment.Length())).ToFloat();
            }
            Input()->LinearVelocity = Velocity;
            if (!Tick(CatchUp ? Steps : 1)) return false;
        } while (!CatchUp && --Steps);
        return true;
    };
    const auto Position = [&] {
        return TSpaceTraits<D25>::GetAbsolutePosition3d(R.GetComponentConst<FLocalTransform2_5DComponent>(Actor)->Value);
    };
    CHECK(Actor.IsValid() && Tick(0) && Drive(2) && Position() == FVec3d{.75, .5, 3});
    const auto Door = [](double X, double Z) { return std::array{FBox3d::FromCenterExtent({X, .5, Z}, {.1, .1, .1})}; };
    CHECK(N->SyncObstacles(Door(1.5, 3)) == ENavResult::Success && !Nav->GetPath(Actor));
    CHECK(Drive(3) && Position() == FVec3d{.75, .5, 3});
    CHECK(Nav->GetPath(Actor) && Nav->GetPath(Actor)->Status == ENavResult::Unreachable);
    CHECK(N->SyncObstacles(Door(1.6, 3)) == ENavResult::Success && Drive(1) && !Nav->GetLastQueryCount());
    CHECK(N->SyncObstacles(Door(1.6, 4)) == ENavResult::Success && !Nav->GetPath(Actor));
    CHECK(Tick(0) && Nav->GetLastQueryCount() == 1 && Drive(3) && Drive(2) && Drive(3));
    CHECK(Position() == Lift.Start && Drive(3) && Position() == Lift.Start);
    const auto* Path = Nav->GetPath(Actor);
    CHECK(Path && Path->Links.size() == 1 && Path->Links.front().LinkId == Lift.LinkId);
    const auto Destination = Path->Waypoints.at(Path->Links.front().ToWaypoint);
    Input()->Teleport = FRigidBodyPose{Destination};
    CHECK(Tick(0) && Position() == Lift.End && Nav->GetPath(Actor) && Nav->GetPath(Actor)->Cost == 0);
    return true;
}

bool TestNavContinuity()
{
    CHECK(TestNavGate(false) && TestNavGate(true));
    TGameplayWorld<D3> Game;
    auto* Nav = Game.AddFeature<FNavigationFeature>();
    CHECK(Nav && Game.Initialize());
    auto& Registry = Game.GetRegistry();
    const FNavAreaTriangle Floor[] = {{{0, 0, 0}, {16, 0, 0}, {0, 0, 16}}};
    CHECK(Nav->GetWorld()->ReplaceSurface(Floor) == ENavResult::Success);
    FLocalTransform3DComponent Local{};
    Local.Value.Position = {1, 0, 1};
    FNavAgentComponent Input{};
    Input.Goal = {6, 0, 2};
    Input.RequestId = 7;
    const auto Actor = Registry.CreateEntityInPartition(8, Local, Input);
    const auto Tick = [&] { return Game.Tick({}) == EResult::Success; };
    CHECK(Actor.IsValid() && !Nav->GetLastPath(Actor) && !Nav->GetPath(Actor));
    CHECK(Tick() && Nav->GetPath(Actor) && Nav->GetPath(Actor)->bComplete);
    const auto Revision = Nav->GetPath(Actor)->Revision;
    const auto Writes = Registry.GetWriteVersion();
    CHECK(Nav->GetLastPath(Actor) && Nav->GetLastPath(Actor)->RequestId == 7);
    CHECK(Registry.GetWriteVersion() == Writes);

    // Tick-boundary state is authoritative. Re-inserting identical inputs reuses the route.
    CHECK(Registry.RemoveComponent<FNavAgentComponent>(Actor));
    CHECK(!Nav->GetPath(Actor) && !Nav->GetLastPath(Actor));
    CHECK(Registry.AddComponent(Actor, Input) && Nav->GetPath(Actor));
    CHECK(Tick() && Nav->GetLastQueryCount() == 0);
    ++Input.RequestId;
    CHECK(Registry.RemoveComponent<FNavAgentComponent>(Actor) && Registry.AddComponent(Actor, Input));
    CHECK(!Nav->GetPath(Actor) && Nav->GetLastPath(Actor) && Nav->GetLastPath(Actor)->RequestId == 7);
    CHECK(Tick() && Nav->GetLastQueryCount() == 1);
    CHECK(Nav->GetPath(Actor) && Nav->GetPath(Actor)->Revision == Revision && Nav->GetLastPath(Actor)->RequestId == 8);

    Registry.GetComponent<FNavAgentComponent>(Actor)->Goal.X = 5;
    CHECK(!Nav->GetPath(Actor) && Nav->GetLastPath(Actor) && Nav->GetLastPath(Actor)->Goal == Input.Goal);
    CHECK(Tick() && Nav->GetPath(Actor) && Nav->GetPath(Actor)->Waypoints.back().X == 5);
    Registry.GetComponent<FLocalTransform3DComponent>(Actor)->Value.Position.X = 2;
    CHECK(!Nav->GetPath(Actor) && Nav->GetLastPath(Actor) && Nav->GetLastPath(Actor)->Start == Local.Value.Position);
    CHECK(Tick() && Nav->GetPath(Actor) && Nav->GetPath(Actor)->Waypoints.front().X == 2);
    Registry.GetComponent<FNavAgentComponent>(Actor)->AreaMask = 0;
    CHECK(!Nav->GetPath(Actor) && Nav->GetLastPath(Actor) && Nav->GetLastPath(Actor)->Path.bComplete);
    CHECK(Tick() && Nav->GetPath(Actor) && Nav->GetPath(Actor)->Status == ENavResult::StartBlocked);
    CHECK(Nav->GetWorld()->ReplaceSurface(Floor) == ENavResult::Success);
    CHECK(!Nav->GetLastPath(Actor) && !Nav->GetPath(Actor) && Tick());
    Registry.SetPartitionGroupActive(8, false);
    CHECK(!Nav->GetLastPath(Actor) && !Nav->GetPath(Actor) && Tick());
    Registry.SetPartitionGroupActive(8, true);
    CHECK(!Nav->GetLastPath(Actor) && Tick() && Nav->GetLastQueryCount() == 1);
    CHECK(Registry.DestroyPartitionGroup(8) == 1);
    const auto Replacement = Registry.CreateEntity(Local, Input);
    CHECK(Replacement.IsValid() && !Nav->GetLastPath(Replacement) && !Nav->GetLastPath(Actor));
    CHECK(Tick() && Nav->GetPath(Replacement) && !Nav->GetLastPath(Actor));
    return true;
}
