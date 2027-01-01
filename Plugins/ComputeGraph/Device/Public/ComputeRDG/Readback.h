// Copyright (c) 2026 Maho Engine contributors.
#pragma once

// This optional adapter requires both Maho::ComputeRDG and Maho::StreamingGPU.
// The caller owns the live ring, device / service leases and destination buffers.
#include <ComputeRDG/Record.h>
#include <StreamingCore/Readback.h>
#include <utility>

namespace Maho::ComputeRDG
{
// One outstanding sample. Move to retain across frames. Always cancel an
// aborted declaration or commit its exact execution and poll to retirement.
// Destruction cannot safely release a submitted or still-recording slot.
class FBufferReadback final
{
    using FRing = Streaming::FStreamingReadbackRing;
public:
    using EResult = FRing::EResult;
    FBufferReadback() = default;
    FBufferReadback(const FBufferReadback&) = delete;
    FBufferReadback& operator=(const FBufferReadback&) = delete;
    FBufferReadback(FBufferReadback&& Other) noexcept
        : Owner(std::exchange(Other.Owner, nullptr)), Slot(Other.Slot), Copy(std::move(Other.Copy)),
          Requested(std::move(Other.Requested)), Submitted(Other.Submitted) {}

    [[nodiscard]] explicit operator bool() const noexcept { return Owner != nullptr; }
    [[nodiscard]] FBufferVersion Version() const noexcept { return Requested; }

    // On failure no slot remains acquired. Abort the graph on declaration errors.
    [[nodiscard]] bool Record(FBufferState& State, FRDGGraphView& Graph, const FBufferVersion& Expected,
                              FRing& Ring, const FRHIBufferDesc& Desc)
    {
        if (Owner || !Expected || !Graph || Graph.HasBuildError() || Desc.SizeBytes > SIZE_MAX) return false;
        const auto Ticket = Ring.Acquire(static_cast<std::size_t>(Desc.SizeBytes));
        if (!Ticket) return false;
        struct FDraft
        {
            FRing& Ring;
            FRing::FTicket Slot;
            ~FDraft() { if (Slot) (void)Ring.Cancel(Slot); }
        } Draft{Ring, Ticket};
        const auto Source = State.Read(Graph, Expected);
        if (!Source.IsValid() || !RecordReadback(Graph, Source, Ticket.Destination, Desc)) return false;
        Owner = &Ring;
        Slot = Ticket;
        Copy = Graph.SubmissionTicket();
        Requested = Expected;
        Submitted = false;
        Draft.Slot = {};
        return true;
    }

    [[nodiscard]] bool Cancel() noexcept
    {
        if (!Owner || Submitted || Copy.GetStatus() != ERDGSubmitStatus::Invalid || !Owner->Cancel(Slot))
            return false;
        Clear();
        return true;
    }

    [[nodiscard]] bool Commit(const FRDGExecution& Execution) noexcept
    {
        if (!Owner || Submitted || !Execution || Copy != Execution || !Owner->Commit(Slot, Execution))
            return false;
        Submitted = true;
        return true;
    }

    // Mismatch leaves both the byte span and slot untouched. Retire a superseded
    // request by polling its original Version() into a separate discard buffer.
    [[nodiscard]] EResult Poll(const FBufferVersion& Expected, std::span<std::byte> Data)
    {
        if (!Owner || !Submitted || Expected != Requested) return EResult::Invalid;
        const auto Result = Owner->Poll(Slot, Data);
        if (Result == EResult::Ready || Result == EResult::Failed) Clear();
        return Result;
    }
private:
    void Clear() noexcept
    {
        Owner = nullptr;
        Slot = {};
        Copy = {};
        Requested = {};
        Submitted = false;
    }
    FRing* Owner{};
    FRing::FTicket Slot;
    FRDGSubmissionTicket Copy;
    FBufferVersion Requested;
    bool Submitted{};
};
}
