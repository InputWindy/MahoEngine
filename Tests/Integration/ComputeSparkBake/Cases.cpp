// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <ComputeBake/Graph.h>
#include <ComputeAsset/Snapshot.h>
#include <ComputeSparks/Snapshot.h>
#include <ComputeSparks/SparkGraph.h>
#include <Runtime/EngineBase.h>
#include <VFS/IVFS.h>

#include <chrono>
#include <cstdio>

namespace
{
using namespace Maho;
using namespace Maho::Compute;
using namespace Maho::ComputeBake;
using namespace Maho::ComputeSparks;
namespace Fs = std::filesystem;

#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "SparkBake line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

bool Reload(const FDataProduct& File, const FRecipe& Recipe, const FWindow& Window, FRowSample& Sample)
{
    auto Vfs = GetVFS();
    auto Assets = GetAssetService();
    CHECK(Vfs && Assets);
    const auto Mount = Vfs->MountPhysical("/Content", File.Asset.parent_path().string(), 10, true);
    CHECK(Mount.IsValid() && Assets->ScanContentRoot("/Content") == 1);
    {
        const auto Key = Identify(Recipe, Window);
        ComputeAsset::TSnapshot<FDataSet> Loader;
        const ComputeAsset::FDemand Demand{File.Guid,Key.Version,{Key.Step,0}};
        const auto Ticket = Loader.Begin(Demand,[&](const IAssetObject& Asset)
        {
            FRowSample Read;
            if (!Decode(Asset,File.Guid,Key,EDemand::Sample,Read)) return FRowSample{};
            if (Decode(Asset,File.Guid,Key,EDemand::ContinueSimulation,Read)) return FRowSample{};
            return Read;
        });
        CHECK(Loader.PumpUntil(Ticket,std::chrono::seconds(5))==ComputeAsset::EStatus::Published);
        Sample = Loader.Find(Demand);
        CHECK(Sample.Value);
        const auto Saved = Sample.Value;
        std::vector<std::byte> Blob;
        CHECK(Encode(Key,Sample,Blob));
        auto Changed = Window;
        ++Changed.Sources[0].Seed;
        CHECK(!Decode(Blob, Identify(Recipe, Changed), EDemand::Sample, Sample));
        Changed = Window;
        Changed.Sources[1].Center.X += 1.f;
        CHECK(!Decode(Blob, Identify(Recipe, Changed), EDemand::Sample, Sample));
        auto Faster = Recipe;
        ++Faster.Frequency;
        CHECK(!Decode(Blob, Identify(Faster, Window), EDemand::Sample, Sample));
        Blob.back() ^= std::byte{1};
        CHECK(!Decode(Blob, Key, EDemand::Sample, Sample));
        Blob.pop_back();
        CHECK(!Decode(Blob, Key, EDemand::Sample, Sample) && Sample.Value == Saved);
    }
    (void)Assets->CollectGarbage();
    Assets->ClearRegistry();
    CHECK(Vfs->Unmount(Mount));
    return true;
}

bool Project(const FSparkGraph& G, const FRowSample& Sample, const FDataSet& Reference)
{
    const FSize Disc{.1f, .1f}, Ribbon{.03f, .4f};
    FCamera Eyes[]{FCamera{}, {{0, 1, 0}, {0, 0, 1}}};
    FInstance World;
    for (unsigned Pass = 0; Pass < 2; ++Pass)
    {
        FRun Run(G.Plan, World);
        // No recipe or event window is bound. The loaded world rows stop demand traversal.
        CHECK(Run.BindSample(G.Rows, Sample, {Sample.Step, 0}));
        CHECK(Run.Bind(G.DiscSize, 1, Disc) && Run.Bind(G.RibbonSize, 1, Ribbon));
        for (unsigned I = 0; I < 2; ++I)
        {
            CHECK(Run.Bind(G.Camera, I ? 1 : Pass + 1, Eyes[I], I + 1));
            CHECK(Run.Require(G.Discs, I + 1) && Run.Require(G.Ribbons, I + 1));
        }
        CHECK(Run.Execute() && !Run.Explain(G.Recipe) && !Run.Explain(G.Window));
        CHECK(Run.Get<FDataSet>(G.Rows) == Sample.Value && Run.Stats().TemporaryBytes == 0);
        CHECK(Run.Stats().Executed == (Pass ? 2u : 4u) && Run.Stats().Reused == (Pass ? 2u : 0u));
        for (unsigned I = 0; I < 2; ++I)
        {
            FBatch A, B;
            CHECK(FaceCamera(Reference, Eyes[I], Disc, A) && FollowVelocity(Reference, Eyes[I], Ribbon, B));
            CHECK(*Run.Get<FBatch>(G.Discs, I + 1) == A && *Run.Get<FBatch>(G.Ribbons, I + 1) == B);
        }
        CHECK(*Run.Get<FBatch>(G.Discs, 1) != *Run.Get<FBatch>(G.Discs, 2) && Run.Commit());
        Eyes[0].Up = {0, 0, 1};
    }
    return true;
}

// One live registry, one snapshot slot and one asset location. The consumer
// retains immutable rows while the producer republishes the package.
template<class TCook>
bool HotReload(const FDataProduct& File, const FRecipe& Recipe, const FWindow& Window, TCook&& Produce)
{
    using namespace ComputeAsset;
    auto Vfs = GetVFS();
    auto Assets = GetAssetService();
    CHECK(Vfs && Assets);
    const auto Mount = Vfs->MountPhysical("/Content", File.Asset.parent_path().string(), 10, true);
    CHECK(Mount.IsValid() && Assets->ScanContentRoot("/Content") == 1);
    const auto Guid = File.Guid;
    const auto Before = Assets->GetStats();
    std::uint64_t PeakBytes{};
    constexpr unsigned Iterations = 128;
    {
        TSnapshot<FDataSet> Loader;
        ComputeAsset::FDemand Last{};
        FRowSample Pinned;
        for (unsigned I=0; I<Iterations; ++I)
        {
            CHECK(Produce() && File.Guid == Guid);
            const auto Key = Identify(Recipe,Window);
            const ComputeAsset::FDemand Demand{Guid,Key.Version,{Key.Step,0}};
            auto Read = [Guid, Key](const IAssetObject& Asset)
            {
                FRowSample Result;
                if (!Decode(Asset,Guid,Key,EDemand::Sample,Result)) return FRowSample{};
                return Result;
            };
            // A replaced loose file alone is not a new registry record. A
            // read in this interval must fail without retiring the snapshot.
            if (I%16 == 0)
            {
                const auto Stale = Loader.Begin(Demand,Read);
                CHECK(Loader.PumpUntil(Stale,std::chrono::seconds(5))==EStatus::Failed);
                CHECK(Loader.Find(Last).Value==Pinned.Value);
                CHECK(Assets->TryEvictUnreferenced(Guid));
            }
            CHECK(Assets->ScanContentRoot("/Content")==1 && Assets->GetRegisteredAssetCount()==1);
            const auto Old = Loader.Begin(Demand,Read);
            auto Wrong = Demand;
            Wrong.Version ^= 1;
            const auto Invalid = Loader.Begin(Wrong,Read);
            CHECK(Loader.Poll(Old)==EStatus::Superseded && !Loader.Cancel(Old));
            CHECK(Loader.PumpUntil(Invalid,std::chrono::seconds(5))==EStatus::Rejected);
            CHECK(Loader.Find(Last).Value==Pinned.Value && !Loader.Find(Demand).Value);
            const auto Ticket = Loader.Begin(Demand,Read);
            CHECK(Loader.PumpUntil(Ticket,std::chrono::seconds(5))==EStatus::Published);
            FDataSet Live;
            const auto Sample = Loader.Find(Demand);
            CHECK(Sample.Value && !Loader.Find(Last).Value && Evaluate(Recipe,Window,Live));
            CHECK(*Sample.Value==Live && (!Pinned.Value || *Pinned.Value!=Live));
            Pinned = Sample;
            Last = Demand;
            const auto Stats = Assets->GetStats();
            if (Stats.ResidentMemoryBytes > PeakBytes) PeakBytes = Stats.ResidentMemoryBytes;
            CHECK(Assets->TryEvictUnreferenced(Guid));
            const auto After = Assets->GetStats();
            CHECK(After.ResidentAssets==Before.ResidentAssets && After.ResidentMemoryBytes==Before.ResidentMemoryBytes
                && !After.InFlightAssetLoads && !After.InFlightChunkLoads && !After.PendingCompletions);
            CHECK(Loader.Find(Last).Value==Pinned.Value && *Pinned.Value==Live);
        }
    }
    Assets->ClearRegistry();
    CHECK(Vfs->Unmount(Mount));
    std::printf("SparkBake same_guid_replacements=%u stale_headers=8 max_service_bytes=%llu retained_delta=0\n",
                Iterations,static_cast<unsigned long long>(PeakBytes));
    return true;
}

bool CheckBake(const Fs::path& Root)
{
    FSparkGraph G;
    std::string Error;
    CHECK(G.Plan.Compile(Error));
    const FRecipe Recipe;
    FWindow Window{34, {{34, 4, 123, {1, 2, 3}}, {29, 8, 77, {-1, 0, 1}}}};
    auto Key = Identify(Recipe, Window);
    CHECK(Key.Version && Key.Bursts.size() == 2);
    auto Invalid = Recipe;
    Invalid.LowSpeed = Invalid.HighSpeed + 1;
    FDataSet Discard;
    CHECK(!Identify(Invalid, Window).Version && !Evaluate(Invalid, Window, Discard));
    auto Redelivered = Window;
    std::swap(Redelivered.Sources[0], Redelivered.Sources[1]);
    Redelivered.Sources.push_back(Window.Sources[0]);
    CHECK(Identify(Recipe, Redelivered) == Key);
    unsigned Evaluations{};
    TOutputCodec<FDataSet> Codec{SnapshotType, SnapshotLimit,
        [&](std::span<const std::byte> Bytes)
        {
            FRowSample Verified;
            if (!Decode(Bytes, Key, EDemand::Sample, Verified)) return FRowSample{};
            return Verified;
        },
        [&](const FRowSample& Sample,std::vector<std::byte>& Bytes)
        {
            ++Evaluations;
            return Encode(Key, Sample, Bytes);
        },
        [&](const FRun& Run) -> FRevision
        {
            const auto R = Run.Get<FRecipe>(G.Recipe);
            const auto W = Run.Get<FWindow>(G.Window);
            return R && W ? Identify(*R, *W).Version : 0;
        }};
    FDataProduct Product;
    unsigned Binds{};
    const auto Bind = [&](FRun& Run)
    {
        ++Binds;
        return Run.Bind(G.Recipe,1,Recipe) && Run.BindSample<FWindow>(G.Window,
            {std::make_shared<const FWindow>(Window),Key.Version,Key.Step},{Key.Step,0});
    };
    auto Cook = [&] { return CookOutput(G.Plan,{G.Rows,Key.Version,Key.Step},Codec,Bind,
                                       "Sparks",Root,Root / "DDC",Product,Error); };
    CHECK(Cook() && !Product.ReusedSource && !Product.ReusedPackage && Evaluations == 1);
    CHECK(Cook() && Product.ReusedSource && Product.ReusedPackage && Evaluations == 1 && Binds == 1);
    CHECK(!CookOutput(G.Plan,{G.Rows,Key.Version,Key.Step+1},Codec,Bind,
                      "Sparks",Root,Root / "DDC",Product,Error) && Evaluations==1);
    FGraph Other;
    auto Device = Other.Add<FDataSet>("Device",{},[](FContext&){return false;},1,EPolicy::Transient);
    CHECK(Other.Compile(Error) && !CookOutput(Other,{Device,Key.Version,Key.Step},Codec,Bind,
                                             "Sparks",Root,Root / "DDC",Product,Error));
    const auto Guid = Product.Guid;
    FRowSample Loaded;
    FDataSet Reference;
    CHECK(Reload(Product, Recipe, Window, Loaded) && Evaluate(Recipe, Window, Reference));
    CHECK(*Loaded.Value == Reference && Project(G, Loaded, Reference));
    ++Window.Sources[0].Seed;
    Key = Identify(Recipe, Window);
    CHECK(Cook() && Product.Guid == Guid && !Product.ReusedSource && !Product.ReusedPackage && Evaluations == 2);
    FRowSample Changed;
    CHECK(Reload(Product, Recipe, Window, Changed) && *Changed.Value != *Loaded.Value);
    std::printf("SparkBake rows=%zu views=2 evaluations=%u cold_projection=4 moved_projection=2\n",
        Reference.Size(), Evaluations);
    return HotReload(Product,Recipe,Window,[&]
    {
        ++Window.Sources[0].Seed;
        Key = Identify(Recipe,Window);
        return Cook() && !Product.ReusedSource;
    });
}

class FSparkBakeCases final : public FEngineBase
{
    int OnRun() override
    {
        const auto Root = Fs::current_path() / ("SparkBake-"
            + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        if (!Fs::create_directory(Root)) return 1;
        struct FCleanup
        {
            Fs::path Path;
            ~FCleanup() { std::error_code Ec; Fs::remove_all(Path, Ec); }
        } Cleanup{Root};
        return CheckBake(Root) ? 0 : 1;
    }
};
}

MAHO_IMPLEMENT_ENGINE(FSparkBakeCases)
