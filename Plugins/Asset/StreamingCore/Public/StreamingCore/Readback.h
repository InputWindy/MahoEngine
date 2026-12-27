// Adapted from Maho2 StreamingCore (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <RDG/IRDG.h>
#include <span>
#include <vector>

namespace Maho::Streaming
{
// Single driver thread. The host owns the distinct, equal-sized GpuToCpu /
// TransferDst buffers, the RHI and RDG leases, and retains them through the
// retirement of all submissions. A ticket is valid only on its original live
// ring. No waiting or staging copies. Missing a ticket means backpressure.
class FStreamingReadbackRing final
{
public:
    struct FTicket
    {
        FRHIBufferHandle Destination{};
        [[nodiscard]] explicit operator bool() const noexcept { return Destination.IsValid(); }
    private:
        friend class FStreamingReadbackRing;
        const FStreamingReadbackRing* Owner = nullptr;
        std::size_t Index = 0;
        std::uint64_t Serial = 0;
    };
    enum class EResult { Invalid, Pending, Ready, Failed };

    FStreamingReadbackRing(IRHI& Device, std::span<const FRHIBufferHandle> Buffers, std::size_t Bytes)
        : RHI(Device), Capacity(Bytes)
    {
        if (!Bytes) return;
        Slots.reserve(Buffers.size());
        for (auto Buffer : Buffers)
        {
            bool Valid = Buffer.IsValid();
            for (const auto& S : Slots) Valid &= S.Buffer != Buffer;
            if (!Valid) { Slots.clear(); return; }
            Slots.push_back({Buffer});
        }
    }
    FStreamingReadbackRing(const FStreamingReadbackRing&) = delete;
    FStreamingReadbackRing& operator=(const FStreamingReadbackRing&) = delete;

    [[nodiscard]] FTicket Acquire(std::size_t Bytes) noexcept
    {
        if (!Bytes || Bytes > Capacity || Next == 0) return {};
        for (std::size_t I = 0; I < Slots.size(); ++I)
        {
            const auto Index = Cursor;
            Cursor = (Cursor + 1) % Slots.size();
            auto& S = Slots[Index];
            if (S.Serial) continue;
            S.Bytes = Bytes;
            FTicket Ticket{};
            Ticket.Owner = this;
            Ticket.Index = Index;
            Ticket.Serial = S.Serial = Next++;
            Ticket.Destination = S.Buffer;
            return Ticket;
        }
        return {};
    }

    // Only cancel a draft whose graph was discarded before Execute.
    [[nodiscard]] bool Cancel(FTicket Ticket) noexcept
    {
        auto* S = Find(Ticket);
        if (!S || S->Submitted) return false;
        S->Serial = 0;
        return true;
    }

    [[nodiscard]] bool Commit(FTicket Ticket, const FRDGExecution& Graph) noexcept
    {
        auto* S = Find(Ticket);
        if (!S || S->Submitted || Graph.GetStatus() == ERDGSubmitStatus::Invalid) return false;
        S->Graph = Graph;
        S->Submitted = true;
        return true;
    }

    // Ready copies exactly the requested bytes, then retires this ticket.
    // A failed graph never publishes bytes. On partial or indeterminate
    // device failure without a completion point, quarantine the slot.
    [[nodiscard]] EResult Poll(FTicket Ticket, std::span<std::byte> Data)
    {
        auto* S = Find(Ticket);
        if (!S || !S->Submitted || Data.size() != S->Bytes) return EResult::Invalid;
        const auto Status = S->Graph.GetStatus();
        if (Status == ERDGSubmitStatus::Pending) return EResult::Pending;
        const auto Result = S->Graph.GetSubmitResult();
        if (Result.Frame.IsValid())
        {
            if (RHI.GetDeviceFault() != ERHIDeviceFault::None) return EResult::Failed;
            if (!RHI.IsFrameEpochComplete(Result.Frame)) return EResult::Pending;
        }
        else if (Result.Status != ERHISubmitStatus::NotSubmitted && Result.Status != ERHISubmitStatus::Rejected)
            return EResult::Failed;
        const bool Ok = Status == ERDGSubmitStatus::Accepted && Result && Result.Frame.IsValid()
            && RHI.ReadbackBuffer(S->Buffer, Data);
        *S = FSlot{S->Buffer};
        return Ok ? EResult::Ready : EResult::Failed;
    }

private:
    struct FSlot
    {
        FRHIBufferHandle Buffer{};
        std::uint64_t Serial = 0;
        std::size_t Bytes = 0;
        bool Submitted = false;
        FRDGExecution Graph{};
    };
    FSlot* Find(FTicket Ticket) noexcept
    {
        if (Ticket.Owner != this || Ticket.Index >= Slots.size()) return nullptr;
        auto& S = Slots[Ticket.Index];
        return S.Serial == Ticket.Serial && S.Buffer == Ticket.Destination ? &S : nullptr;
    }

    IRHI& RHI;
    std::size_t Capacity;
    std::vector<FSlot> Slots;
    std::size_t Cursor = 0;
    std::uint64_t Next = 1;
};
} // namespace Maho::Streaming
