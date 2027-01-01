// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <Asset/IAsset.h>
#include <ComputeBake/Data.h>
#include <Runtime/EngineBase.h>
#include <VFS/IVFS.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <limits>

namespace
{
using namespace Maho;
using namespace Maho::ComputeBake;
namespace Fs = std::filesystem;
using FBytes = std::vector<std::byte>;

#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "DataBake line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

// Independent domain. A revision identifies a set of edge traversal costs.
// This target has no dependency on the field, graph or graphics libraries.
struct FCosts
{
    std::uint32_t Revision{1};
    std::array<std::uint16_t, 4> Weights{100, 20, 12, 33};
    bool operator==(const FCosts&) const = default;
};
constexpr std::size_t MaxBytes = 3 * sizeof(std::uint32_t) + 4 * sizeof(std::uint16_t) + sizeof(std::uint64_t);
constexpr std::string_view CostType = "Navigation.EdgeCosts";

void Encode(const FCosts& Costs, FBytes& Bytes)
{
    FAssetBinaryWriter W(Bytes);
    W.WriteU32(1); // schema
    W.WriteU32(Costs.Revision);
    W.WriteU32(static_cast<std::uint32_t>(Costs.Weights.size()));
    for (auto Cost : Costs.Weights) W.WriteU16(Cost);
    W.WriteU64(ComputeAssetHash64(Bytes.data(), Bytes.size()));
}

bool Accept(std::span<const std::byte> Bytes, const FCosts& Expected)
{
    FAssetBinaryReader R(Bytes);
    std::uint32_t Schema{}, Count{};
    std::uint64_t Hash{};
    FCosts Read;
    if (Bytes.size() != MaxBytes || !R.ReadU32(Schema) || Schema != 1
        || !R.ReadU32(Read.Revision) || !Read.Revision || !R.ReadU32(Count) || Count != Read.Weights.size())
        return false;
    for (auto& Cost : Read.Weights)
        if (!R.ReadU16(Cost) || !Cost || Cost > 4096) return false;
    return R.ReadU64(Hash) && Hash == ComputeAssetHash64(Bytes.data(), Bytes.size() - sizeof(Hash))
        && !R.Remaining() && Read == Expected;
}

bool Reload(const FDataProduct& Product, const FCosts& Expected)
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
        auto Asset = Assets->GetAsset(Handle);
        CHECK(Asset && Asset->GetHeader().TypeTag == CostType
            && Asset->GetHeader().TargetPlatform == EAssetTargetPlatform::Neutral);
        auto Blob = Asset->FindChunk(EAssetChunkKind::DataBlob);
        CHECK(Blob && Accept(Blob->Bytes, Expected));
    }
    CHECK(Assets->Release(Handle));
    (void)Assets->CollectGarbage();
    Assets->ClearRegistry();
    CHECK(Vfs->Unmount(Mount));
    return true;
}

bool CheckPublication(const Fs::path& Root)
{
    FCosts Costs;
    FDataProduct Product;
    std::string Error;
    unsigned Calls{};
    FDataCodec Codec{CostType, MaxBytes,
        [&](std::span<const std::byte> B) { return Accept(B, Costs); },
        [&](FBytes& B, std::string&) { ++Calls; Encode(Costs, B); return true; }};
    const auto Cook = [&] { return CookData(Codec, "Costs", Root, {}, Product, Error); };
    CHECK(!CookData(Codec, "cOn", Root, {}, Product, Error));
    CHECK(!CookData(Codec, "LPT9", Root, {}, Product, Error));
    CHECK(!CookData(Codec, "../Costs", Root, {}, Product, Error));
    CHECK(!CookData(Codec, "Costs", Root, Root / "Content" / "Cache", Product, Error));
    CHECK(!Calls && !Product.Guid.IsValid());

    // Re-enter deterministically during a live write. A competing caller must
    // never reach its encoder or remove the directory owned by the first one.
    const auto Stage = Root / ".bake-costs";
    auto First = Codec;
    First.Encode = [&](FBytes& B, std::string& Reason)
    {
        FDataProduct Other;
        std::string Conflict;
        CHECK(!CookData(Codec, "cOsTs", Root / ".", {}, Other, Conflict));
        CHECK(!Conflict.empty() && !Calls && Fs::is_directory(Stage));
        return Codec.Encode(B, Reason);
    };
    CHECK(CookData(First, "Costs", Root, {}, Product, Error) && Calls == 1 && !Fs::exists(Stage));
    auto Meta = Product.Source;
    Meta += ".meta";
    const std::array Files{Product.Source, Meta, Product.Asset};
    std::array<Fs::file_time_type, 3> Times;
    for (std::size_t I = 0; I < Files.size(); ++I)
    {
        Fs::last_write_time(Files[I], Fs::file_time_type::clock::now() - std::chrono::hours(24));
        Times[I] = Fs::last_write_time(Files[I]);
    }
    CHECK(Cook() && Product.ReusedSource && !Product.ReusedPackage && Calls == 1);
    for (std::size_t I = 0; I < Files.size(); ++I) CHECK(Fs::last_write_time(Files[I]) == Times[I]);

    // Same-length damage and a matching timestamp must not count as a hit.
    {
        std::fstream Disk(Product.Asset, std::ios::in | std::ios::out | std::ios::binary);
        Disk.put(0);
        Disk.close();
        CHECK(Disk.good());
    }
    Fs::last_write_time(Product.Asset, Times[2]);
    CHECK(Cook() && Product.ReusedSource && Calls == 1 && Reload(Product, Costs));

    // Simulate loss of the output directory after preflight. Both the new
    // payload and its new type tag have been published when the final rename
    // fails. A retry with the old demand must be a source hit.
    const auto Saved = Product;
    const auto Initial = Costs;
    ++Costs.Revision;
    auto Missing = Codec;
    Missing.TypeTag = "Navigation.OtherCosts";
    Missing.Encode = [&](FBytes& B, std::string&)
    {
        Encode(Costs, B);
        Fs::rename(Root / "Content", Root / "Offline");
        return true;
    };
    CHECK(!CookData(Missing, "Costs", Root, {}, Product, Error));
    CHECK(Error.find("publish") != std::string::npos && !Fs::exists(Stage));
    CHECK(Product.Guid == Saved.Guid && Product.ReusedSource == Saved.ReusedSource);
    Fs::rename(Root / "Offline", Root / "Content");
    CHECK(Reload(Product, Initial));
    Costs = Initial;
    CHECK(Cook() && Product.ReusedSource && Calls == 1);

    // A stale stage may contain the only remaining backup. Leave it intact.
    CHECK(Fs::create_directory(Stage));
    Fs::copy_file(Product.Source, Stage / "Costs.mdata.previous");
    CHECK(!Cook() && Fs::is_regular_file(Stage / "Costs.mdata.previous"));
    Fs::rename(Stage, Root / "Quarantined");
    ++Costs.Revision;
    CHECK(Cook() && !Product.ReusedSource && Calls == 2 && Reload(Product, Costs));
    std::puts("DataBake publish rollback=1 conflict=1 unchanged_files=3 repaired=1");
    return true;
}

bool CheckData(const Fs::path& Root)
{
    const auto Cache = Root / "Cache";
    FCosts Costs;
    unsigned Calls{};
    FDataCodec Codec{CostType, MaxBytes,
        [&](std::span<const std::byte> B) { return Accept(B, Costs); },
        [&](FBytes& B, std::string&) { ++Calls; Encode(Costs, B); return true; }};
    FDataProduct Product;
    std::string Error;
    const auto Bake = [&] { return CookData(Codec, "Costs", Root, Cache, Product, Error); };
    CHECK(Bake() && !Product.ReusedSource && !Product.ReusedPackage && Calls == 1);
    CHECK(Reload(Product, Costs));
    const auto Guid = Product.Guid;
    CHECK(Bake() && Product.ReusedSource && Product.ReusedPackage && Calls == 1);

    // File length is checked before asking the domain to decode. Repair from
    // the captured input, then reject a damaged Step B image of the same size.
    Fs::resize_file(Product.Source, MaxBytes + 1);
    CHECK(Bake() && !Product.ReusedSource && Product.ReusedPackage && Calls == 2);
    const auto OldImage = Fs::directory_iterator(Cache / "DataStepB")->path();
    // The reader must reject a bloated cache entry before reading it or
    // publishing it to the compiler's output. A normal miss repopulates it.
    const auto ValidSize = Fs::file_size(OldImage);
    Fs::resize_file(OldImage, MaxBytes + 65537u);
    CHECK(Bake() && Product.ReusedSource && !Product.ReusedPackage && !Product.RejectedPackage
        && Fs::file_size(OldImage) == ValidSize && Calls == 2);
    {
        std::fstream Corrupt(OldImage, std::ios::in | std::ios::out | std::ios::binary);
        Corrupt.seekp(-1, std::ios::end);
        Corrupt.put(1);
        Corrupt.close();
        CHECK(Corrupt.good());
    }
    CHECK(Bake() && Product.ReusedSource && !Product.ReusedPackage && Product.RejectedPackage && Calls == 2);
    CHECK(Reload(Product, Costs));
    Fs::copy_file(Product.Asset, OldImage, Fs::copy_options::overwrite_existing);
    ++Costs.Revision;
    CHECK(Bake() && Product.Guid == Guid && !Product.ReusedSource && !Product.ReusedPackage && Calls == 3);
    // Correct asset envelope, correct GUID, wrong source version.
    for (const auto& Entry : Fs::directory_iterator(Cache / "DataStepB"))
        if (Entry.path() != OldImage) Fs::copy_file(OldImage, Entry.path(), Fs::copy_options::overwrite_existing);
    CHECK(Bake() && Product.ReusedSource && Product.RejectedPackage && Calls == 3);
    CHECK(Reload(Product, Costs));

    const auto LastGood = Costs;
    Costs.Weights[1] = 0;
    CHECK(!Bake() && !Error.empty() && Calls == 4);
    Costs = LastGood;
    ++Costs.Revision;
    // Deliberately permissive decoder. The packager still owns size bounds.
    const auto DecodeCosts = Codec.Accept;
    Codec.Accept = [](auto) { return true; };
    Codec.TypeTag = "Other.Costs";
    Codec.Encode = [](FBytes& B, std::string&) { B.resize(MaxBytes + 1); return true; };
    CHECK(!Bake() && !Error.empty());
    Codec.Encode = [](FBytes&, std::string&) { return true; };
    CHECK(!Bake() && !Error.empty());
    Codec.Accept = DecodeCosts;
    Codec.TypeTag = CostType;
    Codec.Encode = [&](FBytes& B, std::string&) { Encode(Costs, B); B.back() ^= std::byte{1}; return true; };
    CHECK(!Bake() && !Error.empty());
    Costs = LastGood;
    Codec.Encode = [&](FBytes& B, std::string&) { ++Calls; Encode(Costs, B); return true; };
    Codec.MaxBytes = std::numeric_limits<std::size_t>::max();
    CHECK(!Bake() && !Error.empty() && Calls == 4);
    Codec.MaxBytes = MaxBytes;
    Codec.TypeTag = "Bad\"Tag";
    CHECK(!Bake() && !Error.empty() && Calls == 4);
    CHECK(Product.Guid == Guid && Reload(Product, LastGood));
    std::printf("DataBake type=Navigation.EdgeCosts revisions=%u encodes=%u\n", LastGood.Revision, Calls);
    return true;
}

bool CheckRaw(FTaskSystem& Tasks, const Fs::path& Root)
{
    const auto Cache = Root / "Cache";
    FBytes Payload{std::byte{'M'},std::byte{'A'},std::byte{'R'},std::byte{'D'}};
    const FDataCodec Codec{"Sample.Binary", 256u * 1024u,
        [&](auto Data) { return std::ranges::equal(Data,Payload); },
        [&](FBytes& Out,std::string&) { Out = Payload; return true; }};
    FDataProduct Product;
    std::string Error;
    // The two opaque four-byte payloads must both round trip as Raw.
    for (const auto Last : {std::byte{'D'}, std::byte{'C'}})
    {
        Payload.back() = Last;
        CHECK(CookData(Codec,"Raw",Root,Cache,Product,Error) && !Product.ReusedSource);
        CHECK(CookData(Codec,"Raw",Root,Cache,Product,Error) && Product.ReusedSource && Product.ReusedPackage);
        CHECK(Fs::file_size(Product.Source) == 4);
    }

    // Independent destinations legitimately share one cold DataStepB key.
    // Validate every package, including any concurrently observed hit.
    Payload.resize(Codec.MaxBytes,std::byte{42});
    constexpr unsigned Roots = 12;
    std::atomic<unsigned> Complete{};
    const auto Jobs = Tasks.ParallelFor("ComputeData.SharedCache", Roots, 1, [&](FTaskBuilder&)
    {
        return [&](std::size_t Begin, std::size_t End)
        {
            for (auto I = Begin; I < End; ++I)
            {
                FDataProduct Local;
                std::string Reason;
                if (CookData(Codec,"Raw",Root / std::to_string(I),Cache,Local,Reason)
                    && !Local.ReusedSource && !Local.RejectedPackage) ++Complete;
            }
        };
    });
    CHECK(Jobs.IsValid());
    Tasks.Wait(Jobs);
    CHECK(Complete == Roots && CookData(Codec,"Raw",Root,Cache,Product,Error)
        && Product.ReusedPackage && !Product.RejectedPackage);
    for (const auto& Entry : Fs::directory_iterator(Cache / "DataStepB"))
        CHECK(Entry.is_regular_file() && Entry.path().extension() == ".ddc");
    std::printf("DataBake raw=MARD/MARC shared_cache_roots=%u oversized_cache=miss\n",Roots);
    return true;
}

class FDataBakeCases final : public FEngineBase
{
    int OnRun() override
    {
        const auto Root = Fs::current_path() / ("ComputeDataBake-"
            + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        if (!Fs::create_directory(Root)) return 1;
        struct FCleanup
        {
            Fs::path Path;
            ~FCleanup() { std::error_code Ec; Fs::remove_all(Path, Ec); }
        } Cleanup{Root};
        return TaskSystem().Advance(1).Frame == 1 && CheckData(Root)
            && CheckPublication(Root / "Publication Check") && CheckRaw(TaskSystem(),Root / "Raw") ? 0 : 1;
    }
};
}

MAHO_IMPLEMENT_ENGINE(FDataBakeCases)
