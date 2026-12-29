// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <Asset/IAsset.h>
#include <Asset/SceneAssetCodec.h>
#include <AssetCompiler/AssetCompiler.h>
#include <Runtime/EngineBase.h>
#include <SceneFeature/SceneComposition.h>
#include <VFS/IVFS.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::AssetCompiler;
namespace Fs = std::filesystem;
using FClock = std::chrono::steady_clock;
using FBytes = std::vector<std::byte>;

#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "SceneCompiler line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

constexpr FAssetGuid RoomId{ 1, 100 };
constexpr FAssetGuid DoorId{ 2, 100 };
constexpr FEntityGuid Instance{ 3, 100 };

bool Write(const Fs::path& File, std::span<const std::byte> Bytes)
{
    std::ofstream Out(File, std::ios::binary | std::ios::trunc);
    Out.write(reinterpret_cast<const char*>(Bytes.data()), static_cast<std::streamsize>(Bytes.size()));
    Out.close();
    return Out.good();
}

bool Text(const Fs::path& File, std::string_view Value)
{
    return Write(File, std::as_bytes(std::span(Value)));
}

FBytes Read(const Fs::path& File)
{
    std::ifstream Input(File, std::ios::binary | std::ios::ate);
    const auto Size = static_cast<std::streamoff>(Input.tellg());
    if (Size <= 0) { return {}; }
    FBytes Bytes(static_cast<std::size_t>(Size));
    Input.seekg(0);
    if (!Input.read(reinterpret_cast<char*>(Bytes.data()), Size)) { return {}; }
    return Bytes;
}

FSceneAsset MakeRoom()
{
    FSceneAsset Room;
    Room.Guid = RoomId;
    FSceneNode Mount;
    Mount.Key = 10;
    Mount.Prefab = DoorId;
    Room.Nodes.push_back(Mount);
    Mount.Key = 20;
    Mount.Local.Position[0] = 4;
    Room.Nodes.push_back(Mount);
    Room.Overrides.push_back({ { 20, 1 }, "Panel", { "Wood", std::string("Walnut") } });
    return Room;
}

bool LoadPak(const Fs::path& Pak)
{
    auto Vfs = GetVFS();
    auto Assets = GetAssetService();
    CHECK(Vfs && Assets);
    const auto Mount = Vfs->MountPak("/Content", Pak.string(), 10);
    CHECK(Mount.IsValid());
    CHECK(Assets->ScanContentRoot("/Content") == 2);
    FAssetRecord Record;
    CHECK(!Assets->FindRecordByPath("/Content/Old.masset", Record));
    CHECK(Assets->FindRecordByPath("/Content/Room.masset", Record) && Record.Guid == RoomId);
    CHECK(Record.Dependencies == std::vector<FAssetGuid>{ DoorId });
    FSceneAsset Room, Door;
    const auto Handle = Assets->LoadSync(RoomId);
    CHECK(Handle.IsValid());
    {
        const auto A = Assets->GetAsset(Handle);
        const auto B = Assets->FindLoadedAsset(DoorId);
        CHECK(A && B && ReadSceneAsset(*A, Room) && ReadSceneAsset(*B, Door));
    }
    CHECK(Assets->Release(Handle) && Assets->CollectGarbage() == 2);
    Assets->ClearRegistry();
    CHECK(Vfs->Unmount(Mount));
    FScenePlan Plan;
    std::string Error;
    CHECK(ComposeScene(Room, Instance, [&](FAssetGuid Id) { return Id == DoorId ? &Door : nullptr; }, Plan, Error));
    CHECK(Plan.Nodes().size() == 4);
    for (const auto Key : { 10u, 20u })
    {
        const auto* Panel = Plan.Find(SceneNodeGuid(Instance, FScenePath{ Key, 1 }));
        CHECK(Panel && Panel->Components.size() == 1 && Panel->Components[0].Fields.size() == 1);
        CHECK(Panel->Components[0].Fields[0].Value == FSceneValue(std::string(Key == 10 ? "Oak" : "Walnut")));
    }
    return true;
}

bool RoundTrip(const Fs::path& Root)
{
    const auto Src = Root / "Source";
    const auto Out = Root / "Cooked";
    const auto Pak = Root / "Doors.mpak";
    CHECK(Fs::create_directories(Src / "Rooms"));
    FCompileOptions Options;
    Options.DdcDirectory = Root / "Cache";
    FBytes Bytes;
    const auto Room = MakeRoom();
    CHECK(SerializeSceneAsset(Room, Bytes) && Write(Src / "Old.mcell", Bytes));
    CHECK(DetectAssetTypeFromExtension("Old.mcell") == EAssetType::WorldCell);
    const auto First = CompileSingleFile(Src / "Old.mcell", Src, Out, Options);
    CHECK(First.bSucceeded && First.Outputs.size() == 1 && First.Outputs[0].Guid == RoomId);
    CHECK(Fs::exists(Src / "Old.mcell.meta"));
    Fs::rename(Src / "Old.mcell", Src / "Room.mcell");
    FSceneAsset Door;
    Door.Guid = DoorId;
    FSceneNode Leaf;
    Leaf.Key = 1;
    Leaf.Components.push_back({ "Panel", 1, { { "Wood", std::string("Oak") } } });
    Door.Nodes.push_back(Leaf);
    CHECK(SerializeSceneAsset(Door, Bytes) && Write(Src / "Rooms" / "Door.MCELL", Bytes));
    const auto Cold = CompileDirectory(Src, Out, Options, Pak);
    CHECK(Cold.bSucceeded && Cold.AssetsProduced == 2 && Cold.DdcStepBHits == 0);
    const auto Expected = Read(Pak);
    const auto Warm = CompileDirectory(Src, Out, Options, Pak);
    CHECK(Warm.bSucceeded && Warm.DdcStepBHits == 2 && Warm.DdcStepAHits == 0);
    CHECK(Read(Pak) == Expected && LoadPak(Pak));

    for (const auto& Entry : Fs::directory_iterator(Options.DdcDirectory / "SceneStepB"))
    {
        auto Damaged = Read(Entry.path());
        CHECK(Damaged.size() > 8);
        Damaged[2] ^= std::byte{ 1 };
        CHECK(Write(Entry.path(), Damaged));
    }
    const auto Repair = CompileDirectory(Src, Out, Options, Pak);
    CHECK(Repair.bSucceeded && Repair.DdcStepBHits == 0 && Read(Pak) == Expected);
    CHECK(!CompileDirectory(Src, Out, Options).bSucceeded);
    CHECK(Fs::remove(Out / "Old.masset"));
    Options.bEnableCompression = false;
    const auto Raw = CompileDirectory(Src, Out, Options);
    CHECK(Raw.bSucceeded && Raw.DdcStepBHits == 0);
    CHECK(BuildSceneAssetFileImage(Room, "/Content/Room.masset", Bytes));
    CHECK(Read(Out / "Room.masset") == Bytes);
    Options.VirtualRoot = "/Other";
    CHECK(CompileDirectory(Src, Out, Options).DdcStepBHits == 0);
    CHECK(BuildSceneAssetFileImage(Room, "/Other/Room.masset", Bytes) && Read(Out / "Room.masset") == Bytes);
    CHECK(SerializeSceneAsset(Room, Bytes) && Write(Src / "Alias.mcell", Bytes));
    CHECK(!CompileDirectory(Src, Out, Options, Pak).bSucceeded && Read(Pak) == Expected);
    CHECK(Fs::remove(Src / "Alias.mcell") && Text(Src / "Room.json", "{}"));
    CHECK(!CompileDirectory(Src, Out, Options, Pak).bSucceeded && Read(Pak) == Expected);
    CHECK(Fs::remove(Src / "Room.mcell") && Text(Src / "Room.mdata", "data"));
    CHECK(!CompileDirectory(Src, Out, Options, Pak).bSucceeded && Read(Pak) == Expected);
    CHECK(!Fs::exists(Src / "Room.json.meta"));
    const auto Aliases = Root / "Aliases";
    CHECK(Fs::create_directory(Aliases));
    CHECK(Write(Aliases / u8"\u00c4.mcell", Bytes) && Text(Aliases / u8"\u00e4.json", "{}"));
    if (Fs::exists(Aliases / u8"\u00e4.mcell"))
    {
        CHECK(!CompileDirectory(Aliases, Root / "AliasOut", Options, Pak).bSucceeded);
        CHECK(Read(Pak) == Expected);
        CHECK(!CompileDirectory(Aliases, Root / "AliasOut", Options).bSucceeded);
    }
    return true;
}

bool ErrorsAndDependencies(const Fs::path& Root)
{
    const auto Src = Root / "Check";
    const auto File = Src / "Test.mcell";
    const auto Meta = Src / "Test.mcell.meta";
    const auto Out = Root / "Output";
    CHECK(Fs::create_directory(Src));
    FCompileOptions Options;
    Options.bWriteSidecarMeta = false;
    const auto Cook = [&]() { return CompileSingleFile(File, Src, Out, Options); };
    auto Scene = MakeRoom();
    const FAssetGuid Mesh{ 4, 7 }, Replacement{ 5, 8 };
    Scene.Nodes[0].Components.push_back({ "View", 1, { { "Mesh", Mesh } } });
    Scene.Overrides.push_back({ { 10 }, "View", { "Mesh", Replacement } });
    FBytes Bytes;
    CHECK(SerializeSceneAsset(Scene, Bytes) && Write(File, Bytes));
    CHECK(Cook().bSucceeded && !Fs::exists(Meta));
    const auto Valid = Read(Out / "Test.masset");
    FAssetHeader Header;
    CHECK(ParseAssetHeader(Valid, Header, Valid.size()));
    const std::vector<FAssetGuid> Deps{ DoorId, Mesh, Replacement };
    CHECK(Header.Dependencies == Deps);
    FAssetMetaSettings Settings;
    std::string Error;
    CHECK(LoadOrCreateMeta(File, "/Content/Test.masset", Settings, false, Error));
    CHECK(Settings.Guid == RoomId && Settings.ExtraDependencies == Deps);
    Options.bWriteSidecarMeta = true;
    Bytes.back() ^= std::byte{ 1 };
    CHECK(Write(File, Bytes) && !Cook().bSucceeded && !Fs::exists(Meta));
    CHECK(Write(File, std::span(Bytes).first(12)) && !Cook().bSucceeded && !Fs::exists(Meta));
    CHECK(SerializeSceneAsset(Scene, Bytes) && Write(File, Bytes));
    CHECK(Text(Meta, "{\"guid\":\"" + DoorId.ToString() + "\"}") && !Cook().bSucceeded);
    CHECK(Text(Meta, "{\"guid\":\"" + RoomId.ToString() + "\",\"reflectedTypeName\":\"Unrelated\"}"));
    CHECK(!Cook().bSucceeded && Read(Out / "Test.masset") == Valid);
    const std::string Prefix = "{\"guid\":\"" + RoomId.ToString() + "\",";
    CHECK(Text(Meta, Prefix + "\"guid\":\"" + DoorId.ToString() + "\"}") && !Cook().bSucceeded);
    CHECK(Text(Meta, Prefix + "\"compression\":false}") && !Cook().bSucceeded);
    CHECK(Text(Meta, Prefix + "\"compression\":\"None\"}") && Cook().bSucceeded);
    CHECK(BuildSceneAssetFileImage(Scene, "/Content/Test.masset", Bytes) && Read(Out / "Test.masset") == Bytes);
    CHECK(Fs::remove(Meta) && Text(File, "{\"$type\":\"Maho.SceneAsset\"}") && !Cook().bSucceeded);
    Options.DdcDirectory = Root / "LegacyCache";
    CHECK(Text(File, "\xEF\xBB\xBF  {\"$type\":\"Legacy\"}") && Cook().bSucceeded);
    const auto Legacy = Read(Out / "Test.masset");
    CHECK(ParseAssetHeader(Legacy, Header) && Header.TypeTag == "Legacy" && Header.Guid != RoomId);
    for (const auto& Entry : Fs::directory_iterator(Options.DdcDirectory / "SceneStepB"))
    {
        Fs::resize_file(Entry.path(), 0);
    }
    const auto Repaired = Cook();
    CHECK(Repaired.bSucceeded && Repaired.Outputs.size() == 1 && !Repaired.Outputs[0].bDdcStepBHit);
    CHECK(Read(Out / "Test.masset") == Legacy);
    return true;
}

bool Measure(const Fs::path& Root)
{
    FSceneAsset Scene;
    Scene.Guid = RoomId;
    Scene.Nodes.resize(16'384);
    for (std::size_t I = 0; I < Scene.Nodes.size(); ++I)
    {
        Scene.Nodes[I].Key = I + 1;
        Scene.Nodes[I].Prefab = DoorId;
        Scene.Nodes[I].Local.Position[0] = static_cast<double>(I);
    }
    const auto File = Root / "Large.mcell";
    FBytes Bytes;
    CHECK(SerializeSceneAsset(Scene, Bytes) && Write(File, Bytes));
    FCompileOptions Options;
    Options.bWriteSidecarMeta = false;
    for (const bool Cached : { false, true })
    {
        if (Cached) { Options.DdcDirectory = Root / "MeasureCache"; }
        std::vector<double> Times;
        std::uint64_t Size = 0;
        for (int I = 0; I <= 10; ++I)
        {
            const auto Begin = FClock::now();
            const auto Result = CompileSingleFile(File, Root, Root / "Cooked", Options);
            const auto End = FClock::now();
            CHECK(Result.bSucceeded && Result.Outputs.size() == 1);
            CHECK(Result.Outputs[0].bDdcStepBHit == (Cached && I != 0));
            Size = Result.Outputs[0].OutputBytes;
            if (I) { Times.push_back(std::chrono::duration<double, std::milli>(End - Begin).count()); }
        }
        std::sort(Times.begin(), Times.end());
        std::printf("scene compiler nodes=%zu source=%zu output=%llu ddc=%d median_ms=%.3f max_ms=%.3f\n",
            Scene.Nodes.size(), Bytes.size(), static_cast<unsigned long long>(Size), Cached ? 1 : 0,
            (Times[4] + Times[5]) / 2, Times.back());
    }
    return true;
}

class FSceneCompilerTests final : public FEngineBase
{
    int OnRun() override
    {
        const auto Root = Fs::current_path() / ("SceneCook-" + std::to_string(FClock::now().time_since_epoch().count()));
        if (!Fs::create_directory(Root)) { return 1; }
        struct FCleanup
        {
            Fs::path Path;
            ~FCleanup() { std::error_code Ec; Fs::remove_all(Path, Ec); }
        } Cleanup{ Root };
        return RoundTrip(Root) && ErrorsAndDependencies(Root) && Measure(Root) ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FSceneCompilerTests)
