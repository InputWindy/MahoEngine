// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeRDG/Record.h>
#include <utility>

namespace Maho::ComputeRDG
{
FBufferState::FBufferState(std::array<FRHIBufferHandle,2> Storage, FRHIBufferDesc Layout) noexcept
    : Buffers(Storage), Desc(Layout)
{
    Desc.DebugName = {};
}

FRDGBufferHandle FBufferState::ImportCommitted(FRDGGraphView& Graph, std::uint64_t Expected)
{
    if (!Graph || Graph.HasBuildError() || !Expected || Expected != Step() || Pending || Recording || Quarantined)
        return {};
    // RDG cannot order accesses from a draft that has not yet been submitted.
    const auto Ticket = Graph.SubmissionTicket();
    if (Reader != Ticket && !Reader.IsScheduled() && Reader.GetStatus()==ERDGSubmitStatus::Pending) return {};
    const auto Input = Graph.ImportExternalBuffer("Compute.Previous", Buffers[0], Desc);
    if (!Input.IsValid() || Graph.GetBufferWrites(Input).PassCount) return {};
    Reader = Ticket;
    return Input;
}

FBufferStep FBufferState::Prepare(FRDGGraphView& Graph, std::uint64_t From, std::uint64_t To,
                                 std::span<const std::byte> Initial)
{
    if (!Graph || Graph.HasBuildError() || Pending || Recording || Quarantined || From != Step() || To <= From
        || !Buffers[0].IsValid() || !Buffers[1].IsValid() || Buffers[0] == Buffers[1]
        || !Desc.SizeBytes || Desc.Memory != ERHIMemoryUsage::GpuOnly
        || !HasFlag(Desc.Usage, ERHIBufferUsage::Storage)
        || Initial.size() != (From ? 0 : Desc.SizeBytes)) return {};
    const auto Ticket = Graph.SubmissionTicket();
    if (!Ticket || (Reader != Ticket && !Reader.IsScheduled() && Reader.GetStatus()==ERDGSubmitStatus::Pending))
        return {};
    const auto Input = From ? ImportCommitted(Graph, From)
        : Graph.CreateTransientBuffer({Desc.SizeBytes, ERHIBufferUsage::Storage,
            ERHIMemoryUsage::CpuToGpu, "Compute.Initial"}, Initial);
    if (!Input.IsValid()) return {};
    const auto Output = Graph.ImportExternalBuffer("Compute.Candidate", Buffers[1], Desc);
    if (!Output.IsValid() || Graph.GetBufferWrites(Output).PassCount) return {};
    Reader = Ticket;
    FBufferStep StepBinding;
    StepBinding.Previous = StepBinding.BoundPrevious = Input;
    StepBinding.Candidate = StepBinding.BoundCandidate = Output;
    StepBinding.From = StepBinding.Start = From;
    StepBinding.To = StepBinding.End = To;
    StepBinding.Declaration = Ticket;
    return StepBinding;
}

FRDGBufferHandle FBufferState::Finish(FRDGGraphView& Graph, const FBufferStep& Binding) noexcept
{
    if (!Binding.BelongsTo(Graph) || Graph.HasBuildError() || Graph.GetBufferWrites(Binding.Previous).PassCount)
        return {};
    const auto Writes = Graph.GetBufferWrites(Binding.Candidate);
    if (!Writes.PassCount || !Writes.WriteFirst) return {};
    Prior = Binding.Previous;
    Writers = Writes.PassCount;
    Pending.Producer = Binding.Declaration;
    Pending.Output = Binding.Candidate;
    Pending.Time = Binding.To;
    return Binding.Candidate;
}

FBufferVersion FBufferState::Candidate(const FRDGGraphView& Graph) const noexcept
{
    if (!Pending || Pending.Producer != Graph.SubmissionTicket() || Graph.HasBuildError() ||
        Graph.GetBufferWrites(Prior).PassCount || Graph.GetBufferWrites(Pending.Output).PassCount != Writers)
        return {};
    return Pending;
}

FRDGBufferHandle FBufferState::Read(FRDGGraphView& Graph, const FBufferVersion& Expected)
{
    if (!Expected) return {};
    if (Pending) return Candidate(Graph) == Expected ? Pending.Output : FRDGBufferHandle{};
    if (Current != Expected) return {};
    return ImportCommitted(Graph, Expected.Step());
}

EPublication FBufferState::Poll() noexcept
{
    if (Quarantined) return EPublication::Quarantined;
    if (!Pending) return EPublication::Idle;
    const auto Status = Pending.Producer.GetStatus();
    if (Status == ERDGSubmitStatus::Pending) return EPublication::Pending;
    const auto Result = Pending.Producer.GetSubmitResult();
    const auto Proposed = Pending;
    Pending = {};
    if (Status == ERDGSubmitStatus::Invalid) return EPublication::Cancelled;
    if (Status == ERDGSubmitStatus::Accepted && Result && Result.Frame.IsValid())
    {
        std::swap(Buffers[0], Buffers[1]);
        Current = Proposed;
        return EPublication::Accepted;
    }
    if (Result.Status == ERHISubmitStatus::NotSubmitted || Result.Status == ERHISubmitStatus::Rejected)
        return EPublication::Failed;
    // A partial device submit can have modified the candidate. Only the owner
    // can retire and reconstruct the chain after draining or resetting the device.
    Quarantined = true;
    return EPublication::Quarantined;
}

bool RecordReadback(FRDGGraphView& Graph, FRDGBufferHandle Source,
                    FRHIBufferHandle Destination, const FRHIBufferDesc& Desc)
{
    if (!Graph || Graph.HasBuildError() || !Source.IsValid() || !Destination.IsValid()
        || !Desc.SizeBytes || Desc.SizeBytes % 4
        || Desc.SizeBytes > Graph.GetBufferSize(Source) || Desc.Memory != ERHIMemoryUsage::GpuToCpu
        || !HasFlag(Desc.Usage, ERHIBufferUsage::TransferDst)) return false;
    const auto Target = Graph.ImportExternalBuffer("Compute.Readback", Destination, Desc, ERHIBufferState::TransferDst);
    const auto Bytes = Desc.SizeBytes;
    return Target.IsValid() && !Graph.GetBufferWrites(Target).PassCount
        && Graph.AddPass("Compute.CopyResult", [=](IRDGPassBuilder& Pass) -> FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Source, ERHIBufferState::TransferSrc)
                || !Pass.WriteBuffer(Target, ERHIBufferState::TransferDst)) return {};
            return [=](const FRDGPassContext& Context)
            {
                Context.CommandList.CopyBuffer(Context.GetRHIBuffer(Source), Context.GetRHIBuffer(Target), Bytes);
            };
        });
}
}
