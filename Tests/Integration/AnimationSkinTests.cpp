// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <RenderFeature/AnimationSkin.h>
#include <Runtime/EngineBase.h>
#include <SceneComponent/SceneComponents.h>

#if defined(MAHO_TEST_SKIN_GRAPHICS)
#include <RenderFeature/AnimationSkinGPUDriven.h>
#elif __has_include(<GPUDriven/Backend.h>) || __has_include(<RenderFramework/RenderFramework.h>)
#error The standalone skin bridge must not depend on Graphics
#endif

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <type_traits>
#include <variant>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
constexpr auto D3 = ESpaceDimType::Space3D;
constexpr FAssetGuid Mesh{3, 1}, Skeleton{4, 2}, Walk{5, 1}, Jump{5, 2}, ForeignId{6, 1};
using FRender = TRenderFeature<D3>;
using FWorld = TGameplayFramework<D3>;
using FPalette = std::shared_ptr<const FSkinPalette>;
static_assert(std::is_const_v<decltype(FSkeletalMeshProxy::Palette)::element_type>);
static_assert(std::is_trivially_copyable_v<FSkeletalMeshComponent>);

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::fprintf(stderr, "AnimationSkin line %d: %s\n", __LINE__, #__VA_ARGS__); return false; \
} } while (false)

bool Near(float A, float B) { return std::abs(A - B) < 1.e-5f; }

FSkeletalMeshComponent Skin()
{
    FSkeletalMeshComponent C;
    C.Mesh = Mesh;
    C.AnimationSkeleton = Skeleton;
    return C;
}

const FSkeletalMeshProxy* Find(const FRenderSceneSnapshot& Scene, FEntity Entity)
{
    for (std::size_t I = 0; Scene && I < Scene->Size(); ++I)
    {
        const auto& P = (*Scene)[I];
        if (P.Object == Entity.Pack() && P.Key().Kind == ERenderProxyKind::SkeletalMesh)
        {
            return std::get_if<FSkeletalMeshProxy>(&P.Payload);
        }
    }
    return nullptr;
}

FPalette Palette(const FRenderSceneSnapshot& Scene, FEntity Entity)
{
    const auto* P = Find(Scene, Entity);
    return P ? P->Palette : nullptr;
}

// Bind root X=2, child X=3. At t=0.5 the root rotates +90 degrees and
// translates to X=4. The child's additional Y=1 is in this rotated space.
bool Register(FAnimationFeature& Animation)
{
    FSkeletonAssetData Rig;
    Rig.Bones.resize(2);
    auto& Root = Rig.Bones[0];
    auto& Child = Rig.Bones[1];
    Root.Name = "Root";
    Root.LocalRestPos[0] = 2;
    Root.InverseBindMat[12] = -2;
    Child.Name = "Hand";
    Child.ParentIndex = 0;
    Child.LocalRestPos[0] = 1;
    Child.InverseBindMat[12] = -3;
    FAnimationChannelData Track[2];
    Track[0].BoneIndex = 0;
    Track[0].PositionKeys = {{0, {2, 0, 0}}, {1, {6, 0, 0}}};
    Track[0].RotationKeys = {{0, {0, 0, 0, 1}}, {.5f, {0, 0, 1, 1}}};
    Track[1].BoneIndex = 1;
    Track[1].PositionKeys = {{0, {1, 0, 0}}, {1, {1, 2, 0}}};
    std::vector<std::byte> Buffer;
    SerializeSkeletonData(Rig, Buffer);
    FSkeletonAssetData Copy;
    CHECK(DeserializeSkeletonData(Buffer, Copy));
    FAnimClipDesc Desc{1, Copy.Bones, Track, {}, EAnimInterpolation::Linear, Skeleton};
    auto& Joint = Copy.Bones[1];
    Joint.InverseBindMat[0] = 0;
    CHECK(!Animation.RegisterClip(Walk, Desc));
    Joint.InverseBindMat[0] = 1;
    Joint.InverseBindMat[7] = .5f;
    CHECK(!Animation.RegisterClip(Walk, Desc));
    Joint.InverseBindMat[7] = 0;
    Joint.InverseBindMat[12] = std::numeric_limits<float>::quiet_NaN();
    CHECK(!Animation.RegisterClip(Walk, Desc));
    Joint.InverseBindMat[12] = -3;
    Track[1].BoneIndex = 2;
    CHECK(!Animation.RegisterClip(Walk, Desc)); // backend rejects after the table was prepared
    Track[1].BoneIndex = 1;
    CHECK(Animation.RegisterClip(Walk, Desc) && !Animation.RegisterClip(Walk, Desc));
    Joint.ParentIndex = -1;
    CHECK(!Animation.RegisterClip(Jump, Desc));
    Joint.ParentIndex = 0;
    Joint.Name = "Other";
    CHECK(!Animation.RegisterClip(Jump, Desc));
    Joint.Name = "Hand";
    Joint.InverseBindMat[12] = -1;
    CHECK(!Animation.RegisterClip(Jump, Desc));
    Joint.InverseBindMat[12] = -3;
    Track[0].PositionKeys = {{0, {8, 0, 0}}, {1, {8, 0, 0}}};
    Track[0].RotationKeys.clear();
    Track[1].PositionKeys.clear();
    CHECK(Animation.RegisterClip(Jump, Desc));
    Desc.SkeletonGuid = ForeignId;
    CHECK(Animation.RegisterClip(ForeignId, Desc));
    return true;
}

#if defined(MAHO_TEST_SKIN_GRAPHICS)
bool CheckBackend(const FRenderSceneSnapshot& Scene, bool WithBindPose = false)
{
    const FAnimationSkinSources Sources(Scene);
    CHECK(Sources.Poses().size() == (WithBindPose ? 1 : 2) && Sources.Snapshot() == Scene);
    std::size_t Index = 0;
    for (std::size_t I = 0; I < Scene->Size(); ++I)
    {
        const auto& S = std::get<FSkeletalMeshProxy>((*Scene)[I].Payload);
        if (!S.Palette) { CHECK(WithBindPose && !S.Pose.IsValid() && !S.PoseRevision); continue; }
        const auto& P = Sources.Poses()[Index++];
        CHECK(P.Pose == S.Pose && P.Revision == S.PoseRevision && P.Skeleton == Skeleton);
        CHECK(P.Bones.size() == 2 && P.Bones.data() == S.Palette->Bones.data());
    }
    const FAssetGuid Material{7, 1};
    FMeshAssetMeta Meta;
    Meta.bIsSkinned = true;
    Meta.SkeletonGuid = Skeleton;
    for (int I = 0; I < 3; ++I) { Meta.BoundsMin[I] = -1; Meta.BoundsMax[I] = 1; }
    Meta.BoundingRadius = 2;
    Meta.MaterialSlots = {{"Base", Material}};
    Meta.Lods = {{0, 3, 3, 0, 1, {{0, 3, 0}}}};
    FSkinnedMeshLodPayload Lod;
    Lod.Vertices.resize(3);
    Lod.Vertices[1].Position[0] = 1;
    Lod.Vertices[2].Position[2] = 1;
    Lod.Vertices[2].BoneIndices[0] = 1;
    Lod.Indices = {0, 2, 1};
    const GPUDriven::FMeshSource Geometry{Mesh, 0, &Meta, {}, {&Lod, 1}};
    GPUDriven::FSceneInput Input{Sources.Snapshot(), {&Geometry, 1}, {}, Sources.Poses(), {}, {&Material, 1}};
    auto Backend = GPUDriven::CreateBackend();
    std::string Error;
    const auto Built = Backend->Build(Input, Error);
    if (!Built) { std::fprintf(stderr, "GPUDriven: %s\n", Error.c_str()); }
    CHECK(Built && Built->Batches.size() == 2 && Built->Identities.size() == 2);
    for (const auto& Id : Built->Identities)
    {
        const auto& SkinMesh = std::get<FSkeletalMeshProxy>((*Scene)[Id.Proxy].Payload);
        const auto& Matrices = Built->Batches[Id.Batch].Bones;
        if (SkinMesh.Palette) { CHECK(Matrices == SkinMesh.Palette->Bones); }
        else
        {
            CHECK(Matrices.size() == 2);
            for (const auto& M : Matrices)
            {
                for (unsigned I = 0; I < 16; ++I) { CHECK(M[I] == (I % 5 == 0 ? 1.f : 0.f)); }
            }
        }
    }
    if (WithBindPose) { return true; }
    Meta.SkeletonGuid = ForeignId;
    CHECK(!Backend->Build(Input, Error));
    Meta.SkeletonGuid = Skeleton;
    auto First = Sources.Poses()[0];
    First.Bones = First.Bones.first(1);
    const std::array Short{First, Sources.Poses()[1]};
    Input.Poses = Short;
    CHECK(!Backend->Build(Input, Error));
    return true;
}
#endif

bool Exercise()
{
    FAnimationFeature Animation;
    FRender Render(MakeAnimationSkin(Animation));
    FWorld Game;
    CHECK(Game.AttachExternalFeature(&Render));
    CHECK(!Game.Initialize()); // absent producer
    CHECK(Game.AttachExternalFeature(&Render) && Game.AttachExternalFeature(&Animation) && Game.Initialize());
    CHECK(!Game.DetachExternalFeature(&Animation));
    CHECK(Register(Animation));
    auto& Reg = Game.GetRegistry();
    FWorldTransform3DComponent World{};
    World.RelativePosition.X = 50;
    FSceneBoundsComponent Bounds{};
    Bounds.RelativeWorldAabb = FAabb3::FromCenterExtent(World.RelativePosition, {20, 20, 20});
    FAnimationComponent A{Walk}, B{Walk};
    B.bPaused = true;
    const auto Actor = Reg.CreateEntityInPartition(1, World, Bounds, Skin(), A);
    const auto Rest = Reg.CreateEntityInPartition(2, World, Bounds, Skin(), B);
    CHECK(Actor.IsValid() && Rest.IsValid());
    CHECK(!Animation.GetSkinSample(Reg, Actor, Skeleton).Instance.IsValid());
    FGameplayFrameParams Frame{};
    const auto Step = [&](double Dt)
    {
        Frame.DeltaTime = Dt;
        ++Frame.FrameNumber;
        return Game.Tick(Frame) == EGameplayTickResult::Success;
    };
    CHECK(Step(.5) && Render.GetStats().LastNewPalettes == 2);
    const auto First = Render.Snapshot();
    CHECK(First && First->Size() == 2);
    const auto Moving = Palette(First, Actor), Still = Palette(First, Rest);
    CHECK(Moving && Still && Moving->Pose != Still->Pose && Moving->Revision && Still->Revision);
    CHECK(Moving->Bones.size() == 2 && Moving->Skeleton == Skeleton && Still->Bones.size() == 2);
    CHECK(Moving->Revision == Reg.GetComponentConst<FAnimationComponent>(Actor)->PoseRevision);
    CHECK(!Reg.GetComponentConst<FSkeletalMeshComponent>(Actor)->Pose.IsValid());
    CHECK(Find(First, Actor)->Pose == Moving->Pose && Find(First, Actor)->PoseRevision == Moving->Revision);
    for (const auto& Matrix : Still->Bones)
    {
        for (unsigned I = 0; I < 16; ++I) { CHECK(Near(Matrix[I], I % 5 == 0 ? 1.f : 0.f)); }
    }
    CHECK(Near(Moving->Bones[0][12], 4) && Near(Moving->Bones[0][13], -2));
    CHECK(Near(Moving->Bones[1][12], 3) && Near(Moving->Bones[1][13], -2));
    CHECK(Near(Moving->Bones[1][0], 0) && Near(Moving->Bones[1][1], 1));
    CHECK(!Animation.GetSkinSample(Reg, Actor, ForeignId).Instance.IsValid());

    // The animation column alone has changed. Retain a second instance, the old
    // page, and its palette while animating this one.
    CHECK(Step(.25) && Render.GetStats().LastNewPalettes == 1);
    const auto Second = Render.Snapshot();
    const auto Later = Palette(Second, Actor);
    CHECK(Later && Later->Pose == Moving->Pose && Later->Revision > Moving->Revision);
    CHECK(Palette(Second, Rest) == Still && Near(Later->Bones[0][12], 5));
    CHECK(Second->ChangesSince(First) && Second->ChangesSince(First)->size() == 1);
    CHECK(Step(0) && Render.Snapshot() == Second && !Render.GetStats().LastNewPalettes);

    auto* C = Reg.GetComponent<FAnimationComponent>(Actor);
    C->Clip = Jump;
    C->BlendSeconds = .5;
    C->Rate = 0;
    CHECK(!Animation.GetSkinSample(Reg, Actor, Skeleton).Instance.IsValid());
    CHECK(Step(.25));
    const auto Blend = Palette(Render.Snapshot(), Actor);
    CHECK(Blend && Blend->Pose == Moving->Pose && Blend->Revision > Later->Revision);
    CHECK(Reg.GetComponentConst<FAnimationComponent>(Actor)->BlendAlpha == .5f);
    CHECK(!Near(Blend->Bones[0][12], 6));
    CHECK(Step(.25));
    const auto End = Palette(Render.Snapshot(), Actor);
    CHECK(End && End->Revision > Blend->Revision && Near(End->Bones[1][12], 6));
    CHECK(Step(.25) && Palette(Render.Snapshot(), Actor) == End);
    C = Reg.GetComponent<FAnimationComponent>(Actor);
    C->Rate = 1;
    CHECK(Step(.125) && Palette(Render.Snapshot(), Actor) == End); // advancing constant track
    CHECK(Render.GetStats().LastNewPalettes == 0);
    Reg.GetComponent<FWorldTransform3DComponent>(Actor)->RelativePosition.X += 1;
    CHECK(Step(0) && Palette(Render.Snapshot(), Actor) == End);
    CHECK(Reg.RemoveComponent<FAnimationComponent>(Actor) && Step(0));
    CHECK(Find(Render.Snapshot(), Actor) && !Find(Render.Snapshot(), Actor)->Pose.IsValid()
        && !Palette(Render.Snapshot(), Actor) && Animation.UnregisterClip(Jump));
#if defined(MAHO_TEST_SKIN_GRAPHICS)
    CHECK(CheckBackend(Render.Snapshot(), true));
#endif
    CHECK(Reg.AddComponent(Actor, A) && Step(.5));
    const auto NewInstance = Palette(Render.Snapshot(), Actor);
    CHECK(NewInstance && NewInstance->Pose != Moving->Pose && NewInstance->Bones == Moving->Bones);
    Reg.SetPartitionGroupActive(1, false);
    CHECK(Step(.1) && !Find(Render.Snapshot(), Actor) && Palette(Render.Snapshot(), Rest) == Still);
    Reg.SetPartitionGroupActive(1, true);
    CHECK(Step(.5));
    const auto Recreated = Palette(Render.Snapshot(), Actor);
    CHECK(Recreated && Recreated->Pose != NewInstance->Pose && Recreated->Bones == Moving->Bones);
    CHECK(Reg.RemoveComponent<FSkeletalMeshComponent>(Actor) && Step(.125));
    CHECK(!Find(Render.Snapshot(), Actor) && !Render.GetStats().LastNewPalettes);
    auto External = Skin();
    External.AnimationSkeleton = {};
    External.Pose = ForeignId;
    External.PoseRevision = 17;
    CHECK(Reg.AddComponent(Actor, External) && Step(0));
    const auto* Manual = Find(Render.Snapshot(), Actor);
    CHECK(Manual && Manual->Pose == ForeignId && Manual->PoseRevision == 17 && !Manual->Palette);
    CHECK(Reg.DestroyEntity(Actor) && Reg.DestroyEntity(Rest) && Step(.1));
    CHECK(!Render.Snapshot()->Size() && Animation.UnregisterClip(Walk) && Animation.UnregisterClip(ForeignId));
    CHECK(Game.DetachExternalFeature(&Render) && Game.DetachExternalFeature(&Animation));
    Game.Shutdown();
    CHECK(!Render.Snapshot() && Palette(First, Actor) == Moving && Near(Moving->Bones[1][12], 3));
#if defined(MAHO_TEST_SKIN_GRAPHICS)
    CHECK(CheckBackend(First) && CheckBackend(Second));
#endif
    return true;
}

bool Retry()
{
    // Direct drivers can repair and retry a rejected batch. Framework tick
    // failures latch until shutdown, as checked separately below.
    FWorld Owner, Foreign;
    CHECK(Owner.Initialize() && Foreign.Initialize());
    auto& Reg = Owner.GetRegistry();
    FAnimationFeature Animation;
    FRender Render(MakeAnimationSkin(Animation));
    FGameplayContext Context{};
    Context.Registry = &Reg;
    Context.Services = &GetServiceRegistry();
    CHECK(Animation.OnAttach(Context) && Render.OnAttach(Context) && Register(Animation));
    FSimulationClock Clock{};
    const auto Tick = [&](IGameplayFeature& Feature)
    {
        FGameplayTickContext Step{};
        static_cast<FGameplayContext&>(Step) = Context;
        Step.Clock = &Clock;
        Feature.OnTick(Step);
        return !Step.HasFailed();
    };
    const auto Actor = Reg.CreateEntity(FWorldTransform3DComponent{}, Skin(), FAnimationComponent{Walk});
    CHECK(Actor.IsValid() && Tick(Animation) && Tick(Render));
    const auto Before = Render.Snapshot();
    CHECK(Palette(Before, Actor));
    CHECK(!Animation.GetSkinSample(Foreign.GetRegistry(), Actor, Skeleton).Instance.IsValid());
    Reg.GetComponent<FAnimationComponent>(Actor)->StartSeconds = .5;
    CHECK(!Tick(Render) && Render.Snapshot() == Before); // ECS edit after sampling
    CHECK(Tick(Animation));
    Reg.GetComponent<FSkeletalMeshComponent>(Actor)->AnimationSkeleton = ForeignId;
    CHECK(!Tick(Render) && Render.Snapshot() == Before);
    Reg.GetComponent<FSkeletalMeshComponent>(Actor)->AnimationSkeleton = Skeleton;
    Reg.GetComponent<FSkeletalMeshComponent>(Actor)->Pose = ForeignId;
    CHECK(!Tick(Render) && Render.Snapshot() == Before);
    Reg.GetComponent<FSkeletalMeshComponent>(Actor)->Pose = {};
    const auto Broken = Reg.CreateEntity(FWorldTransform3DComponent{}, FStaticMeshComponent{});
    CHECK(Broken.IsValid() && !Tick(Render) && !Tick(Render) && Render.Snapshot() == Before);
    CHECK(Reg.DestroyEntity(Broken) && Tick(Render) && Render.GetStats().LastNewPalettes == 1);
    const auto After = Render.Snapshot();
    CHECK(After != Before && Palette(After, Actor) && Near(Palette(After, Actor)->Bones[1][12], 3));
    CHECK(Near(Palette(Before, Actor)->Bones[1][12], 0));
    CHECK(Tick(Render) && Render.Snapshot() == After && !Render.GetStats().LastVisitedEntities);
    Reg.GetComponent<FAnimationComponent>(Actor)->Clip = ForeignId;
    CHECK(!Tick(Animation) && !Animation.GetSkinSample(Reg, Actor, Skeleton).Instance.IsValid());
    CHECK(!Tick(Render) && Render.Snapshot() == After);
    Render.OnDetach(Context);
    Animation.OnDetach(Context);
    return true;
}

bool FailedFrame()
{
    FWorld Game;
    auto* Animation = Game.AddFeature<FAnimationFeature>();
    CHECK(Animation);
    auto* Render = Game.AddFeature<FRender>(MakeAnimationSkin(*Animation));
    CHECK(Render && Game.Initialize());
    auto& Reg = Game.GetRegistry();
    FSkeletonBoneDesc Root;
    FAnimationChannelData Channel;
    Channel.BoneIndex = 0;
    Channel.ScaleKeys = {{0, {1, 1, 1}}, {.5f, {0, 1, 1}}};
    CHECK(Animation->RegisterClip(Walk, {1, {&Root, 1}, {&Channel, 1}, {},
        EAnimInterpolation::Step, Skeleton}));
    const auto Actor = Reg.CreateEntity(FWorldTransform3DComponent{}, Skin(), FAnimationComponent{Walk});
    CHECK(Actor.IsValid() && Game.Tick({}) == EGameplayTickResult::Success);
    const auto Before = Render->Snapshot();
    CHECK(Palette(Before, Actor));
    FGameplayFrameParams Frame{};
    Frame.DeltaTime = .25;
    CHECK(Game.Tick(Frame) == EGameplayTickResult::Success && Render->Snapshot() == Before);
    CHECK(!Render->GetStats().LastNewPalettes); // step holds, clock changes
    CHECK(Game.Tick(Frame) == EGameplayTickResult::FeatureFailed);
    CHECK(Game.GetFailedFeatureName() == "Render" && Render->Snapshot() == Before);
    CHECK(Palette(Before, Actor)->Bones[0][0] == 1);
    return true;
}

bool Rebind()
{
    FAnimationFeature Animation;
    FRender Render(MakeAnimationSkin(Animation));
    FWorld Game;
    const auto Attach = [&]
    {
        return Game.AttachExternalFeature(&Animation) && Game.AttachExternalFeature(&Render) && Game.Initialize();
    };
    CHECK(Attach());
    FSkeletonBoneDesc Root;
    Root.Name = "Root";
    const FAnimClipDesc Clip{1, {&Root, 1}, {}, {}, EAnimInterpolation::Linear, Skeleton};
    CHECK(Animation.RegisterClip(Walk, Clip));
    const auto Entity = Game.GetRegistry().CreateEntity(FWorldTransform3DComponent{}, Skin(), FAnimationComponent{Walk});
    CHECK(Entity.IsValid() && Game.Tick({}) == EGameplayTickResult::Success);
    const auto First = Render.Snapshot();
    const auto Original = Palette(First, Entity);
    CHECK(Original && Original->Bones[0][12] == 0);
    Root.InverseBindMat[12] = -4;
    CHECK(!Animation.RegisterClip(Jump, Clip));
    auto& Reg = Game.GetRegistry();
    CHECK(Reg.RemoveComponent<FAnimationComponent>(Entity) && Game.Tick({}) == EGameplayTickResult::Success);
    CHECK(Animation.UnregisterClip(Walk) && Animation.RegisterClip(Walk, Clip));
    CHECK(Reg.AddComponent(Entity, FAnimationComponent{Walk}) && Game.Tick({}) == EGameplayTickResult::Success);
    const auto Replacement = Palette(Render.Snapshot(), Entity);
    CHECK(Replacement && Replacement->Pose != Original->Pose && Replacement->Bones[0][12] == -4);
    Game.Shutdown();
    Root.InverseBindMat[12] = -8;
    CHECK(Attach() && Animation.RegisterClip(Walk, Clip));
    const auto Fresh = Game.GetRegistry().CreateEntity(FWorldTransform3DComponent{}, Skin(), FAnimationComponent{Walk});
    CHECK(Fresh.IsValid() && Game.Tick({}) == EGameplayTickResult::Success);
    const auto Replay = Palette(Render.Snapshot(), Fresh);
    CHECK(Replay && Replay->Revision == Original->Revision && Replay->Pose != Original->Pose);
    CHECK(Replay->Bones[0][12] == -8 && Replacement->Bones[0][12] == -4 && Original->Bones[0][12] == 0);
    CHECK(!FRenderScenePacket::SameScene(First, Render.Snapshot()));
    return true;
}

bool Benchmark()
{
    constexpr std::size_t Count = 1024, BoneCount = 32, Frames = 24;
    FWorld Game;
    auto* Animation = Game.AddFeature<FAnimationFeature>();
    CHECK(Animation);
    auto* Render = Game.AddFeature<FRender>(MakeAnimationSkin(*Animation));
    CHECK(Render && Game.Initialize());
    std::array<FSkeletonBoneDesc, BoneCount> Bones;
    std::array<FAnimationChannelData, BoneCount> Tracks;
    for (std::size_t I = 0; I < BoneCount; ++I)
    {
        Bones[I].ParentIndex = static_cast<int>(I) - 1;
        Tracks[I].BoneIndex = static_cast<int>(I);
        Tracks[I].PositionKeys = {{0, {0, 0, 0}}, {1, {1, 0, 0}}};
    }
    CHECK(Animation->RegisterClip(Walk, {1, Bones, Tracks, {}, EAnimInterpolation::Linear, Skeleton}));
    auto& Reg = Game.GetRegistry();
    FEntity Focus{};
    for (std::size_t I = 0; I < Count; ++I)
    {
        Focus = Reg.CreateEntity(FWorldTransform3DComponent{}, Skin(), FAnimationComponent{Walk});
        CHECK(Focus.IsValid());
    }
    FGameplayFrameParams Step{};
    Step.DeltaTime = 1. / 60.;
    auto Tick = [&] { ++Step.FrameNumber; return Game.Tick(Step) == EGameplayTickResult::Success; };
    CHECK(Tick() && Render->GetStats().LastNewPalettes == Count);
    const auto Measure = [&](std::size_t Active)
    {
        const auto Start = std::chrono::steady_clock::now();
        for (std::size_t I = 0; I < Frames; ++I)
        {
            CHECK(Tick());
            const auto Stats = Animation->GetLastSyncStats();
            CHECK(Stats.Evaluated == Active && Stats.Readbacks == Active && Stats.WrittenRows == Active);
            CHECK(Render->GetStats().LastNewPalettes == Active);
            if (!Active) { CHECK(!Stats.InputRows && !Render->GetStats().LastVisitedEntities); }
            if (Active == 1) { CHECK(Render->GetStats().LastVisitedEntities < Count); }
        }
        const auto Duration = std::chrono::steady_clock::now() - Start;
        std::printf("AnimationSkin: %zu x %zu bones, %zu active, %.4f ms/tick over %zu frames\n",
            Count, BoneCount, Active, std::chrono::duration<double, std::milli>(Duration).count() / Frames, Frames);
        return true;
    };
    CHECK(Measure(Count));
    Reg.Query().ForEach([](FAnimationComponent& C) { C.bPaused = true; });
    CHECK(Tick() && !Render->GetStats().LastNewPalettes);
    const auto Frozen = Render->Snapshot();
    CHECK(Measure(0) && Frozen == Render->Snapshot());
    Reg.GetComponent<FAnimationComponent>(Focus)->bPaused = false;
    CHECK(Tick() && Measure(1));
    CHECK(Palette(Frozen, Focus)->Revision < Palette(Render->Snapshot(), Focus)->Revision);
    return true;
}

class FAnimationSkinTests final : public FEngineBase
{
    int OnRun() override
    {
        return Exercise() && Retry() && FailedFrame() && Rebind() && Benchmark() ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FAnimationSkinTests)
