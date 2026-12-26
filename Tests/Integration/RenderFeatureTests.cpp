// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <RenderComponent/RenderComponents.h>
#include <RenderFeature/RenderFeature.h>
#include <RenderScene/RenderSceneTypes.h>
#include <Runtime/EngineBase.h>
#include <SceneFeature/SceneFeature.h>

#include <cmath>
#include <cstdio>
#include <limits>
#include <variant>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
constexpr auto D2 = ESpaceDimType::Space2D;
constexpr auto D25 = ESpaceDimType::Space2_5D;
constexpr auto D3 = ESpaceDimType::Space3D;
using EResult = EGameplayTickResult;
using EKind = ERenderProxyKind;

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::fprintf(stderr, "RenderFeatureTests line %d: %s\n", __LINE__, #__VA_ARGS__); return false; \
} } while (false)

FSpriteComponent Sprite(std::uint32_t Frame = 0)
{
    FSpriteComponent Value{};
    Value.Proxy.Texture = {7, 8};
    Value.Proxy.Frame = Frame;
    return Value;
}

const FRenderProxy* Find(const FRenderSceneSnapshot& Snapshot, FEntity Entity, EKind Kind)
{
    if (!Snapshot) { return nullptr; }
    for (std::size_t I = 0; I < Snapshot->Size(); ++I)
    {
        const auto& Item = (*Snapshot)[I];
        if (Item.Object == Entity.Pack() && Item.Key().Kind == Kind) { return &Item; }
    }
    return nullptr;
}

template <ESpaceDimType Dim>
bool Hierarchy()
{
    TGameplayFramework<Dim> Game;
    // Reversed registration exercises the execution order of the two features.
    auto* Render = Game.template AddFeature<TRenderFeature<Dim>>();
    auto* Scene = Game.template AddFeature<TSceneFeature<Dim>>();
    CHECK(Render && Scene && Game.Initialize() && !Render->Snapshot());
    auto& Registry = Game.GetRegistry();
    typename TSpaceTraits<Dim>::FTransform RootPose{}, ChildPose{};
    constexpr float Angle = KPi * 0.5f;
    if constexpr (Dim == D2)
    {
        RootPose = {{10, 20}, Angle, {2, 1}};
        ChildPose.Position = {5, 0};
    }
    else if constexpr (Dim == D25)
    {
        RootPose = {{10, 20}, 3, Angle, {2, 1, 3}, 4};
        ChildPose = {{5, 0}, 1, 0, {1, 1, 1}, 2};
    }
    else
    {
        RootPose = {{10, 20, 3}, FQuat::FromAxisAngle({0, 0, 1}, Angle), {2, 1, 3}};
        ChildPose.Position = {5, 0, 1};
    }
    const auto Parent = Scene->SpawnNode({}, RootPose);
    const auto Child = Scene->SpawnNode({}, ChildPose);
    CHECK(Parent.IsValid() && Child.IsValid() && Scene->SetParent(Child, Parent));
    CHECK(Registry.AddComponent(Child, Sprite(2)) && Registry.AddComponent(Child, FLightComponent{}));
    FGameplayFrameParams Step{};
    const auto Tick = [&] { ++Step.FrameNumber; return Game.Tick(Step) == EResult::Success; };
    CHECK(Tick());
    const auto First = Render->Snapshot();
    CHECK(First && First->Size() == 2 && First->Dimension == Dim);
    const auto* Bounds = Registry.template GetComponentConst<FSceneBoundsComponent>(Child);
    CHECK(Bounds);
    for (const auto Kind : {EKind::Sprite, EKind::Light})
    {
        const auto* Item = Find(First, Child, Kind);
        CHECK(Item && Item->RelativeWorldAabb == Bounds->RelativeWorldAabb);
        CHECK(std::abs(Item->RelativePosition.X - 10) < 0.001f && std::abs(Item->RelativePosition.Y - 30) < 0.001f);
        CHECK(Item->RelativePosition.Z == (Dim == D2 ? 0 : 6));
        CHECK(Item->Scale == FVec3{2, 1, Dim == D2 ? 1.0f : 3.0f});
        CHECK(std::abs(Item->Rotation.Z - std::sin(Angle / 2)) < 0.001f);
        CHECK(Item->SortingLayer == (Dim == D25 ? 6 : 0));
    }
    CHECK(Tick() && Render->Snapshot() == First && Render->GetStats().LastVisitedEntities == 0);
    CHECK(Registry.AddComponent(Child, FRenderSortComponent{-3, 17}) && Tick());
    const auto Sorted = Render->Snapshot();
    CHECK(Sorted && Sorted->Revision > First->Revision && Sorted->Size() == 2);
    CHECK((*Sorted)[0].SortingLayer == -3 && (*Sorted)[1].OrderInLayer == 17);
    Registry.template GetComponent<FRenderSortComponent>(Child)->OrderInLayer = -9;
    CHECK(Tick() && (*Render->Snapshot())[0].OrderInLayer == -9 && (*Sorted)[0].OrderInLayer == 17);
    CHECK(Registry.template RemoveComponent<FRenderSortComponent>(Child) && Tick());
    CHECK((*Render->Snapshot())[0].SortingLayer == (Dim == D25 ? 6 : 0));
    auto* Local = Registry.template GetComponent<TLocalTransformComponent<Dim>>(Parent);
    CHECK(Local);
    if constexpr (Dim == D25) { Local->Value.PlanarPosition.X += 7; }
    else { Local->Value.Position.X += 7; }
    CHECK(Tick() && std::abs((*Render->Snapshot())[1].RelativePosition.X - 17) < 0.001f);
    CHECK(Scene->DestroyNode(Parent) && Tick() && (*Render->Snapshot())[0].RelativePosition.X == 5);
    CHECK(Scene->DestroyNode(Child) && Tick() && Render->Snapshot()->Size() == 0);
    Game.Shutdown();
    CHECK(std::abs((*First)[0].RelativePosition.Y - 30) < 0.001f && First->Size() == 2);
    return true;
}

bool Rebase()
{
    TGameplayFramework<D3> Game;
    FSceneFeatureDesc Desc{};
    Desc.OriginPolicy = ELwcPolicyType::TileRebase;
    Desc.LwcRebaseThreshold = 512;
    auto* Scene = Game.AddFeature<TSceneFeature<D3>>(Desc);
    auto* Render = Game.AddFeature<TRenderFeature<D3>>();
    CHECK(Scene && Render && Game.Initialize());
    constexpr double Offset = 1073741824.0;
    FTransform3D Pose{};
    Pose.Position = {Offset + 0.125, 4, -Offset - 0.25};
    const auto Object = Scene->SpawnNode({}, Pose);
    CHECK(Object.IsValid() && Game.GetRegistry().AddComponent(Object, FCameraComponent{}));
    FGameplayFrameParams Step{};
    Step.FocusWorldPos = {Offset, 0, -Offset};
    CHECK(Game.Tick(Step) == EResult::Success);
    const auto First = Render->Snapshot();
    CHECK(First && First->Size() == 1 && First->Origin == Step.FocusWorldPos);
    CHECK((*First)[0].RelativePosition == FVec3{0.125f, 4, -0.25f});
    Step.FocusWorldPos.X += 1024;
    ++Step.FrameNumber;
    CHECK(Game.Tick(Step) == EResult::Success);
    const auto Next = Render->Snapshot();
    CHECK(Next && Next->Size() == 1 && Next->Origin == Step.FocusWorldPos);
    CHECK((*Next)[0].RelativePosition.X == -1023.875f && (*Next)[0].RelativeWorldAabb.Min.X == -1024.375f);
    CHECK((*First)[0].RelativePosition.X == 0.125f && First->Origin.X == Offset);
    return true;
}

bool ComponentsAndVisibility()
{
    TGameplayFramework<D3> Game;
    auto* Render = Game.AddFeature<TRenderFeature<D3>>();
    CHECK(Render && Game.Initialize());
    auto& Reg = Game.GetRegistry();
    FStaticMeshComponent Static{};
    Static.Proxy.Mesh = {10, 1};
    FSkeletalMeshComponent Skin{};
    Skin.Proxy.Mesh = {10, 2};
    FDecalComponent Decal{};
    Decal.Proxy.Material = {20, 1};
    const auto Entity = Reg.CreateEntityInPartition(4, Sprite(), Static, Skin, FLightComponent{}, FCameraComponent{}, Decal);
    FGameplayFrameParams Step{};
    const auto Tick = [&] { ++Step.FrameNumber; return Game.Tick(Step) == EResult::Success; };
    CHECK(Entity.IsValid() && Tick() && Render->Snapshot() && Render->Snapshot()->Size() == 0);
    FWorldTransform3DComponent World{};
    World.RelativePosition = {6, 2, 4};
    CHECK(Reg.AddComponent(Entity, World) && Tick());
    const auto Full = Render->Snapshot();
    CHECK(Full && Full->Size() == 6);
    for (const auto Kind : {EKind::Sprite, EKind::StaticMesh, EKind::SkeletalMesh, EKind::Light, EKind::Camera, EKind::Decal})
    {
        const auto* Item = Find(Full, Entity, Kind);
        CHECK(Item && Item->RelativeWorldAabb.Min == World.RelativePosition && Item->RelativeWorldAabb.Max == World.RelativePosition);
    }
    CHECK(std::get<FStaticMeshProxy>(Find(Full, Entity, EKind::StaticMesh)->Payload).Mesh == Static.Proxy.Mesh);
    CHECK(std::get<FSkeletalMeshProxy>(Find(Full, Entity, EKind::SkeletalMesh)->Payload).Mesh == Skin.Proxy.Mesh);
    CHECK(std::get<FDecalProxy>(Find(Full, Entity, EKind::Decal)->Payload).Material == Decal.Proxy.Material);

    // Exercise each change filter in isolation. Other columns must not mask a missed edit.
    const auto Change = [&]<class T>(EKind Kind, TRenderComponent<T> Value)
    {
        auto* Target = Reg.GetComponent<TRenderComponent<T>>(Entity);
        CHECK(Target);
        *Target = Value;
        CHECK(Tick() && Render->GetStats().LastVisitedEntities == 1);
        const auto Packet = Render->Snapshot();
        const auto* Item = Find(Packet, Entity, Kind);
        CHECK(Item && std::get<T>(Item->Payload) == Value.Proxy);
        return true;
    };
    Static.Proxy.Section = 6;
    Skin.Proxy.Pose = {30, 1};
    Skin.Proxy.PoseRevision = 25;
    FLightComponent Light{};
    Light.Proxy.Intensity = 5;
    FCameraComponent Camera{};
    Camera.Proxy.Projection = ECameraProjection::Perspective;
    Decal.Proxy.Opacity = 0.25f;
    CHECK(Change(EKind::StaticMesh, Static) && Change(EKind::SkeletalMesh, Skin));
    CHECK(Change(EKind::Light, Light) && Change(EKind::Camera, Camera) && Change(EKind::Decal, Decal));
    CHECK(std::get<FSkeletalMeshProxy>(Find(Full, Entity, EKind::SkeletalMesh)->Payload).PoseRevision == 0);
    FSceneBoundsComponent Bounds{};
    Bounds.RelativeWorldAabb = {{0, 0, 0}, {10, 10, 10}};
    CHECK(Reg.AddComponent(Entity, Bounds) && Tick() && (*Render->Snapshot())[0].RelativeWorldAabb == Bounds.RelativeWorldAabb);
    Reg.GetComponent<FSceneBoundsComponent>(Entity)->RelativeWorldAabb.Max.Z = 32;
    CHECK(Tick() && (*Render->Snapshot())[0].RelativeWorldAabb.Max.Z == 32);
    CHECK(Reg.RemoveComponent<FSceneBoundsComponent>(Entity) && Tick());
    CHECK((*Render->Snapshot())[0].RelativeWorldAabb.Max == World.RelativePosition);
    Reg.GetComponent<FSpriteComponent>(Entity)->VisibilityMask = 0;
    CHECK(Reg.RemoveComponent<FLightComponent>(Entity) && Tick() && Render->Snapshot()->Size() == 4);
    CHECK(!Find(Render->Snapshot(), Entity, EKind::Sprite) && !Find(Render->Snapshot(), Entity, EKind::Light));
    Reg.GetComponent<FSpriteComponent>(Entity)->VisibilityMask = 0x80000000u;
    CHECK(Tick() && Render->Snapshot()->Size() == 5);
    const auto* Visible = Find(Render->Snapshot(), Entity, EKind::Sprite);
    CHECK(Visible && Visible->VisibilityMask == 0x80000000u);
    CHECK(Reg.RemoveComponent<FSpriteComponent>(Entity) && Reg.AddComponent(Entity, Sprite(79)) && Tick());
    const auto* Replaced = Find(Render->Snapshot(), Entity, EKind::Sprite);
    CHECK(Replaced && std::get<FSpriteProxy>(Replaced->Payload).Frame == 79);
    CHECK(Reg.RemoveComponent<FWorldTransform3DComponent>(Entity) && Tick() && Render->Snapshot()->Size() == 0);
    CHECK(Reg.AddComponent(Entity, World) && Tick() && Render->Snapshot()->Size() == 5);
    Reg.SetPartitionGroupActive(4, false);
    CHECK(Tick() && Render->Snapshot()->Size() == 0);
    CHECK(Reg.AddComponent(Entity, FLightComponent{}) && Tick() && Render->Snapshot()->Size() == 0);
    Reg.SetPartitionGroupActive(4, true);
    CHECK(Tick() && Render->Snapshot()->Size() == 6);
    Reg.SetPartitionGroupActive(5, false);
    CHECK(Reg.SetEntityPartitionGroup(Entity, 5) && Tick() && Render->Snapshot()->Size() == 0);
    CHECK(Reg.SetEntityPartitionGroup(Entity, 4) && Tick() && Render->Snapshot()->Size() == 6);
    CHECK(Reg.DestroyPartitionGroup(4) == 1);
    const auto New = Reg.CreateEntity(World, Sprite(8));
    CHECK(New.IsValid() && New != Entity && Tick() && Render->Snapshot()->Size() == 1);
    CHECK(!Find(Render->Snapshot(), Entity, EKind::Sprite) && Find(Render->Snapshot(), New, EKind::Sprite));
    CHECK(Reg.RemoveComponent<FSpriteComponent>(New) && Tick() && Render->Snapshot()->Size() == 0);
    CHECK(Reg.AddComponent(New, Sprite(9)) && Tick() && Render->Snapshot()->Size() == 1);
    Reg.Clear();
    CHECK(Tick() && Render->Snapshot()->Size() == 0 && Full->Size() == 6);
    return true;
}

// The three groups have the same archetype. The last group matches two
// independent dirty columns, and its first row is deliberately hidden.
bool MixedDirtyChunks()
{
    TGameplayFramework<D2> Game;
    auto* Render = Game.AddFeature<TRenderFeature<D2>>();
    CHECK(Render && Game.Initialize());
    auto& Reg = Game.GetRegistry();
    FEntity Rows[3][4]{};
    for (unsigned Group = 0; Group < 3; ++Group)
    {
        for (unsigned J = 0; J < 4; ++J)
        {
            auto S = Sprite();
            if (Group == 2 && !J) { S.VisibilityMask = 0; }
            Rows[Group][J] = Reg.CreateEntityInPartition(Group + 1, FWorldTransform2DComponent{}, S);
            CHECK(Rows[Group][J].IsValid());
        }
    }
    CHECK(Game.Tick({}) == EResult::Success);
    CHECK(Render->Snapshot() && Render->Snapshot()->Size() == 11);
    Reg.GetComponent<FWorldTransform2DComponent>(Rows[0][2])->RelativePosition.X = 1;
    Reg.GetComponent<FSpriteComponent>(Rows[1][1])->Proxy.Frame = 2;
    Reg.GetComponent<FWorldTransform2DComponent>(Rows[2][3])->RelativePosition.X = 3;
    Reg.GetComponent<FSpriteComponent>(Rows[2][3])->Proxy.Frame = 4;
    CHECK(Game.Tick({.FrameNumber = 1}) == EResult::Success);
    const auto Packet = Render->Snapshot();
    CHECK(Packet && Packet->Size() == 11 && Render->GetStats().LastVisitedEntities == 12);
    CHECK(!Find(Packet, Rows[2][0], EKind::Sprite));
    const auto* A = Find(Packet, Rows[0][2], EKind::Sprite);
    const auto* B = Find(Packet, Rows[1][1], EKind::Sprite);
    const auto* C = Find(Packet, Rows[2][3], EKind::Sprite);
    CHECK(A && B && C && A->RelativePosition.X == 1 && C->RelativePosition.X == 3);
    CHECK(std::get<FSpriteProxy>(B->Payload).Frame == 2 && std::get<FSpriteProxy>(C->Payload).Frame == 4);
    return true;
}

bool WorldsAndRollback()
{
    TRenderFeature<D2> Render;
    TGameplayFramework<D2> A, B;
    CHECK(A.AttachExternalFeature(&Render) && A.Initialize({"A"}));
    CHECK(!A.AddFeature<TRenderFeature<D3>>() && !A.AddFeature<TRenderFeature<D2>>());
    const auto Object = A.GetRegistry().CreateEntity(FWorldTransform2DComponent{}, Sprite(11));
    CHECK(Object.IsValid() && A.Tick({}) == EResult::Success);
    const auto Saved = Render.Snapshot();
    CHECK(Saved && Saved->Size() == 1);
    CHECK(B.AttachExternalFeature(&Render) && !B.Initialize({"B"}) && B.GetFeatureCount() == 0);
    CHECK(Render.Snapshot() == Saved);
    auto* Other = B.AddFeature<TRenderFeature<D2>>();
    CHECK(Other && B.Initialize({"B"}));
    const auto Second = B.GetRegistry().CreateEntity(FWorldTransform2DComponent{}, Sprite(22));
    CHECK(Second.IsValid() && B.Tick({}) == EResult::Success);
    const auto OtherSnapshot = Other->Snapshot();
    CHECK(OtherSnapshot && OtherSnapshot->Size() == 1 && (*OtherSnapshot)[0].Object == Second.Pack());
    CHECK(std::get<FSpriteProxy>((*OtherSnapshot)[0].Payload).Frame == 22);
    CHECK(A.DetachExternalFeature(&Render) && !Render.Snapshot());
    CHECK(A.AttachExternalFeature(&Render) && A.Tick({}) == EResult::Success && Render.Snapshot()->Size() == 1);
    const auto Good = Render.Snapshot();
    CHECK(A.GetRegistry().AddComponent(Object, FSpriteComponent{}));
    CHECK(A.Tick({}) == EResult::FeatureFailed && A.GetFailedFeatureName() == Render.GetName());
    CHECK(Render.Snapshot() == Good && A.Tick({}) == EResult::FeatureFailed);
    A.Shutdown();
    CHECK(!Render.Snapshot() && A.AttachExternalFeature(&Render) && A.Initialize({"A"}));
    CHECK(A.Tick({}) == EResult::Success && Render.Snapshot()->Size() == 0);
    CHECK(B.Tick({}) == EResult::Success && Other->Snapshot() == OtherSnapshot);
    CHECK(std::get<FSpriteProxy>((*Saved)[0].Payload).Frame == 11);
    return true;
}

// The framework latches a failed tick. Exercise the feature directly to verify its
// transaction cursor never advances past work that failed to reach the backend.
bool RetryBatch()
{
    TGameplayFramework<D2> World;
    CHECK(World.Initialize());
    auto& Reg = World.GetRegistry();
    TRenderFeature<D2> Render;
    FGameplayContext Context{};
    Context.Dimension = D2;
    Context.Registry = &Reg;
    FServiceRegistry Empty;
    Context.Services = &Empty;
    CHECK(!Render.OnAttach(Context));
    Context.Services = &GetServiceRegistry();
    CHECK(Render.OnAttach(Context));
    struct FDetach
    {
        TRenderFeature<D2>& Feature;
        const FGameplayContext& Context;
        ~FDetach() { Feature.OnDetach(Context); }
    } Detach{Render, Context};
    const auto Tick = [&]
    {
        FGameplayTickContext Step{};
        static_cast<FGameplayContext&>(Step) = Context;
        Step.Clock = &World.GetClock();
        Render.OnTick(Step);
        return !Step.HasFailed();
    };
    const auto Gone = Reg.CreateEntityInPartition(1, FWorldTransform2DComponent{}, Sprite());
    const auto Edited = Reg.CreateEntityInPartition(2, FWorldTransform2DComponent{}, Sprite(1));
    CHECK(Gone.IsValid() && Edited.IsValid() && Tick());
    const auto Before = Render.Snapshot();
    CHECK(Before && Before->Size() == 2);
    CHECK(Reg.DestroyEntity(Gone) && Reg.AddComponent(Edited, Sprite(77)));
    const auto Bad = Reg.CreateEntityInPartition(3, FWorldTransform2DComponent{}, FSpriteComponent{});
    CHECK(Bad.IsValid() && !Tick() && Render.Snapshot() == Before);
    CHECK(!Tick() && Render.Snapshot() == Before);
    CHECK(Reg.AddComponent(Bad, Sprite(88)) && Tick());
    const auto After = Render.Snapshot();
    CHECK(After && After->Size() == 2 && After->Revision > Before->Revision);
    CHECK(!Find(After, Gone, EKind::Sprite) && Find(After, Bad, EKind::Sprite));
    const auto* Updated = Find(After, Edited, EKind::Sprite);
    CHECK(Updated && std::get<FSpriteProxy>(Updated->Payload).Frame == 77);

    // Converting an invalid angle must not silently turn the sprite upright.
    Reg.GetComponent<FWorldTransform2DComponent>(Edited)->Absolute.RotationRad =
        std::numeric_limits<float>::quiet_NaN();
    CHECK(!Tick() && Render.Snapshot() == After);
    Reg.GetComponent<FSpriteComponent>(Edited)->VisibilityMask = 0;
    CHECK(Tick() && Render.Snapshot()->Size() == 1);
    Reg.GetComponent<FSpriteComponent>(Edited)->VisibilityMask = 1;
    CHECK(!Tick() && Render.Snapshot()->Size() == 1);
    Reg.GetComponent<FWorldTransform2DComponent>(Edited)->Absolute.RotationRad = KPi;
    CHECK(Tick() && Render.Snapshot()->Size() == 2);
    const auto* Turned = Find(Render.Snapshot(), Edited, EKind::Sprite);
    CHECK(Turned && std::abs(Turned->Rotation.Z - 1) < 0.001f);
    return true;
}

class FWriters final : public IGameplayFeature
{
public:
    std::string_view GetName() const noexcept override { return "Writers"; }
    void OnTick(const FGameplayTickContext& Ctx) override
    {
        if (!Ctx.Tasks) { return; }
        auto& Reg = *Ctx.Registry;
        if (!Reg.Query().ScheduleParallel(*Ctx.Tasks, "World", [](FWorldTransform2DComponent& World)
            { World.RelativePosition.X += 3; }).IsValid()
            || !Reg.Query().ScheduleParallel(*Ctx.Tasks, "Sprites", [](FSpriteComponent& Item)
            { Item.Proxy.Frame += 12; }).IsValid()
            || !Reg.Query().ScheduleParallel(*Ctx.Tasks, "Order", [](FRenderSortComponent& Sort)
            { Sort.OrderInLayer += 5; }).IsValid())
        {
            Ctx.Fail();
        }
    }
};

bool ProducerTasks(FTaskSystem& Tasks)
{
    TGameplayFramework<D2> Game;
    auto* Render = Game.AddFeature<TRenderFeature<D2>>();
    CHECK(Render && Game.AddFeature<FWriters>() && Game.Initialize());
    auto& Reg = Game.GetRegistry();
    constexpr std::uint32_t Count = 4096;
    for (std::uint32_t I = 0; I < Count; ++I)
    {
        CHECK(Reg.CreateEntity(FWorldTransform2DComponent{}, Sprite(), FRenderSortComponent{}).IsValid());
    }
    CHECK(Game.Tick({}) == EResult::Success);
    const auto Before = Render->Snapshot();
    CHECK(Before && Before->Size() == Count);
    FGameplayFrameParams Step{};
    Step.Tasks = &Tasks;
    Step.bWaitTasksAtFrameEnd = false;
    Tasks.Advance(++Step.FrameNumber);
    CHECK(Game.Tick(Step) == EResult::Success);
    const auto Updated = Render->Snapshot();
    CHECK(Updated && Updated->Size() == Count && Updated->Revision > Before->Revision);
    for (std::size_t I = 0; I < Count; ++I)
    {
        const auto& Item = (*Updated)[I];
        CHECK(Item.RelativePosition.X == 3 && Item.OrderInLayer == 5 && std::get<FSpriteProxy>(Item.Payload).Frame == 12);
        CHECK((*Before)[I].RelativePosition.X == 0);
    }
    Tasks.Wait();
    return true;
}

class FRenderFeatureTestApp final : public FEngineBase
{
    int OnRun() override
    {
        return Hierarchy<D2>() && Hierarchy<D25>() && Hierarchy<D3>() && Rebase()
            && ComponentsAndVisibility() && MixedDirtyChunks() && WorldsAndRollback() && RetryBatch() && ProducerTasks(TaskSystem()) ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FRenderFeatureTestApp)
