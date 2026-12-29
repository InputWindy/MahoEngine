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
#include <vector>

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
    Static.Mesh = {10, 1};
    FSkeletalMeshComponent Skin{};
    Skin.Mesh = {10, 2};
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
    CHECK(std::get<FStaticMeshProxy>(Find(Full, Entity, EKind::StaticMesh)->Payload).Mesh == Static.Mesh);
    CHECK(std::get<FSkeletalMeshProxy>(Find(Full, Entity, EKind::SkeletalMesh)->Payload).Mesh == Skin.Mesh);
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
    Static.Mesh = {10, 3};
    Skin.Pose = {30, 1};
    Skin.PoseRevision = 25;
    FLightComponent Light{};
    Light.Proxy.Intensity = 5;
    FCameraComponent Camera{};
    Camera.Proxy.Projection = ECameraProjection::Perspective;
    Decal.Proxy.Opacity = 0.25f;
    *Reg.GetComponent<FStaticMeshComponent>(Entity) = Static;
    CHECK(Tick() && Render->GetStats().LastVisitedEntities == 1);
    const auto* ChangedMesh = Find(Render->Snapshot(), Entity, EKind::StaticMesh);
    CHECK(ChangedMesh && std::get<FStaticMeshProxy>(ChangedMesh->Payload).Mesh == Static.Mesh);
    *Reg.GetComponent<FSkeletalMeshComponent>(Entity) = Skin;
    CHECK(Tick() && Render->GetStats().LastVisitedEntities == 1);
    const auto* ChangedSkin = Find(Render->Snapshot(), Entity, EKind::SkeletalMesh);
    CHECK(ChangedSkin && std::get<FSkeletalMeshProxy>(ChangedSkin->Payload).Pose == Skin.Pose
        && std::get<FSkeletalMeshProxy>(ChangedSkin->Payload).PoseRevision == Skin.PoseRevision);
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

bool GeometryLods()
{
    TGameplayFramework<D3> Game;
    auto* Render = Game.AddFeature<TRenderFeature<D3>>();
    CHECK(Render && Game.Initialize());
    auto& Reg = Game.GetRegistry();
    FGameplayFrameParams Step{};
    const auto Tick = [&] { ++Step.FrameNumber; return Game.Tick(Step) == EResult::Success; };
    FStaticMeshComponent Static{};
    Static.Mesh = {10, 1};
    FSkeletalMeshComponent Skin{};
    Skin.Mesh = {10, 2};
    FDecalComponent Decal{};
    Decal.Proxy.Material = {11, 1};
    FLandscapeComponent Land{};
    Land.Proxy.Heightmap = {12, 1};
    Land.Proxy.Material = {12, 2};
    Land.Proxy.QuadsX = 64;
    Land.Proxy.QuadsY = 32;
    FFoliageComponent Trees{};
    Trees.Mesh = Static.Mesh;
    Trees.Instances = {{13, 1}, 7, 8192, 1};
    FHLODComponent Group{};
    Group.Mesh = Static.Mesh;
    Group.Cluster = 1234;
    Group.Layer = 2;
    FInstancedStaticMeshComponent Props{};
    Props.Mesh = Static.Mesh;
    Props.Instances = {{13, 2}, 15, 32, 3};
    FDynamicMeshComponent Dynamic{};
    Dynamic.Mesh = Static.Mesh;
    Dynamic.GeometryRevision = 5;
    FSplineMeshComponent Rail{};
    Rail.Mesh = Static.Mesh;
    FBillboardComponent Marker{};
    Marker.Proxy.Texture = {14, 3};
    const auto E = Reg.CreateEntityInPartition(4, FWorldTransform3DComponent{}, Sprite(), Static, Skin,
        FLightComponent{}, FCameraComponent{}, Decal, Land, Trees, Group, Props, Dynamic, Rail, Marker);
    CHECK(E.IsValid());
    constexpr FAssetGuid Paint{20, 1}, Cloth{20, 2}, Leaves{20, 3}, Baked{20, 4};
    constexpr FAssetGuid Wood{20, 5}, Stone{20, 6}, Steel{20, 7};
    CHECK(Render->SetMaterial<FStaticMeshComponent>(E, 0, Paint));
    CHECK(Render->SetMaterial<FSkeletalMeshComponent>(E, 0, Cloth));
    CHECK(Render->SetMaterial<FFoliageComponent>(E, 0, Leaves));
    CHECK(Render->SetMaterial<FHLODComponent>(E, 0, Baked));
    CHECK(Render->SetMaterial<FInstancedStaticMeshComponent>(E, 0, Wood));
    CHECK(Render->SetMaterial<FDynamicMeshComponent>(E, 0, Stone));
    CHECK(Render->SetMaterial<FSplineMeshComponent>(E, 0, Steel) && Tick());
    constexpr auto Count = std::variant_size_v<FRenderProxyPayload>;
    const auto Full = Render->Snapshot();
    CHECK(Full && Full->Size() == Count);
    for (const auto Kind : {EKind::Sprite, EKind::StaticMesh, EKind::SkeletalMesh, EKind::Light, EKind::Camera,
                            EKind::Decal, EKind::Landscape, EKind::Foliage, EKind::HLOD,
                            EKind::InstancedStaticMesh, EKind::DynamicMesh, EKind::SplineMesh, EKind::Billboard})
    {
        CHECK(Find(Full, E, Kind));
    }
    const auto& Batch = std::get<FFoliageProxy>(Find(Full, E, EKind::Foliage)->Payload);
    const auto& Cluster = std::get<FHLODProxy>(Find(Full, E, EKind::HLOD)->Payload);
    const auto& PropBatch = std::get<FInstancedStaticMeshProxy>(Find(Full, E, EKind::InstancedStaticMesh)->Payload);
    const auto& Geometry = std::get<FDynamicMeshProxy>(Find(Full, E, EKind::DynamicMesh)->Payload);
    const auto& Spline = std::get<FSplineMeshProxy>(Find(Full, E, EKind::SplineMesh)->Payload);
    CHECK(Batch.Instances == Trees.Instances && PropBatch.Instances == Props.Instances);
    CHECK(Cluster.Cluster == Group.Cluster && Cluster.Layer == Group.Layer);

    // The two components share the mesh and entity. Only the foliage policy changes.
    auto* Foliage = Reg.GetComponent<FFoliageComponent>(E);
    CHECK(Foliage);
    Foliage->Intent.Set(ERenderParticipation::CastShadow, false);
    const auto NoCast = Foliage->Intent;
    CHECK(Tick() && Render->GetStats().LastVisitedEntities == 1);
    const auto Edited = Render->Snapshot();
    CHECK(Edited && Edited != Full && Edited->Size() == Count);
    const auto* NewFoliage = Find(Edited, E, EKind::Foliage);
    const auto* UnchangedProps = Find(Edited, E, EKind::InstancedStaticMesh);
    CHECK(NewFoliage && NewFoliage->Intent == NoCast && NewFoliage->VisibilityMask == Trees.VisibilityMask
        && std::get<FFoliageProxy>(NewFoliage->Payload) == Batch);
    CHECK(Find(Full, E, EKind::Foliage)->Intent.Allows(ERenderParticipation::CastShadow));
    CHECK(UnchangedProps && UnchangedProps->Intent == FRenderIntent{});
    Reg.GetComponent<FFoliageComponent>(E)->Intent = NoCast;
    CHECK(Tick() && Render->Snapshot() == Edited);

    // Only one LOD column changes per tick. Shared mesh IDs must not alias material bindings.
    const auto EditLod = [&]<class T>(const TRenderComponent<T>& Source, EKind Kind, FAssetGuid Material)
    {
        auto* Value = Reg.GetComponent<TRenderComponent<T>>(E);
        CHECK(Value);
        auto Lod = Source.Lod;
        Lod.Min = Lod.Max = 2;
        Value->Lod = Lod;
        CHECK(Tick() && Render->GetStats().LastVisitedEntities == 1);
        const auto* Item = Find(Render->Snapshot(), E, Kind);
        CHECK(Item);
        const auto& Proxy = std::get<T>(Item->Payload);
        CHECK(Proxy.Mesh == Source.Mesh && Proxy.Lod == Lod && Proxy.OverrideMaterials.GetMaterial(0) == Material);
        CHECK(std::get<T>(Find(Full, E, Kind)->Payload).Lod == Source.Lod);
        return true;
    };
    CHECK(EditLod(Static, EKind::StaticMesh, Paint) && EditLod(Skin, EKind::SkeletalMesh, Cloth));
    CHECK(EditLod(Trees, EKind::Foliage, Leaves) && EditLod(Group, EKind::HLOD, Baked));
    CHECK(EditLod(Props, EKind::InstancedStaticMesh, Wood));
    CHECK(EditLod(Dynamic, EKind::DynamicMesh, Stone) && EditLod(Rail, EKind::SplineMesh, Steel));
    Reg.GetComponent<FLandscapeComponent>(E)->Proxy.Lod.Bias = 1;
    CHECK(Tick() && Render->GetStats().LastVisitedEntities == 1);
    const auto* Tile = Find(Render->Snapshot(), E, EKind::Landscape);
    CHECK(Tile && std::get<FLandscapeProxy>(Tile->Payload).Lod.Bias == 1);
    CHECK(std::get<FLandscapeProxy>(Find(Full, E, EKind::Landscape)->Payload) == Land.Proxy);

    // Keep the asset IDs fixed. A new revision or segment must publish even
    // when the instance range, LOD and materials are otherwise unchanged.
    const auto EditStream = [&]<class T>(const TRenderComponent<T>& Source, EKind Kind, FAssetGuid Material)
    {
        auto Next = Source.Instances;
        ++Next.Revision;
        Reg.GetComponent<TRenderComponent<T>>(E)->Instances.Revision = Next.Revision;
        CHECK(Tick() && Render->GetStats().LastVisitedEntities == 1);
        const auto* Item = Find(Render->Snapshot(), E, Kind);
        CHECK(Item);
        const auto& Proxy = std::get<T>(Item->Payload);
        CHECK(Proxy.Instances == Next && Proxy.OverrideMaterials.GetMaterial(0) == Material);
        return true;
    };
    CHECK(EditStream(Trees, EKind::Foliage, Leaves) && EditStream(Props, EKind::InstancedStaticMesh, Wood));
    ++Reg.GetComponent<FDynamicMeshComponent>(E)->GeometryRevision;
    CHECK(Tick() && Render->GetStats().LastVisitedEntities == 1);
    const auto* Updated = Find(Render->Snapshot(), E, EKind::DynamicMesh);
    CHECK(Updated);
    const auto& Changed = std::get<FDynamicMeshProxy>(Updated->Payload);
    CHECK(Changed.Mesh == Dynamic.Mesh && Changed.GeometryRevision == Dynamic.GeometryRevision + 1);
    CHECK(Changed.OverrideMaterials.GetMaterial(0) == Stone);
    auto Segment = Rail.Segment;
    Segment.Start = {1, 2, 3};
    Segment.End = {5, 6, 7};
    Segment.StartTangent = {3, 0, 1};
    Segment.EndTangent = {1, 2, 0};
    Segment.StartRollRad = -0.25f;
    Segment.EndRollRad = 0.5f;
    Segment.ForwardAxis = ESplineMeshAxis::Y;
    Reg.GetComponent<FSplineMeshComponent>(E)->Segment = Segment;
    CHECK(Tick() && Render->GetStats().LastVisitedEntities == 1);
    const auto* Bent = Find(Render->Snapshot(), E, EKind::SplineMesh);
    CHECK(Bent);
    const auto& Curve = std::get<FSplineMeshProxy>(Bent->Payload);
    CHECK(Curve.Segment == Segment && Curve.OverrideMaterials.GetMaterial(0) == Steel);

    // Withdrawing the ninth bit must preserve the lower and higher bits.
    Reg.GetComponent<FHLODComponent>(E)->VisibilityMask = 0;
    CHECK(Tick() && Render->Snapshot()->Size() == Count - 1 && Render->GetStats().LastRemovals == 1);
    CHECK(!Find(Render->Snapshot(), E, EKind::HLOD) && Find(Render->Snapshot(), E, EKind::Sprite));
    CHECK(Find(Render->Snapshot(), E, EKind::SplineMesh));
    Reg.GetComponent<FHLODComponent>(E)->VisibilityMask = 1;
    CHECK(Tick() && Render->Snapshot()->Size() == Count);
    Reg.SetPartitionGroupActive(4, false);
    CHECK(Tick() && !Render->Snapshot()->Size() && Render->GetStats().LastRemovals == Count);
    Reg.SetPartitionGroupActive(4, true);
    CHECK(Tick() && Render->Snapshot()->Size() == Count);
    const auto* Restored = Find(Render->Snapshot(), E, EKind::HLOD);
    CHECK(Restored && Restored->VisibilityMask == 1);
    const auto* RestoredFoliage = Find(Render->Snapshot(), E, EKind::Foliage);
    CHECK(RestoredFoliage && RestoredFoliage->Intent == NoCast);
    const auto& Retained = std::get<FHLODProxy>(Restored->Payload);
    CHECK(Retained.OverrideMaterials.GetMaterial(0) == Baked && Retained.Lod.Min == 2 && Retained.Lod.Max == 2);
    CHECK(Reg.RemoveComponent<FHLODComponent>(E) && Tick() && Render->Snapshot()->Size() == Count - 1);
    CHECK(!Find(Render->Snapshot(), E, EKind::HLOD));
    CHECK(Reg.AddComponent(E, Group) && Tick() && Render->Snapshot()->Size() == Count);
    const auto* Fresh = Find(Render->Snapshot(), E, EKind::HLOD);
    CHECK(Fresh && !std::get<FHLODProxy>(Fresh->Payload).OverrideMaterials.Size());
    CHECK(Render->GetMaterials<FFoliageComponent>(E).GetMaterial(0) == Leaves);
    CHECK(Reg.DestroyEntity(E) && Tick() && Render->Snapshot()->Size() == 0);
    CHECK(Cluster.OverrideMaterials.GetMaterial(0) == Baked && Batch.OverrideMaterials.GetMaterial(0) == Leaves);
    CHECK(Batch.Instances == Trees.Instances && PropBatch.Instances == Props.Instances);
    CHECK(Geometry.GeometryRevision == Dynamic.GeometryRevision && Spline.Segment == Rail.Segment);
    return true;
}

bool MeshOverrides()
{
    using FStatic = FStaticMeshComponent;
    using FSkin = FSkeletalMeshComponent;
    constexpr FAssetGuid Brick{1, 1}, Glass{1, 2}, Cloth{1, 3}, Metal{1, 4};
    constexpr std::uint32_t Last = KMaxMeshMaterialSlots - 1;
    TRenderFeature<D3> Render;
    TGameplayFramework<D3> Game;
    CHECK(Game.AttachExternalFeature(&Render) && Game.Initialize());
    auto& Reg = Game.GetRegistry();
    FStatic Static{};
    Static.Mesh = {2, 1};
    FSkin Skin{};
    Skin.Mesh = {2, 2};
    Skin.Pose = {3, 1};
    Skin.PoseRevision = 17;
    const auto A = Reg.CreateEntityInPartition(1, FWorldTransform3DComponent{}, Static, Skin);
    const auto B = Reg.CreateEntityInPartition(2, FWorldTransform3DComponent{}, Static);
    CHECK(A.IsValid() && B.IsValid());
    FGameplayFrameParams Step{};
    const auto Tick = [&] { ++Step.FrameNumber; return Game.Tick(Step) == EResult::Success; };
    const auto Mesh = [](const FRenderSceneSnapshot& S, FEntity E)
    {
        const auto* P = Find(S, E, EKind::StaticMesh);
        return P ? std::get_if<FStaticMeshProxy>(&P->Payload) : nullptr;
    };
    const auto Skeletal = [&](const FRenderSceneSnapshot& S)
    {
        const auto* P = Find(S, A, EKind::SkeletalMesh);
        return P ? std::get_if<FSkeletalMeshProxy>(&P->Payload) : nullptr;
    };

    // Both objects start with the same sparse set. Editing the source object
    // must not affect either installed copy, even before the first extraction.
    FMeshMaterialOverrides Shared;
    CHECK(Shared.SetMaterial(Last, Metal) && Shared.SetMaterial(0, Brick) && Shared.SetMaterial(3, Glass));
    CHECK(Shared.Size() == 3 && !Shared.GetMaterial(2).IsValid());
    CHECK(Render.SetMaterials<FStatic>(A, Shared) && Render.SetMaterials<FStatic>(B, Shared));
    CHECK(Render.SetMaterial<FSkin>(A, 3, Cloth) && Render.SetMaterial<FSkin>(A, Last, Brick));
    // A transient mesh swap must not make inspection or an invalid edit
    // destructive. Neither row has changed mesh at the extraction boundary.
    auto* Inspected = Reg.GetComponent<FStatic>(A);
    auto* Rejected = Reg.GetComponent<FStatic>(B);
    CHECK(Inspected && Rejected);
    Inspected->Mesh = Rejected->Mesh = FAssetGuid{2, 3};
    CHECK(!Render.GetMaterials<FStatic>(A).Size());
    CHECK(!Render.SetMaterial<FStatic>(B, KMaxMeshMaterialSlots, Metal));
    Inspected->Mesh = Rejected->Mesh = Static.Mesh;
    CHECK(Shared.ClearMaterial(3) && Shared.SetMaterial(0, Cloth) && Tick());
    const auto Saved = Render.Snapshot();
    CHECK(Saved && Saved->Size() == 3);
    for (const auto Entity : {A, B})
    {
        const auto* Entry = Mesh(Saved, Entity);
        CHECK(Entry && Entry->Mesh == Static.Mesh && Entry->OverrideMaterials.Size() == 3);
        CHECK(Entry->OverrideMaterials.GetMaterial(0) == Brick && Entry->OverrideMaterials.GetMaterial(3) == Glass
            && Entry->OverrideMaterials.GetMaterial(Last) == Metal && !Entry->OverrideMaterials.GetMaterial(2).IsValid());
    }
    const auto* InitialSkin = Skeletal(Saved);
    CHECK(InitialSkin && InitialSkin->Mesh == Skin.Mesh && InitialSkin->Pose == Skin.Pose
        && InitialSkin->PoseRevision == Skin.PoseRevision && InitialSkin->OverrideMaterials.Size() == 2
        && InitialSkin->OverrideMaterials.GetMaterial(3) == Cloth && InitialSkin->OverrideMaterials.GetMaterial(Last) == Brick);

    CHECK(!Render.SetMaterial<FStatic>(A, 0, {}) && !Render.SetMaterial<FSkin>(A, KMaxMeshMaterialSlots, Glass));
    CHECK(!Render.SetMaterial<FStatic>(A, std::numeric_limits<std::uint32_t>::max(), Glass));
    CHECK(!Render.SetMaterial<FSkin>(B, 0, Brick) && !Render.SetMaterials<FStatic>({}, Shared));
    CHECK(Tick() && Render.Snapshot() == Saved);
    CHECK(Render.SetMaterial<FStatic>(A, 0, Metal) && Render.ClearMaterial<FStatic>(A, 3));
    CHECK(Render.ClearMaterial<FSkin>(A, Last) && Tick());
    const auto Updated = Render.Snapshot();
    const auto* Edited = Mesh(Updated, A);
    CHECK(Edited && Edited->OverrideMaterials.Size() == 2 && Edited->OverrideMaterials.GetMaterial(0) == Metal
        && !Edited->OverrideMaterials.GetMaterial(3).IsValid() && Edited->OverrideMaterials.GetMaterial(Last) == Metal);
    CHECK(Skeletal(Updated) && Skeletal(Updated)->OverrideMaterials.Size() == 1
        && Skeletal(Updated)->OverrideMaterials.GetMaterial(3) == Cloth);
    CHECK(Mesh(Updated, B) && *Mesh(Updated, B) == *Mesh(Saved, B));
    CHECK(Render.SetMaterial<FStatic>(A, 0, Metal));
    CHECK(Tick() && Render.Snapshot() == Updated && Render.GetStats().LastVisitedEntities == 0);

    // ECS relocation is a byte copy. Copying a live component into a new entity
    // cannot transfer the old owner's binding. Explicit copying remains possible.
    const auto Copied = *Reg.GetComponentConst<FStatic>(A);
    const auto Clone = Reg.CreateEntity(FWorldTransform3DComponent{}, Copied);
    CHECK(Clone.IsValid() && Tick() && Mesh(Render.Snapshot(), Clone)
        && Mesh(Render.Snapshot(), Clone)->OverrideMaterials.Size() == 0);
    CHECK(Render.SetMaterials<FStatic>(Clone, Render.GetMaterials<FStatic>(A)) && Tick());
    CHECK(Mesh(Render.Snapshot(), Clone) && *Mesh(Render.Snapshot(), Clone) == *Edited);
    CHECK(Reg.DestroyEntity(Clone));

    // Suspending extraction does not delete the instance data. Reattach while
    // the partition is asleep and confirm changes on the other partition.
    Reg.SetPartitionGroupActive(1, false);
    CHECK(Tick() && Render.Snapshot()->Size() == 1);
    CHECK(Game.DetachExternalFeature(&Render) && !Render.Snapshot());
    CHECK(!Render.SetMaterial<FStatic>(A, 0, Cloth));
    CHECK(Game.AttachExternalFeature(&Render) && Tick() && Render.Snapshot()->Size() == 1);
    CHECK(Render.SetMaterials<FStatic>(B, {}) && Tick());
    CHECK(Mesh(Render.Snapshot(), B) && Mesh(Render.Snapshot(), B)->OverrideMaterials.Size() == 0);
    Reg.SetPartitionGroupActive(1, true);
    CHECK(Tick() && Render.Snapshot()->Size() == 3);
    CHECK(Mesh(Render.Snapshot(), A) && *Mesh(Render.Snapshot(), A) == *Edited);
    CHECK(Skeletal(Render.Snapshot()) && *Skeletal(Render.Snapshot()) == *Skeletal(Updated));
    Reg.GetComponent<FSkin>(A)->VisibilityMask = 0;
    CHECK(Tick() && !Skeletal(Render.Snapshot()));
    Reg.GetComponent<FSkin>(A)->VisibilityMask = 1;
    CHECK(Tick() && Skeletal(Render.Snapshot()) && *Skeletal(Render.Snapshot()) == *Skeletal(Updated));

    // A replacement with the same asset must not inherit the former component's
    // overrides. Neither may an entity reusing the index of a destroyed object.
    CHECK(Reg.RemoveComponent<FStatic>(A) && Reg.AddComponent(A, Static) && Tick());
    CHECK(Mesh(Render.Snapshot(), A) && Mesh(Render.Snapshot(), A)->OverrideMaterials.Size() == 0);
    CHECK(Skeletal(Render.Snapshot()) && *Skeletal(Render.Snapshot()) == *Skeletal(Updated));
    Reg.GetComponent<FSkin>(A)->Mesh = {2, 5};
    CHECK(Tick() && Skeletal(Render.Snapshot()) && Skeletal(Render.Snapshot())->OverrideMaterials.Size() == 0);
    Reg.GetComponent<FSkin>(A)->Mesh = Skin.Mesh;
    CHECK(Tick() && Skeletal(Render.Snapshot()) && Skeletal(Render.Snapshot())->OverrideMaterials.Size() == 0);
    // A mesh replacement while sleeping or missing a transform must retire
    // the old binding even if the original asset is restored before drawing.
    CHECK(Render.SetMaterial<FSkin>(A, 1, Cloth));
    Reg.SetPartitionGroupActive(1, false);
    Reg.GetComponent<FSkin>(A)->Mesh = {5, 2};
    CHECK(Tick());
    Reg.GetComponent<FSkin>(A)->Mesh = Skin.Mesh;
    Reg.SetPartitionGroupActive(1, true);
    CHECK(Tick() && Skeletal(Render.Snapshot()) && !Skeletal(Render.Snapshot())->OverrideMaterials.Size());
    CHECK(Reg.RemoveComponent<FWorldTransform3DComponent>(A) && Render.SetMaterial<FSkin>(A, 1, Cloth));
    Reg.GetComponent<FSkin>(A)->Mesh = {5, 2};
    CHECK(Tick());
    Reg.GetComponent<FSkin>(A)->Mesh = Skin.Mesh;
    CHECK(Reg.AddComponent(A, FWorldTransform3DComponent{}) && Tick());
    CHECK(Skeletal(Render.Snapshot()) && !Skeletal(Render.Snapshot())->OverrideMaterials.Size());
    // A dense table at the asset limit cannot fit in a 16 KiB ECS chunk.
    std::vector<FMeshMaterialOverride> Slots;
    for (std::uint32_t I = KMaxMeshMaterialSlots; I > 0; --I)
    {
        Slots.push_back({I - 1, {51, I}});
    }
    FMeshMaterialOverrides Dense;
    CHECK(Dense.Assign(Slots) && Dense.Size() == KMaxMeshMaterialSlots);
    Slots.back() = Slots.front();
    CHECK(!Dense.Assign(Slots) && Dense.GetMaterial(0) == FAssetGuid{51, 1});
    CHECK(Render.SetMaterials<FStatic>(A, Dense) && Tick());
    const auto Full = Render.Snapshot();
    CHECK(Mesh(Full, A) && Mesh(Full, A)->OverrideMaterials.Size() == KMaxMeshMaterialSlots);
    for (std::uint32_t Slot = 0; Slot < KMaxMeshMaterialSlots; ++Slot)
    {
        CHECK(Mesh(Full, A)->OverrideMaterials.GetMaterial(Slot) == FAssetGuid{51, Slot + 1});
    }
    CHECK(Reg.DestroyEntity(A) && !Render.SetMaterial<FStatic>(A, 0, Brick));
    const auto New = Reg.CreateEntity(FWorldTransform3DComponent{}, Static, Skin);
    CHECK(New.IsValid() && New != A && Tick() && Render.Snapshot()->Size() == 3);
    CHECK(Mesh(Render.Snapshot(), New) && Mesh(Render.Snapshot(), New)->OverrideMaterials.Size() == 0);
    Game.Shutdown();
    CHECK(Mesh(Saved, A)->OverrideMaterials.GetMaterial(0) == Brick
        && InitialSkin->OverrideMaterials.GetMaterial(Last) == Brick && Edited->OverrideMaterials.GetMaterial(0) == Metal);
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

    const auto Valid = Render.Snapshot();
    Reg.GetComponent<FSpriteComponent>(Edited)->Intent.Flags = 0x40u;
    Reg.GetComponent<FSpriteComponent>(Bad)->Intent.Flags = 0;
    CHECK(!Tick() && Render.Snapshot() == Valid);
    Reg.GetComponent<FSpriteComponent>(Edited)->Intent = {};
    CHECK(Tick() && Render.Snapshot()->Size() == 2);
    const auto* Changed = Find(Render.Snapshot(), Bad, EKind::Sprite);
    const auto* Previous = Find(Valid, Bad, EKind::Sprite);
    CHECK(Changed && Changed->Intent.Flags == 0 && Previous && Previous->Intent == FRenderIntent{});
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
    CHECK(Game.Tick(Step) == EResult::Pending);
    const auto Updated = Render->Snapshot();
    CHECK(Updated && Updated->Size() == Count && Updated->Revision > Before->Revision);
    for (std::size_t I = 0; I < Count; ++I)
    {
        const auto& Item = (*Updated)[I];
        CHECK(Item.RelativePosition.X == 3 && Item.OrderInLayer == 5 && std::get<FSpriteProxy>(Item.Payload).Frame == 12);
        CHECK((*Before)[I].RelativePosition.X == 0);
    }
    CHECK(Game.FinishTick() == EResult::Success);
    return true;
}

class FRenderFeatureTestApp final : public FEngineBase
{
    int OnRun() override
    {
        return Hierarchy<D2>() && Hierarchy<D25>() && Hierarchy<D3>() && Rebase()
            && ComponentsAndVisibility() && GeometryLods() && MeshOverrides() && MixedDirtyChunks() && WorldsAndRollback()
            && RetryBatch() && ProducerTasks(TaskSystem()) ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FRenderFeatureTestApp)
