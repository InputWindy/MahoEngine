// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <SceneFeature/SceneAssembly.h>
#include "SceneAssemblyDifferential.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
constexpr auto Flat = ESpaceDimType::Space2D;
constexpr auto Floors = ESpaceDimType::Space2_5D;
constexpr auto Space = ESpaceDimType::Space3D;
constexpr FEntityGuid Placement{ 91, 27 };

#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "SceneAssemblyContracts line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

FEntityGuid Id(std::uint64_t Key) { return SceneNodeGuid(Placement, std::array{ Key }); }

FSceneNode Node(std::uint64_t Key, std::uint64_t Parent, double X)
{
    FSceneNode Result;
    Result.Key = Key;
    Result.Parent = Parent;
    Result.Local.Position[0] = X;
    return Result;
}

struct FRegistryState
{
    std::size_t Entities, Types, Layouts, Chunks;
    std::uint64_t Writes, Components, Events;
    bool operator==(const FRegistryState&) const = default;
};

FRegistryState ReadState(const IECSRegistry& R)
{
    return { R.GetEntityCount(), R.GetRegisteredComponentCount(), R.GetArchetypeCount(), R.GetChunkCount(),
        R.GetWriteVersion(), R.GetComponentWriteVersion(), R.GetLifecycleEventSequence() };
}

bool TestDimensions()
{
    TGameplayFramework<Flat> Map;
    TGameplayFramework<Floors> House;
    auto* Plane = Map.AddFeature<TSceneFeature<Flat>>();
    auto* Building = House.AddFeature<TSceneFeature<Floors>>();
    CHECK(Plane && Building && Map.Initialize() && House.Initialize());
    TSceneAssembly<Flat> Signs;
    TSceneAssembly<Floors> Rooms;
    const auto& A = Map.GetRegistry();
    const auto& B = House.GetRegistry();
    FSceneAsset Asset;
    Asset.Guid = { 1, 7 };
    Asset.Nodes = { Node(1, 0, 5), Node(2, 1, 1) };
    auto& Root = Asset.Nodes[0].Local;
    auto& Child = Asset.Nodes[1].Local;
    Root.Position[1] = 10;
    Root.Rotation = { 0, 0, std::sqrt(.5f), std::sqrt(.5f) };
    Root.Scale = { 2, 3, 1 };
    FScenePlan Plan;
    std::string Error;
    const auto Compose = [&] { return ComposeScene(Asset, Placement, {}, Plan, Error); };
    CHECK(Compose() && Signs.Apply(*Plane, Plan, {}, Error));
    CHECK(Map.Tick({}) == EGameplayTickResult::Success);
    const auto Sign = Plane->FindEntityByGuid(Id(2));
    const auto* W = A.GetComponentConst<FWorldTransform2DComponent>(Sign);
    CHECK(W && std::abs(W->Absolute.Position.X - 5) < 1e-5 && std::abs(W->Absolute.Position.Y - 12) < 1e-5);
    Map.GetRegistry().GetComponent<FSceneBoundsComponent>(Sign)->LocalHalfExtents.X = 2;
    Asset.Nodes[1].HalfExtents[2] = 3;
    CHECK(Compose() && Signs.Apply(*Plane, Plan, {}, Error) && !Signs.Stats().Edits);
    CHECK(A.GetComponentConst<FSceneBoundsComponent>(Sign)->LocalHalfExtents.X == 2);
    const auto Stable = ReadState(A);
    Child.Position[2] = 1.5;
    CHECK(Compose() && !Signs.Apply(*Plane, Plan, {}, Error) && !Error.empty() && ReadState(A) == Stable);
    Root.Position[2] = 4;
    Root.Scale[2] = 2;
    Root.Floor = 3;
    Child.Floor = -4;
    CHECK(Compose() && Rooms.Apply(*Building, Plan, {}, Error));
    CHECK(House.Tick({}) == EGameplayTickResult::Success);
    const auto Room = Building->FindEntityByGuid(Id(2));
    CHECK(Room.IsValid() && !B.IsAlive(Sign) && !A.IsAlive(Room));
    const auto* H = B.GetComponentConst<FWorldTransform2_5DComponent>(Room);
    CHECK(H && H->Absolute.Elevation == 7 && H->Absolute.FloorLayer == -1);
    CHECK(std::abs(H->Absolute.PlanarPosition.Y - 12) < 1e-5);

    const auto Original = ReadState(B);
    Root.Floor = std::numeric_limits<std::int32_t>::min();
    CHECK(Compose() && !Rooms.Apply(*Building, Plan, {}, Error) && !Error.empty() && ReadState(B) == Original);
    Root.Floor = 3;
    Child.Rotation = { 1, 0, 0, 0 };
    CHECK(Compose() && !Rooms.Apply(*Building, Plan, {}, Error) && !Error.empty() && ReadState(B) == Original);
    Child.Rotation = { 0, 0, 0, 1 };
    Child.Floor = 2;
    CHECK(Compose() && Rooms.Apply(*Building, Plan, {}, Error));
    CHECK(Building->FindEntityByGuid(Id(2)) == Room);
    const auto* Retry = B.GetComponentConst<FWorldTransform2_5DComponent>(Room);
    CHECK(Retry && Retry->Absolute.FloorLayer == 5 && Retry->Absolute.Elevation == 7);
    CHECK(Plane->FindEntityByGuid(Id(2)) == Sign && ReadState(A) == Stable);
    CHECK(Signs.Unload(*Plane, Error) && Rooms.Unload(*Building, Error));
    House.Shutdown();
    Map.Shutdown();
    return true;
}

bool TestPlacementLifetime()
{
    // Both worlds receive the same plan and the same sequence of writes.
    // A matching placement, row index and version cannot establish ownership.
    TSceneFeature<Space> Left, Right;
    TGameplayFramework<Space> A, B;
    CHECK(A.AttachExternalFeature(&Left) && B.AttachExternalFeature(&Right));
    CHECK(A.Initialize() && B.Initialize());
    TSceneAssembly<Space> One, Two;
    FSceneAsset Asset;
    Asset.Guid = { 4, 7 };
    Asset.Nodes = { Node(1, 0, 2), Node(2, 1, 3) };
    FScenePlan Source;
    std::string Error;
    CHECK(ComposeScene(Asset, Placement, {}, Source, Error));
    const FScenePlan Plan = std::move(Source);
    CHECK(One.Apply(Left, Plan, {}, Error) && Two.Apply(Right, Plan, {}, Error));
    const auto& RA = A.GetRegistry();
    const auto& RB = B.GetRegistry();
    const auto First = Left.FindEntityByGuid(Id(2));
    const auto Second = Right.FindEntityByGuid(Id(2));
    CHECK(First.IsValid() && Second.IsValid() && First.Index == Second.Index && First != Second);
    const auto Before = ReadState(RA);
    CHECK(ReadState(RB) == Before);
    CHECK(!One.Apply(Right, Plan, {}, Error) && !Error.empty());
    CHECK(!Two.Apply(Left, Plan, {}, Error) && !Error.empty());
    CHECK(!One.Unload(Right, Error) && !Error.empty());
    CHECK(!Two.Unload(Left, Error) && !Error.empty());
    // Changing all keys must not smuggle another controller into the same namespace.
    TSceneAssembly<Space> Alternate;
    FScenePlan Other;
    Asset.Nodes = { Node(50, 0, 3) };
    CHECK(ComposeScene(Asset, Placement, {}, Other, Error));
    CHECK(!Alternate.Apply(Left, Other, {}, Error) && ReadState(RA) == Before);

    // A moved-from plan must never act as an authored empty scene.
    CHECK(!Source.Instance().IsValid() && Source.Nodes().empty() && !Source.Find(Id(1)));
    CHECK(!One.Apply(Left, Source, {}, Error) && !Error.empty());
    CHECK(!A.DetachExternalFeature(&Left) && A.IsAttached(Left, &RA));
    CHECK(ReadState(RA) == Before && ReadState(RB) == Before);
    CHECK(Left.FindEntityByGuid(Id(2)) == First && Right.FindEntityByGuid(Id(2)) == Second);
    CHECK(One.Apply(Left, Plan, {}, Error) && One.Stats().Edits == 0);
    CHECK(One.Unload(Left, Error) && !RA.IsAlive(First));
    const auto Reject = [](const FScenePlanNode&, FSceneRow&) { return false; };
    CHECK(!Alternate.Apply(Left, Other, Reject, Error));
    const auto Probe = [&](const FScenePlanNode&, FSceneRow&)
    {
        std::string Reentrant;
        return !One.Apply(Left, Plan, {}, Reentrant) && !Reentrant.empty() && !Left.CanDetachExternal();
    };
    CHECK(Alternate.Apply(Left, Other, Probe, Error) && Alternate.Unload(Left, Error));
    CHECK(A.DetachExternalFeature(&Left) && !A.IsAttached(Left, &RA));
    CHECK(!B.DetachExternalFeature(&Right) && RB.IsAlive(Second));
    CHECK(Two.Unload(Right, Error) && !RB.IsAlive(Second));
    CHECK(B.DetachExternalFeature(&Right));
    B.Shutdown();
    A.Shutdown();
    return true;
}

bool TestPendingExternalDeletion()
{
    TGameplayFramework<Space> Game;
    auto* Scene = Game.AddFeature<TSceneFeature<Space>>();
    CHECK(Scene && Game.Initialize());
    auto& R = Game.GetRegistry();
    TSceneAssembly<Space> Instance;
    FSceneAsset Asset;
    Asset.Guid = { 5, 7 };
    Asset.Nodes = { Node(1, 0, 1) };
    FScenePlan Plan;
    std::string Error;
    CHECK(ComposeScene(Asset, Placement, {}, Plan, Error) && Instance.Apply(*Scene, Plan, {}, Error));
    const auto Root = Scene->FindEntityByGuid(Id(1));
    const auto Parent = Scene->SpawnNode({ 44, 1 }, {});
    const auto Child = Scene->SpawnNode({ 44, 2 }, {});
    CHECK(Root.IsValid() && Scene->SetParent(Child, Parent) && R.DestroyEntity(Parent));
    const auto Pending = [&]
    {
        const auto* Link = R.GetComponentConst<FHierarchyComponent>(Child);
        return Link && Link->Parent == Parent && Link->Depth == 1 && Scene->GetStats().TrackedNodeCount == 3;
    };
    CHECK(Pending());
    const auto Before = ReadState(R);
    Asset.Nodes[0].Local.Position[0] = 7;
    CHECK(ComposeScene(Asset, Placement, {}, Plan, Error));
    bool Called = false;
    const auto Reject = [&](const FScenePlanNode&, FSceneRow&) { Called = true; return false; };
    CHECK(!Instance.Apply(*Scene, Plan, Reject, Error) && Called && !Error.empty());
    CHECK(ReadState(R) == Before && Pending());
    const auto* Original = R.GetComponentConst<FLocalTransform3DComponent>(Root);
    CHECK(Original && Original->Value.Position.X == 1);

    // Only the scene's own synchronization point may detach the orphan.
    CHECK(Scene->ReconcileDeletedEntities() == 1);
    const auto* Link = R.GetComponentConst<FHierarchyComponent>(Child);
    CHECK(Link && !Link->Parent.IsValid() && Link->Depth == 0);
    CHECK(R.GetComponentWriteVersion() > Before.Components);
    CHECK(Instance.Apply(*Scene, Plan, {}, Error));
    const auto* Updated = R.GetComponentConst<FLocalTransform3DComponent>(Root);
    CHECK(Updated && Updated->Value.Position.X == 7);
    CHECK(Instance.Unload(*Scene, Error) && Scene->DestroyNode(Child));
    Game.Shutdown();
    return true;
}

struct FSetting { int Value; };
struct FState { int Angle; };
struct FExternal { int Value; };
struct FStaged { int Value; };
template<std::size_t I> struct TExtra { int Value; };

template<std::size_t... I>
bool AddColumns(FSceneRow& Row, std::index_sequence<I...>)
{
    return (Row.Set(TExtra<I>{ 1 }) && ...);
}

bool TestBatchAndOwnership()
{
    TGameplayFramework<Space> Game;
    auto* Scene = Game.AddFeature<TSceneFeature<Space>>();
    CHECK(Scene && Game.Initialize());
    auto& Registry = Game.GetRegistry();
    TSceneAssembly<Space> Instance;
    FSceneAsset Asset;
    Asset.Guid = { 2, 7 };
    Asset.Nodes = { Node(1, 0, 7) };
    FScenePlan Plan;
    std::string Error;
    const auto Bind = [](const FScenePlanNode& Input, FSceneRow& Row)
    {
        if (Input.Key != 1) { return true; }
        const auto Value = static_cast<int>(Input.Local.Position[0]);
        return Row.Set(FSetting{ Value }) && Row.Seed(FState{ 0 })
            && (Input.Components.empty() || (Input.Components.front().Type == "Staged" && Row.Set(FStaged{ Value })));
    };
    CHECK(ComposeScene(Asset, Placement, {}, Plan, Error) && Instance.Apply(*Scene, Plan, Bind, Error));
    const auto Root = Scene->FindEntityByGuid(Id(1));
    CHECK(Root.IsValid() && Registry.AddComponent(Root, FExternal{ 77 }));
    CHECK(Instance.Apply(*Scene, Plan, Bind, Error));
    Registry.GetComponent<FEntityGuidComponent>(Root)->Guid = Id(99);
    CHECK(!Instance.Apply(*Scene, Plan, Bind, Error) && !Error.empty());
    Registry.GetComponent<FEntityGuidComponent>(Root)->Guid = Id(1);
    CHECK(Instance.Apply(*Scene, Plan, Bind, Error));
    Registry.GetComponent<FHierarchyComponent>(Root)->Depth = 5;
    CHECK(!Instance.Apply(*Scene, Plan, Bind, Error));
    Registry.GetComponent<FHierarchyComponent>(Root)->Depth = 0;
    CHECK(Instance.Apply(*Scene, Plan, Bind, Error));
    Registry.SetPartitionGroupActive(55, false);
    CHECK(Registry.SetEntityPartitionGroup(Root, 55));
    CHECK(!Instance.Apply(*Scene, Plan, Bind, Error));
    CHECK(Registry.SetEntityPartitionGroup(Root, KGlobalChunkGroup));
    CHECK(Instance.Apply(*Scene, Plan, Bind, Error));
    CHECK(Registry.HasComponent<FState>(Root));
    Registry.GetComponent<FState>(Root)->Angle = 65;
    Asset.Nodes[0].Local.Position[0] = 8;
    Asset.Nodes[0].Components.push_back({ "Staged", 1, {} });
    Asset.Nodes.push_back(Node(2, 1, 1));
    CHECK(ComposeScene(Asset, Placement, {}, Plan, Error));
    const auto Original = ReadState(Registry);
    const auto Reject = [&](const FSceneBinder& Project)
    {
        Error.clear();
        CHECK(!Instance.Apply(*Scene, Plan, Project, Error) && !Error.empty());
        CHECK(ReadState(Registry) == Original);
        CHECK(Scene->GetStats().TrackedNodeCount == 1 && Scene->GetStats().TrackedGuidCount == 1);
        CHECK(Scene->FindEntityByGuid(Id(1)) == Root && !Scene->FindEntityByGuid(Id(2)).IsValid());
        const auto* Spec = Registry.GetComponentConst<FSetting>(Root);
        const auto* State = Registry.GetComponentConst<FState>(Root);
        const auto* Other = Registry.GetComponentConst<FExternal>(Root);
        const auto* Pose = Registry.GetComponentConst<FLocalTransform3DComponent>(Root);
        CHECK(Spec && Spec->Value == 7 && State && State->Angle == 65 && Other && Other->Value == 77);
        CHECK(Pose && Pose->Value.Position.X == 7);
        return true;
    };
    CHECK(Reject([&](const auto& N, FSceneRow& Row)
    {
        return Bind(N, Row) && (N.Key != 1 || Row.Set(FExternal{ 99 }));
    }));
    CHECK(Reject([&](const auto& N, FSceneRow& Row)
    {
        return Bind(N, Row) && (N.Key != 2 || Row.Set(FHierarchyComponent{}));
    }));
    bool Duplicate = false;
    CHECK(Reject([&](const auto& N, FSceneRow& Row)
    {
        if (!Bind(N, Row)) { return false; }
        if (N.Key == 1) { Duplicate = !Row.Seed(FSetting{ 0 }); }
        return true; // Ignoring a rejected write must not make the row valid.
    }) && Duplicate);
    CHECK(Reject([&](const auto& N, FSceneRow& Row)
    {
        if (N.Key == 2) { throw std::runtime_error("project rejected second node"); }
        return Bind(N, Row);
    }));

    // The first edit registers a type and stages an archetype move. The second
    // passes projection, then exceeds the real ECS limit in ApplyBatchRaw.
    bool Projected = false;
    CHECK(Reject([&](const auto& N, FSceneRow& Row)
    {
        if (N.Key == 1) { return Bind(N, Row); }
        Projected = AddColumns(Row, std::make_index_sequence<2 * KMaxArchetypeComponents>{});
        return Projected;
    }));
    CHECK(Projected && Error.find("batch") != std::string::npos && !Registry.IsComponentRegistered<TExtra<0>>());
    CHECK(!Registry.IsComponentRegistered<FStaged>());
    CHECK(Instance.Apply(*Scene, Plan, Bind, Error) && Error.empty());
    CHECK(Scene->FindEntityByGuid(Id(1)) == Root && Registry.GetEntityCount() == 2 && Registry.HasComponent<FStaged>(Root));
    CHECK(Scene->GetParent(Scene->FindEntityByGuid(Id(2))) == Root);
    const auto* Applied = Registry.GetComponentConst<FSetting>(Root);
    const auto* Preserved = Registry.GetComponentConst<FState>(Root);
    CHECK(Applied && Applied->Value == 8 && Preserved && Preserved->Angle == 65);

    // Even an identical reimport must detect a missing gameplay-owned column.
    CHECK(Registry.RemoveComponent<FState>(Root));
    const auto Missing = ReadState(Registry);
    CHECK(!Instance.Apply(*Scene, Plan, Bind, Error) && !Error.empty());
    CHECK(ReadState(Registry) == Missing && !Registry.HasComponent<FState>(Root));
    CHECK(Registry.AddComponent(Root, FState{ 49 }));
    CHECK(Instance.Apply(*Scene, Plan, Bind, Error) && Instance.Stats().Edits == 0);
    const auto* Restored = Registry.GetComponentConst<FState>(Root);
    CHECK(Restored && Restored->Angle == 49);
    CHECK(Instance.Unload(*Scene, Error) && Registry.GetEntityCount() == 0);
    Game.Shutdown();
    return true;
}

bool TestReparentAndConflicts()
{
    TGameplayFramework<Space> Game;
    auto* Scene = Game.AddFeature<TSceneFeature<Space>>();
    CHECK(Scene && Game.Initialize());
    auto& R = Game.GetRegistry();
    TSceneAssembly<Space> Instance;
    FSceneAsset Asset;
    Asset.Guid = { 3, 7 };
    Asset.Nodes = { Node(1, 0, 10), Node(2, 1, 1), Node(3, 2, .5) };
    FScenePlan Plan;
    std::string Error;
    const auto Compose = [&] { return ComposeScene(Asset, Placement, {}, Plan, Error); };
    const auto Apply = [&] { return Instance.Apply(*Scene, Plan, {}, Error); };
    CHECK(Compose() && Apply());
    const auto Root = Scene->FindEntityByGuid(Id(1));
    const auto Pivot = Scene->FindEntityByGuid(Id(2));
    const auto Leaf = Scene->FindEntityByGuid(Id(3));
    CHECK(Root.IsValid() && Pivot.IsValid() && Leaf.IsValid());
    CHECK(R.HasComponent<FLocalTransform3DComponent>(Pivot) && R.HasComponent<FSceneBoundsComponent>(Leaf));
    R.GetComponent<FLocalTransform3DComponent>(Pivot)->Value.Position.X = 2;
    R.GetComponent<FSceneBoundsComponent>(Leaf)->LocalHalfExtents.X = 2;
    CHECK(Game.Tick({}) == EGameplayTickResult::Success);
    const auto Verify = [&](double X)
    {
        CHECK(Scene->FindEntityByGuid(Id(2)) == Pivot && Scene->FindEntityByGuid(Id(3)) == Leaf);
        const auto* Local = R.GetComponentConst<FLocalTransform3DComponent>(Pivot);
        const auto* World = R.GetComponentConst<FWorldTransform3DComponent>(Leaf);
        const auto* Bounds = R.GetComponentConst<FSceneBoundsComponent>(Leaf);
        CHECK(Local && Local->Value.Position.X == 2 && World && World->Absolute.Position.X == X);
        CHECK(Bounds && Bounds->LocalHalfExtents.X == 2);
        CHECK(Bounds->RelativeWorldAabb.Min.X == X - 2 && Bounds->RelativeWorldAabb.Max.X == X + 2);
        return true;
    };
    CHECK(Verify(12.5));
    Asset.Nodes[0].Local.Position[0] = 20;
    CHECK(Compose() && Apply() && Verify(22.5));

    // A newly created parent is referenced by an existing child. Its own
    // child keeps its transform parent but needs a new depth and world pose.
    Asset.Nodes[1].Parent = 4;
    Asset.Nodes.push_back(Node(4, 1, 5));
    CHECK(Compose() && Apply() && Verify(27.5));
    const auto Mount = Scene->FindEntityByGuid(Id(4));
    CHECK(Mount.IsValid() && Scene->GetParent(Mount) == Root && Scene->GetParent(Pivot) == Mount);
    CHECK(Scene->GetParent(Leaf) == Pivot && Instance.Stats().Created == 1);
    const auto* ParentLink = R.GetComponentConst<FHierarchyComponent>(Pivot);
    const auto* LeafLink = R.GetComponentConst<FHierarchyComponent>(Leaf);
    CHECK(ParentLink && ParentLink->Parent == Mount && ParentLink->Depth == 2);
    CHECK(LeafLink && LeafLink->Parent == Pivot && LeafLink->Depth == 3);
    std::vector<FEntity> Children;
    Scene->GetChildren(Root, Children);
    CHECK(Children.size() == 1 && Children.front() == Mount);
    Scene->GetChildren(Mount, Children);
    CHECK(Children.size() == 1 && Children.front() == Pivot);
    CHECK(Game.Tick({}) == EGameplayTickResult::Success && Verify(27.5));
    CHECK(Apply() && Instance.Stats().Edits == 0);

    // A valid edit to the root must not leak through a later local conflict.
    const auto Before = ReadState(R);
    Asset.Nodes[0].Local.Position[0] = 30;
    Asset.Nodes[1].Local.Position[0] = 3;
    CHECK(Compose() && !Apply() && !Error.empty() && ReadState(R) == Before && Verify(27.5));
    Asset.Nodes[1].Local.Position[0] = 1;
    Asset.Nodes[2].HalfExtents[0] = 3;
    CHECK(Compose() && !Apply() && !Error.empty() && ReadState(R) == Before && Verify(27.5));
    Asset.Nodes[2].HalfExtents[0] = 2;
    Asset.Nodes[1].Local.Position[0] = 2;
    CHECK(Compose() && Apply() && Verify(37.5));

    const auto Guest = Scene->SpawnNode({ 81, 11 }, {});
    CHECK(Guest.IsValid() && Scene->SetParent(Guest, Leaf));
    const auto Attached = ReadState(R);
    Asset.Nodes.erase(Asset.Nodes.begin() + 2);
    CHECK(Compose() && !Apply() && !Error.empty());
    CHECK(!Instance.Unload(*Scene, Error) && !Error.empty());
    CHECK(ReadState(R) == Attached && Scene->GetParent(Guest) == Leaf && Verify(37.5));
    CHECK(Scene->SetParent(Guest, KInvalidEntity) && Apply() && !R.IsAlive(Leaf));
    CHECK(Instance.Unload(*Scene, Error) && R.GetEntityCount() == 1 && R.IsAlive(Guest));
    CHECK(Scene->DestroyNode(Guest));
    Game.Shutdown();
    return true;
}

struct FSceneAssemblyContracts final : FEngineBase
{
    int OnRun() override
    {
        const bool Dimensions = TestDimensions();
        const bool Lifetime = TestPlacementLifetime();
        const bool ExternalDeletion = TestPendingExternalDeletion();
        const bool Batch = TestBatchAndOwnership();
        const bool Hierarchy = TestReparentAndConflicts();
        const bool Differential = MahoSceneDifferential::Run();
        return Dimensions && Lifetime && ExternalDeletion && Batch && Hierarchy && Differential ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FSceneAssemblyContracts)
