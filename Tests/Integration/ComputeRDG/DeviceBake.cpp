// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeAsset/Snapshot.h>
#include <ComputeBake/Bake.h>
#include <ComputeCPU/Batch.h>
#include <VFS/IVFS.h>
#include "WaterHost.h"

#include <cstring>

namespace
{
using namespace Maho;
using namespace Maho::ComputeTest;
using namespace Maho::ComputeBake;
namespace Fs = std::filesystem;

struct FImpact
{
    std::uint32_t Step, Cell;
    int Millimetres;
};

struct FPending
{
    FRing::FTicket Ticket;
    FHeightKey Key;
    std::shared_ptr<const FQuery> Query;
};

FSnapshot Reload(const FProduct& Product, FHeightKey Requested, FHeightKey Other)
{
    using ComputeAsset::EStatus;
    using FSource = ComputeAsset::TSnapshot<FHeight>;
    auto Vfs = GetVFS();
    auto Assets = GetAssetService();
    CHECK(Vfs && Assets);
    const auto Mount = Vfs->MountPhysical("/Content", Product.Asset.parent_path().string(), 10, true);
    CHECK(Mount.IsValid());
    const auto Guid = Product.Guid;
    const auto Path = "/Content/" + Product.Asset.filename().string();
    const ComputeAsset::FDemand Exact{Guid, Requested.Digest, {Requested.Step, 0}};
    const ComputeAsset::FDemand Lagged{Guid, Requested.Digest, {Requested.Step + 1u, 1}};
    const ComputeAsset::FDemand TooOld{Guid, Requested.Digest, {Requested.Step + 1u, 0}};
    const ComputeAsset::FDemand WrongVersion{Guid, Other.Digest, Exact.Time};
    const auto DecodeHeight = [Guid, Requested, Other](const IAssetObject& Object) -> FSource::FSample
    {
        FSnapshot Height;
        if (Decode(Object, Guid, Other, EDemand::Sample, Height)
            || Decode(Object, Guid, Requested, EDemand::ContinueSimulation, Height)
            || !Decode(Object, Guid, Requested, EDemand::Sample, Height)) return {};
        return {Height, Height->Key.Digest, Height->Key.Step};
    };

    FSource Source;
    const auto First = Source.Begin(Exact, DecodeHeight, Path);
    const auto Second = Source.Begin(Lagged, DecodeHeight); // same registered GUID, same load
    CHECK(Source.Poll(First) == EStatus::Superseded && !Source.Cancel(First));
    FSource Peer;
    const auto AlsoReading = Peer.Begin(Exact, DecodeHeight);
    CHECK(Peer.Cancel(AlsoReading) && Peer.Poll(AlsoReading) == EStatus::Cancelled);
    CHECK(Source.PumpUntil(Second, std::chrono::seconds(8)) == EStatus::Published);
    const auto Loaded = Source.Find(Exact).Value;
    CHECK(Loaded && Source.Find(Lagged).Step == Requested.Step);
    CHECK(!Source.Find(TooOld).Value && !Source.Find(WrongVersion).Value);

    // Reject a new identity or unsatisfied time without erasing the previous sample.
    CHECK(Source.Poll(Source.Begin(WrongVersion, DecodeHeight)) == EStatus::Rejected);
    CHECK(Source.Poll(Source.Begin(TooOld, DecodeHeight)) == EStatus::Rejected);
    const ComputeAsset::FDemand Different{FAssetGuid::FromPath("/Content/Other.masset"), Exact.Version, Exact.Time};
    CHECK(Source.Poll(Source.Begin(Different, DecodeHeight, Path)) == EStatus::Rejected);
    CHECK(!Source.Find(Different).Value);
    FSource::FTicket Replacement;
    const auto DuringDecode = Source.Begin(Exact, [&](const IAssetObject& Object)
    {
        Replacement = Source.Begin(Exact, DecodeHeight);
        return DecodeHeight(Object);
    });
    CHECK(Source.Poll(DuringDecode) == EStatus::Superseded && Source.Cancel(Replacement));
    CHECK(Source.Find(Exact).Value == Loaded);
    const auto Missing = Source.Begin(Exact, DecodeHeight, "/Content/Absent.masset");
    CHECK(Source.Poll(Missing) == EStatus::Failed);
    const auto Cancel = Source.Begin(Exact, DecodeHeight);
    CHECK(Source.Cancel(Cancel) && !Source.Cancel(Cancel) && Source.Find(Exact).Value == Loaded);
    {
        FSource Abandoned;
        (void)Abandoned.Begin(Exact, DecodeHeight);
    }
    // The test host evicts every unreferenced asset to catch leaked handles.
    CHECK(Assets->CollectGarbage() && !Assets->FindLoadedAsset(Guid));
    CHECK(Vfs->Unmount(Mount));

    Compute::FGraph Plan;
    const auto FromDisk = Plan.Input<FHeight>("Baked");
    const auto FirstCell = Plan.Map("FirstCell", [](const FHeight& H) { return H.Samples[0]; }, FromDisk);
    std::string Error;
    CHECK(Plan.Compile(Error));
    Compute::FInstance Instance;
    Compute::FRun Run(Plan, Instance);
    CHECK(!Source.Bind(Run, FromDisk, TooOld) && Source.Bind(Run, FromDisk, Lagged));
    CHECK(Run.Request({FirstCell, 0, Lagged.Time}) && Run.Execute() && Run.Commit());
    const auto Cell = Run.Get<float>(FirstCell);
    CHECK(Cell && *Cell == Loaded->Samples[0] && Run.ActualStep(FirstCell) == Requested.Step);
    return Loaded;
}

FSnapshot Bake(const FPending& Request, const FField& Ready, FHeightKey Other)
{
    CHECK(Ready.Step == Request.Key.Step && Ready.Width == Request.Key.Width && Ready.Height == Request.Key.Height);
    auto Height = std::make_shared<FHeight>();
    Height->Key = Request.Key;
    for (const auto& Cell : Ready.Cells) Height->Samples.push_back(Cell.Height);
    const auto Root = Fs::current_path() / ("DeviceBake-"
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    CHECK(Fs::create_directory(Root));
    struct FCleanup
    {
        Fs::path Path;
        ~FCleanup() { std::error_code Ec; Fs::remove_all(Path, Ec); }
    } Cleanup{Root};
    FProduct Built;
    std::string Error;
    CHECK(!CookHeight(Other, Height, "Wave", Root, Root / "DDC", Built, Error) && !Error.empty());
    if (!CookHeight(Request.Key, Height, "Wave", Root, Root / "DDC", Built, Error))
        throw std::runtime_error(Error);
    CHECK(Built.Key == Request.Key && !Built.Executed && !Built.ReusedPackage);
    CHECK(Fs::is_regular_file(Built.Source) && Fs::is_regular_file(Built.Asset));
    const auto Loaded = Reload(Built, Request.Key, Other);
    CHECK(Matches(Loaded, Request.Key) && Loaded != Height && Loaded->Samples.size() == Height->Samples.size());
    CHECK(!std::memcmp(Loaded->Samples.data(), Height->Samples.data(), Height->Samples.size() * sizeof(float)));
    return Loaded;
}

class FDeviceBakeCases final : public FWaterHost
{
    void RunCase(IRHI& Device, IRDGService& RDG, const TComputePipeline<FIntegrate>& Pipeline,
                 FBufferState& State, FRing& Ring) override
    {
        auto Initial = MakeField(Size.Width, Size.Height);
        Initial.Cells[0] = {.125f, -.02f};
        const std::vector<FImpact> Impacts{
            {1, 0, 150}, {2, 74, -250}, {2, 74, 75}, {4, 376, 100}, {6, 199, 500}};
        Compute::FGraph Plan;
        const auto Input = Plan.Input<std::vector<FImpact>>("Impacts");
        const auto Recording = Plan.Input<FRecording>("Recording");
        const auto Log = Plan.Map("ConvertImpacts", [](const std::vector<FImpact>& Source)
        {
            std::vector<FImpulse> Result;
            for (const auto& E : Source)
                Result.push_back({E.Step, E.Cell % Size.Width, E.Cell / Size.Width, E.Millimetres / 1000.f});
            return Result;
        }, Input);
        const auto Output = AddWater(Plan, "Water", Recording, Log);
        std::string Error;
        CHECK(Plan.Compile(Error));
        Compute::FInstance Instance;
        auto& Tasks = TaskSystem();
        const auto Submit = [&](std::uint32_t To, bool Cancel)
        {
            FRDGBuilder Graph(RDG, {ERDGQueuePolicy::AllowAsyncCompute, false});
            const auto From = State.Step();
            const auto Seed = From ? std::span<const std::byte>{} : std::as_bytes(std::span(Initial.Cells));
            Compute::FRun Run(Plan, Instance);
            const auto Record = [&](const FBufferStep& Binding)
            {
                const FRecording R{Graph.View(), Pipeline, Device.GetCapabilities(), Binding, Size, 4};
                if (!Run.Bind(Input, 1, Impacts) || !Run.Bind(Recording, Graph.View().GetGraphId(), R)
                    || !Run.Require(Output) || !Compute::ScheduleMixed(Run, Tasks)) return false;
                const auto Written = Run.Get<FRDGBufferHandle>(Output);
                return Written && *Written == Binding.Candidate;
            };
            const auto Buffer = State.RecordRDG(Graph.View(), From, To, Seed, Record);
            CHECK(Buffer.IsValid());
            // Cancellation drops the CPU candidate too. Only a committed
            // conversion may be reused. The RDG declaration always runs.
            CHECK(Run.Stats().Tasks == (From ? 0u : 1u) && Run.Stats().Executed == Run.Stats().Tasks + 1);
            const auto Converted = Run.Get<std::vector<FImpulse>>(Log);
            CHECK(Converted && Converted->size() == Impacts.size());
            const auto Query = std::make_shared<const FQuery>(FQuery{Initial, *Converted, To});
            FPending Pending{Ring.Acquire(Bytes), Identify(*Query), Query};
            CHECK(Pending.Key.Digest && Pending.Ticket);
            CHECK(RecordReadback(Graph.View(), Buffer, Pending.Ticket.Destination, ReadbackDesc));
            if (Cancel)
            {
                Graph.Abort();
                Run.Cancel();
                CHECK(Ring.Cancel(Pending.Ticket) && !Run.Commit());
                CHECK(State.Poll() == EPublication::Cancelled && State.Step() == From);
                return FPending{};
            }
            const auto Execution = Graph.Execute(Tasks);
            CHECK(Execution && Ring.Commit(Pending.Ticket, Execution));
            Tasks.Wait(Execution.Task);
            CHECK(State.Poll() == EPublication::Accepted && State.Step() == To && Run.Commit());
            return Pending;
        };

        Submit(4, true);
        const auto Early = Submit(4, false);
        const auto Late = Submit(7, false);
        CHECK(Early.Key != Late.Key && !Ring.Acquire(Bytes));
        const auto Newer = ReadCompleted(Ring, Late.Ticket, Late.Key.Step);
        const auto Older = ReadCompleted(Ring, Early.Ticket, Early.Key.Step);
        CHECK(State.Step() == Late.Key.Step && Older.Cells != Newer.Cells);

        // No CPU integration has taken place. Publish the older readback
        // under its own identity, independent of the current device state.
        const auto Loaded = Bake(Early, Older, Late.Key);
        FSampleResult Result;
        CHECK(Sample(Early.Query, Loaded, false, 11, Result, Error));
        CHECK(!Result.Executed && Result.Height == Loaded && !Result.State);
        CHECK(Sample(Early.Query, Loaded, true, 19, Result, Error));
        CHECK(Result.Executed == 1 && Result.Height == Loaded && Result.State);
        const auto FirstError = MaxError(Older, *Result.State);
        CHECK(Sample(Late.Query, Loaded, true, 11, Result, Error));
        CHECK(Result.Executed == 2 && Result.State && Matches(Result.Height, Late.Key));
        const auto LastError = MaxError(Newer, *Result.State);
        for (std::size_t I = 0; I < Newer.Cells.size(); ++I)
            CHECK(std::abs(Newer.Cells[I].Height - Result.Height->Samples[I]) <= SampleTolerance);
        std::printf("ComputeDeviceBake cells=%zu baked=%u resident=%u cpu_tasks=1/1/0 "
                    "executed=0/1/2 max_abs_error=%g tolerance=%g\n", Older.Cells.size(), Older.Step,
                    Newer.Step, std::max(FirstError, LastError), SampleTolerance);
    }
};
}
MAHO_IMPLEMENT_ENGINE(FDeviceBakeCases)
