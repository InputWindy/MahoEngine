// Copyright (c) 2026 Maho Engine contributors.
#include <Animation/IAnimation.h>
#include <ComputeCPU/Batch.h>
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>

namespace
{
using namespace Maho;
using namespace Maho::Compute;

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::fprintf(stderr, "Compute.Animation line %d: %s\n", __LINE__, #__VA_ARGS__); return false; \
} } while (false)

using FPalette = std::array<FMat4, 2>;
struct FPose
{
    std::array<FAnimBonePose, 2> Local;
    FPalette Model;
};
struct FSample
{
    IAnimationWorld* World;
    FAnimClipHandle Clip;
    double Seconds;
};

bool Near(FVec3 A, FVec3 B)
{
    return std::abs(A.X-B.X)<1.e-5f && std::abs(A.Y-B.Y)<1.e-5f && std::abs(A.Z-B.Z)<1.e-5f;
}

bool Exercise(IAnimationService& Service, FTaskSystem& Tasks)
{
    // One serialized sampler per world. The world owns the registered clip.
    // A short-lived non-looping player samples at absolute time, so a failed
    // or cancelled evaluation cannot advance any live gameplay player.
    const auto Release = [&](IAnimationWorld* W) { Service.DestroyWorld(W); };
    using FWorld = std::unique_ptr<IAnimationWorld, decltype(Release)>;
    FWorld A(Service.CreateWorld({ESpaceDimType::Space3D, 1, "A"}), Release);
    FWorld B(Service.CreateWorld({ESpaceDimType::Space3D, 1, "B"}), Release);
    CHECK(A && B);

    std::array<FSkeletonBoneDesc, 2> Bones{};
    Bones[0].Name = "Root";
    Bones[0].LocalRestPos[0] = 2;
    Bones[0].InverseBindMat[12] = -2;
    Bones[1].Name = "Hand";
    Bones[1].ParentIndex = 0;
    Bones[1].LocalRestPos[0] = 1;
    Bones[1].InverseBindMat[12] = -3;
    FPalette InverseBind{};
    for (std::size_t I = 0; I < Bones.size(); ++I)
        std::ranges::copy(Bones[I].InverseBindMat, InverseBind[I].M);
    std::array<FAnimationChannelData, 2> Tracks{};
    Tracks[0].BoneIndex = 0;
    Tracks[0].PositionKeys = {{0, {2,0,0}}, {1, {6,0,0}}};
    Tracks[0].RotationKeys = {{0, {0,0,0,1}}, {.5f, {0,0,1,1}}};
    Tracks[1].BoneIndex = 1;
    Tracks[1].PositionKeys = {{0, {1,0,0}}, {1, {1,2,0}}};
    const FAnimClipDesc Clip{1, Bones, Tracks, {}, EAnimInterpolation::Linear, {3,7}};
    const auto ClipA = A->RegisterClip(Clip), ClipB = B->RegisterClip(Clip);
    CHECK(ClipA.IsValid() && ClipB.IsValid() && ClipA != ClipB);

    std::atomic_uint Samples{};
    FGraph Graph;
    const auto Time = Graph.Input<FSample>("Clip and time");
    const auto Bind = Graph.Input<FPalette>("Inverse bind");
    const auto Eye = Graph.Input<FVec3>("Eye", true);
    const auto Pose = Graph.Add<FPose>("Sample clip", {Time}, [&Samples](FContext& C)
    {
        const auto& Q = C.Read<FSample>(0);
        const auto Player = Q.World->CreateInstance(Q.Clip, {Q.Seconds, 1, false});
        if (!Player.IsValid()) return false;
        ++Samples;
        FPose P{};
        const bool Copied = Q.World->CopyPose(Player, P.Local, P.Model);
        return Q.World->DestroyInstance(Player) && Copied && C.Write(P);
    });
    const auto Socket = Graph.Map("Hand socket", [](const FPose& P)
    {
        return P.Model[1].TransformPoint({1,0,0});
    }, Pose);
    const auto Skin = Graph.Map("Skin matrices", [](const FPose& P, const FPalette& Inverse)
    {
        return FPalette{P.Model[0]*Inverse[0], P.Model[1]*Inverse[1]};
    }, Pose, Bind);
    const auto Vertex = Graph.Map("Weighted vertex", [](const FPalette& Matrices)
    {
        constexpr FVec3 Rest{4,0,0};
        return Matrices[0].TransformPoint(Rest)*.25f + Matrices[1].TransformPoint(Rest)*.75f;
    }, Skin);
    const auto Relative = Graph.Map("Camera relative vertex", [](const FVec3& P, const FVec3& Origin)
    {
        return P - Origin;
    }, Vertex, Eye);
    std::string Error;
    CHECK(Graph.Compile(Error));
    FInstance First, Second;
    const auto Frame = [&](FRevision Version, double Seconds, FRevision CameraVersion, float Offset,
                           FVec3 Tip, FVec3 Point, unsigned Executed, unsigned Reads)
    {
        FRun Run(Graph, First);
        CHECK(Run.Bind(Time, Version, FSample{A.get(),ClipA,Seconds}) && Run.Bind(Bind, 1, InverseBind));
        CHECK(Run.Bind(Eye, 1, FVec3{1,0,0}, 10) && Run.Bind(Eye, CameraVersion, FVec3{0,Offset,0}, 20));
        CHECK(Run.Require(Socket) && Run.Require(Skin, 10) && Run.Require(Skin, 20));
        CHECK(Run.Require(Relative, 10) && Run.Require(Relative, 20) && Run.Require(Socket, 20));
        CHECK(ScheduleCPU(Run, Tasks) && Run.Stats().Tasks == Executed && Run.Stats().Reused == 6-Executed);
        CHECK(Samples.load() == Reads && A->GetInstanceCount() == 0);
        const auto P = Run.Get<FPose>(Pose);
        const auto M = Run.Get<FPalette>(Skin, 10);
        CHECK(P && P == Run.Get<FPose>(Pose, 20) && M && M == Run.Get<FPalette>(Skin, 20));
        CHECK(Near(P->Local[1].Position, {1,float(2*Seconds),0}));
        CHECK(Near((*M)[0].TransformPoint({2,0,0}), {float(2+4*Seconds),0,0}));
        CHECK(Near((*M)[1].TransformPoint({3,0,0}), Tip-FVec3{0,1,0}));
        const auto Matches = [&](FPort Output, FViewKey View, FVec3 Expected)
        {
            const auto Position = Run.Get<FVec3>(Output, View);
            return Position && Near(*Position, Expected);
        };
        CHECK(Matches(Socket,0,Tip) && Matches(Vertex,0,Point));
        CHECK(Matches(Relative,10,Point-FVec3{1,0,0}) && Matches(Relative,20,Point-FVec3{0,Offset,0}));
        CHECK(Run.Commit());
        return true;
    };

    // At half time the root has rotated +90 degrees. The hand's local
    // translation (1,1,0) now places it at (3,1,0), one unit below the tip.
    CHECK(Frame(1,.5,1,1, {3,2,0},{3.25f,2,0}, 6,1));
    CHECK(Frame(1,.5,1,1, {3,2,0},{3.25f,2,0}, 0,1));
    CHECK(Frame(1,.5,2,3, {3,2,0},{3.25f,2,0}, 1,1));

    // Same graph and input revision, different world and time. No cameras,
    // bind matrices or render requests are supplied on the server.
    FRun Server(Graph, Second);
    CHECK(Server.Bind(Time,1,FSample{B.get(),ClipB,0}) && Server.Require(Socket));
    CHECK(ScheduleCPU(Server, Tasks) && Server.Stats().Tasks == 2 && Samples.load() == 2);
    const auto Tip = Server.Get<FVec3>(Socket);
    CHECK(Tip && Near(*Tip,{4,0,0}) && !Server.Get<FPalette>(Skin) && !Server.Get<FVec3>(Vertex));
    CHECK(Server.Commit() && B->GetInstanceCount() == 0);
    CHECK(Frame(2,1,2,3, {4,2,0},{4.5f,2,0}, 6,3));
    std::puts("Compute.Animation bones=2 views=2 worlds=2 pose_samples=3 tasks=6/0/1/2/6 socket+skin=ok");
    return true;
}

class FAnimationCases final : public FEngineBase
{
    int OnRun() override
    {
        auto Service = GetAnimationService();
        auto& Tasks = TaskSystem();
        return Service && Tasks.Advance(1).Frame == 1 && Exercise(*Service, Tasks)
            && Service->GetWorldCount() == 0 ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FAnimationCases)
