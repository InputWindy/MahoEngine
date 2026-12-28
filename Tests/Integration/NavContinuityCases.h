// Copyright (c) 2026 Maho Engine contributors.
#pragma once

// Included by MotionFeatureTests, shared by both navigation implementations.
bool TestNavContinuity()
{
    TGameplayFramework<D3> Game;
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
