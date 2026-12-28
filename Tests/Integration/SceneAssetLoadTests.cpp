// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <Asset/IAsset.h>
#include <Asset/SceneAssetCodec.h>
#include <Runtime/EngineBase.h>
#include <SceneFeature/SceneComposition.h>
#include <VFS/IVFS.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace
{
using namespace Maho;

#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "SceneAssetLoad line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

constexpr FAssetGuid RoomId{ 1, 100 };
constexpr FAssetGuid DoorId{ 2, 100 };
constexpr FAssetGuid LeafId{ 3, 100 };
constexpr FEntityGuid Instance{ 4, 100 };
constexpr std::string_view Root = "/SceneTest";
constexpr std::string_view RoomPath = "/SceneTest/Room.masset";

bool WriteScene(IVirtualFileSystem& Vfs, std::string_view Path, const FSceneAsset& Scene)
{
    std::vector<std::byte> Bytes;
    CHECK(BuildSceneAssetFileImage(Scene, Path, Bytes));
    CHECK(Vfs.WriteFile(Path, Bytes));
    return true;
}

bool WriteRoomAndDoor(IVirtualFileSystem& Vfs)
{
    FSceneAsset Room;
    Room.Guid = RoomId;
    FSceneNode Left;
    Left.Key = 10;
    Left.Local.Position[0] = -4.0;
    Left.Prefab = DoorId;
    auto Right = Left;
    Right.Key = 20;
    Right.Local.Position[0] = 4.0;
    Room.Nodes = { Right, Left };
    Room.Overrides.push_back({ { 20, 2, 3 }, "Panel", { "Wood", std::string("Walnut") } });

    FSceneAsset Door;
    Door.Guid = DoorId;
    FSceneNode Controller;
    Controller.Key = 1;
    Controller.Components.push_back({ "Door", 1, { { "Locked", false } } });
    Controller.Roles.push_back({ "Leaf", "Panel" });
    FSceneNode Hinge;
    Hinge.Key = 2;
    Hinge.Parent = Controller.Key;
    Hinge.Prefab = LeafId;
    Door.Nodes = { Controller, Hinge };
    Door.Bindings.push_back({ { 1 }, "Leaf", { 2, 3 } });
    Door.Overrides.push_back({ { 2, 3 }, "Panel", { "Wood", std::string("Oak") } });

    return WriteScene(Vfs, RoomPath, Room) && WriteScene(Vfs, "/SceneTest/WoodenDoor.masset", Door);
}

FSceneAsset MakeLeaf()
{
    FSceneAsset Leaf;
    Leaf.Guid = LeafId;
    FSceneNode Panel;
    Panel.Key = 3;
    Panel.Components.push_back({ "Panel", 1, { { "Wood", std::string("Pine") } } });
    Leaf.Nodes.push_back(Panel);
    return Leaf;
}

bool ReadRoomAndDoor(IAssetService& Assets, FSceneAsset& Room, FSceneAsset& Door)
{
    FAssetRecord Record;
    CHECK(Assets.FindRecordByPath(RoomPath, Record) && Record.Guid == RoomId);
    CHECK(Record.AssetType == EAssetType::WorldCell);
    CHECK(Record.Dependencies.size() == 1 && Record.Dependencies.front() == DoorId);

    // Two readers share the room. The second reader must still own the
    // prefetched door after the first reader releases its handle.
    const auto First = Assets.LoadSync(Record.Guid);
    CHECK(First.IsValid());
    const auto Second = Assets.LoadSync(Record.Guid);
    const bool Released = Assets.Release(First);
    const auto Evicted = Assets.CollectGarbage();
    const auto RoomObject = Assets.GetAsset(Second);
    const auto DoorObject = Assets.FindLoadedAsset(Record.Dependencies.front());
    const bool Decoded = RoomObject && DoorObject && ReadSceneAsset(*RoomObject, Room)
        && ReadSceneAsset(*DoorObject, Door);
    CHECK(Second.IsValid() && Assets.Release(Second));
    CHECK(Released && Evicted == 0 && Decoded);
    CHECK(Room.Guid == RoomId && Door.Guid == DoorId);
    return true;
}

bool LoadAndCompose(IVirtualFileSystem& Vfs, IAssetService& Assets, FScenePlan& Plan)
{
    CHECK(WriteRoomAndDoor(Vfs));
    CHECK(Assets.ScanContentRoot(Root) == 2);
    FSceneAsset Room, Door, Leaf;
    CHECK(ReadRoomAndDoor(Assets, Room, Door));
    CHECK(Assets.CollectGarbage() == 2);
    CHECK(!Assets.FindLoadedAsset(RoomId) && !Assets.FindLoadedAsset(DoorId));

    // Only the direct dependency was prefetched. A missing nested definition
    // must leave the plan unpublished until its own file becomes available.
    FAssetRecord DoorRecord, LeafRecord;
    CHECK(Assets.FindRecordByGuid(Door.Guid, DoorRecord));
    CHECK(DoorRecord.Dependencies.size() == 1 && DoorRecord.Dependencies.front() == LeafId);
    const auto Nested = DoorRecord.Dependencies.front();
    CHECK(!Assets.FindRecordByGuid(Nested, LeafRecord));
    const auto Resolve = [&](FAssetGuid Guid) -> const FSceneAsset*
    {
        if (Guid == Door.Guid) { return &Door; }
        return Guid == Leaf.Guid && Leaf.Guid.IsValid() ? &Leaf : nullptr;
    };
    std::string Error;
    CHECK(!ComposeScene(Room, Instance, Resolve, Plan, Error));
    CHECK(!Error.empty() && !Plan.Instance().IsValid() && Plan.Nodes().empty());

    CHECK(WriteScene(Vfs, "/SceneTest/Leaf.masset", MakeLeaf()));
    CHECK(Assets.ScanContentRoot(Root) == 3 && Assets.FindRecordByGuid(Nested, LeafRecord));
    const auto Handle = Assets.LoadSync(Nested);
    CHECK(Handle.IsValid());
    {
        const auto Object = Assets.GetAsset(Handle);
        const bool Decoded = Object && ReadSceneAsset(*Object, Leaf);
        CHECK(Assets.Release(Handle));
        CHECK(Decoded && Leaf.Guid == Nested);
    }
    CHECK(Assets.CollectGarbage() == 1 && !Assets.FindLoadedAsset(Nested));
    if (!ComposeScene(Room, Instance, Resolve, Plan, Error))
    {
        std::fprintf(stderr, "Wooden door composition failed: %s\n", Error.c_str());
        return false;
    }
    CHECK(Leaf == MakeLeaf());
    return true;
}

bool CheckDoor(const FScenePlan& Plan, std::uint64_t Key, double X, std::string_view Wood)
{
    const auto* Mount = Plan.Find(SceneNodeGuid(Instance, FScenePath{ Key }));
    const auto* Controller = Plan.Find(SceneNodeGuid(Instance, FScenePath{ Key, 1 }));
    const auto* Hinge = Plan.Find(SceneNodeGuid(Instance, FScenePath{ Key, 2 }));
    const auto* Leaf = Plan.Find(SceneNodeGuid(Instance, FScenePath{ Key, 2, 3 }));
    CHECK(Mount && Controller && Hinge && Leaf);
    CHECK(Mount->Definition == RoomId && Mount->Local.Position[0] == X);
    CHECK(Controller->Definition == DoorId && Controller->Parent == Mount->Guid);
    CHECK(Hinge->Parent == Controller->Guid && Leaf->Parent == Hinge->Guid);
    CHECK(Controller->Bindings.size() == 1 && Controller->Bindings.front().Role == "Leaf");
    CHECK(Controller->Bindings.front().Target == Leaf->Guid && Leaf->Definition == LeafId);
    CHECK(Leaf->Components.size() == 1 && Leaf->Components.front().Type == "Panel");
    const auto& Fields = Leaf->Components.front().Fields;
    CHECK(Fields.size() == 1 && Fields.front().Name == "Wood");
    CHECK(Fields.front().Value == FSceneValue(std::string(Wood)));
    return true;
}

bool TestWoodenDoors()
{
    FScenePlan Plan;
    {
        auto Vfs = GetVFS();
        auto Assets = GetAssetService();
        CHECK(Vfs && Assets);
        const auto Mount = Vfs->MountMemory(Root);
        CHECK(Mount.IsValid());
        const bool Composed = LoadAndCompose(*Vfs, *Assets, Plan);
        Assets->ClearRegistry();
        CHECK(Vfs->Unmount(Mount));
        CHECK(Composed && Assets->GetStats().ResidentAssets == 0);
    }
    // The plan owns its values after every source, asset handle and lease is gone.
    CHECK(Plan.Instance() == Instance && Plan.Nodes().size() == 8);
    CHECK(CheckDoor(Plan, 10, -4.0, "Oak"));
    CHECK(CheckDoor(Plan, 20, 4.0, "Walnut"));
    return true;
}

class FSceneAssetLoadTests final : public FEngineBase
{
    int OnRun() override { return TestWoodenDoors() ? 0 : 1; }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FSceneAssetLoadTests)
