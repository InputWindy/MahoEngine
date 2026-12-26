// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <Asset/AssetFormat.h>
#include <SceneFeature/AssetStreamingBridge.h>
#include <GameplayFramework/GameplayFramework.h>
#include <SceneFeature/SceneFeature.h>
#include <SceneFeature/SceneSpatialBridge.h>
#include <Runtime/EngineBase.h>
#include <VFS/IVFS.h>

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
    TGameplayFramework<ESpaceDimType::Space2D> A;
    TGameplayFramework<ESpaceDimType::Space2_5D> B;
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
    A.Shutdown();
    // No pump has run. The second world still owns the pending load.
    CHECK(!Assets->CancelLoad(Initial));
    CHECK(Assets->Release(Initial));
    Assets->FlushAsyncLoads();
    CHECK(B.AreCellAssetsReady(Cell));
    CHECK(Assets->CollectGarbage(0) == 0);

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
        CHECK(Assets->CollectGarbage(0) == 1);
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

class FWorldAssetTests final : public FEngineBase
{
    int OnRun() override
    {
        const bool Worlds = TestIndependentWorlds();
        return TestSharedAsset() && Worlds ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FWorldAssetTests)
