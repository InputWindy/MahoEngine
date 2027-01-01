// Copyright (c) 2026 Maho Engine contributors.
#include <Core/Diagnostics/Assertion.h>
#include <EntryPoint.h>
#include <Physics/IPhysics.h>
#include <Runtime/EngineBase.h>
#include <Runtime/Async/TaskSystem.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>

namespace
{
using namespace Maho;

constexpr float NaN = std::numeric_limits<float>::quiet_NaN();

bool Near(float A, float B, float Tolerance = 0.0001f)
{
    return std::abs(A - B) <= Tolerance;
}

FPhysicsBodyState Read(const IPhysicsWorld& World, FPhysicsBodyHandle Handle)
{
    FPhysicsBodyState State;
    MAHO_VERIFY(World.GetBodyState(Handle, State));
    return State;
}

void CheckOwnership(IPhysicsService& Physics)
{
    FPhysicsWorldDesc Desc;
    Desc.SubSteps = 0;
    MAHO_VERIFY(!Physics.CreateWorld(Desc));
    Desc.SubSteps = 2;
    Desc.Gravity.X = NaN;
    MAHO_VERIFY(!Physics.CreateWorld(Desc));
    Desc.Gravity = {};
    std::string Name = "WorldA";
    Desc.Name = Name;
    auto* A = Physics.CreateWorld(Desc);
    Name[5] = 'B';
    auto* B = Physics.CreateWorld(Desc);
    MAHO_VERIFY(A && B && A->GetName() == "WorldA" && B->GetName() == "WorldB");
    MAHO_VERIFY(Physics.GetWorldCount() == 2);
    FPhysicsBodyDesc Body;
    const auto H = A->CreateBody(Body);
    const auto Other = B->CreateBody(Body);
    MAHO_VERIFY(H.IsValid() && Other.IsValid() && H != Other);
    MAHO_VERIFY(!B->DestroyBody(H) && !A->ApplyImpulse(Other, { 1, 0, 0 }));
    MAHO_VERIFY(A->DestroyBody(H) && !A->DestroyBody(H));
    const auto Next = A->CreateBody(Body);
    MAHO_VERIFY(Next.IsValid() && Next != H && !A->DestroyBody(H));
    FPhysicsBodyState State;
    State.Position.X = 10;
    MAHO_VERIFY(!A->GetBodyState(H, State) && State.Position.X == 10);
    State.Rotation = { 0, 0, 0, 0 };
    MAHO_VERIFY(!A->SetBodyState(Next, State));
    MAHO_VERIFY(!A->Step(0) && !A->Step(NaN) && !A->Step(2));
    MAHO_VERIFY(!A->ApplyImpulse(Next, { NaN, 0, 0 }));
    Body.Radius = -1;
    MAHO_VERIFY(!A->CreateBody(Body).IsValid());
    Body.Radius = 1;
    Body.Mass = 0;
    MAHO_VERIFY(!A->CreateBody(Body).IsValid());
    MAHO_VERIFY(A->GetBodyCount() == 1 && B->GetBodyCount() == 1);
    MAHO_VERIFY(!A->ShiftOrigin({ 1.0e200, 0, 0 }));
    MAHO_VERIFY(Read(*A, Next).Position == FVec3{});
    MAHO_VERIFY(!Physics.DestroyWorld(nullptr) && Physics.DestroyWorld(A) && Physics.DestroyWorld(B));
    MAHO_VERIFY(Physics.GetWorldCount() == 0);
}

void CheckFallingBodies(IPhysicsService& Physics, ESpaceDimType Dimension)
{
    FPhysicsWorldDesc Desc;
    Desc.Dimension = Dimension;
    auto* World = Physics.CreateWorld(Desc);
    MAHO_VERIFY(World && World->GetDimension() == Dimension);
    FPhysicsBodyDesc Floor;
    Floor.Motion = EPhysicsMotion::Static;
    Floor.State.Position = { 0, -0.5f, 0 };
    Floor.Shape = EPhysicsShape::Box;
    Floor.HalfExtent = { 10, 0.5f, 10 };
    const auto Ground = World->CreateBody(Floor);
    MAHO_VERIFY(Ground.IsValid() && !World->ApplyImpulse(Ground, { 0, 1, 0 }));
    FPhysicsBodyDesc Body;
    Body.State.Position = { 2, 4, 0 };
    Body.UserData = 42;
    const auto Ball = World->CreateBody(Body);
    Body.Shape = EPhysicsShape::Box;
    Body.State.Position.X = -2;
    const auto Box = World->CreateBody(Body);
    MAHO_VERIFY(Ball.IsValid() && Box.IsValid());
    for (int I = 0; I < 180; ++I) MAHO_VERIFY(World->Step(World->GetFixedDeltaTime()));
    MAHO_VERIFY(World->GetContacts().size() == 2);
    for (const auto& Hit : World->GetContacts())
    {
        MAHO_VERIFY(Hit.NormalImpulse > 0 && Near(Hit.Normal.Length(), 1));
        MAHO_VERIFY(Hit.Penetration < 0.01f && !Hit.bSensor);
    }
    for (const auto Id : { Ball, Box })
    {
        const auto State = Read(*World, Id);
        MAHO_VERIFY(Near(State.Position.Y, 0.5f, 0.003f) && Near(State.LinearVelocity.Y, 0.0f));
        MAHO_VERIFY(Near(State.Position.Z, 0.0f));
    }
    MAHO_VERIFY(World->ApplyImpulseAtPoint(Box, { 0, 1, 0 }, { -1.5f, 0.5f, 0 }));
    MAHO_VERIFY(Read(*World, Box).AngularVelocity.Z > 0);
    MAHO_VERIFY(World->Step(0.01));
    MAHO_VERIFY(Read(*World, Box).Rotation.Z > 0);
    if (Dimension == ESpaceDimType::Space2D)
    {
        Body.State.Position.Z = 0.25f;
        MAHO_VERIFY(!World->CreateBody(Body).IsValid());
        MAHO_VERIFY(!World->ApplyImpulse(Box, { 0, 0, 1 }));
        MAHO_VERIFY(World->ShiftOrigin({ 10, 10, 10 }));
        MAHO_VERIFY(Read(*World, Box).Position.Z == 0);
    }
    MAHO_VERIFY(Physics.DestroyWorld(World));
}

void CheckPairAndSensor(IPhysicsService& Physics)
{
    FPhysicsWorldDesc Desc;
    Desc.Gravity = {};
    Desc.SubSteps = 1;
    auto* World = Physics.CreateWorld(Desc);
    MAHO_VERIFY(World);
    FPhysicsBodyDesc Body;
    Body.State.Position = { -0.5f, 0, 0 };
    Body.State.LinearVelocity.X = 1;
    Body.Restitution = 1;
    const auto A = World->CreateBody(Body);
    Body.State.Position.X = 0.5f;
    Body.State.LinearVelocity.X = -1;
    const auto B = World->CreateBody(Body);
    MAHO_VERIFY(A.IsValid() && B.IsValid() && World->Step(0.01));
    MAHO_VERIFY(Near(Read(*World, A).LinearVelocity.X, -1));
    MAHO_VERIFY(Near(Read(*World, B).LinearVelocity.X, 1));
    MAHO_VERIFY(World->DestroyBody(B));
    Body.bSensor = true;
    Body.Motion = EPhysicsMotion::Kinematic;
    Body.State.Position = {};
    Body.State.LinearVelocity.X = 2;
    const auto Sensor = World->CreateBody(Body);
    MAHO_VERIFY(Sensor.IsValid() && World->Step(0.01));
    const auto Hits = World->GetContacts();
    MAHO_VERIFY(Hits.size() == 1 && Hits[0].bSensor && Hits[0].NormalImpulse == 0);
    MAHO_VERIFY(Near(Read(*World, A).LinearVelocity.X, -1));
    MAHO_VERIFY(Near(Read(*World, Sensor).Position.X, 0.02f));
    MAHO_VERIFY(World->DestroyBody(Sensor));
    Body.CollidesWith = 2;
    MAHO_VERIFY(World->CreateBody(Body).IsValid());
    MAHO_VERIFY(World->Step(0.01) && World->GetContacts().empty());
    MAHO_VERIFY(Physics.DestroyWorld(World));
}

void CheckQueries(IPhysicsService& Physics, ESpaceDimType Dimension)
{
    FPhysicsWorldDesc Desc;
    Desc.Dimension = Dimension;
    Desc.Gravity = {};
    auto* World = Physics.CreateWorld(Desc);
    MAHO_VERIFY(World);
    FPhysicsBodyDesc Body;
    Body.Motion = EPhysicsMotion::Static;
    Body.State.Position = { 3, 0, 0 };
    Body.Layer = 1ull << 50;
    Body.UserData = 1234;
    const auto Ball = World->CreateBody(Body);
    Body.Shape = EPhysicsShape::Box;
    Body.HalfExtent = { 1, 0.5f, 0.25f };
    Body.Layer = 2;
    Body.State.Position.X = 6;
    Body.State.Rotation = FQuat::FromAxisAngle({ 0, 0, 1 }, 1.570796327f);
    const auto Box = World->CreateBody(Body);
    MAHO_VERIFY(Ball.IsValid() && Box.IsValid());
    FPhysicsRaycastHit Hit;
    FRay3 Ray{ {}, { 2, 0, 0 }, 0, 10 };
    MAHO_VERIFY(World->Raycast(Ray, Hit) && Hit.Body == Ball && Hit.UserData == 1234);
    MAHO_VERIFY(Near(Hit.Distance, 2.5f) && Near(Hit.Normal.X, -1));
    MAHO_VERIFY(World->Raycast(Ray, Hit, 2) && Hit.Body == Box && Near(Hit.Distance, 5.5f));
    MAHO_VERIFY(!World->Raycast(Ray, Hit, 0) && Hit.Body == Box);
    Ray.TMax = 2;
    MAHO_VERIFY(!World->Raycast(Ray, Hit));
    Ray.TMax = 20;
    Ray.TMin = 3;
    MAHO_VERIFY(World->Raycast(Ray, Hit) && Near(Hit.Distance, 3));
    Ray.Direction = {};
    MAHO_VERIFY(!World->Raycast(Ray, Hit));
    if (Dimension != ESpaceDimType::Space2D)
    {
        Ray = { { 6, 0, 4 }, { 0, 0, -1 }, 0, 20 };
        MAHO_VERIFY(World->Raycast(Ray, Hit) && Hit.Body == Box && Near(Hit.Distance, 3.75f));
        MAHO_VERIFY(Near(Hit.Normal.Z, 1));
    }
    MAHO_VERIFY(World->ShiftOrigin({ 3, 0, 0 }));
    MAHO_VERIFY(Read(*World, Ball).Position == FVec3{});
    MAHO_VERIFY(World->Raycast({ { -1, 0, 0 }, { 1, 0, 0 } }, Hit) && Near(Hit.Distance, 0.5f));
    MAHO_VERIFY(Physics.DestroyWorld(World));
}

bool CheckRayIntervals(IPhysicsService& Physics, ESpaceDimType Dimension)
{
    FPhysicsWorldDesc Desc{};
    Desc.Dimension = Dimension;
    Desc.Gravity = {};
    Desc.SubSteps = 1;
    auto* World = Physics.CreateWorld(Desc);
    MAHO_VERIFY(World);
    FPhysicsBodyDesc Moving{};
    Moving.Motion = EPhysicsMotion::Kinematic;
    Moving.State.Position = {60, 80, 0};
    Moving.State.LinearVelocity = {3, 4, 0};
    Moving.Radius = 1;
    Moving.Layer = 1;
    const auto Ball = World->CreateBody(Moving);
    FPhysicsBodyDesc Trigger{};
    Trigger.Motion = EPhysicsMotion::Static;
    Trigger.Shape = EPhysicsShape::Box;
    Trigger.State.Position = {20, 22, 0};
    Trigger.HalfExtent = {2, 1, 1};
    Trigger.Layer = 2;
    Trigger.bSensor = true;
    const auto Box = World->CreateBody(Trigger);
    MAHO_VERIFY(Ball.IsValid() && Box.IsValid());

    // Exact integer triangles. The sphere center ends at 21*(3,4), so
    // first contact is 21*5 - 1. The box starts at Y=21 along (20,21).
    const auto Check = [&](FPhysicsBodyHandle Target, std::uint64_t Mask, FVec3 Direction, float Range)
    {
        FRay3 Ray{{}, Direction, 0, Range};
        FPhysicsRaycastHit Hit{};
        const bool AtLimit = World->Raycast(Ray, Hit, Mask);
        Ray.TMax = std::nextafter(Range, 0.f);
        const bool TooShort = World->Raycast(Ray, Hit, Mask);
        Ray.TMin = Ray.TMax = Range;
        const bool AtPoint = World->Raycast(Ray, Hit, Mask);
        Ray.TMin = 0;
        Ray.TMax = Range + 1;
        const bool Beyond = World->Raycast(Ray, Hit, Mask);
        if (AtLimit && !TooShort && AtPoint && Beyond && Hit.Body == Target && Hit.Distance == Range)
            return true;
        std::fprintf(stderr, "Physics ray layer=%llu range=%g limit=%d short=%d point=%d actual=%.9g\n",
            static_cast<unsigned long long>(Mask), Range, AtLimit, TooShort, AtPoint, Hit.Distance);
        return false;
    };
    MAHO_VERIFY(World->Step(1));
    bool Valid = Check(Ball, 1, {3, 4, 0}, 104);
    Valid &= Check(Box, 2, {20, 21, 0}, 29);
    FPhysicsRaycastHit Front{};
    Valid &= World->Raycast({{}, {3, 4, 0}, 0, 104}, Front, 1) &&
        Near(Front.Point.X, 62.4f) && Near(Front.Point.Y, 83.2f) &&
        Near(Front.Normal.X, -.6f) && Near(Front.Normal.Y, -.8f);
    Valid &= World->Raycast({{}, {20, 21, 0}, 0, 29}, Front, 2) &&
        Near(Front.Point.X, 20) && Near(Front.Point.Y, 21) && Near(Front.Normal.Y, -1);
    MAHO_VERIFY(World->SetBodyState(Ball, Moving.State));
    MAHO_VERIFY(World->Step(.125) && World->Step(.375) && World->Step(.5));
    Valid &= Check(Ball, 1, {3, 4, 0}, 104);
    if (Dimension != ESpaceDimType::Space2D)
    {
        FPhysicsRaycastHit Hit{};
        FRay3 Tangent{{0, 0, 1}, {3, 4, 0}, 0, 106};
        Valid &= World->Raycast(Tangent, Hit, 1) && Hit.Body == Ball && Hit.Distance == 105 && Near(Hit.Normal.Z, 1);
        Tangent.Origin.Z = std::nextafter(1.f, 2.f);
        Valid &= !World->Raycast(Tangent, Hit, 1) && Hit.Body == Ball && Hit.Distance == 105;
    }
    // Normalizing (5,12) before projecting can still round above 91 in
    // double precision. The scale of a nonzero direction does not set range.
    Moving.State.Position = {35, 84, 0};
    Moving.State.LinearVelocity = {};
    MAHO_VERIFY(World->SetBodyState(Ball, Moving.State));
    for (const float Scale : {0x1p-90f, 1.f, 0x1p90f})
    {
        Valid &= Check(Ball, 1, {5 * Scale, 12 * Scale, 0}, 90);
        Valid &= Check(Box, 2, {20 * Scale, 21 * Scale, 0}, 29);
    }
    const FVec3 Direction{5, 12, 0};
    FPhysicsRaycastHit Exit{};
    Valid &= World->Raycast({{}, Direction, 92, 92}, Exit, 1) && Exit.Distance == 92;
    Valid &= !World->Raycast({{}, Direction, std::nextafter(92.f, 93.f), 93}, Exit, 1) && Exit.Distance == 92;
    // The two entry distances round to the same returned float. Select the
    // nearest shape first, reserving the slot tie break for equal distances.
    Moving.Radius = std::nextafter(1.f, 2.f);
    const auto Nearer = World->CreateBody(Moving);
    MAHO_VERIFY(Nearer.IsValid());
    Valid &= World->Raycast({{}, Direction, 0, 91}, Exit, 1) && Exit.Body == Nearer && Exit.Distance == 90;
    MAHO_VERIFY(Physics.DestroyWorld(World));
    return Valid;
}

void CheckRotatedBoxesAndRollback(IPhysicsService& Physics)
{
    FPhysicsWorldDesc Desc;
    Desc.Gravity = {};
    auto* World = Physics.CreateWorld(Desc);
    MAHO_VERIFY(World);
    FPhysicsBodyDesc Body;
    Body.Shape = EPhysicsShape::Box;
    Body.HalfExtent = { 2, 0.1f, 0.25f };
    Body.State.Rotation = FQuat::FromAxisAngle({ 0, 1, 0 }, 0.7853981634f);
    Body.bSensor = true;
    const auto A = World->CreateBody(Body);
    Body.State.Position = { 0.6f, 0, 0.6f };
    const auto B = World->CreateBody(Body);
    MAHO_VERIFY(A.IsValid() && B.IsValid() && World->Step(0.01));
    MAHO_VERIFY(World->GetContacts().empty()); // Their world-aligned bounds overlap.
    Body.State.Position = { 0.1f, 0, 0.1f };
    MAHO_VERIFY(World->SetBodyState(B, Body.State) && World->Step(0.01));
    MAHO_VERIFY(World->GetContacts().size() == 1 && World->GetContacts()[0].bSensor);
    MAHO_VERIFY(Physics.DestroyWorld(World));

    Desc.Gravity = { 0, -1.0e20f, 0 };
    World = Physics.CreateWorld(Desc);
    MAHO_VERIFY(World);
    Body.State.LinearVelocity = { 1, 0, 0 };
    Body.Motion = EPhysicsMotion::Kinematic;
    const auto First = World->CreateBody(Body);
    Body.Motion = EPhysicsMotion::Dynamic;
    Body.GravityScale = 1.0e20f;
    const auto Last = World->CreateBody(Body);
    MAHO_VERIFY(First.IsValid() && Last.IsValid());
    MAHO_VERIFY(!World->Step(1));
    MAHO_VERIFY(Read(*World, First).Position == Body.State.Position);
    MAHO_VERIFY(Read(*World, Last).LinearVelocity == Body.State.LinearVelocity);
    MAHO_VERIFY(Physics.DestroyWorld(World));
}

void CheckParallelWorlds(FTaskSystem& Tasks)
{
    (void)Tasks.Advance(1);
    auto Done = Tasks.ParallelFor("Physics independent worlds", 24, 1, [](FTaskBuilder&)
    {
        return [](std::size_t Begin, std::size_t End)
        {
            auto Physics = GetPhysicsService();
            MAHO_VERIFY(Physics);
            for (auto Job = Begin; Job < End; ++Job)
            {
                FPhysicsWorldDesc Desc;
                Desc.Dimension = Job % 2 == 0 ? ESpaceDimType::Space2D : ESpaceDimType::Space3D;
                auto* World = Physics->CreateWorld(Desc);
                MAHO_VERIFY(World);
                FPhysicsBodyDesc Body;
                for (int I = 0; I < 64; ++I)
                {
                    Body.State.Position.X = 2.0f * (64 - I);
                    MAHO_VERIFY(World->CreateBody(Body).IsValid());
                }
                for (int Tick = 0; Tick < 8; ++Tick)
                {
                    MAHO_VERIFY(World->Step(Desc.FixedDeltaTime));
                    FPhysicsRaycastHit Hit;
                    MAHO_VERIFY(World->Raycast({ {}, { 1, 0, 0 } }, Hit));
                    MAHO_VERIFY(World->DestroyBody(Hit.Body) && !World->DestroyBody(Hit.Body));
                }
                MAHO_VERIFY(World->GetBodyCount() == 56);
                MAHO_VERIFY(Physics->DestroyWorld(World));
            }
        };
    });
    MAHO_VERIFY(Done != KInvalidTaskHandle);
    Tasks.Wait(Done);
}

void CheckTransientOverlap(IPhysicsService& Physics, ESpaceDimType Dimension)
{
    FPhysicsWorldDesc Desc{};
    Desc.Dimension = Dimension;
    Desc.Gravity = {};
    Desc.SubSteps = 4;
    Desc.OverlapEventCapacity = 0;
    MAHO_VERIFY(!Physics.CreateWorld(Desc));
    Desc.OverlapEventCapacity = 2;
    auto* World = Physics.CreateWorld(Desc);
    MAHO_VERIFY(World);
    FPhysicsBodyDesc Sensor;
    Sensor.Motion = EPhysicsMotion::Static;
    Sensor.bSensor = true;
    Sensor.Shape = EPhysicsShape::Box;
    Sensor.HalfExtent = {.25f, .5f, .5f};
    Sensor.UserData = 17;
    const auto Volume = World->CreateBody(Sensor);
    FPhysicsBodyDesc Traveller;
    Traveller.Radius = .25f;
    Traveller.State.Position = {-4, 0, 0};
    Traveller.State.LinearVelocity = {8, 0, 0};
    Traveller.UserData = 29;
    const auto Body = World->CreateBody(Traveller);
    MAHO_VERIFY(Volume.IsValid() && Body.IsValid() && World->Step(1));
    MAHO_VERIFY(World->GetContacts().empty() && World->GetOverlaps().empty());
    const auto State = Read(*World, Body);
    MAHO_VERIFY(State.Position.X == 4 && State.LinearVelocity.X == 8);
    FPhysicsOverlapCursor Cursor{};
    std::array<FPhysicsOverlapEvent, 2> Events{};
    const auto Result = World->ReadOverlapEvents(Cursor, Events);
    MAHO_VERIFY(Result.Count == 2 && Result.Status == EPhysicsOverlapRead::Complete);
    MAHO_VERIFY(Events[0].Phase == EPhysicsOverlap::Begin && Events[0].SubStep == 2);
    MAHO_VERIFY(Events[1].Phase == EPhysicsOverlap::End && Events[1].SubStep == 3);
    MAHO_VERIFY(Events[0].Pair == Events[1].Pair && Events[0].Step == 1 && Events[1].Step == 1);
    const auto& Pair = Events[0].Pair;
    MAHO_VERIFY(Pair.A.Handle == Volume && Pair.A.UserData == 17 && Pair.A.bSensor);
    MAHO_VERIFY(Pair.B.Handle == Body && Pair.B.UserData == 29 && !Pair.B.bSensor);
    MAHO_VERIFY(Pair.Other(Volume) == &Pair.B && Pair.Other(Body) == &Pair.A && !Pair.Other({}));
    MAHO_VERIFY(World->GetOverlapCursor() == Cursor && Cursor.Sequence == 2);
    MAHO_VERIFY(Physics.DestroyWorld(World));
}

void CheckWorkload(IPhysicsService& Physics)
{
    FPhysicsWorldDesc Desc;
    auto* World = Physics.CreateWorld(Desc);
    MAHO_VERIFY(World);
    FPhysicsBodyDesc Floor;
    Floor.Motion = EPhysicsMotion::Static;
    Floor.Shape = EPhysicsShape::Box;
    Floor.State.Position = { 0, -0.5f, 0 };
    Floor.HalfExtent = { 100, 0.5f, 100 };
    MAHO_VERIFY(World->CreateBody(Floor).IsValid());
    FPhysicsBodyDesc Body;
    Body.Layer = 2;
    for (int Z = 0; Z < 32; ++Z)
    {
        for (int X = 0; X < 32; ++X)
        {
            Body.State.Position = { 2.0f * X, 0.5f, 2.0f * Z };
            MAHO_VERIFY(World->CreateBody(Body).IsValid());
        }
    }
    for (int I = 0; I < 4; ++I) MAHO_VERIFY(World->Step(Desc.FixedDeltaTime));
    constexpr int Frames = 30;
    constexpr int Rays = 128;
    const auto Start = std::chrono::steady_clock::now();
    for (int I = 0; I < Frames; ++I) MAHO_VERIFY(World->Step(Desc.FixedDeltaTime));
    const auto Stepped = std::chrono::steady_clock::now();
    MAHO_VERIFY(World->GetBodyCount() == 1025 && World->GetContacts().size() == 1024);
    MAHO_VERIFY(World->GetOverlapCursor().Sequence == 0 && World->GetOverlaps().empty());
    FPhysicsRaycastHit Hit;
    for (int I = 0; I < Rays; ++I)
    {
        const FRay3 Ray{ { 2.0f * (I % 32), 10, 2.0f * (I / 32) }, { 0, -1, 0 } };
        MAHO_VERIFY(World->Raycast(Ray, Hit, 2) && Near(Hit.Distance, 9, 0.005f));
    }
    const auto End = std::chrono::steady_clock::now();
    std::printf("Physics 1024 resting spheres: %.3f ms/tick (%d ticks), %.3f us/ray (%d closest hits)\n",
        std::chrono::duration<double, std::milli>(Stepped - Start).count() / Frames, Frames,
        std::chrono::duration<double, std::micro>(End - Stepped).count() / Rays, Rays);
    MAHO_VERIFY(Physics.DestroyWorld(World));
}

class FPhysicsTestApp final : public FEngineBase
{
    int OnRun() override
    {
        auto Physics = GetPhysicsService();
        MAHO_VERIFY(Physics && Physics->GetWorldCount() == 0);
        CheckOwnership(*Physics);
        CheckPairAndSensor(*Physics);
        CheckRotatedBoxesAndRollback(*Physics);
        for (auto Dimension : { ESpaceDimType::Space2D, ESpaceDimType::Space2_5D, ESpaceDimType::Space3D })
        {
            CheckFallingBodies(*Physics, Dimension);
            CheckQueries(*Physics, Dimension);
            CheckTransientOverlap(*Physics, Dimension);
            if (!CheckRayIntervals(*Physics, Dimension)) return 1;
        }
        CheckParallelWorlds(TaskSystem());
        MAHO_VERIFY(Physics->GetWorldCount() == 0);
        CheckWorkload(*Physics);
        MAHO_VERIFY(Physics->GetWorldCount() == 0);
        return 0;
    }
};
}

MAHO_IMPLEMENT_ENGINE(FPhysicsTestApp)
