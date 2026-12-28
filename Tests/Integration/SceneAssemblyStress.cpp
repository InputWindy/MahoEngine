// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <SceneFeature/SceneAssembly.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <variant>
#include <vector>

namespace
{
using namespace Maho;
constexpr auto Dim = ESpaceDimType::Space3D;
constexpr FEntityGuid HallId{ 22, 44 };
constexpr FAssetGuid OakMesh{ 5, 10 }, WalnutMesh{ 5, 11 };
constexpr std::uint64_t DoorKey = 11, PanelKey = 21;
constexpr std::size_t Rounds = MAHO_BUILD_DEVELOPMENT ? 3 : 20;

#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "SceneAssemblyStress line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

struct FDoor { FEntityGuid Leaf; std::int64_t Resistance; };
struct FDoorState { int Angle = 0; };
struct FPanel { FAssetGuid Mesh; };

FEntityGuid DoorGuid(std::uint64_t Key)
{
    return SceneNodeGuid(HallId, std::array{ Key, DoorKey });
}

FSceneBinder DoorBinder(FEntityGuid SavedDoor = {}, FDoorState Saved = {})
{
    return [=](const FScenePlanNode& Node, FSceneRow& Row)
    {
        if (Node.Components.empty()) { return Node.Bindings.empty(); }
        if (Node.Components.size() != 1 || Node.Components.front().Fields.size() != 1) { return false; }
        const auto& Component = Node.Components.front();
        const auto& Field = Component.Fields.front();
        if (Component.Type == "Panel" && Field.Name == "Mesh" && Node.Bindings.empty())
        {
            const auto* Mesh = std::get_if<FAssetGuid>(&Field.Value);
            return Mesh && Row.Set(FPanel{ *Mesh });
        }
        const auto* Resistance = std::get_if<std::int64_t>(&Field.Value);
        return Component.Type == "Door" && Field.Name == "Resistance" && Resistance
            && Node.Bindings.size() == 1 && Node.Bindings.front().Role == "Leaf"
            && Row.Set(FDoor{ Node.Bindings.front().Target, *Resistance })
            && Row.Seed(Node.Guid == SavedDoor ? Saved : FDoorState{}, Component.Version);
    };
}

struct FDefinitions
{
    FSceneAsset Hall, Door, Panel;

    explicit FDefinitions(std::uint64_t Count)
    {
        Hall.Guid = { 1, 1 };
        Door.Guid = { 1, 2 };
        Panel.Guid = { 1, 3 };
        Hall.Nodes.resize(Count);
        for (std::uint64_t Key = 1; Key <= Count; ++Key)
        {
            auto& Mount = Hall.Nodes[Key - 1];
            Mount.Key = Key;
            Mount.Local.Position[0] = static_cast<double>(Key) * 2;
            Mount.Prefab = Door.Guid;
        }
        auto& Hinge = Door.Nodes.emplace_back();
        Hinge.Key = DoorKey;
        Hinge.Prefab = Panel.Guid;
        Hinge.Local.Position[0] = .5;
        Hinge.Components.push_back({ "Door", 1, { { "Resistance", std::int64_t{ 7 } } } });
        Hinge.Roles.push_back({ "Leaf", "Panel" });
        Door.Bindings.push_back({ { DoorKey }, "Leaf", { DoorKey, PanelKey } });
        auto& Leaf = Panel.Nodes.emplace_back();
        Leaf.Key = PanelKey;
        Leaf.Local.Position[0] = .25;
        Leaf.Components.push_back({ "Panel", 1, { { "Mesh", OakMesh } } });
    }

    bool Compose(FScenePlan& Plan) const
    {
        std::string Error;
        const auto Resolve = [this](FAssetGuid Id) -> const FSceneAsset*
        {
            if (Id == Door.Guid) { return &Door; }
            return Id == Panel.Guid ? &Panel : nullptr;
        };
        if (ComposeScene(Hall, HallId, Resolve, Plan, Error)) { return true; }
        std::fprintf(stderr, "ComposeScene failed: %s\n", Error.c_str());
        return false;
    }
};

struct FTimings
{
    std::vector<double> Ms;

    bool Measure(auto&& Work)
    {
        using FClock = std::chrono::steady_clock;
        const auto Start = FClock::now();
        const bool Ok = Work();
        const auto Elapsed = FClock::now() - Start;
        Ms.push_back(std::chrono::duration<double, std::milli>(Elapsed).count());
        return Ok;
    }

    void Report(std::size_t Count, const char* Name)
    {
        std::sort(Ms.begin(), Ms.end());
        const auto Percentile = [&](std::size_t P) { return Ms[(Ms.size() * P - 1) / 100]; };
        std::printf("scene doors=%zu entities=%zu stage=%s samples=%zu p50_ms=%.3f p95_ms=%.3f\n",
            Count, 3 * Count, Name, Ms.size(), Percentile(50), Percentile(95));
    }
};

// Check every placement against its authored path, independently of traversal order.
bool VerifyDoors(const TSceneFeature<Dim>& Scene, const IECSRegistry& Registry,
    std::size_t Count, FAssetGuid Mesh)
{
    CHECK(Registry.GetEntityCount() == Count * 3 && Scene.GetStats().TrackedGuidCount == Count * 3);
    for (std::uint64_t Key = 1; Key <= Count; ++Key)
    {
        const auto Mount = Scene.FindEntityByGuid(SceneNodeGuid(HallId, std::array{ Key }));
        const auto Controller = Scene.FindEntityByGuid(DoorGuid(Key));
        const auto Expected = SceneNodeGuid(HallId, std::array{ Key, DoorKey, PanelKey });
        const auto Leaf = Scene.FindEntityByGuid(Expected);
        CHECK(Mount.IsValid() && Controller.IsValid() && Leaf.IsValid());
        CHECK(Scene.GetParent(Controller) == Mount && Scene.GetParent(Leaf) == Controller);
        const auto* Spec = Registry.GetComponentConst<FDoor>(Controller);
        const auto* State = Registry.GetComponentConst<FDoorState>(Controller);
        const auto* Panel = Registry.GetComponentConst<FPanel>(Leaf);
        const auto* World = Registry.GetComponentConst<FWorldTransform3DComponent>(Leaf);
        const bool Special = Key == Count / 2;
        CHECK(Spec && Spec->Leaf == Expected && Spec->Resistance == (Special ? 35 : 7));
        CHECK(State && State->Angle == (Special ? 65 : 0));
        CHECK(Panel && Panel->Mesh == Mesh);
        CHECK(World && World->Absolute.Position.X == static_cast<double>(Key) * 2 + .75);
    }
    return true;
}

bool Stress(std::size_t Count)
{
    TGameplayFramework<Dim> Game;
    auto* Scene = Game.AddFeature<TSceneFeature<Dim>>();
    CHECK(Scene && Game.Initialize());
    auto& Registry = Game.GetRegistry();
    const IECSRegistry& Read = Registry;
    TSceneAssembly<Dim> Instance;
    const auto Bind = DoorBinder();
    std::string Error;
    const auto Apply = [&](const FScenePlan& Plan)
    {
        if (Instance.Apply(*Scene, Plan, Bind, Error)) { return true; }
        std::fprintf(stderr, "Assembly failed: %s\n", Error.c_str());
        return false;
    };

    FDefinitions Data(Count);
    const std::uint64_t Special = Count / 2;
    const auto SpecialId = DoorGuid(Special);
    const FSceneOverride Change{ { Special, DoorKey }, "Door", { "Resistance", std::int64_t{ 35 } } };
    // Keep composition and application costs separate. Each sparse sample starts
    // with a freshly assembled hall, one open door and the same immutable edit.
    FScenePlan Changed;
    Data.Hall.Overrides.push_back(Change);
    CHECK(Data.Compose(Changed));
    Data.Hall.Overrides.clear();
    FTimings Compose, Batch, Repeat, Sparse;
    for (std::size_t I = 0; I < Rounds; ++I)
    {
        FScenePlan Base;
        CHECK(Compose.Measure([&] { return Data.Compose(Base); }));
        CHECK(Base.Nodes().size() == Count * 3);
        CHECK(Batch.Measure([&] { return Apply(Base); }));
        CHECK(Instance.Stats().Created == Count * 3 && Registry.GetEntityCount() == Count * 3);
        const auto Controller = Scene->FindEntityByGuid(SpecialId);
        {
            const auto* Original = Registry.GetComponentConst<FDoor>(Controller);
            auto* State = Registry.GetComponent<FDoorState>(Controller);
            CHECK(Original && Original->Resistance == 7 && State && State->Angle == 0);
            State->Angle = 65;
        }
        const auto Writes = Registry.GetComponentWriteVersion();
        const auto Events = Registry.GetLifecycleEventSequence();
        CHECK(Repeat.Measure([&] { return Apply(Base); }));
        CHECK(Instance.Stats().Edits == 0 && Instance.Stats().Unchanged == Count * 3);
        CHECK(Registry.GetComponentWriteVersion() == Writes && Registry.GetLifecycleEventSequence() == Events);
        CHECK(Sparse.Measure([&] { return Apply(Changed); }));
        CHECK(Instance.Stats().Updated == 1 && Instance.Stats().Edits == 1);
        CHECK(Instance.Stats().Unchanged == Count * 3 - 1 && Registry.GetComponentWriteVersion() > Writes);
        CHECK(Registry.GetLifecycleEventSequence() == Events && Scene->FindEntityByGuid(SpecialId) == Controller);
        CHECK(Read.Query().WithChangedSinceVersion<FDoor>(Writes).ChunkCount() == 1);
        CHECK(Read.Query().WithChangedSinceVersion<FDoorState>(Writes).ChunkCount() == 0);
        CHECK(Read.Query().WithChangedSinceVersion<FPanel>(Writes).ChunkCount() == 0);
        {
            const auto* Edited = Registry.GetComponentConst<FDoor>(Controller);
            const auto* State = Registry.GetComponentConst<FDoorState>(Controller);
            CHECK(Edited && Edited->Resistance == 35 && State && State->Angle == 65);
        }
        if (I + 1 < Rounds)
        {
            CHECK(Instance.Unload(*Scene, Error));
            CHECK(Registry.GetEntityCount() == 0 && !Registry.IsAlive(Controller));
        }
    }
    Compose.Report(Count, "compose");
    Batch.Report(Count, "batch_apply");
    Repeat.Report(Count, "repeat_apply");
    Sparse.Report(Count, "one_door_apply");

    const auto Survivor = Scene->FindEntityByGuid(SpecialId);
    Data.Hall.Overrides.push_back(Change);
    std::reverse(Data.Hall.Nodes.begin(), Data.Hall.Nodes.end());
    FScenePlan Next;
    const auto Ordered = Registry.GetWriteVersion();
    CHECK(Data.Compose(Next) && Apply(Next));
    CHECK(Instance.Stats().Edits == 0 && Registry.GetWriteVersion() == Ordered);
    CHECK(Game.Tick({}) == EGameplayTickResult::Success && VerifyDoors(*Scene, Registry, Count, OakMesh));

    // An incompatible state schema cannot publish even part of the new art.
    Data.Panel.Nodes.front().Components.front().Fields.front().Value = WalnutMesh;
    Data.Door.Nodes.front().Components.front().Version = 2;
    const auto BeforeFailure = Registry.GetWriteVersion();
    CHECK(Data.Compose(Next) && !Instance.Apply(*Scene, Next, Bind, Error) && !Error.empty());
    CHECK(Registry.GetWriteVersion() == BeforeFailure && VerifyDoors(*Scene, Registry, Count, OakMesh));
    Data.Door.Nodes.front().Components.front().Version = 1;
    CHECK(Data.Compose(Next) && Apply(Next));
    CHECK(Instance.Stats().Updated == Count && Instance.Stats().Edits == Count);
    CHECK(Read.Query().WithChangedSinceVersion<FDoor>(BeforeFailure).ChunkCount() == 0);
    CHECK(Read.Query().WithChangedSinceVersion<FDoorState>(BeforeFailure).ChunkCount() == 0);
    CHECK(Game.Tick({}) == EGameplayTickResult::Success && VerifyDoors(*Scene, Registry, Count, WalnutMesh));

    const auto Retired = Scene->FindEntityByGuid(DoorGuid(Count));
    const auto RemovedMount = Data.Hall.Nodes.front();
    Data.Hall.Nodes.erase(Data.Hall.Nodes.begin());
    CHECK(Data.Compose(Next) && Apply(Next));
    CHECK(Instance.Stats().Removed == 3 && Registry.GetEntityCount() == (Count - 1) * 3);
    CHECK(!Registry.IsAlive(Retired) && !Scene->FindEntityByGuid(DoorGuid(Count)).IsValid());
    Data.Hall.Nodes.push_back(RemovedMount);
    CHECK(Data.Compose(Next) && Apply(Next));
    CHECK(Instance.Stats().Created == 3 && !Registry.IsAlive(Retired));
    CHECK(Scene->FindEntityByGuid(SpecialId) == Survivor);
    CHECK(Game.Tick({}) == EGameplayTickResult::Success && VerifyDoors(*Scene, Registry, Count, WalnutMesh));

    // Project-owned save data is keyed by stable identity, never by the retired handle.
    FDoorState Saved;
    {
        const auto* State = Registry.GetComponentConst<FDoorState>(Survivor);
        CHECK(State && State->Angle == 65);
        Saved = *State;
    }
    CHECK(Instance.Unload(*Scene, Error) && Registry.GetEntityCount() == 0);
    CHECK(Instance.Apply(*Scene, Next, DoorBinder(SpecialId, Saved), Error, KGlobalChunkGroup, 2));
    CHECK(!Registry.IsAlive(Survivor) && Scene->FindEntityByGuid(SpecialId) != Survivor);
    CHECK(Game.Tick({}) == EGameplayTickResult::Success && VerifyDoors(*Scene, Registry, Count, WalnutMesh));
    CHECK(Instance.Unload(*Scene, Error));
    CHECK(Registry.GetEntityCount() == 0 && Scene->GetStats().TrackedGuidCount == 0);
    Game.Shutdown();
    return true;
}

struct FSceneAssemblyStress final : FEngineBase
{
    int OnRun() override { return Stress(1'000) && Stress(10'000) ? 0 : 1; }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FSceneAssemblyStress)
