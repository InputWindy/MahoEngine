// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <Asset/AssetFormat.h>
#include <SceneFeature/AssetStreamingBridge.h>
#include <GameplayFramework/GameplayFramework.h>
#include <SceneFeature/SceneFeature.h>
#include <SceneFeature/SceneSpatialBridge.h>
#include <Runtime/EngineBase.h>
#include <VFS/IVFS.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <span>
#include <vector>

namespace
{
using namespace Maho;
using FClock = std::chrono::steady_clock;

#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "WorldAssets line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

bool TestIndependentWorlds()
{
    TGameplayWorld<ESpaceDimType::Space2D> A;
    TGameplayWorld<ESpaceDimType::Space2_5D> B;
    auto* Scene = B.AddFeature<TSceneFeature<ESpaceDimType::Space2_5D>>(
        FSceneFeatureDesc{ .bSpatialIndex = true });
    CHECK(Scene);
    CHECK(A.Initialize({ "A" }) && B.Initialize({ "B" }));
    CHECK(Scene->GetSpatialIndex() && !Scene->GetPartition() && !Scene->GetLeaseSession());
    auto& First = A.GetRegistry();
    auto& Second = B.GetRegistry();
    const FEntity Left = First.CreateEntity();
    const FEntity Right = Second.CreateEntity();
    CHECK(Left.Index == Right.Index);
    CHECK(!First.IsAlive(Right) && !Second.DestroyEntity(Left));
    CHECK(First.DestroyEntity(Left));
    const FEntity Reused = First.CreateEntity();
    CHECK(Left.Index == Reused.Index && First.IsAlive(Reused));
    CHECK(!First.IsAlive(Left) && !Second.IsAlive(Reused));
    First.Clear();
    CHECK(!First.IsAlive(Reused));
    A.Shutdown();
    CHECK(Second.IsAlive(Right));

    const auto Start = FClock::now();
    constexpr int Rounds = 32;
    constexpr int Batch = 4096;
    std::vector<FEntity> Previous(Batch);
    for (int Pass = 0; Pass < Rounds; ++Pass)
    {
        Second.Clear();
        for (auto& Old : Previous)
        {
            const auto Fresh = Second.CreateEntity();
            CHECK(!Second.IsAlive(Old) && Second.IsAlive(Fresh));
            Old = Fresh;
        }
        CHECK(!Second.IsAlive(Left) && !Second.IsAlive(Reused) && !Second.IsAlive(Right));
    }
    std::printf("Clear and recreate %d entities with stale checks: %.3f ms\n",
        Batch * Rounds, std::chrono::duration<double, std::milli>(FClock::now() - Start).count());

    struct FBounds { FAabb3 Box; };
    TSpatialSyncBridge<FBounds> Bridge;
    Bridge.Bind(Second, *Scene->GetSpatialIndex());
    const auto Extract = [](const FBounds& Value) { return Value.Box; };
    for (int I = 0; I < Batch; ++I)
    {
        const float X = 2.0f * static_cast<float>(I);
        CHECK(Second.CreateEntityInPartition(7, FBounds{ { { X, 0, 0 }, { X + 1, 1, 1 } } }).IsValid());
    }
    Bridge.SyncFromRegistry(Extract);
    CHECK(Bridge.GetTrackedProxyCount() == Batch);
    const auto IdleStart = FClock::now();
    for (int I = 0; I < 10000; ++I)
    {
        Bridge.SyncFromRegistry(Extract);
        CHECK(Bridge.GetLastVisitedEntityCount() == 0 && Bridge.GetTrackedProxyCount() == Batch);
    }
    std::printf("10000 idle syncs with %d proxies: %.3f ms\n", Batch,
        std::chrono::duration<double, std::milli>(FClock::now() - IdleStart).count());
    Second.SetPartitionGroupActive(7, false);
    Bridge.SyncFromRegistry(Extract);
    CHECK(Bridge.GetTrackedProxyCount() == 0);
    Second.SetPartitionGroupActive(7, true);
    Bridge.SyncFromRegistry(Extract);
    CHECK(Bridge.GetTrackedProxyCount() == Batch);
    Second.Clear();
    Bridge.SyncFromRegistry(Extract);
    CHECK(Bridge.GetTrackedProxyCount() == 0);
    Bridge.Unbind();
    B.Shutdown();
    return true;
}

bool TestSharedAsset()
{
    auto Vfs = GetVFS();
    auto Assets = GetAssetService();
    CHECK(Vfs && Assets);
    const auto Mount = Vfs->MountMemory("/World");
    CHECK(Mount.IsValid());
    FAssetHeader Header{};
    Header.Guid = { 100, 101 };
    Header.AssetType = EAssetType::DataAsset;
    Header.VirtualPath = "/World/shared.masset";
    FAssetChunkWriteInput Chunk{};
    Chunk.StoredBytes.resize(64);
    Chunk.UncompressedSize = Chunk.StoredBytes.size();
    std::vector<std::byte> Image;
    CHECK(BuildAssetFileImage(Header, { &Chunk, 1 }, Image));
    CHECK(Vfs->WriteFile(Header.VirtualPath, Image));

    FCellAssetStreamer A, B;
    A.Initialize(GetServiceRegistry());
    B.Initialize(GetServiceRegistry());
    const FCellKey Cell{};
    const auto Initial = Assets->LoadAsyncByPath(Header.VirtualPath);
    CHECK(Initial.IsValid());
    CHECK(A.AcquireCellAssets(Cell, { &Header.Guid, 1 }) == 1);
    CHECK(B.AcquireCellAssets(Cell, { &Header.Guid, 1 }) == 1);
    CHECK(!Assets->TryEvictUnreferenced(Header.Guid));
    A.Shutdown();
    // No pump has run. The second world still owns the pending load.
    CHECK(!Assets->CancelLoad(Initial));
    CHECK(Assets->Release(Initial));
    Assets->FlushAsyncLoads();
    CHECK(B.AreCellAssetsReady(Cell));
    CHECK(Assets->CollectGarbage(0) == 0);

    // One world continuously requests cached assets, another waits for a mip.
    // A one-completion frame budget must still make progress in both FIFOs.
    {
        constexpr int Count = 32;
        int Whole = 0, Chunks = 0;
        bool Ordered = true;
        for (int I = 0; I < Count; ++I)
        {
            const auto Hit = Assets->LoadAsync(Header.Guid, {}, [&, I](const auto& C)
            {
                if (C.State != EAssetLoadState::Ready || Whole++ != I) Ordered = false;
            });
            CHECK(Hit.IsValid());
            CHECK(Assets->RequestChunkAsync(Hit, EAssetChunkKind::Metadata, 0,
                EAssetLoadPriority::Normal, [&, I](const auto& C)
                {
                    if (!C.bSucceeded || Chunks++ != I) Ordered = false;
                }).IsValid());
            CHECK(Assets->Release(Hit));
        }
        CHECK(Assets->GetStats().PendingCompletions == 2 * Count);
        for (int I = 1; I <= 2 * Count; ++I)
        {
            CHECK(Assets->PumpCompleted(1) == 1);
            CHECK(Assets->GetStats().PendingCompletions == static_cast<std::size_t>(2 * Count - I));
            CHECK(Ordered && Whole + Chunks == I && Whole <= Chunks + 1 && Chunks <= Whole + 1);
        }
        CHECK(Whole == Count && Chunks == Count && !Assets->PumpCompleted(1));
    }

    const auto Start = FClock::now();
    int Late = 0;
    constexpr int Rounds = 128;
    for (int Pass = 0; Pass < Rounds; ++Pass)
    {
        const auto Cached = Assets->LoadAsync(Header.Guid, {}, [&](const auto&) { ++Late; });
        CHECK(Cached.IsValid());
        const auto Request = Assets->RequestChunkAsync(Cached, EAssetChunkKind::Metadata, 0,
            EAssetLoadPriority::Normal, [&](const auto&) { ++Late; });
        CHECK(Request.IsValid());
        B.ReleaseCellAssets(Cell);
        CHECK(Assets->Release(Cached));
        CHECK(Assets->TryEvictUnreferenced(Header.Guid));
        CHECK(!Assets->TryEvictUnreferenced(Header.Guid));
        const auto Reloaded = Assets->LoadAsync(Header.Guid);
        CHECK(Reloaded.Index == Cached.Index && Reloaded.Generation != Cached.Generation);
        CHECK(!Assets->Release(Cached) && !Assets->CancelLoad(Cached));
        CHECK(B.AcquireCellAssets(Cell, { &Header.Guid, 1 }) == 1);
        CHECK(Assets->Release(Reloaded));
        Assets->FlushAsyncLoads();
        CHECK(B.AreCellAssetsReady(Cell) && Late == 0);
    }
    std::printf("Evict and reload %d shared assets with stale callbacks: %.3f ms\n",
        Rounds, std::chrono::duration<double, std::milli>(FClock::now() - Start).count());
    B.Shutdown();
    CHECK(Assets->CollectGarbage(0) == 1);

    // A callback can synchronously remove its own idle entry. A second
    // subscriber must not see a ready result for a recycled generation.
    FAssetHandle Next{};
    const auto First = Assets->LoadAsync(Header.Guid, {}, [&](const auto& Result)
    {
        if (Result.State == EAssetLoadState::Ready && Assets->TryEvictUnreferenced(Header.Guid))
            Next = Assets->LoadAsync(Header.Guid);
    });
    const auto Second = Assets->LoadAsync(Header.Guid, {}, [&](const auto&) { ++Late; });
    CHECK(First.IsValid() && First == Second && Assets->Release(First) && Assets->Release(Second));
    Assets->FlushAsyncLoads();
    CHECK(Next.IsValid() && Next.Index == First.Index && Next.Generation != First.Generation && !Late);
    Assets->FlushAsyncLoads();
    CHECK(Assets->GetAsset(Next) && Assets->Release(Next) && Assets->TryEvictUnreferenced(Header.Guid));

    int Cancelled = 0;
    const auto Exclusive = Assets->LoadAsync(Header.Guid, {}, [&](const auto& Result)
    {
        if (Result.State == EAssetLoadState::Cancelled) { ++Cancelled; }
        else { ++Late; }
    });
    CHECK(Assets->CancelLoad(Exclusive));
    CHECK(!Assets->CancelLoad(Exclusive));
    CHECK(Assets->Release(Exclusive));
    CHECK(Assets->CollectGarbage(0) == 1);
    const auto Fresh = Assets->LoadAsync(Header.Guid);
    Assets->FlushAsyncLoads();
    CHECK(Cancelled == 1 && Late == 0 && Assets->GetLoadState(Fresh) == EAssetLoadState::Ready);
    CHECK(Assets->Release(Fresh) && Assets->CollectGarbage(0) == 1);
    CHECK(Vfs->Unmount(Mount));
    return true;
}

bool TestDirectDependencies(FTaskSystem& Tasks)
{
    auto Vfs = GetVFS();
    auto Assets = GetAssetService();
    CHECK(Vfs && Assets);
    const auto Mount = Vfs->MountMemory("/Dependency");
    CHECK(Mount.IsValid());
    constexpr FAssetGuid Mesh{ 23, 1 }, A{ 23, 2 }, B{ 23, 3 }, Texture{ 23, 4 };
    constexpr FAssetGuid Broken{ 23, 5 }, MissingMip{ 23, 6 }, Parent{ 23, 7 };
    constexpr FAssetGuid Left{ 23, 8 }, Right{ 23, 9 };
    const auto Write = [&](FAssetGuid Guid, EAssetType Type, std::vector<FAssetGuid> Dependencies, bool Damage = false)
    {
        FAssetHeader Header;
        Header.Guid = Guid;
        Header.AssetType = Type;
        Header.VirtualPath = "/Dependency/" + Guid.ToString() + ".masset";
        Header.Dependencies = std::move(Dependencies);
        FAssetChunkWriteInput Chunk;
        Chunk.StoredBytes.resize(32);
        Chunk.UncompressedSize = Chunk.StoredBytes.size();
        Chunk.ContentHash64 = ComputeAssetHash64(Chunk.StoredBytes.data(), Chunk.StoredBytes.size());
        if (Damage) { Chunk.StoredBytes.back() ^= std::byte{ 1 }; }
        std::vector<std::byte> Image;
        return BuildAssetFileImage(Header, { &Chunk, 1 }, Image) && Vfs->WriteFile(Header.VirtualPath, Image);
    };
    const auto Refs = [&](FAssetGuid Guid)
    {
        std::vector<FAssetSlotInspectInfo> Slots;
        Assets->EnumerateLoadedSlots(Slots);
        for (const auto& Slot : Slots) { if (Slot.Guid == Guid) { return Slot.RefCount; } }
        return UINT32_MAX;
    };
    CHECK(Write(Mesh, EAssetType::StaticMesh, { A }));
    CHECK(Write(A, EAssetType::Material, { Texture, Texture }));
    CHECK(Write(B, EAssetType::Material, { Texture }));
    CHECK(Write(Texture, EAssetType::Texture, {}));
    CHECK(Write(Broken, EAssetType::Material, { Texture }, true));
    CHECK(Write(MissingMip, EAssetType::Texture, {}, true));
    CHECK(Write(Parent, EAssetType::Material, { MissingMip }));
    CHECK(Write(Left, EAssetType::DataAsset, { Right, Left }));
    CHECK(Write(Right, EAssetType::DataAsset, { Left }));
    const auto RegisteredBefore = Assets->GetRegisteredAssetCount();
    CHECK(Assets->ScanContentRoot("/Dependency") == 9);

    // A failed move must preserve both directions of both path bindings.
    FAssetRecord Existing, Occupied, Found;
    CHECK(Assets->FindRecordByGuid(A, Existing) && Assets->FindRecordByGuid(B, Occupied));
    auto Clash = Existing;
    Clash.VirtualPath = Occupied.VirtualPath;
    CHECK(!Assets->RegisterAssetRecord(Clash));
    CHECK(Assets->FindRecordByGuid(A, Found) && Found.VirtualPath == Existing.VirtualPath);
    CHECK(Assets->FindRecordByPath(Existing.VirtualPath, Found) && Found.Guid == A);
    CHECK(Assets->FindRecordByPath(Occupied.VirtualPath, Found) && Found.Guid == B);
    Clash.VirtualPath = "/" + Occupied.VirtualPath;
    CHECK(!Assets->RegisterAssetRecord(Clash));
    CHECK(Assets->FindRecordByPath(Clash.VirtualPath, Found) && Found.Guid == B);
    CHECK(Assets->FindRecordByPath(Existing.VirtualPath, Found) && Found.Guid == A);
    CHECK(Assets->GetRegisteredAssetCount() == RegisteredBefore + 9);

    // Remove one idle entry while another unreferenced entry stays hot.
    FAssetRecord TextureEntry;
    CHECK(Assets->FindRecordByGuid(Texture, TextureEntry));
    const auto Keep = Assets->LoadAsyncByPath("/" + TextureEntry.VirtualPath);
    Assets->FlushAsyncLoads();
    CHECK(Assets->FindRecordByPath(TextureEntry.VirtualPath, Found) && Found.Guid == Texture);
    const auto Drop = Assets->LoadSync(Mesh, { .bLoadDependencies = false });
    const auto Saved = Assets->GetAsset(Keep);
    CHECK(Saved && Assets->GetAsset(Drop) && Assets->Release(Keep) && Assets->Release(Drop));
    const auto Evictions = Assets->GetStats().TotalAssetsEvicted;
    CHECK(Assets->TryEvictUnreferenced(Mesh) && !Assets->GetAsset(Drop));
    CHECK(Assets->GetStats().TotalAssetsEvicted == Evictions + 1);
    CHECK(Assets->LoadSync(Texture) == Keep && Assets->GetAsset(Keep) == Saved);
    CHECK(Assets->Release(Keep) && Assets->TryEvictUnreferenced(Texture));

    // The mesh prefetches just the material. Explicit use, including a
    // warm hit with no surviving caller, must also pin the texture.
    const auto Model = Assets->LoadSync(Mesh);
    CHECK(Assets->GetAsset(Model) && Assets->FindLoadedAsset(A) && !Assets->FindLoadedAsset(Texture));
    const auto First = Assets->LoadSync(A);
    CHECK(Assets->GetAsset(First) && Assets->FindLoadedAsset(Texture) && Refs(Texture) == 1);
    CHECK(Assets->Release(First) && !Assets->Release(First) && Refs(A) == 1);
    CHECK(!Assets->TryEvictUnreferenced(A));
    CHECK(Assets->CollectGarbage() == 1 && !Assets->FindLoadedAsset(Texture));
    const auto Cached = Assets->LoadSync(A);
    const auto Other = Assets->LoadSync(B);
    CHECK(Assets->FindLoadedAsset(Texture) && Refs(Texture) == 2);
    CHECK(Assets->Release(Other) && Assets->CollectGarbage() == 1 && Refs(Texture) == 1);
    CHECK(Assets->Release(Model) && Assets->Release(Cached) && Assets->CollectGarbage() == 3);

    // Re-registering the GUID must not change the dependencies of a read
    // already in flight, even if its first caller opted out of prefetch.
    FAssetRecord Base;
    CHECK(Assets->FindRecordByGuid(B, Base));
    const auto Bare = Assets->LoadAsync(B, { .bLoadDependencies = false });
    CHECK(Bare.IsValid() && Refs(Texture) == UINT32_MAX);
    auto Replacement = Base;
    Replacement.Dependencies = { MissingMip };
    CHECK(Assets->RegisterAssetRecord(Replacement));
    const auto Upgraded = Assets->LoadAsync(B);
    CHECK(Upgraded.IsValid() && Refs(Texture) == 1 && Refs(MissingMip) == UINT32_MAX);
    Assets->FlushAsyncLoads();
    CHECK(Assets->GetAsset(Upgraded) && Assets->FindLoadedAsset(Texture));
    CHECK(Assets->Release(Upgraded) && Refs(Texture) == 1);
    CHECK(Assets->Release(Bare) && Assets->CollectGarbage() == 2);
    CHECK(Assets->RegisterAssetRecord(Base));

    // No pump yet. Cancellation can race the old read. A stale completion
    // must not drop the retry's pin, even while the cancelled handle survives.
    const auto Old = Assets->LoadAsync(B);
    CHECK(Assets->CancelLoad(Old) && Refs(Texture) == 0);
    const auto Retry = Assets->LoadAsync(B);
    CHECK(Assets->Release(Old) && Refs(Texture) == 1);
    CHECK(Assets->Release(Retry) && Refs(Texture) == 0);
    const auto Loading = Assets->LoadAsync(B);
    Assets->FlushAsyncLoads();
    CHECK(Assets->GetAsset(Loading) && Assets->FindLoadedAsset(Texture) && Refs(Texture) == 1);
    CHECK(Assets->Release(Loading) && Assets->CollectGarbage() == 2);

    // Retry a failed owner and then retry a failed child of a ready owner.
    const auto Bad = Assets->LoadSync(Broken);
    CHECK(Assets->GetLoadState(Bad) == EAssetLoadState::Failed && Refs(Texture) == 0);
    CHECK(Write(Broken, EAssetType::Material, { Texture }));
    const auto Fixed = Assets->LoadSync(Broken);
    CHECK(Assets->GetAsset(Fixed) && Refs(Texture) == 1);
    CHECK(Assets->Release(Bad) && Assets->Release(Fixed) && Assets->CollectGarbage() == 2);
    const auto Original = Assets->LoadSync(Parent);
    CHECK(Assets->GetAsset(Original) && !Assets->FindLoadedAsset(MissingMip));
    CHECK(Write(MissingMip, EAssetType::Texture, {}));
    const auto Again = Assets->LoadSync(Parent);
    CHECK(Assets->FindLoadedAsset(MissingMip) && Refs(MissingMip) == 1);
    CHECK(Assets->Release(Original) && Assets->Release(Again) && Assets->CollectGarbage() == 2);

    const auto L = Assets->LoadAsync(Left);
    const auto R = Assets->LoadAsync(Right);
    Assets->FlushAsyncLoads();
    CHECK(Assets->GetAsset(L) && Assets->GetAsset(R) && Refs(Left) == 2 && Refs(Right) == 2);
    CHECK(Assets->Release(L) && Refs(Right) == 1 && Assets->CollectGarbage() == 0);
    CHECK(Assets->Release(R) && Assets->CollectGarbage() == 2);

    std::atomic<bool> Good{true};
    Tasks.Advance(1);
    const auto Batch = Tasks.ParallelFor("Asset.SharedDependency", 256, 4, [&](FTaskBuilder&)
    {
        return [&](std::size_t Begin, std::size_t End)
        {
            for (auto I = Begin; I < End; ++I)
            {
                const auto Handle = Assets->LoadAsync(I % 2 ? A : B);
                if (!Handle.IsValid() || !Assets->Release(Handle)) { Good = false; }
            }
        };
    });
    CHECK(Batch.IsValid());
    Tasks.Wait(Batch);
    Assets->FlushAsyncLoads();
    CHECK(Good.load() && Refs(Texture) == 0 && Assets->CollectGarbage() == 3);
    Assets->ClearRegistry();
    CHECK(Vfs->Unmount(Mount));
    return true;
}

class FWorldAssetTests final : public FEngineBase
{
    int OnRun() override
    {
        const bool Worlds = TestIndependentWorlds();
        return TestSharedAsset() && TestDirectDependencies(TaskSystem()) && Worlds ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FWorldAssetTests)
