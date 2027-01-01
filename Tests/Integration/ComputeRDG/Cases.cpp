// Copyright (c) 2026 Maho Engine contributors.
#include "WaterHost.h"
#include "WaterPass.h"
#include <ComputeRDG/Readback.h>

namespace
{
using namespace Maho;
using namespace Maho::ComputeTest;

struct FRequest
{
    FBufferReadback Sample;
    FField Expected;
};

// Archived verification explicitly names the original version. A live consumer
// would request State.Version() and discard a result for a superseded value.
float Compare(FRequest Request)
{
    using E = FBufferReadback::EResult;
    const auto Version = Request.Sample.Version();
    CHECK(Version && Version.Step()==Request.Expected.Step);
    auto Actual = MakeField(Size.Width, Size.Height);
    Actual.Step = static_cast<std::uint32_t>(Version.Step());
    const auto Data = std::as_writable_bytes(std::span(Actual.Cells));
    CHECK(Request.Sample.Poll(Version, Data.subspan(1))==E::Invalid);
    const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    E Status;
    do
    {
        Status = Request.Sample.Poll(Version, Data);
        if (Status == E::Pending) std::this_thread::yield();
    } while (Status == E::Pending && std::chrono::steady_clock::now() < Deadline);
    CHECK(Status==E::Ready && Request.Sample.Poll(Version, Data)==E::Invalid);
    return MaxError(Actual, Request.Expected);
}

enum class ECase { Cancel, FailRecording, AdvanceOnly, Sample };

class FComputeCases final : public FWaterHost
{
    void RunCase(IRHI& Device, IRDGService& RDG, const TComputePipeline<FIntegrate>& Pipeline,
                 FBufferState& State, FRing& Ring) override
    {
        std::string Error;
        FWaterPlan Plan;
        CHECK(Plan.Plan.Compile(Error));
        auto& Tasks = TaskSystem();
        auto Reference = MakeField(Size.Width, Size.Height);
        Reference.Cells[0] = {.12f, -.01f};
        Reference.Cells.back() = {-.1f, .03f};
        const std::vector<FImpulse> Log{{1,0,0,.35f}, {2,7,8,.07f}, {2,7,8,-.02f},
            {4,28,12,-.1f}, {6,7,8,.29f}, {7,28,0,-.2f}, {8,15,6,.35f}, {11,0,12,-.32f}};
        CHECK(IsValid(Reference) && std::ranges::all_of(Log, [&](auto E) { return IsValid(E,Reference); }));

        FBufferStep Stale;
        {
            FRDGBuilder Graph(RDG);
            const auto Seed = std::as_bytes(std::span(Reference.Cells));
            auto Empty = [](const FBufferStep&) { return true; };
            CHECK(!State.RecordRDG(Graph.View(), 0, 1, Seed, Empty).IsValid());
            CHECK(!State.RecordRDG(Graph.View(), 0, 0, Seed, Empty).IsValid());
            const auto OverBudget = [&](const FBufferStep& Binding)
            {
                return Plan.Record({Graph.View(), Pipeline, Device.GetCapabilities(), Binding, Size, 2}, Log);
            };
            CHECK(!State.RecordRDG(Graph.View(), 0, 3, Seed, OverBudget).IsValid());
            const auto BadImpulse = [&](const FBufferStep& Binding)
            {
                return Plan.Record({Graph.View(), Pipeline, Device.GetCapabilities(), Binding, Size, 1},
                                   {{1, Size.Width, 0, .1f}});
            };
            CHECK(!State.RecordRDG(Graph.View(), 0, 1, Seed, BadImpulse).IsValid());
            FBufferState Alias({Resident[0],Resident[0]}, DeviceDesc);
            CHECK(!Alias.RecordRDG(Graph.View(), 0, 1, Seed, Empty).IsValid());
            struct FInjectedRejection {};
            bool Reentered = false;
            const auto Reject = [&](const FBufferStep& Binding) -> bool
            {
                Stale = Binding;
                CHECK(Binding.BelongsTo(Graph.View()));
                // A valid ticket alone cannot vouch for edited handles or
                // a different interval inside the same declaration.
                const auto Fake = Graph.CreateTransientBuffer({Bytes, ERHIBufferUsage::Storage,
                    ERHIMemoryUsage::GpuOnly, "Test.OtherState"});
                CHECK(Fake.IsValid());
                for (unsigned Field = 0; Field < 4; ++Field)
                {
                    auto Edited = Binding;
                    if (Field == 0) Edited.Previous = Fake;
                    if (Field == 1) Edited.Candidate = Fake;
                    if (Field == 2) ++Edited.From;
                    if (Field == 3) ++Edited.To;
                    CHECK(!Edited.BelongsTo(Graph.View()));
                    CHECK(!Plan.Record({Graph.View(), Pipeline, Device.GetCapabilities(), Edited, Size, 2}, Log));
                }
                const auto Nested = [&](const FBufferStep&) { Reentered = true; return true; };
                CHECK(!State.RecordRDG(Graph.View(), 0, 1, Seed, Nested).IsValid() && !Reentered);
                auto Limits = Device.GetCapabilities();
                Limits.MaxComputeWorkGroupInvocations = 63;
                CHECK(!Plan.Record({Graph.View(), Pipeline, Limits, Binding, Size, 1}, Log));
                Limits = Device.GetCapabilities();
                Limits.MaxStorageBufferRange = Bytes;
                const std::vector<FImpulse> Overflow(Bytes/sizeof(FImpulse)+1, Log.front());
                CHECK(!Plan.Record({Graph.View(), Pipeline, Limits, Binding, Size, 1}, Overflow));
                throw FInjectedRejection{};
            };
            bool Threw = false;
            try { (void)State.RecordRDG(Graph.View(), 0, 1, Seed, Reject); }
            catch (const FInjectedRejection&) { Threw = true; }
            CHECK(Threw && !State.Candidate(Graph.View()) && !State.Version());
            Graph.Abort();
            CHECK(State.Poll()==EPublication::Idle);
        }

        const auto SharedLog = std::make_shared<const std::vector<FImpulse>>(Log);
        std::array<unsigned,2> Slots{};
        unsigned Passes = 0, Samples = 0;
        FRDGExecution PreviousExecution;
        FBufferVersion RejectedVersion;
        const auto Submit = [&](std::uint32_t To, ECase Mode)
        {
            const auto From = Reference.Step;
            const auto Prior = State.Version();
            CHECK(From==State.Step() && From==Prior.Step() && To>From);
            const auto Initial = From ? std::span<const std::byte>{} : std::as_bytes(std::span(Reference.Cells));
            FRDGBuilder Graph(RDG, {ERDGQueuePolicy::AllowAsyncCompute, false});
            CHECK(Graph && !Graph.GetPresentSource().IsValid());
            const auto Before = Device.GetCounters();
            const auto Record = [&](const FBufferStep& Binding)
            {
                CHECK(Binding.BelongsTo(Graph.View()) && !Stale.BelongsTo(Graph.View()));
                if (!From)
                {
                    // Matching numerical handles, dimensions and step do not grant ownership.
                    Stale.Previous = Binding.Previous;
                    Stale.Candidate = Binding.Candidate;
                    CHECK(!Plan.Record({Graph.View(), Pipeline, Device.GetCapabilities(), Stale, Size, 4}, Log));
                }
                return Plan.RecordShared({Graph.View(), Pipeline, Device.GetCapabilities(), Binding, Size, 4}, SharedLog);
            };
            const auto Output = State.RecordRDG(Graph.View(), From, To, Initial, Record);
            CHECK(Output.IsValid() && State.Poll()==EPublication::Pending && State.Step()==From);
            CHECK(!State.RecordRDG(Graph.View(), From, To, Initial, Record).IsValid());
            const auto Staged = State.Candidate(Graph.View());
            CHECK(Staged && Staged.Step()==To && State.Read(Graph.View(), Staged)==Output);
            CHECK(!State.Read(Graph.View(), Prior).IsValid() && State.Version()==Prior);
            if (RejectedVersion.Step()==To)
            {
                CHECK(Staged!=RejectedVersion && !State.Read(Graph.View(),RejectedVersion).IsValid());
                FBufferReadback Wrong;
                CHECK(!Wrong.Record(State,Graph.View(),RejectedVersion,Ring,ReadbackDesc) && !Wrong);
            }
            FRequest Request{};
            if (Mode != ECase::AdvanceOnly)
            {
                CHECK(Request.Sample.Record(State,Graph.View(),Staged,Ring,ReadbackDesc));
                CHECK(!Request.Sample.Cancel() && !Request.Sample.Record(State,Graph.View(),Staged,Ring,ReadbackDesc));
            }
            if (Mode == ECase::Cancel)
            {
                FRDGBuilder Other(RDG);
                CHECK(Other && !State.Candidate(Other.View()) && !State.Read(Other.View(),Staged).IsValid());
                Other.Abort();
                if (From)
                {
                    // An extra writer violates the producer contract even if the
                    // graph itself accepts the declaration. Never submit this graph.
                    CHECK(Graph.AddPass("Water.UnexpectedWriter", [Output](IRDGPassBuilder& Pass) -> FRDGExecuteFn
                    {
                        if (!Pass.WriteBuffer(Output, ERHIBufferState::StorageReadWrite)) return {};
                        return [](const FRDGPassContext&) {};
                    }));
                    CHECK(!Graph.HasBuildError() && !State.Candidate(Graph.View()));
                    CHECK(!State.Read(Graph.View(), Staged).IsValid());
                }
                Graph.Abort();
                CHECK(State.Poll()==EPublication::Cancelled && State.Version()==Prior && Request.Sample.Cancel());
                CHECK(!Request.Sample.Cancel());
                RejectedVersion = Staged;
                return FRequest{};
            }
            if (Mode == ECase::FailRecording)
            {
                CHECK(Graph.AddPass("Water.InjectFailure", [](IRDGPassBuilder&) -> FRDGExecuteFn
                {
                    return [](const FRDGPassContext&) { throw std::runtime_error("test recording failure"); };
                }, ERDGPassFlags::NeverCull));
            }
            const auto Execution = Graph.Execute(Tasks);
            CHECK(Execution);
            if (Request.Sample)
            {
                CHECK(PreviousExecution && !Request.Sample.Commit(PreviousExecution));
                CHECK(Request.Sample.Commit(Execution) && !Request.Sample.Commit(Execution));
            }
            Tasks.Wait(Execution.Task); // CPU submission only.
            CHECK(State.Version()==Prior);
            if (Mode == ECase::FailRecording)
            {
                CHECK(Execution.GetFailure().Stage==ERDGFailureStage::Recording && !RDG.WaitForSubmissions());
                CHECK(State.Poll()==EPublication::Failed && State.Version()==Prior);
                std::array<std::byte,Bytes> Rejected{};
                CHECK(Request.Sample.Poll(Staged, Rejected)==FRing::EResult::Failed && !Request.Sample);
                RejectedVersion = Staged;
                return FRequest{};
            }
            PreviousExecution = Execution;
            CHECK(State.Poll()==EPublication::Accepted && State.Poll()==EPublication::Idle && State.Version()==Staged);
            CHECK(Execution.Slot < Slots.size());
            ++Slots[Execution.Slot];
            const auto Stats = RDG.GetLastCompileStats();
            CHECK(Stats.ExecutedPassCount == To-From + (Request.Sample ? 1u : 0u));
            Passes += Stats.ExecutedPassCount;
            const auto After = Device.GetCounters();
            CHECK(Before.Readbacks == After.Readbacks && Before.BlockingUploads == After.BlockingUploads);
            while (Reference.Step < To)
            {
                FField Next;
                CHECK(Advance(Reference, Log, Next));
                Reference = std::move(Next);
            }
            if (Request.Sample) { Request.Expected = Reference; ++Samples; }
            return Request;
        };

        Submit(1, ECase::Cancel);
        Submit(1, ECase::AdvanceOnly);
        auto A = Submit(4, ECase::Sample);
        Submit(7, ECase::FailRecording);
        auto B = Submit(7, ECase::Sample);
        CHECK(!Ring.Acquire(Bytes));
        Submit(8, ECase::AdvanceOnly);
        const auto Earlier = A.Sample.Version();
        std::array<std::byte,Bytes> Sentinel{};
        Sentinel.fill(std::byte{0x3a});
        CHECK(A.Sample.Poll(State.Version(), Sentinel)==FRing::EResult::Invalid);
        CHECK(B.Sample.Poll(RejectedVersion, Sentinel)==FRing::EResult::Invalid);
        CHECK(B.Sample.Version().Step()==RejectedVersion.Step() && B.Sample.Version()!=RejectedVersion);
        CHECK(std::ranges::all_of(Sentinel, [](auto Byte) { return Byte==std::byte{0x3a}; }));
        CHECK(!Ring.Acquire(Bytes));
        float Worst = Compare(std::move(B));
        Worst = std::max(Worst, Compare(std::move(A)));
        Submit(9, ECase::Cancel);
        {
            // A reader after a cancelled step sees the last accepted state.
            FRDGBuilder Graph(RDG);
            CHECK(!State.ImportCommitted(Graph.View(), 9).IsValid() && !State.Read(Graph.View(),Earlier).IsValid());
            const auto Source = State.ImportCommitted(Graph.View(), 8);
            CHECK(Source.IsValid() && State.Read(Graph.View(), State.Version())==Source);
            FRDGBuilder Overlap(RDG);
            CHECK(Overlap && !State.ImportCommitted(Overlap.View(), 8).IsValid());
            Overlap.Abort();
            FRequest Read{};
            Read.Expected = Reference;
            CHECK(Read.Sample.Record(State,Graph.View(),State.Version(),Ring,ReadbackDesc));
            const auto Execution = Graph.Execute(Tasks);
            CHECK(Execution && !Read.Sample.Commit(PreviousExecution) && Read.Sample.Commit(Execution));
            Tasks.Wait(Execution.Task);
            CHECK(RDG.GetLastCompileStats().ExecutedPassCount==1 && State.Poll()==EPublication::Idle);
            CHECK(State.Step()==8 && State.Version()==Read.Sample.Version());
            Worst = std::max(Worst, Compare(std::move(Read)));
            ++Passes;
            ++Samples;
        }
        for (const auto Step : {9u,10u,11u,15u})
            Worst = std::max(Worst, Compare(Submit(Step, ECase::Sample)));
        CHECK(Slots[0]>1 && Slots[1]>1 && State.Step()==15);
        std::printf("ComputeRDG steps=%u samples=%u passes=%u slots=%u/%u cancelled=2 failed=1 "
            "rejected_stale=2 max_abs_error=%g tolerance=%g\n",
            Reference.Step,Samples,Passes,Slots[0],Slots[1],Worst,SampleTolerance);
    }
};
}
MAHO_IMPLEMENT_ENGINE(FComputeCases)
