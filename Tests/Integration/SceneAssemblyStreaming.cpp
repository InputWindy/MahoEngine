// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <Runtime/Async/AsyncHost.h>
#include <SceneFeature/SceneAssembly.h>

#include <any>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace
{
using namespace Maho;
constexpr auto Dim = ESpaceDimType::Space3D;
constexpr FEntityGuid Placement{ 40, 50 };
constexpr FCellKey DoorCellKey{};

#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "SceneAssemblyStreaming line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

struct FDoorState { int Angle = 0; };
enum class ESource { MissingPrefab, UnknownSchema, Ready };

// Only the completed immutable plan crosses from GameplayCellLoader to the driver.
FCellAsyncLoadFn DoorLoader(ESource Source)
{
    return [Source](const FCellKey& Requested, const FCellDescriptor&, FCellLoadedPayload& Payload)
    {
        if (Requested != DoorCellKey) { return false; }
        FSceneAsset Room, Door;
        Room.Guid = { 1, 10 };
        Door.Guid = { 1, 20 };
        auto& Mount = Room.Nodes.emplace_back();
        Mount.Key = 10;
        Mount.Local.Position = { 32, 0, 32 };
        Mount.Prefab = Door.Guid;
        auto& Hinge = Door.Nodes.emplace_back();
        Hinge.Key = 20;
        Hinge.Components.push_back({ "Door", Source == ESource::UnknownSchema ? 2u : 1u, {} });
        const auto Resolve = [&](FAssetGuid Id) -> const FSceneAsset*
        {
            return Source != ESource::MissingPrefab && Id == Door.Guid ? &Door : nullptr;
        };
        FScenePlan Plan;
        std::string Error;
        if (!ComposeScene(Room, Placement, Resolve, Plan, Error)) { return false; }
        Payload.UserData = std::move(Plan);
        return true;
    };
}

bool TestStreaming(FTaskSystem& Tasks)
{
    // Driver-only state outlives every streaming callback, including on early exits.
    const auto DoorId = SceneNodeGuid(Placement, FScenePath{ 10, 20 });
    std::optional<TSceneAssembly<Dim>> Live;
    FEntityGuid SavedId{};
    FDoorState Saved;
    int Published = 0, Saves = 0, Rejected = 0;
    bool CleanupOk = true;
    TGameplayFramework<Dim> Game;
    auto* Scene = Game.AddFeature<TSceneFeature<Dim>>(FSceneFeatureDesc{ .bWorldPartition = true });
    CHECK(Scene && Game.Initialize({ "StreamingDoors" }));
    auto* Partition = Scene->GetPartition();
    auto* Bridge = Scene->GetStreamingBridge();
    CHECK(Partition && Bridge);
    auto& Registry = Game.GetRegistry();
    const auto Unrelated = Registry.CreateEntity();
    CHECK(Unrelated.IsValid());
    FGridDesc Grid;
    Grid.Name = "Hall";
    Grid.CellSize = 64;
    Grid.LoadingRange = 96;
    FCellDescriptor Cell;
    Cell.Key = DoorCellKey;
    Cell.Bounds = { { 0, -8, 0 }, { 64, 8, 64 } };
    CHECK(Partition->RegisterGrid(Grid) && Partition->RegisterCell(Cell));

    const auto Materialize = [Scene, &Live, &SavedId, &Saved, &Published, &Rejected, &CleanupOk](
        const FCellKey& Requested, FChunkGroupId Group, IECSRegistry& R, const FCellLoadedPayload& Payload)
    {
        const auto* Plan = std::any_cast<FScenePlan>(&Payload.UserData);
        if (!Plan || Requested != DoorCellKey || Live || Group == KGlobalChunkGroup || R.IsPartitionGroupActive(Group))
            throw std::logic_error("Unexpected cell materialization");
        const auto Bind = [SavedId, Saved](const FScenePlanNode& Node, FSceneRow& Row)
        {
            if (Node.Components.empty()) { return true; }
            const auto& Component = Node.Components.front();
            return Node.Components.size() == 1 && Component.Type == "Door" && Component.Version == 1
                && Row.Seed(Node.Guid == SavedId ? Saved : FDoorState{});
        };
        std::string Error;
        if (!Live.emplace().Apply(*Scene, *Plan, Bind, Error, Group))
        {
            // Check atomicity before the bridge has a chance to clean the group.
            if (Error.empty() || R.GetPartitionGroupEntityCount(Group) || Scene->GetStats().TrackedGuidCount)
                CleanupOk = false;
            ++Rejected;
            Live.reset();
            return false;
        }
        ++Published;
        return true;
    };
    Bridge->SetCellMaterializer(Materialize);
    Bridge->SetCellBeforeUnloadCallback([Scene, DoorId, &Live, &SavedId, &Saved, &Saves, &CleanupOk](
        const FCellKey&, FChunkGroupId Group, IECSRegistry& R)
    {
        if (!Live) { return; } // Failed materialization must never overwrite a prior save.
        const auto Door = Scene->FindEntityByGuid(DoorId);
        const auto* State = R.GetComponentConst<FDoorState>(Door);
        const auto* Id = R.GetComponentConst<FEntityGuidComponent>(Door);
        if (!State || !Id || Id->Guid != DoorId || R.IsPartitionGroupActive(Group)
            || R.GetEntityPartitionGroup(Door) != Group)
        {
            CleanupOk = false;
            return;
        }
        SavedId = Id->Guid;
        Saved = *State;
        ++Saves;
    });
    Bridge->SetCellAfterUnloadCallback([Scene, &Live, &CleanupOk](
        const FCellKey&, FChunkGroupId Group, IECSRegistry& R)
    {
        // WorldPartition owns group destruction. Discard this residency's
        // controller and reconcile the scene index after that single deletion.
        const auto Pruned = Scene->ReconcileDeletedEntities();
        if (Pruned != (Live ? 2u : 0u) || R.GetPartitionGroupEntityCount(Group)) { CleanupOk = false; }
        Live.reset();
    });

    FStreamingSourceDesc Player;
    Player.Name = "Observer";
    const auto Move = [&](double X, bool Activate)
    {
        Player.Location = { X, 0, 32 };
        Player.bActivate = Activate;
        Partition->SetStreamingSources({ &Player, 1 });
    };
    FGameplayFrameParams Frame;
    Frame.Tasks = &Tasks;
    const auto Tick = [&]
    {
        Tasks.Advance(++Frame.FrameNumber);
        Frame.FocusWorldPos = Player.Location;
        return Game.Tick(Frame) == EGameplayTickResult::Success;
    };
    const auto Empty = [&]
    {
        return CleanupOk && !Live && Partition->GetCellState(DoorCellKey) == ECellStateType::Unloaded
            && Bridge->FindCellChunkGroup(DoorCellKey) == KGlobalChunkGroup && !Scene->FindEntityByGuid(DoorId).IsValid()
            && Scene->GetStats().TrackedGuidCount == 0 && Registry.IsAlive(Unrelated) && Registry.GetEntityCount() == 1;
    };

    // An unresolved dependency returns the request to Unloaded. The next
    // frame can retry without publishing an incomplete mount or an empty save.
    Move(32, false);
    Bridge->SetCellLoader(DoorLoader(ESource::MissingPrefab));
    CHECK(Tick());
    Bridge->FlushAsyncCellLoads();
    CHECK(Empty() && Published == 0 && Saves == 0 && Partition->GetStats().LastLoadFailureCount == 1);
    Bridge->SetCellLoader(DoorLoader(ESource::Ready));
    CHECK(Tick());
    Bridge->FlushAsyncCellLoads();
    const auto InitialGen = Partition->GetCellLoadGeneration(DoorCellKey);
    const auto FirstGroup = Bridge->FindCellChunkGroup(DoorCellKey);
    const auto First = Scene->FindEntityByGuid(DoorId);
    CHECK(InitialGen && First.IsValid() && FirstGroup != KGlobalChunkGroup);
    CHECK(Partition->GetCellState(DoorCellKey) == ECellStateType::Loaded && Live && Published == 1);
    CHECK(Registry.GetPartitionGroupEntityCount(FirstGroup) == 2 && !Registry.IsPartitionGroupActive(FirstGroup));
    CHECK(Registry.Query().WithAll<FDoorState>().Count() == 0);
    CHECK(Registry.Query().WithInactive().WithAll<FDoorState>().Count() == 1);
    Move(32, true);
    CHECK(Tick() && Partition->GetCellState(DoorCellKey) == ECellStateType::Activated);
    CHECK(Registry.Query().WithAll<FDoorState>().Count() == 1);
    {
        auto* State = Registry.GetComponent<FDoorState>(First);
        CHECK(State && State->Angle == 0);
        State->Angle = 74;
    }
    Move(32, false);
    CHECK(Tick() && Partition->GetCellState(DoorCellKey) == ECellStateType::Loaded);
    CHECK(!Registry.IsPartitionGroupActive(FirstGroup) && Registry.IsAlive(First) && Saves == 0);
    Move(4096, false);
    CHECK(Tick() && Empty() && !Registry.IsAlive(First));
    CHECK(Saves == 1 && SavedId == DoorId && Saved.Angle == 74);

    // Cancel a request before the driver consumes its asynchronous result.
    Move(32, true);
    CHECK(Partition->UpdateStreaming(1, 1, 1) == 1);
    const auto Abandoned = Partition->GetCellLoadGeneration(DoorCellKey);
    CHECK(Abandoned > InitialGen && Partition->GetCellState(DoorCellKey) == ECellStateType::Loading);
    Move(4096, false);
    CHECK(Partition->UpdateStreaming(1, 1, 1) == 1 && Empty());
    Bridge->FlushAsyncCellLoads();
    CHECK(Bridge->GetCompletionStats().Stale == 1 && Empty());

    // Precompose an incompatible definition and deliver it synchronously so
    // both completions are consumed inside the same Game.Tick, in key order.
    FCellLoadedPayload Bad;
    Bad.Key = DoorCellKey;
    CHECK(DoorLoader(ESource::UnknownSchema)(DoorCellKey, Cell, Bad));
    FCellDescriptor Adjacent;
    Adjacent.Key.CoordX = 1;
    Adjacent.Bounds = { { 64, -8, 0 }, { 128, 8, 64 } };
    CHECK(Partition->RegisterCell(Adjacent));
    Bridge->SetCellLoader({});
    Bridge->SetCellMaterializer([Materialize, Bad = std::move(Bad), Other = Adjacent.Key](
        const FCellKey& Requested, FChunkGroupId Group, IECSRegistry& R, const FCellLoadedPayload&)
    {
        if (Requested == Other) { return R.CreateEntityInPartition(Group).IsValid(); }
        return Materialize(Requested, Group, R, Bad);
    });
    Move(32, true);
    CHECK(Tick());
    const auto Stats = Bridge->GetCompletionStats();
    CHECK(Stats.Retired == 2 && Stats.Failed == 1 && Stats.Materialized == 1 && !Stats.Outstanding);
    CHECK(Rejected == 1 && CleanupOk && !Live && Published == 1 && Saves == 1 && Saved.Angle == 74);
    CHECK(Partition->GetCellState(DoorCellKey) == ECellStateType::Unloaded);
    CHECK(Bridge->FindCellChunkGroup(DoorCellKey) == KGlobalChunkGroup && !Scene->FindEntityByGuid(DoorId).IsValid());
    CHECK(Partition->GetCellState(Adjacent.Key) == ECellStateType::Loaded);
    CHECK(Registry.GetPartitionGroupEntityCount(Bridge->FindCellChunkGroup(Adjacent.Key)) == 1);
    CHECK(Partition->UnregisterCell(Adjacent.Key) && Empty());

    // Correct the input. The very next frame of this world can retry the cell.
    Bridge->SetCellMaterializer(Materialize);
    Bridge->SetCellLoader(DoorLoader(ESource::Ready));
    CHECK(Tick());
    Bridge->FlushAsyncCellLoads();
    CHECK(Partition->GetCellLoadGeneration(DoorCellKey) > Abandoned);
    CHECK(Tick() && Partition->GetCellState(DoorCellKey) == ECellStateType::Activated);
    const auto Reloaded = Scene->FindEntityByGuid(DoorId);
    CHECK(Live && Published == 2 && Reloaded.IsValid() && Reloaded != First && !Registry.IsAlive(First));
    CHECK(Registry.GetEntityPartitionGroup(Reloaded) == Bridge->FindCellChunkGroup(DoorCellKey));
    CHECK(Registry.Query().WithAll<FDoorState>().Count() == 1 && Registry.IsAlive(Unrelated));
    {
        auto* State = Registry.GetComponent<FDoorState>(Reloaded);
        CHECK(State && State->Angle == 74);
        State->Angle = 12;
    }
    Game.Shutdown(); // Shutdown also retires a currently active placement.
    CHECK(CleanupOk && !Live && Saves == 2 && SavedId == DoorId && Saved.Angle == 12);
    return true;
}

struct FSceneAssemblyStreaming final : FEngineBase
{
    int OnRun() override { return TestStreaming(TaskSystem()) ? 0 : 1; }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FSceneAssemblyStreaming)
