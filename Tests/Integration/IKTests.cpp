// Copyright (c) 2026 Maho Engine contributors.
#include <IK/IK.h>
#if defined(MAHO_TEST_IK_GAMEPLAY)
#include <AnimationFeature/IKFeature.h>
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>
#if defined(MAHO_TEST_IK_GRAPHICS)
#include <AnimationFeature/IKGraphics.h>
#include <SceneComponent/SceneComponents.h>
#elif __has_include(<GPUDriven/Backend.h>) || __has_include(<RenderFeature/RenderFeature.h>)
#error Headless IK must not depend on a renderer.
#endif
#elif __has_include(<ECS/IECS.h>) || __has_include(<AnimationFeature/AnimationFeature.h>)
#error The standalone IK solver must not require an ECS or gameplay host.
#endif

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

namespace
{
using namespace Maho;
#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::fprintf(stderr, "IKTests line %d: %s\n", __LINE__, #__VA_ARGS__); return false; \
} } while (false)

constexpr auto D3 = ESpaceDimType::Space3D;
constexpr auto D2 = ESpaceDimType::Space2D;
constexpr auto D25 = ESpaceDimType::Space2_5D;
constexpr float Bad = std::numeric_limits<float>::quiet_NaN();
bool Near(FVec3 A, FVec3 B, float Limit = 1.e-4f) { return (A - B).Length() < Limit; }
FVec3 Point(const FMat4& M) { return {M.M[12], M.M[13], M.M[14]}; }

bool TwoBone()
{
    auto Solver = CreateIKSolver();
    std::array<std::int32_t, 5> Parents{-1, 0, 1, 2, 0};
    std::array<FAnimBonePose, 5> Base{}, Out{};
    Base[1].Position.X = Base[2].Position.X = 1;
    Base[3].Position = {.5f, 0, 0};
    Base[4].Position = {0, .5f, 0};
    std::array<FMat4, 5> Model{};
    FIKInput Input{Parents, Base, {0, 2, {1, 1, 0}, {0, 1, 0}}};
    auto& G = Input.Goal;
    FIKResult Result{};
    const auto Solve = [&] { return Solver->Solve(Input, Out, Model, Result); };
    CHECK(Solver && Solve() && Result.Status == EIKStatus::Reached && Result.Error < 1.e-5f);
    CHECK(Near(Point(Model[1]), {0, 1, 0}) && Near(Point(Model[2]), G.Target));
    CHECK(Near(Point(Model[3]), {1.5f, 1, 0}) && Near(Point(Model[4]), {-.5f, 0, 0}));
    G.Pole = {1, 0, 0};
    CHECK(Solve() && Near(Point(Model[1]), {1, 0, 0}) && Near(Point(Model[3]), {1, 1.5f, 0}));
    G.Pole = {0, 1, 0};
    G.Weight = .5f;
    CHECK(Solve() && Result.Status == EIKStatus::Weighted);
    CHECK(Near(Point(Model[1]), {.7071068f, .7071068f, 0}));
    G.Weight = 0;
    CHECK(Solve() && Result.Status == EIKStatus::Skipped && Near(Point(Model[2]), {2, 0, 0}));
    G.Weight = 1;
    G.Target = {-8, 0, 0};
    CHECK(Solve() && Result.Status == EIKStatus::Clamped && Near(Point(Model[2]), {-2, 0, 0}));
    G.Target = G.Pole = {};
    CHECK(Solve() && Result.Status == EIKStatus::Reached && Near(Point(Model[2]), {}));
    Base[1].Position.X = 3;
    G.Target = {.25f, 0, 0};
    CHECK(Solve() && Result.Status == EIKStatus::Clamped && Near(Point(Model[2]), {2, 0, 0}));
    Base[1].Position.X = 1;
    G.Target = G.Pole = {1, 0, 0}; // collinear pole fallback
    for (const auto Dim : {D2, D25, D3})
    {
        Input.Dimension = Dim;
        CHECK(Solve() && Near(Point(Model[2]), G.Target));
        CHECK(Out[0].Rotation.X == 0 && Out[0].Rotation.Y == 0);
    }
    Input.Dimension = D25;
    Base[0].Position.Z = 2;
    G.Target.Z = 2;
    CHECK(Solve() && Near(Point(Model[2]), G.Target));
    G.Target.Z = 0;
    CHECK(!Solve());
    Base[0].Position.Z = 0;
    Input.Dimension = D3;
    G.Target = {1, 0, 1};
    G.Pole = {0, 0, 1};
    CHECK(Solve() && Near(Point(Model[1]), {0, 0, 1}) && Near(Point(Model[2]), G.Target));

    // All validation failures must preserve both arrays and the status.
    Out[0].Position.Y = 725;
    Model.back().M[14] = 93;
    Result.Error = -1;
    G.Weight = Bad;
    CHECK(!Solve());
    G.Weight = 1;
    G.Pole.X = Bad;
    CHECK(!Solve());
    G.Pole.X = 0;
    Parents[4] = 4;
    CHECK(!Solve());
    Parents[4] = 0;
    Base[1].Position.X = 0;
    CHECK(!Solve());
    Base[1].Position.X = 1;
    Base[0].Scale.X = 2;
    CHECK(!Solve());
    Base[0].Scale = {1, 1, 1};
    G.Tip = 4;
    CHECK(!Solve());
    G.Tip = 2;
    CHECK(!Solver->Solve(Input, Out, std::span(Model).first(4), Result));
    CHECK(Out[0].Position.Y == 725 && Model.back().M[14] == 93 && Result.Error == -1);
    CHECK(Solver->Solve(Input, Base, Model, Result) && Near(Point(Model[2]), G.Target));
    return true;
}

bool Chains()
{
    auto Solver = CreateIKSolver();
    std::uint32_t Seed = 9751;
    const auto Number = [&]
    {
        Seed = Seed * 1664525u + 1013904223u;
        return static_cast<float>(Seed >> 8) / 16777216.f * 2 - 1;
    };
    // Construct reachable targets via independent forward kinematics. The
    // solution need not reproduce those rotations, only the verified endpoint.
    for (unsigned Pass = 0; Pass < 512; ++Pass)
    {
        const auto Count = 3u + Pass % 15;
        std::vector<FAnimBonePose> Input(Count), Output(Count);
        std::vector<std::int32_t> Parents(Count);
        std::vector<FMat4> Model(Count);
        FQuat Rotation = FQuat::FromAxisAngle({0, 0, 1}, Number());
        Input[0] = {{1, 2, 3}, Rotation, {1.25f, 1.25f, 1.25f}};
        Parents[0] = -1;
        FVec3 Target = Input[0].Position;
        for (unsigned I = 1; I < Count; ++I)
        {
            Parents[I] = static_cast<int>(I) - 1;
            Input[I].Position = {1.2f + Number(), Number(), Number()};
            Input[I].Rotation = FQuat::FromAxisAngle({1, 1, 0}, Number());
            Target += Rotation.RotateVector(Input[I].Position) * 1.25f;
            Rotation = (Rotation * FQuat::FromAxisAngle({Number(), Number(), Number()}, Number() * 2)).Normalized();
        }
        FIKGoal Goal{1, Count - 1, Target, {Number(), Number(), Number()}, 1, EIKMethod::Chain};
        FIKResult R{};
        CHECK(Solver->Solve({Parents, Input, Goal}, Output, Model, R));
        CHECK(R.Error < .001f && Near(Point(Model.back()), Target, .001f));
        CHECK(Output[0].Rotation == Input[0].Rotation);
        for (std::size_t I = 1; I < Count; ++I)
        {
            CHECK(Input[I].Position == Output[I].Position && Input[I].Scale == Output[I].Scale);
            const auto Size = (Point(Model[I]) - Point(Model[I - 1])).Length();
            CHECK(std::abs(Size - Input[I].Position.Length() * 1.25f) < 1.e-4f);
        }
    }
    const std::int32_t Parents[]{-1, 0, 1, 2};
    FAnimBonePose Local[4]{};
    FMat4 Model[4]{};
    Local[1].Position = Local[3].Position = {1, 0, 0};
    Local[2].Position = {5, 0, 0};
    FIKGoal G{0, 3, {0, .5f, 0}, {0, 0, 0}, 1, EIKMethod::Chain};
    FIKResult R{};
    CHECK(Solver->Solve({Parents, Local, G}, Local, Model, R));
    CHECK(R.Status == EIKStatus::Clamped && Near(Point(Model[3]), {0, 3, 0}));
    G.Target = Point(Model[3]);
    G.Pole = {1, 0, 1};
    const auto Before = Local[1].Rotation;
    CHECK(Solver->Solve({Parents, Local, G}, Local, Model, R) && Local[1].Rotation == Before);
    return true;
}
} // namespace

#if !defined(MAHO_TEST_IK_GAMEPLAY)
int main() { return TwoBone() && Chains() ? 0 : 1; }
#else
namespace
{
constexpr FAssetGuid RigId{11, 1}, WalkId{12, 1}, StopId{12, 2}, MeshId{13, 1};
using ETick = EGameplayTickResult;

bool Register(FIKFeature& IK, std::size_t Count = 4)
{
    std::vector<FSkeletonBoneDesc> Bones(Count);
    for (std::size_t I = 0; I < Count; ++I)
    {
        Bones[I].ParentIndex = static_cast<std::int32_t>(I) - 1;
        Bones[I].LocalRestPos[0] = I ? 1.f : 0.f;
        Bones[I].InverseBindMat[12] = -static_cast<float>(I);
    }
    FAnimationChannelData Root;
    Root.BoneIndex = 0;
    Root.PositionKeys = {{0, {0, 0, 0}}, {1, {1, 0, 0}}};
    FAnimClipDesc Desc{1, Bones, {&Root, 1}, {}, EAnimInterpolation::Linear, RigId};
    CHECK(IK.RegisterClip(WalkId, Desc) && !IK.RegisterClip(WalkId, Desc));
    Bones[1].InverseBindMat[12] = -4;
    CHECK(!IK.RegisterClip(StopId, Desc));
    Bones[1].InverseBindMat[12] = -1;
    Root.PositionKeys = {{0, {.25f, 0, 0}}};
    return IK.RegisterClip(StopId, Desc);
}

FIKTargetComponent GoalForActor()
{
    return {RigId, {0, 2, {1, 1, 0}, {0, 1, 0}}};
}

template<ESpaceDimType Dim>
bool World()
{
    TGameplayWorld<Dim> Game;
    FAnimationFeature Animation;
    FIKFeature IK(Game, Animation);
    struct FClose { TGameplayWorld<Dim>& Owner; ~FClose() { Owner.Shutdown(); } } Cleanup{Game};
    CHECK(Game.AttachExternalFeature(&IK) && Game.AttachExternalFeature(&Animation));
    CHECK(Game.Initialize() && Register(IK) && !Game.DetachExternalFeature(&Animation));
    CHECK(!Game.DetachExternalFeature(&IK));
    auto& Reg = Game.GetRegistry();
    FAnimationComponent Player{WalkId};
    Player.bPaused = true;
    auto Target = GoalForActor();
    const auto Actor = Reg.CreateEntityInPartition(3, Player, Target);
    const auto Neighbor = Reg.CreateEntity(Player, Target);
    FGameplayFrameParams Params{};
    Params.DeltaTime = .125;
    const auto Step = [&] { ++Params.FrameNumber; return Game.Tick(Params) == ETick::Success; };
    CHECK(Actor.IsValid() && Neighbor.IsValid() && !IK.GetPose(Actor) && Step());
    const auto First = IK.GetPose(Actor), Still = IK.GetPose(Neighbor);
    CHECK(First && Still && First->Pose != Still->Pose && First->Skin.empty() && First->Revision);
    CHECK(First->Result.Error < 1.e-5f && Near(Point(First->Model[2]), Target.Goal.Target));
    CHECK(Near(Point(First->Model[3]), {2, 1, 0}));
    std::array<FMat4, 4> Unchanged{};
    CHECK(Animation.CopyPose(Actor, {}, Unchanged) && Near(Point(Unchanged[2]), {2, 0, 0}));
    CHECK(!IK.UnregisterClip(WalkId) && Step() && !IK.GetLastStats().Candidates);
    Target.Goal.Target = {-1, 1, 0};
    *Reg.template GetComponent<FIKTargetComponent>(Actor) = Target;
    CHECK(!IK.GetPose(Actor) && Step() && IK.GetLastStats().Solved == 1);
    const auto Second = IK.GetPose(Actor);
    CHECK(Second && Second->Revision > First->Revision && Near(Point(Second->Model[2]), {-1, 1, 0}));
    CHECK(IK.GetPose(Neighbor) == Still && Near(Point(First->Model[2]), {1, 1, 0}));
    // Same playback commands used by a clip selector. No second playback instance.
    auto* P = Reg.template GetComponent<FAnimationComponent>(Actor);
    P->Clip = StopId;
    P->BlendSeconds = .25;
    P->bPaused = false;
    ++P->Request;
    CHECK(!IK.GetPose(Actor) && Step());
    const auto Fade = IK.GetPose(Actor);
    // Both playheads advance. Half weight between old .125 and new .25.
    CHECK(Fade && Fade->Clip == StopId && Near(Point(Fade->Model[0]), {.1875f, 0, 0}));
    CHECK(Step() && Near(Point(IK.GetPose(Actor)->Model[0]), {.25f, 0, 0}));
    CHECK(Animation.GetWorld()->GetInstanceCount() == 2);
    Reg.SetPartitionGroupActive(3, false);
    CHECK(!IK.GetPose(Actor) && Step() && !IK.GetPose(Actor));
    Reg.SetPartitionGroupActive(3, true);
    CHECK(Step() && IK.GetPose(Actor) && IK.GetPose(Actor)->Revision > Fade->Revision);
    CHECK(Reg.DestroyEntity(Actor));
    const auto Fresh = Reg.CreateEntity(Player, Target);
    CHECK(Fresh.IsValid() && Fresh != Actor && !IK.GetPose(Fresh) && Step());
    CHECK(!IK.GetPose(Actor) && IK.GetPose(Fresh) && IK.GetPose(Fresh)->Pose != First->Pose);
    CHECK(Reg.template RemoveComponent<FAnimationComponent>(Fresh) && Step() && !IK.GetPose(Fresh));
    CHECK(Reg.AddComponent(Fresh, Player) && Step() && IK.GetPose(Fresh));
    CHECK(Reg.template RemoveComponent<FIKTargetComponent>(Fresh) && Step() && !IK.GetPose(Fresh));
    CHECK(Reg.template RemoveComponent<FAnimationComponent>(Fresh) && Reg.DestroyEntity(Neighbor) && Step());
    CHECK(IK.UnregisterClip(WalkId) && IK.UnregisterClip(StopId));
    CHECK(Game.DetachExternalFeature(&IK));
    // Keep the same entity alive across two independent IK attachments.
    CHECK(Game.AttachExternalFeature(&IK) && Register(IK));
    CHECK(Reg.AddComponent(Fresh, Player) && Reg.AddComponent(Fresh, Target) && Step());
    const auto Held = IK.GetPose(Fresh);
    CHECK(Held && Reg.template RemoveComponent<FAnimationComponent>(Fresh) && Step());
    CHECK(IK.UnregisterClip(WalkId) && IK.UnregisterClip(StopId) && Game.DetachExternalFeature(&IK));
    CHECK(Game.AttachExternalFeature(&IK) && Register(IK));
    Reg.template GetComponent<FIKTargetComponent>(Fresh)->Goal.Target = {1, -1, 0};
    CHECK(Reg.AddComponent(Fresh, Player) && Step());
    const auto New = IK.GetPose(Fresh);
    CHECK(New && Held->Pose == New->Pose && Held->Revision < New->Revision);
    CHECK(!Near(Point(Held->Model[2]), Point(New->Model[2])));
    CHECK(Reg.DestroyEntity(Fresh) && Step() && IK.UnregisterClip(WalkId) && IK.UnregisterClip(StopId));
    CHECK(Game.DetachExternalFeature(&IK) && Game.DetachExternalFeature(&Animation));
    CHECK(!IK.GetPose(Fresh) && Near(Point(First->Model[2]), {1, 1, 0}));
    return true;
}

bool WrongWorld()
{
    TGameplayWorld<D3> One, Two;
    auto* Producer = One.AddFeature<FAnimationFeature>();
    CHECK(Producer && One.Initialize());
    CHECK(Two.AddFeature<FAnimationFeature>() && Two.AddFeature<FIKFeature>(Two, *Producer));
    CHECK(!Two.Initialize() && One.IsInitialized());
    return true;
}

bool Workload()
{
    constexpr std::size_t Count = 1024, Joints = 32, Frames = 24;
    TGameplayWorld<D3> Game;
    auto* Animation = Game.AddFeature<FAnimationFeature>();
    CHECK(Animation);
    auto* IK = Game.AddFeature<FIKFeature>(Game, *Animation);
    CHECK(IK && Game.Initialize() && Register(*IK, Joints));
    auto& Reg = Game.GetRegistry();
    auto Goal = GoalForActor();
    Goal.Goal.Method = EIKMethod::Chain;
    Goal.Goal.Tip = Joints - 1;
    Goal.Goal.Target = {7, 3, 1};
    FEntity Focus{};
    for (std::size_t I = 0; I < Count; ++I)
    {
        Focus = Reg.CreateEntity(FAnimationComponent{WalkId}, Goal);
        CHECK(Focus.IsValid());
    }
    FGameplayFrameParams Frame{};
    Frame.DeltaTime = 1. / 60.;
    const auto Step = [&] { ++Frame.FrameNumber; return Game.Tick(Frame) == ETick::Success; };
    CHECK(Step() && IK->GetLastStats().Solved == Count);
    const auto Measure = [&](std::size_t Solves)
    {
        using Clock = std::chrono::steady_clock;
        const auto Start = Clock::now();
        for (std::size_t I = 0; I < Frames; ++I)
        {
            if (Solves == 1) Reg.GetComponent<FIKTargetComponent>(Focus)->Goal.Target.X += .01f;
            CHECK(Step());
            const auto Stats = IK->GetLastStats();
            CHECK(Stats.Solved == Solves && !Stats.MeshWrites);
            if (!Solves) CHECK(!Stats.Candidates);
            if (Solves == 1) CHECK(Stats.Candidates < Count);
        }
        const auto Cost = std::chrono::duration<double, std::milli>(Clock::now() - Start).count();
        std::printf("IK %zu actors x %zu joints, %zu solves, %.5f ms/tick (%zu frames)\n",
            Count, Joints, Solves, Cost / Frames, Frames);
        const auto Pose = IK->GetPose(Focus);
        CHECK(Pose && Pose->Result.Error < .001f);
        return true;
    };
    CHECK(Measure(Count));
    Reg.Query().ForEach([](FAnimationComponent& C) { C.bPaused = true; });
    CHECK(Step() && !IK->GetLastStats().Solved);
    const auto Old = IK->GetPose(Focus);
    CHECK(Measure(0) && IK->GetPose(Focus) == Old && Measure(1));
    CHECK(IK->GetPose(Focus)->Revision > Old->Revision);
    return true;
}

bool TaskAndFailure(FTaskSystem& Tasks)
{
    TGameplayWorld<D3> Game;
    auto* Animation = Game.AddFeature<FAnimationFeature>();
    CHECK(Animation);
    auto* IK = Game.AddFeature<FIKFeature>(Game, *Animation);
    CHECK(IK && Game.Initialize() && Register(*IK));
    auto& Reg = Game.GetRegistry();
    const auto First = Reg.CreateEntity(FAnimationComponent{WalkId}, GoalForActor());
    const auto Last = Reg.CreateEntity(FAnimationComponent{WalkId}, GoalForActor());
    CHECK(First.IsValid() && Last.IsValid() && Game.Tick({}) == ETick::Success);
    FGameplayFrameParams Frame{};
    Frame.Tasks = &Tasks;
    Frame.FrameNumber = Tasks.Frame() + 1;
    Tasks.Advance(Frame.FrameNumber);
    const auto Write = Reg.Query().ScheduleParallel(Tasks, "IK.Goals", [](FIKTargetComponent& T)
    {
        T.Goal.Target = {1, -1, 0};
    });
    CHECK(Write.IsValid() && Game.Tick(Frame) == ETick::Success);
    const auto Old = IK->GetPose(First);
    CHECK(Old && Near(Point(Old->Model[2]), {1, -1, 0}));
    Reg.GetComponent<FIKTargetComponent>(First)->Goal.Target = {1, 0, 1};
    Reg.GetComponent<FIKTargetComponent>(Last)->Skeleton = {};
    CHECK(Game.Tick({}) == ETick::FeatureFailed && Game.GetFailedFeatureName() == "IK");
    CHECK(!IK->GetPose(First) && !IK->GetPose(Last) && Near(Point(Old->Model[2]), {1, -1, 0}));
    return true;
}

#if defined(MAHO_TEST_IK_GRAPHICS)
bool Geometry(bool AutoSkin)
{
    using namespace Maho::Gameplay;
    TGameplayWorld<D3> Game;
    auto* Animation = Game.AddFeature<FAnimationFeature>();
    CHECK(Animation);
    auto* IK = Game.AddFeature<FIKFeature>(Game, *Animation);
    auto* Render = Game.AddFeature<TRenderFeature<D3>>();
    CHECK(IK && Render && Game.Initialize() && Register(*IK));
    auto& Reg = Game.GetRegistry();
    auto Goal = GoalForActor();
    Goal.Mesh = MeshId;
    FSkeletalMeshComponent Skin;
    Skin.Mesh = MeshId;
    FSceneBoundsComponent Bounds;
    Bounds.RelativeWorldAabb = FAabb3::FromCenterExtent({}, {8, 8, 8});
    FAnimationComponent Paused{WalkId};
    Paused.bPaused = true;
    const auto Actor = Reg.CreateEntityInPartition(1, FWorldTransform3DComponent{}, Bounds, Skin, Goal, Paused);
    CHECK(Actor.IsValid() && Game.Tick({}) == ETick::Success && IK->GetLastStats().MeshWrites == 1);
    const auto First = FIKRenderSnapshot::Capture(Game, *IK, *Render);
    const auto Pose = IK->GetPose(Actor);
    CHECK(First && First->PoseSources().size() == 1 && Pose && Pose->Skin.size() == 4);
    CHECK(First->PoseSources()[0].Bones.data() == Pose->Skin.data());
    CHECK(Game.Tick({}) == ETick::Success && !IK->GetLastStats().MeshWrites && Render->Snapshot() == First->Snapshot());
    Reg.GetComponent<FIKTargetComponent>(Actor)->Goal.Target = {-1, 1, 0};
    CHECK(!FIKRenderSnapshot::Capture(Game, *IK, *Render));
    CHECK(Game.Tick({}) == ETick::Success && IK->GetLastStats().MeshWrites == 1);
    const auto Edited = FIKRenderSnapshot::Capture(Game, *IK, *Render);
    CHECK(Edited && Edited->PoseSources().size() == 1);
    CHECK(Edited->PoseSources()[0].Revision > Pose->Revision && Edited->PoseSources()[0].Pose == Pose->Pose);
    CHECK(Edited->Snapshot() != First->Snapshot() && First->PoseSources()[0].Revision == Pose->Revision);
    Reg.SetPartitionGroupActive(1, false);
    CHECK(Game.Tick({}) == ETick::Success && Render->Snapshot()->Size() == 0 && !IK->GetPose(Actor));
    Reg.SetPartitionGroupActive(1, true);
    CHECK(Game.Tick({}) == ETick::Success && Render->Snapshot()->Size() == 1);
    CHECK(Reg.RemoveComponent<FIKTargetComponent>(Actor) && Game.Tick({}) == ETick::Success);
    CHECK(!Reg.GetComponentConst<FSkeletalMeshComponent>(Actor)->Pose.IsValid());
    CHECK(!std::get<FSkeletalMeshProxy>((*Render->Snapshot())[0].Payload).Pose.IsValid());
    CHECK(Reg.AddComponent(Actor, Goal) && Game.Tick({}) == ETick::Success);
    const auto Before = Render->Snapshot();
    const auto OldRevision = Reg.GetComponentConst<FSkeletalMeshComponent>(Actor)->PoseRevision;
    Reg.GetComponent<FIKTargetComponent>(Actor)->Goal.Target = {0, 1, 0};
    if (AutoSkin) Skin.AnimationSkeleton = RigId; // auto skin owns the palette, even without a manual key
    else Skin.Pose = {91, 2}; // external owner
    const auto Conflict = Reg.CreateEntity(FWorldTransform3DComponent{}, Skin, Goal, Paused);
    CHECK(Conflict.IsValid() && Game.Tick({}) == ETick::FeatureFailed && Game.GetFailedFeatureName() == "IK");
    CHECK(Reg.GetComponentConst<FSkeletalMeshComponent>(Actor)->PoseRevision == OldRevision);
    CHECK(Reg.GetComponentConst<FSkeletalMeshComponent>(Conflict)->Pose == Skin.Pose && Render->Snapshot() == Before);
    Game.Shutdown();

    // Feed the retained frame to the real CPU scene compiler. The weighted
    // bind-space vertex at x=2 must land on the same hand as gameplay saw.
    constexpr FAssetGuid Mat{42, 1};
    FMeshAssetMeta Meta;
    Meta.bIsSkinned = true;
    Meta.SkeletonGuid = RigId;
    for (int I = 0; I < 3; ++I) { Meta.BoundsMin[I] = -3; Meta.BoundsMax[I] = 3; }
    Meta.BoundingRadius = 6;
    Meta.MaterialSlots = {{"Cloth", Mat}};
    Meta.Lods = {{0, 3, 3, 0, 1, {{0, 3, 0}}}};
    FSkinnedMeshLodPayload Lod;
    Lod.Vertices.resize(3);
    Lod.Vertices[0].Position[0] = 2;
    Lod.Vertices[0].BoneIndices[0] = 2;
    Lod.Vertices[2].Position[2] = 1;
    Lod.Indices = {0, 1, 2};
    const GPUDriven::FMeshSource Mesh{MeshId, 0, &Meta, {}, {&Lod, 1}};
    auto Backend = GPUDriven::CreateBackend();
    std::string Error;
    const auto Scene = Backend->Build({First->Snapshot(), {&Mesh, 1}, {}, First->PoseSources(), {}, {&Mat, 1}}, Error);
    if (!Scene) std::fprintf(stderr, "IK geometry: %s\n", Error.c_str());
    CHECK(Scene && Scene->Batches.size() == 1 && Scene->Batches[0].Bones == Pose->Skin);
    const auto& M = Scene->Batches[0].Bones[2];
    const FVec3 Hand{2 * M[0] + M[12], 2 * M[1] + M[13], 2 * M[2] + M[14]};
    CHECK(Near(Hand, Point(Pose->Model[2])) && Near(Hand, Goal.Goal.Target));
    return true;
}
#endif

class FIKTests final : public FEngineBase
{
    int OnRun() override
    {
        if (!TwoBone() || !Chains() || !World<D2>() || !World<D25>() || !World<D3>() || !WrongWorld()
            || !TaskAndFailure(TaskSystem()) || !Workload()) return 1;
#if defined(MAHO_TEST_IK_GRAPHICS)
        if (!Geometry(false) || !Geometry(true)) return 1;
#endif
        return 0;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FIKTests)
#endif
