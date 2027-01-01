// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <ComputeBake/Bake.h>
#include <Runtime/EngineBase.h>
#include <VFS/IVFS.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <limits>
#include <utility>

namespace
{
using namespace Maho;
using namespace Maho::ComputeField;
using namespace Maho::ComputeBake;
namespace Fs = std::filesystem;

#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "FieldBakeCases line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

bool CheckSolver()
{
    auto A = MakeField(2, 1);
    A.Cells[0].Height = 1.f;
    FImpulse Events[]{{1, 0, 0, .25f}, {1, 0, 0, .125f}, {2, 1, 0, 2.f}};
    FField B;
    CHECK(Advance(A, Events, B) && B.Step == 1);
    CHECK(B.Cells[0].Velocity == .25390625f && B.Cells[0].Height == 1.25390625f);
    CHECK(B.Cells[1].Velocity == .12109375f && B.Cells[1].Height == .12109375f);
    const auto Saved = B;
    CHECK(!Advance(A, Events, A) && A.Step == 0);
    Events[0].X = 2;
    CHECK(!Advance(A, Events, B) && B == Saved);
    A.Step = UINT32_MAX;
    CHECK(!Advance(A, {}, B) && B == Saved);
    A.Step = 0;
    A.Cells[0].Velocity = std::numeric_limits<float>::quiet_NaN();
    CHECK(!Advance(A, {}, B) && B == Saved);
    CHECK(!IsValid(MakeField(0, 1)) && !IsValid(MakeField(UINT32_MAX, UINT32_MAX)));
    return true;
}

template<class FRead>
bool WithAsset(const FDataProduct& Product, FRead Read)
{
    auto Vfs = GetVFS();
    auto Assets = GetAssetService();
    CHECK(Vfs && Assets);
    const auto Mount = Vfs->MountPhysical("/Content", Product.Asset.parent_path().string(), 10, true);
    CHECK(Mount.IsValid() && Assets->ScanContentRoot("/Content") == 1);
    const auto Handle = Assets->LoadAsync(Product.Guid);
    CHECK(Handle.IsValid());
    Assets->FlushAsyncLoads();
    {
        auto Object = Assets->GetAsset(Handle);
        CHECK(Object && Object->FindChunk(EAssetChunkKind::DataBlob));
        CHECK(Read(*Object));
    }
    CHECK(Assets->Release(Handle));
    (void)Assets->CollectGarbage();
    Assets->ClearRegistry();
    CHECK(Vfs->Unmount(Mount));
    return true;
}

bool Reload(const FProduct& Product, FSnapshot& Out)
{
    return WithAsset(Product, [&](const IAssetObject& Object)
    {
        CHECK(Decode(Object, Product.Guid, Product.Key, EDemand::Sample, Out));
        const auto Before = Out;
        CHECK(!Decode(Object, FAssetGuid::FromPath("/Content/Other.masset"), Product.Key, EDemand::Sample, Out));
        CHECK(!Decode(Object, Product.Guid, Product.Key, EDemand::ContinueSimulation, Out));
        CHECK(Out == Before);
        return true;
    });
}

bool Reload(const FCheckpointProduct& Product, const FQuery& Query, FCheckpoint& Out)
{
    return WithAsset(Product, [&](const IAssetObject& Object)
    {
        const auto Requested = IdentifyCheckpoint(Query, Product.Key.Step);
        CHECK(DecodeCheckpoint(Object, Product.Guid, Requested, Out));
        const auto Before = Out;
        auto Other = Requested;
        ++Other.Step;
        CHECK(!DecodeCheckpoint(Object, Product.Guid, Other, Out));
        CHECK(!DecodeCheckpoint(Object, FAssetGuid::FromPath("/Content/Other.masset"), Requested, Out));
        CHECK(Out.Key == Before.Key && Out.State == Before.State);
        FSnapshot Height;
        CHECK(!Decode(Object, Product.Guid, Identify(Query), EDemand::Sample, Height));
        return true;
    });
}

bool CheckCodec(const FSnapshot& Value, const FQuery& Query)
{
    std::vector<std::byte> Bytes;
    const auto Key = Identify(Query);
    CHECK(Encode(Value, Key, Bytes));
    FSnapshot Current;
    CHECK(Decode(Bytes, Key, EDemand::Sample, Current) && Current->Samples == Value->Samples);
    const auto Saved = Current;
    auto Changed = Query;
    Changed.Initial.Cells[0].Velocity += 1.f;
    CHECK(Identify(Changed) != Key && !Decode(Bytes, Identify(Changed), EDemand::Sample, Current));
    Changed = Query;
    ++Changed.TargetStep;
    CHECK(Identify(Changed) != Key && !Encode(Value, Identify(Changed), Bytes));
    Changed = Query;
    Changed.Impulses.push_back({Key.Step + 1, 0, 0, .2f});
    CHECK(Identify(Changed) == Key);
    CHECK(!Decode(Bytes, Key, EDemand::ContinueSimulation, Current));
    auto Damaged = Bytes;
    Damaged.back() ^= std::byte{1};
    CHECK(!Decode(Damaged, Key, EDemand::Sample, Current));
    Damaged.pop_back();
    CHECK(!Decode(Damaged, Key, EDemand::Sample, Current));
    // A valid checksum cannot turn non-finite heights into a usable sample.
    Damaged.resize(Bytes.size() - sizeof(float) - sizeof(std::uint64_t));
    FAssetBinaryWriter W(Damaged);
    W.WriteF32(std::numeric_limits<float>::quiet_NaN());
    W.WriteU64(ComputeAssetHash64(Damaged.data(), Damaged.size()));
    CHECK(!Decode(Damaged, Key, EDemand::Sample, Current) && Current == Saved);
    return true;
}

bool Damage(const Fs::path& Path)
{
    std::ofstream Stream(Path, std::ios::binary | std::ios::trunc);
    Stream << "broken";
    Stream.close();
    return Stream.good();
}

bool CheckSampleRevision(const Fs::path& Root)
{
    // A recipe can be satisfied by either signed zero. They compare
    // equal as floats, but the exact physical outputs are distinguishable.
    const auto Key = Identify({MakeField(1,1), {}, 0});
    const auto A = std::make_shared<const FHeight>(FHeight{Key,{0.f}});
    const auto B = std::make_shared<const FHeight>(FHeight{Key,{-0.f}});
    CHECK(A->Samples == B->Samples && SampleRevision(A) != SampleRevision(B) && !SampleRevision({}));
    FProduct Product;
    std::string Error;
    FSnapshot Loaded;
    CHECK(CookHeight(Key,A,"Zero",Root,{},Product,Error));
    CHECK(CookHeight(Key,B,"Zero",Root,{},Product,Error) && !Product.ReusedSource);
    CHECK(Reload(Product, Loaded) && std::signbit(Loaded->Samples.front()) && SampleRevision(Loaded) == SampleRevision(B));
    CHECK(CookHeight(Key,B,"Zero",Root,{},Product,Error) && Product.ReusedSource);
    return true;
}

bool CheckBake(const Fs::path& Root)
{
    auto Q = std::make_shared<FQuery>();
    Q->Initial = MakeField(13, 7);
    Q->Initial.Cells[5].Velocity = .125f;
    Q->Impulses = {{1, 0, 0, .25f}, {1, 0, 0, .125f}, {3, 6, 4, -.5f}, {3, 12, 6, .75f}};
    Q->TargetStep = 8;
    auto Live = Q->Initial;
    while (Live.Step < Q->TargetStep)
    {
        FField Next;
        CHECK(Advance(Live, Q->Impulses, Next));
        Live = std::move(Next);
    }
    const auto Ddc = Root / "DDC";
    std::string Error;
    FProduct Built;
    const auto Bake = [&] {
        if (Cook(Q, "Wave", Root, Ddc, Built, Error)) return true;
        std::fprintf(stderr, "Cook failed: %s\n", Error.c_str());
        return false;
    };
    CHECK(Bake() && !Built.ReusedSource && !Built.ReusedPackage && Built.Executed == 2);
    CHECK(Fs::is_regular_file(Built.Source) && Fs::is_regular_file(Built.Asset));
    const auto Cold = Built;
    FSnapshot Height;
    CHECK(Reload(Built, Height) && CheckCodec(Height, *Q));
    CHECK(Height->Samples.size() == Live.Cells.size());
    float MaxError = 0.f;
    for (std::size_t I = 0; I < Live.Cells.size(); ++I)
        MaxError = std::max(MaxError, std::abs(Height->Samples[I] - Live.Cells[I].Height));
    CHECK(MaxError <= SampleTolerance);
    FSampleResult Result;
    CHECK(Sample(Q, Height, false, 11, Result, Error));
    CHECK(!Result.Executed && Result.Height == Height && !Result.State);
    CHECK(Sample(Q, Height, true, 19, Result, Error));
    CHECK(Result.Executed == 1 && Result.Height == Height && Result.State && *Result.State == Live);
    ++Q->TargetStep;
    CHECK(Sample(Q, Height, false, 11, Result, Error) && Result.Executed == 2);
    CHECK(Result.Height->Key.Step == Q->TargetStep && Result.Height != Height);
    --Q->TargetStep;
    CHECK(Bake() && Built.ReusedSource && Built.ReusedPackage && !Built.Executed);
    CHECK(CookHeight(Cold.Key, Height, "Wave", Root, Ddc, Built, Error) && Built.ReusedSource && !Built.Executed);
    auto Stale = Cold.Key;
    ++Stale.Step;
    CHECK(!CookHeight(Stale, Height, "Wave", Root, Ddc, Built, Error));
    CHECK(!CookHeight(Cold.Key, {}, "Wave", Root, Ddc, Built, Error));
    auto Incomplete = std::make_shared<FHeight>(*Height);
    Incomplete->Samples.pop_back();
    CHECK(!CookHeight(Cold.Key, Incomplete, "Wave", Root, Ddc, Built, Error));
    CHECK(Built.Key == Cold.Key);

    CHECK(Damage(Built.Source));
    CHECK(Bake() && !Built.ReusedSource && Built.ReusedPackage && Built.Executed == 2);
    for (const auto& Item : Fs::directory_iterator(Ddc / "DataStepB"))
        if (Item.is_regular_file()) CHECK(Damage(Item.path()));
    CHECK(Bake() && Built.ReusedSource && !Built.ReusedPackage && Built.RejectedPackage && !Built.Executed);
    FSnapshot Repaired;
    CHECK(Reload(Built, Repaired) && Repaired->Samples == Height->Samples);

    Q->Impulses[0].Strength += .5f;
    CHECK(Sample(Q, Height, false, 11, Result, Error) && Result.Executed == 2);
    CHECK(Bake() && !Built.ReusedSource && !Built.ReusedPackage && Built.Executed == 2);
    CHECK(Cold.Guid == Built.Guid && Cold.Key != Built.Key);
    FSnapshot Replaced;
    CHECK(Reload(Built, Replaced) && Replaced->Samples == Result.Height->Samples);
    CHECK(Replaced->Samples != Height->Samples && !Matches(Height, Built.Key));
    Q->Initial.Step = Q->TargetStep + 1;
    CHECK(!Cook(Q, "Wave", Root, Ddc, Built, Error) && !Error.empty());
    CHECK(Reload(Built, Repaired) && Repaired->Samples == Replaced->Samples);
    std::printf("FieldBake cells=%zu steps=%u max_abs_error=%g tolerance=%g\n",
        Live.Cells.size(), Live.Step, MaxError, SampleTolerance);
    return true;
}

bool CheckCheckpointCodec(const FCheckpoint& Saved, const FQuery& Query, const FSnapshot& Height)
{
    const auto Key = IdentifyCheckpoint(Query, Saved.Key.Step);
    std::vector<std::byte> Bytes, Samples;
    CHECK(EncodeCheckpoint(Saved, Key, Bytes) && Encode(Height, Identify(Query), Samples));
    CHECK(Bytes.size() == 48 + Saved.State->Cells.size() * sizeof(FCell) + 8);
    FSnapshot View;
    CHECK(!Decode(Bytes, Height->Key, EDemand::Sample, View));
    FCheckpoint Current;
    CHECK(DecodeCheckpoint(Bytes, Key, Current));
    const auto Before = Current.State;
    CHECK(std::ranges::equal(std::as_bytes(std::span(Before->Cells)), std::as_bytes(std::span(Saved.State->Cells))));
    CHECK(!DecodeCheckpoint(Samples, Key, Current));
    auto Bad = Bytes;
    Bad[48] ^= std::byte{1};
    CHECK(!DecodeCheckpoint(Bad, Key, Current));
    Bad.pop_back();
    CHECK(!DecodeCheckpoint(Bad, Key, Current));
    Bad = Bytes;
    Bad.push_back(std::byte{});
    CHECK(!DecodeCheckpoint(Bad, Key, Current));
    // A valid checksum cannot change schema, solver, units, layout, dimensions or prefix.
    for (const auto Offset : {0u, 4u, 8u, 12u, 16u, 20u, 24u, 28u, 32u, 36u, 40u})
    {
        Bad = Bytes;
        Bad[Offset] ^= std::byte{1};
        Bad.resize(Bad.size() - 8);
        FAssetBinaryWriter Writer(Bad);
        Writer.WriteU64(ComputeAssetHash64(Bad.data(), Bad.size()));
        CHECK(!DecodeCheckpoint(Bad, Key, Current));
    }
    for (const bool BadVelocity : {false, true})
    {
        Bad = Bytes;
        Bad.resize(Bad.size() - 8 - sizeof(FCell));
        FAssetBinaryWriter Writer(Bad);
        Writer.WriteF32(BadVelocity ? 0.f : std::numeric_limits<float>::infinity());
        Writer.WriteF32(BadVelocity ? std::numeric_limits<float>::quiet_NaN() : 0.f);
        Writer.WriteU64(ComputeAssetHash64(Bad.data(), Bad.size()));
        CHECK(!DecodeCheckpoint(Bad, Key, Current));
    }
    auto Huge = Key;
    Huge.Width = Huge.Height = UINT32_MAX;
    CHECK(!DecodeCheckpoint(Bytes, Huge, Current) && Current.State == Before && Current.Key == Key);
    auto Wrong = std::make_shared<FField>(*Before);
    FCheckpoint Invalid{Key, Wrong};
    ++Wrong->Step;
    CHECK(!EncodeCheckpoint(Invalid, Key, Bad));
    --Wrong->Step;
    std::swap(Wrong->Width, Wrong->Height);
    CHECK(!EncodeCheckpoint(Invalid, Key, Bad));
    std::swap(Wrong->Width, Wrong->Height);
    Wrong->Cells.pop_back();
    CHECK(!EncodeCheckpoint(Invalid, Key, Bad));
    return true;
}

bool CheckCheckpoint(const Fs::path& Root)
{
    const auto Checkpoints = Root / "Checkpoints", Heights = Root / "Heights", Ddc = Root / "Cache";
    auto Prefix = std::make_shared<FQuery>();
    Prefix->Initial = MakeField(9, 4);
    Prefix->Initial.Step = 2;
    Prefix->Initial.Cells[1] = {-.125f, .25f};
    // Unsorted log, repeated contributions, an event already in the initial
    // state, one at the cut and events on both sides of the final target.
    Prefix->Impulses = {{6, 2, 1, .5f}, {5, 8, 3, -.75f}, {3, 0, 0, .5f}, {2, 3, 0, 9.f},
                        {3, 0, 0, .25f}, {14, 0, 0, 1.f}, {8, 4, 1, -.25f}};
    Prefix->TargetStep = 5;
    std::string Error;
    FCheckpointProduct Built;
    const auto Bake = [&] { return CookCheckpoint(Prefix, "Start", Checkpoints, Ddc, Built, Error); };
    CHECK(Bake() && Built.Executed == 1 && Built.AdvancedSteps == 3 && !Built.ReusedSource);
    CHECK(Built.Key.Step == 5 && Built.Key.Digest != Identify(*Prefix).Digest);
    FCheckpoint Saved;
    CHECK(Reload(Built, *Prefix, Saved) && Matches(Saved, Built.Key));
    FSampleResult Result, Direct;
    CHECK(Sample(Prefix, {}, true, 0, Direct, Error) && *Saved.State == *Direct.State);
    CHECK(CheckCheckpointCodec(Saved, *Prefix, Direct.Height));
    CHECK(Resume(Prefix, Saved, 3, Result, Error));
    CHECK(Result.State == Saved.State && Result.Executed == 1 && Result.AdvancedSteps == 0);
    CHECK(Result.Height->Samples == Direct.Height->Samples);

    auto Query = std::make_shared<FQuery>(*Prefix);
    Query->TargetStep = 10;
    FProduct HeightProduct;
    const auto Compare = [&]
    {
        CHECK(IdentifyCheckpoint(*Query, 5) == Saved.Key);
        CHECK(Sample(Query, {}, true, 31, Direct, Error) && Direct.AdvancedSteps == 8);
        CHECK(Resume(Query, Saved, 17, Result, Error) && Result.AdvancedSteps == 5 && Result.Executed == 2);
        CHECK(Result.Height->Key == Identify(*Query) && Result.Height->Samples == Direct.Height->Samples);
        CHECK(*Result.State == *Direct.State);
        CHECK(Cook(Query, Saved, "Tail", Heights, Ddc, HeightProduct, Error));
        CHECK(HeightProduct.AdvancedSteps == 5 && HeightProduct.Key == Direct.Height->Key);
        FSnapshot Loaded;
        CHECK(Reload(HeightProduct, Loaded) && Loaded->Samples == Result.Height->Samples);
        CHECK(Cook(Query, "Tail", Heights, Ddc, HeightProduct, Error));
        CHECK(HeightProduct.ReusedSource && HeightProduct.ReusedPackage && !HeightProduct.AdvancedSteps);
        return true;
    };
    CHECK(Compare());
    const auto Original = Result;
    Query->Impulses[0].Strength = Prefix->Impulses[0].Strength = -1.f;
    CHECK(Bake() && Built.ReusedSource && Built.ReusedPackage && !Built.Executed && !Built.AdvancedSteps);
    CHECK(Compare());
    CHECK(Result.Height->Key != Original.Height->Key && Result.Height->Samples != Original.Height->Samples);
    CHECK(*Result.State != *Original.State);

    const auto BeforeFailure = Result;
    auto Changed = std::make_shared<FQuery>(*Query);
    Changed->Impulses[3].Strength = .75f; // Already accounted for in Initial.
    CHECK(IdentifyCheckpoint(*Changed, 5) == Saved.Key && Identify(*Changed) == Identify(*Query));
    std::swap(Changed->Impulses[2], Changed->Impulses[4]);
    CHECK(IdentifyCheckpoint(*Changed, 5) != Saved.Key);
    *Changed = *Query;
    Changed->Initial.Cells[1].Velocity += .25f;
    CHECK(!Resume(Changed, Saved, 0, Result, Error));
    *Changed = *Query;
    Changed->TargetStep = 4;
    CHECK(!IdentifyCheckpoint(*Changed, 5).Digest && !IdentifyCheckpoint(*Changed, 1).Digest);
    CHECK(!Resume(Changed, Saved, 0, Result, Error));
    *Changed = *Query;
    Changed->Impulses[5].X = Query->Initial.Width; // Even a future event must be well formed.
    CHECK(!IdentifyCheckpoint(*Changed, 5).Digest && !Resume(Changed, Saved, 0, Result, Error));
    *Changed = *Query;
    Changed->Impulses[1].Strength += .5f;
    CHECK(IdentifyCheckpoint(*Changed, 5) != Saved.Key);
    CHECK(!Resume(Changed, Saved, 0, Result, Error) && !Error.empty());
    CHECK(!Cook(Changed, Saved, "Tail", Heights, Ddc, HeightProduct, Error));
    CHECK(!Resume(Query, {}, 0, Result, Error));
    // The previous result and warm height must survive bad state and a failed suffix.
    auto Invalid = std::make_shared<FField>(*Saved.State);
    Invalid->Cells[0].Velocity = std::numeric_limits<float>::infinity();
    const FCheckpoint Broken{Saved.Key, Invalid};
    CHECK(!Resume(Query, Broken, 0, Result, Error));
    CHECK(!Cook(Query, Broken, "Tail", Heights, Ddc, HeightProduct, Error));
    *Changed = *Query;
    const auto Max = std::numeric_limits<float>::max();
    Changed->Impulses.push_back({6, 0, 0, Max});
    Changed->Impulses.push_back({6, 0, 0, Max});
    CHECK(!Resume(Changed, Saved, 0, Result, Error));
    CHECK(!Cook(Changed, Saved, "Tail", Heights, Ddc, HeightProduct, Error));
    CHECK(Result.Height == BeforeFailure.Height && Result.State == BeforeFailure.State);
    CHECK(Result.AdvancedSteps == BeforeFailure.AdvancedSteps && HeightProduct.Key == Direct.Height->Key);
    FSnapshot Loaded;
    CHECK(Reload(HeightProduct, Loaded) && Loaded->Samples == Result.Height->Samples);
    const auto Previous = Built;
    Prefix->Impulses[1].Strength += .5f;
    CHECK(Bake() && !Built.ReusedSource && Built.Key != Previous.Key && Built.Guid == Previous.Guid);
    FCheckpoint Updated;
    CHECK(Reload(Built, *Prefix, Updated) && *Updated.State != *Saved.State);
    Prefix->Initial.Cells.clear();
    CHECK(!Bake());
    std::printf("FieldCheckpoint prefix=%u suffix=%u full=%u future_edit=matched stale_prefix=rejected\n",
        Saved.Key.Step, Result.AdvancedSteps, Direct.AdvancedSteps);
    return true;
}

class FFieldBakeCases final : public FEngineBase
{
    int OnRun() override
    {
        const auto Root = Fs::current_path() / ("FieldBake-"
            + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        if (!Fs::create_directory(Root)) return 1;
        struct FCleanup
        {
            Fs::path Path;
            ~FCleanup() { std::error_code Ec; Fs::remove_all(Path, Ec); }
        } Cleanup{Root};
        return CheckSolver() && CheckBake(Root) && CheckCheckpoint(Root)
            && CheckSampleRevision(Root / "Revision") ? 0 : 1;
    }
};
}

MAHO_IMPLEMENT_ENGINE(FFieldBakeCases)
