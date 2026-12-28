// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <PhysicsFeature/PhysicsFeature.h>
#include <Runtime/EngineBase.h>
#include <SceneComponent/SceneComponents.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <vector>

namespace
{
using namespace Maho;
using EPhase = EPhysicsOverlap;
using ERead = EPhysicsOverlapRead;
using FEvent = FPhysicsOverlapEvent;

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::fprintf(stderr, "PhysicsOverlapTests line %d: %s\n", __LINE__, #__VA_ARGS__); return false; \
} } while (false)

bool TestHistory(IPhysicsService& Service)
{
    FPhysicsWorldDesc Desc{};
    Desc.OverlapEventCapacity = 3;
    auto* W = Service.CreateWorld(Desc);
    CHECK(W);
    FPhysicsBodyDesc D{};
    D.Motion = EPhysicsMotion::Static;
    D.bSensor = true;
    std::array<FPhysicsBodyHandle, 4> Bodies{};
    for (unsigned I = 0; I < Bodies.size(); ++I)
    {
        D.UserData = I;
        D.State.Position.X = -.1f * I; // Opposite of body index order in the sweep.
        Bodies[I] = W->CreateBody(D);
        CHECK(Bodies[I].IsValid());
    }
    auto Slow = W->GetOverlapCursor();
    CHECK(W->Step(.1) && W->GetContacts().size() == 6);
    std::array<FEvent, 3> Events{};
    Events[0].Step = 123;
    CHECK(W->ReadOverlapEvents(Slow, Events).Status == ERead::Overflow);
    CHECK(Slow.Sequence == 0 && Events[0].Step == 123);
    const auto Active = W->GetOverlaps();
    CHECK(Active.size() == 6);
    std::size_t K = 0;
    for (unsigned I = 0; I < Bodies.size(); ++I)
        for (unsigned J = I + 1; J < Bodies.size(); ++J)
        {
            const auto& Pair = Active[K++];
            CHECK(Pair.A.Handle == Bodies[I] && Pair.B.Handle == Bodies[J] && Pair.A.bSensor && Pair.B.bSensor);
        }

    // Discard history only after recovering membership. Two readers resume
    // independently, one in pages while the other reads a wrapped batch.
    Slow = W->GetOverlapCursor();
    auto Fast = Slow;
    CHECK(Fast.Sequence == 6 && W->DestroyBody(Bodies[1]) && !W->DestroyBody(Bodies[1]));
    D.UserData = 100;
    const auto Replacement = W->CreateBody(D);
    CHECK(Replacement.IsValid() && Replacement.Index == Bodies[1].Index && Replacement != Bodies[1]);
    CHECK(W->ReadOverlapEvents(Fast, {}).Status == ERead::More && Slow == Fast);
    const auto Page = W->ReadOverlapEvents(Fast, std::span(Events).first<1>());
    CHECK(Page.Status == ERead::More && Page.Count == 1 && Fast.Sequence == 7);
    const auto Tail = W->ReadOverlapEvents(Fast, std::span(Events).subspan<1>());
    CHECK(Tail.Status == ERead::Complete && Tail.Count == 2 && Fast.Sequence == 9);
    std::array<FEvent, 3> Copy{};
    CHECK(W->ReadOverlapEvents(Slow, Copy).Count == 3 && Copy == Events && Slow == Fast);
    CHECK(Events[0].Pair.A.Handle == Bodies[0] && Events[1].Pair.B.Handle == Bodies[2]
        && Events[2].Pair.B.Handle == Bodies[3]);
    for (const auto& E : Events)
    {
        const auto* Other = E.Pair.Other(Bodies[1]);
        CHECK(E.Phase == EPhase::End && E.SubStep == 0 && E.Step == 1 && Other);
        CHECK(E.Pair.Other(Other->Handle)->UserData == 1 && !E.Pair.Other(Replacement));
    }
    // Do not compact between removals. Old links must not end a recycled pair.
    CHECK(W->DestroyBody(Bodies[2]) && W->DestroyBody(Bodies[0]));
    CHECK(W->ReadOverlapEvents(Fast, Events).Count == 3 && W->GetOverlaps().empty());
    CHECK(W->Step(.1) && W->GetOverlaps().size() == 1);
    CHECK(W->ReadOverlapEvents(Fast, Events).Count == 1 && Events[0].Phase == EPhase::Begin);
    CHECK(Events[0].Pair.A.Handle == Replacement && Events[0].Pair.A.UserData == 100);
    auto Future = Fast;
    ++Future.Sequence;
    CHECK(W->ReadOverlapEvents(Future, Events).Status == ERead::InvalidCursor);
    CHECK(Events[0].Phase == EPhase::Begin && Future.Sequence == Fast.Sequence + 1);
    CHECK(Service.DestroyWorld(W));
    W = Service.CreateWorld(Desc);
    CHECK(W && W->ReadOverlapEvents(Fast, Events).Status == ERead::InvalidCursor);
    CHECK(Service.DestroyWorld(W));
    return true;
}

bool TestRollback(IPhysicsService& Service)
{
    FPhysicsWorldDesc Desc{};
    Desc.SubSteps = 4;
    Desc.Gravity = {};
    auto* W = Service.CreateWorld(Desc);
    CHECK(W);
    FPhysicsBodyDesc D{};
    D.Motion = EPhysicsMotion::Static;
    D.bSensor = true;
    const auto Sensor = W->CreateBody(D);
    D.bSensor = false;
    D.Motion = EPhysicsMotion::Kinematic;
    D.State.LinearVelocity = {3, 0, 0};
    const auto Moving = W->CreateBody(D);
    // Squared length overflows only after several substeps, after the
    // moving body has already staged both a Stay and an End.
    D.CollidesWith = 0;
    D.State.Position.X = 1.e19f;
    D.State.LinearVelocity.X = 1.e19f;
    const auto Distant = W->CreateBody(D);
    CHECK(Sensor.IsValid() && Moving.IsValid() && Distant.IsValid());
    CHECK(W->Step(.01) && W->GetOverlaps().size() == 1 && W->GetContacts().size() == 1);
    const auto Before = W->GetOverlapCursor();
    const auto Pair = W->GetOverlaps()[0];
    FPhysicsBodyState State{};
    CHECK(Before.Sequence == 1 && W->GetBodyState(Moving, State));
    CHECK(!W->Step(1) && !W->Step(0) && Before == W->GetOverlapCursor());
    FPhysicsBodyState After{};
    CHECK(W->GetBodyState(Moving, After) && After.Position == State.Position);
    CHECK(W->GetOverlaps().size() == 1 && W->GetOverlaps()[0] == Pair && W->GetContacts().size() == 1);
    CHECK(W->DestroyBody(Distant) && W->ShiftOrigin({100, 1, 2}) && W->GetOverlapCursor() == Before);
    CHECK(W->Step(1) && W->GetOverlaps().empty());
    FPhysicsOverlapCursor Cursor{};
    std::array<FEvent, 3> Events{};
    CHECK(W->ReadOverlapEvents(Cursor, Events).Count == 3);
    CHECK(Events[0].Phase == EPhase::Begin && Events[0].Step == 1 && Events[0].Sequence == 1);
    CHECK(Events[1].Phase == EPhase::Stay && Events[1].SubStep == 1 && Events[1].Step == 2);
    CHECK(Events[2].Phase == EPhase::End && Events[2].SubStep == 2 && Events[2].Step == 2);
    CHECK(Service.DestroyWorld(W));
    return true;
}

template <ESpaceDimType Dim>
bool TestVolume()
{
    using FLocal = TLocalTransformComponent<Dim>;
    TGameplayFramework<Dim> Game;
    auto* Physics = Game.template AddFeature<FPhysicsFeature>(5u);
    CHECK(Physics && Game.Initialize({"Overlap"}));
    auto* W = Physics->GetWorld();
    auto& R = Game.GetRegistry();
    FGameplayFrameParams Frame{};
    const auto Tick = [&](unsigned Steps)
    {
        ++Frame.FrameNumber;
        Frame.DeltaTime = W->GetFixedDeltaTime() * Steps;
        return Game.Tick(Frame) == EGameplayTickResult::Success;
    };
    FPhysicsVolume Trigger({.Shape = EPhysicsShape::Box, .Layer = 1, .CollidesWith = 2});
    CHECK(Trigger.Collider.bSensor && Trigger.Body.Config.Motion == EPhysicsMotion::Static);
    const auto Volume = R.CreateEntityInPartition(7, FLocal{}, Trigger.Body, Trigger.Collider);
    FRigidBodyComponent Dynamic{};
    Dynamic.Config.GravityScale = 0;
    FColliderComponent Shape{.Layer = 2, .CollidesWith = 1};
    const auto Actor = R.CreateEntity(FLocal{}, Dynamic, Shape, FRigidBodyInputComponent{});
    CHECK(Actor.IsValid() && Volume.IsValid() && Tick(0));
    const auto Sensor = Physics->GetBody(Volume);
    const auto First = Physics->GetBody(Actor);
    auto Cursor = W->GetOverlapCursor();
    CHECK(Sensor.IsValid() && First.IsValid() && !Cursor.Sequence && W->GetOverlaps().empty());
    CHECK(Tick(3) && Tick(0) && W->GetOverlaps().size() == 1);
    std::array<FEvent, 5> Events{};
    const auto Read = [&](std::size_t Count)
    {
        const auto Result = W->ReadOverlapEvents(Cursor, Events);
        return Result.Count == Count && Result.Status == ERead::Complete;
    };
    CHECK(Read(3) && Events[0].Phase == EPhase::Begin && Events[1].Phase == EPhase::Stay
        && Events[2].Phase == EPhase::Stay && Events[2].Step == 3 && Read(0));
    const auto* Visitor = Events[0].Pair.Other(Sensor);
    CHECK(Visitor && Visitor->Handle == First && !Visitor->bSensor && Physics->GetOverlapEntity(*Visitor) == Actor);
    FPhysicsBodyState State{};
    CHECK(W->GetBodyState(First, State) && State.Position == FVec3{} && State.LinearVelocity == FVec3{});

    // A direct user may supply the same bits as a packed ECS entity.
    FPhysicsBodyDesc Direct{};
    Direct.Motion = EPhysicsMotion::Static;
    Direct.UserData = Actor.Pack();
    Direct.Layer = 2;
    Direct.CollidesWith = 1;
    const auto Other = W->CreateBody(Direct);
    CHECK(Other.IsValid() && Tick(1) && W->GetOverlaps().size() == 2 && Read(2));
    CHECK(W->DestroyBody(Other) && Read(1) && Events[0].Phase == EPhase::End);
    Visitor = Events[0].Pair.Other(Sensor);
    CHECK(Visitor && Visitor->Handle == Other && !Physics->GetOverlapEntity(*Visitor).IsValid());

    R.SetPartitionGroupActive(7, false);
    CHECK(Tick(0) && Read(1) && Events[0].Phase == EPhase::End && !Events[0].SubStep);
    CHECK(!Physics->GetBody(Volume).IsValid() && W->GetOverlaps().empty());
    const auto* OldSensor = Events[0].Pair.Other(First);
    CHECK(OldSensor && OldSensor->Handle == Sensor && Physics->GetOverlapEntity(*OldSensor) == Volume);
    R.SetPartitionGroupActive(7, true);
    CHECK(Tick(1) && Read(1) && Events[0].Phase == EPhase::Begin);
    const auto NewSensor = Physics->GetBody(Volume);
    CHECK(NewSensor.IsValid() && NewSensor != Sensor && Events[0].Pair.Other(NewSensor));

    // A replacement closes the old identity before publishing the new one.
    R.template GetComponent<FColliderComponent>(Actor)->Radius = .4f;
    CHECK(Tick(1) && Read(2) && Events[0].Phase == EPhase::End && Events[1].Phase == EPhase::Begin);
    const auto Second = Physics->GetBody(Actor);
    CHECK(Second != First && Events[0].Pair.Other(First) && Events[1].Pair.Other(Second));
    auto* Input = R.template GetComponent<FRigidBodyInputComponent>(Actor);
    Input->Teleport = FRigidBodyPose{{5, 0, 0}};
    CHECK(Tick(0) && Read(0) && W->GetOverlaps().size() == 1);
    CHECK(Tick(1) && Read(1) && Events[0].Phase == EPhase::End && Events[0].SubStep == 1);
    R.template GetComponent<FRigidBodyInputComponent>(Actor)->Teleport = FRigidBodyPose{};
    CHECK(Tick(1) && Read(1) && Events[0].Phase == EPhase::Begin);
    CHECK(R.DestroyEntity(Actor));
    const auto Replacement = R.CreateEntity(FLocal{}, Dynamic, Shape, FRigidBodyInputComponent{});
    CHECK(Replacement.IsValid() && Actor != Replacement && Tick(1) && Read(2));
    CHECK(Events[0].Phase == EPhase::End && Events[1].Phase == EPhase::Begin);
    Visitor = Events[0].Pair.Other(NewSensor);
    CHECK(Visitor && Visitor->Handle == Second && Physics->GetOverlapEntity(*Visitor) == Actor);
    Visitor = Events[1].Pair.Other(NewSensor);
    CHECK(Visitor && Visitor->Handle == Physics->GetBody(Replacement)
        && Physics->GetOverlapEntity(*Visitor) == Replacement);

    const auto Lost = Cursor;
    CHECK(Tick(3) && Tick(3) && W->ReadOverlapEvents(Cursor, Events).Status == ERead::Overflow);
    CHECK(Cursor == Lost && W->GetOverlaps().size() == 1 && W->GetOverlaps()[0].Other(NewSensor));
    Cursor = W->GetOverlapCursor();
    CHECK(R.DestroyPartitionGroup(7) == 1 && Tick(0) && Read(1) && Events[0].Phase == EPhase::End);
    CHECK(W->GetOverlaps().empty() && !Physics->GetBody(Volume).IsValid());
    Game.Shutdown();
    return true;
}

// Independent exhaustive oracle. Integer coordinates and velocities at the
// sample points make sphere overlap equivalent to equality of positions.
bool Differential(IPhysicsService& Service)
{
    constexpr std::size_t N = 24;
    FPhysicsWorldDesc Desc{};
    Desc.SubSteps = 4;
    Desc.OverlapEventCapacity = 2048;
    auto* W = Service.CreateWorld(Desc);
    CHECK(W);
    std::array<FPhysicsBodyHandle, N> H{};
    std::array<bool, N * N> In{};
    std::array<int, N> X{}, Speed{};
    for (std::size_t I = 0; I < N; ++I)
    {
        FPhysicsBodyDesc D{};
        D.Motion = EPhysicsMotion::Kinematic;
        D.bSensor = I % 3 != 0;
        D.Layer = I % 2 ? 1 : 2;
        D.CollidesWith = I % 5 ? 3 : 1;
        D.Radius = .25f;
        H[I] = W->CreateBody(D);
        CHECK(H[I].IsValid());
    }
    auto Cursor = W->GetOverlapCursor();
    std::vector<FEvent> Events(Desc.OverlapEventCapacity);
    for (unsigned Tick = 1; Tick <= 48; ++Tick)
    {
        for (std::size_t I = 0; I < N; ++I)
        {
            X[I] = int((I * (Tick + 7) + Tick / 3) % 9) - 4;
            Speed[I] = int((I * I + Tick * I + Tick / 2) % 5) - 2;
            FPhysicsBodyState S{};
            S.Position.X = static_cast<float>(X[I]);
            S.LinearVelocity.X = static_cast<float>(4 * Speed[I]);
            CHECK(W->SetBodyState(H[I], S));
        }
        CHECK(W->Step(1));
        const auto R = W->ReadOverlapEvents(Cursor, Events);
        CHECK(R.Status == ERead::Complete);
        std::size_t Count = 0, Active = 0;
        const auto Final = W->GetOverlaps();
        for (unsigned Sub = 1; Sub <= Desc.SubSteps; ++Sub)
        {
            for (std::size_t I = 0; I < N; ++I) X[I] += Speed[I];
            for (std::size_t I = 0; I < N; ++I)
                for (std::size_t J = I + 1; J < N; ++J)
                {
                    const bool Next = X[I] == X[J] && (I % 3 || J % 3)
                        && (I % 5 || J % 2) && (J % 5 || I % 2);
                    bool& Last = In[I * N + J];
                    if (Sub == Desc.SubSteps && Next)
                    {
                        CHECK(Active < Final.size() && Final[Active].A.Handle == H[I] && Final[Active].B.Handle == H[J]);
                        ++Active;
                    }
                    if (Last == Next && (!Next || Sub > 1)) continue;
                    CHECK(Count < R.Count);
                    const auto& E = Events[Count++];
                    CHECK(E.Phase == (!Next ? EPhase::End : Last ? EPhase::Stay : EPhase::Begin));
                    CHECK(E.Step == Tick && E.SubStep == Sub && E.Sequence == Cursor.Sequence - R.Count + Count);
                    CHECK(E.Pair.A.Handle == H[I] && E.Pair.B.Handle == H[J]);
                    Last = Next;
                }
        }
        CHECK(Count == R.Count && Active == Final.size());
    }
    CHECK(Service.DestroyWorld(W));
    return true;
}

bool Workload(IPhysicsService& Service, unsigned Count, bool Sensor, bool Masked)
{
    using Clock = std::chrono::steady_clock;
    constexpr std::size_t Rounds = MAHO_BUILD_DEVELOPMENT ? 5 : 32;
    const auto Ms = [](auto A, auto B) { return std::chrono::duration<double, std::milli>(B - A).count(); };
    FPhysicsWorldDesc Desc{};
    Desc.OverlapEventCapacity = Count;
    auto* W = Service.CreateWorld(Desc);
    CHECK(W);
    std::vector<FPhysicsBodyHandle> Volumes;
    for (unsigned I = 0; I < Count; ++I)
    {
        FPhysicsBodyDesc D{};
        D.Motion = EPhysicsMotion::Static;
        D.State.Position.X = I * 4.f;
        D.bSensor = Sensor;
        D.CollidesWith = Masked ? 0 : 1;
        Volumes.push_back(W->CreateBody(D));
        D.bSensor = false;
        D.CollidesWith = 1;
        CHECK(Volumes.back().IsValid() && W->CreateBody(D).IsValid());
    }
    const auto Expected = Sensor && !Masked ? Count : 0;
    std::vector<FEvent> Events(Count);
    CHECK(W->Step(Desc.FixedDeltaTime) && W->GetOverlaps().size() == Expected);
    auto Cursor = W->GetOverlapCursor();
    std::array<double, Rounds> Samples{}, Reads{};
    for (std::size_t I = 0; I < Rounds; ++I)
    {
        const auto Start = Clock::now();
        CHECK(W->Step(Desc.FixedDeltaTime));
        const auto End = Clock::now();
        const auto R = W->ReadOverlapEvents(Cursor, Events);
        const auto Read = Clock::now();
        CHECK(R.Status == ERead::Complete && R.Count == Expected && W->GetOverlaps().size() == Expected);
        for (std::size_t J = 0; J < R.Count; ++J)
        {
            CHECK(Events[J].Phase == EPhase::Stay && Events[J].Pair.A.Handle == Volumes[J]);
            CHECK(Events[J].Pair == W->GetOverlaps()[J]);
        }
        Samples[I] = Ms(Start, End);
        Reads[I] = Ms(End, Read);
    }
    const auto Start = Clock::now();
    for (auto V : Volumes) CHECK(W->DestroyBody(V));
    CHECK(W->GetOverlaps().empty());
    const double Retire = Ms(Start, Clock::now());
    const auto Ends = W->ReadOverlapEvents(Cursor, Events);
    CHECK(Ends.Status == ERead::Complete && Ends.Count == Expected);
    for (std::size_t J = 0; J < Ends.Count; ++J)
        CHECK(Events[J].Phase == EPhase::End && Events[J].Pair.A.Handle == Volumes[J]);
    std::sort(Samples.begin(), Samples.end());
    std::sort(Reads.begin(), Reads.end());
    constexpr auto Mid = (Rounds - 1) / 2;
    constexpr auto P95 = (Rounds * 95 + 99) / 100 - 1;
    std::printf("Overlap %u pairs %s x%zu, ms P50/P95 step %.4f/%.4f read %.4f/%.4f retire %.4f\n",
        Count, !Sensor ? "static" : Masked ? "masked" : "active", Rounds,
        Samples[Mid], Samples[P95], Reads[Mid], Reads[P95], Retire);
    CHECK(Service.DestroyWorld(W));
    return true;
}

class FOverlapTests final : public FEngineBase
{
    int OnRun() override
    {
        auto Service = GetPhysicsService();
        if (!Service || !TestHistory(*Service) || !TestRollback(*Service) || !Differential(*Service)
            || !TestVolume<ESpaceDimType::Space2D>() || !TestVolume<ESpaceDimType::Space2_5D>()
            || !TestVolume<ESpaceDimType::Space3D>()) return 1;
        for (unsigned Count : {1'000u, 10'000u})
            if (!Workload(*Service, Count, false, false) || !Workload(*Service, Count, true, true)
                || !Workload(*Service, Count, true, false)) return 1;
        return Service->GetWorldCount() ? 1 : 0;
    }
};
}

MAHO_IMPLEMENT_ENGINE(FOverlapTests)
