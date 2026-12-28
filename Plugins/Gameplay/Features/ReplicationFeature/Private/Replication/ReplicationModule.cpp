// Copyright (c) 2026 Maho Engine contributors.
#include <Core/Module/Module.h>
#include <Replication/IReplication.h>

#include "StateImage.h"

#include <thread>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using namespace Maho::Gameplay::ReplicationDetail;

class FStream final : public IReplicationStream
{
public:
    FStream(FReplicationScope InScope, FReplicationLimits InLimits, const bool& InStopping)
        : Scope(InScope), Limits(InLimits), Stopping(InStopping)
    {
        // Preallocate descriptors so receiver Commit cannot fail after the
        // application has accepted a staged image.
        Frames.reserve(Limits.MaxInFlight);
    }

    EResult Build(std::uint64_t Step, std::span<const FReplicationRecord> Visible,
        std::size_t ByteBudget, bool ForceFull) noexcept override
    {
        if (!OnDriver() || Stopping) { return EResult::Stopped; }
        if (Visible.size() > Limits.MaxRecords) { return EResult::Capacity; }
        try
        {
            std::vector<FReplicationRow> Storage;
            Storage.reserve(Visible.size());
            for (const auto& Record : Visible) { Storage.push_back({Record.Key, Record.Payload, Record.Priority}); }
            return Project(Step, Storage, ByteBudget, ForceFull, Storage);
        }
        catch (...) { return EResult::Capacity; }
    }

    EResult BuildRows(std::uint64_t Step, FRows Visible, std::size_t ByteBudget, bool ForceFull) noexcept override
    {
        if (!OnDriver() || Stopping) { return EResult::Stopped; }
        try
        {
            std::vector<FReplicationRow> Storage;
            return Project(Step, Visible, ByteBudget, ForceFull, Storage);
        }
        catch (...) { return EResult::Capacity; }
    }

    FBytes Packet() const noexcept override { return Outstanding() ? FBytes{Frames.back().Wire} : FBytes{}; }
    FBytes Retry(std::size_t Offset) const noexcept override
    {
        return Offset < Outstanding() ? FBytes{Frames[Frames.size() - RetryCount + Offset].Wire} : FBytes{};
    }
    std::size_t Outstanding() const noexcept override
    {
        return OnDriver() && Role == ERole::Sender ? RetryCount : 0;
    }

    EResult Acknowledge(FBytes Bytes) noexcept override
    {
        if (!OnDriver() || Stopping) { return EResult::Stopped; }
        if (Role != ERole::Sender) { return EResult::Invalid; }
        FHeader AckHeader;
        const auto Result = ReadAck(Bytes, Scope, AckHeader);
        if (Result != EResult::Success) { return Result; }
        if (AckHeader.Sequence < Confirmed.Header.Sequence) { return EResult::Stale; }
        if (AckHeader.Sequence == Confirmed.Header.Sequence)
        {
            return AckHeader.Tag == Confirmed.Header.Tag ? EResult::Duplicate : EResult::Invalid;
        }
        // History is a contiguous suffix, even across visibility changes.
        // A valid delayed ACK can name a snapshot whose wire was withdrawn.
        if (AckHeader.Sequence > LastSequence) { return EResult::Invalid; }
        const auto Age = LastSequence - AckHeader.Sequence;
        if (Age >= Frames.size()) { return EResult::Stale; }
        const auto It = Frames.end() - 1 - static_cast<std::ptrdiff_t>(Age);
        if (It->Header.Tag != AckHeader.Tag) { return EResult::Invalid; }

        // A later applied image subsumes all older state, including skipped
        // packets. Unconfirmed descendants retain their exact wire base.
        Recycle(Confirmed);
        Confirmed.Header = It->Header;
        Confirmed.Image = std::move(It->Image);
        Frames.erase(Frames.begin(), It + 1);
        RetryCount = (std::min)(RetryCount, Frames.size());
        AwaitingRebuild = false;
        return EResult::Success;
    }

    EResult Stage(FBytes PacketBytes) noexcept override
    {
        if (!OnDriver() || Stopping) { return EResult::Stopped; }
        if (Role == ERole::Sender) { return EResult::Invalid; }
        if (PacketBytes.size() > Limits.MaxPacketBytes) { return EResult::Capacity; }

        FFrame Next;
        auto& Header = Next.Header;
        std::uint32_t Count{};
        auto Result = ReadHeader(PacketBytes, Scope, Header, Count);
        if (Result != EResult::Success) { return Result; }
        const auto& Applied = Confirmed.Header;
        if (Header.Sequence == Applied.Sequence)
        {
            return Header.Tag == Applied.Tag ? EResult::Duplicate : EResult::Invalid;
        }
        if (Header.Sequence < Applied.Sequence || Header.Step < Applied.Step
            || Header.Sequence < Candidate.Header.Sequence || Header.Step < Candidate.Header.Step)
        {
            return EResult::Stale;
        }
        if (Header.Sequence == Candidate.Header.Sequence)
        {
            return Header.Tag == Candidate.Header.Tag ? EResult::Success : EResult::Invalid;
        }
        if (Header.Base > Applied.Sequence)
        {
            // A withdrawn predecessor can still arrive, but it will never be
            // retried. Do not strand a mixed route waiting for that packet.
            return Header.BaseRetired ? EResult::NeedFull : EResult::BasePending;
        }
        const auto* Base = FindBase(Header.Base);
        if (!Base || Base->Header.Tag != Header.BaseTag) { return EResult::NeedFull; }
        try
        {
            std::vector<FOperation> Operations;
            Result = ReadOperations(PacketBytes, Count, Limits, Operations);
            if (Result != EResult::Success) { return Result; }
            Result = Materialize(*Base, Operations, Limits, Spare, Next);
            if (Result != EResult::Success) { return Result; }
        }
        catch (...) { return EResult::Capacity; }

        Candidate = std::move(Next);
        Role = ERole::Receiver;
        return EResult::Success;
    }

    EResult Commit(FInstall Install, void* Context) noexcept override
    {
        if (!OnDriver() || Stopping) { return EResult::Stopped; }
        if (!Candidate.Header.Sequence) { return EResult::Invalid; }
        if (Install && !Install(Context)) { return EResult::Invalid; }
        if (Confirmed.Header.Sequence)
        {
            Remember(std::move(Confirmed));
        }
        Confirmed = std::exchange(Candidate, {});
        WriteAck(AckBytes, Scope, Confirmed.Header);
        return EResult::Success;
    }

    void Discard() noexcept override
    {
        if (OnDriver() && Role == ERole::Receiver) { Candidate = {}; }
    }

    FBytes Ack() const noexcept override
    {
        return OnDriver() && Role == ERole::Receiver && Confirmed.Header.Sequence ? FBytes{AckBytes} : FBytes{};
    }

    FReplicationView Current() const noexcept override { return OnDriver() ? Confirmed.View() : FReplicationView{}; }

    FReplicationView Staged() const noexcept override
    {
        if (!OnDriver()) { return {}; }
        return Outstanding() ? Frames.back().View() : Candidate.View();
    }

private:
    bool OnDriver() const noexcept { return Driver == std::this_thread::get_id(); }

    // Serialized driver only. A progress-only packet can share the entire
    // image with a live base, so only reclaim uniquely held, retiring images.
    // Retain at most one set of empty vector capacities per stream.
    void Recycle(FFrame& Old) noexcept
    {
        if (!Spare && Old.Image.use_count() == 1)
        {
            Spare = std::move(Old.Image);
            Spare->Clear();
        }
    }

    // The receiver remembers applied bases. The sender remembers potential
    // confirmations. Both consume the same bounded, preallocated window.
    void Remember(FFrame&& Frame) noexcept
    {
        if (Frames.size() == Limits.MaxInFlight)
        {
            Recycle(Frames.front());
            Frames.erase(Frames.begin());
        }
        Frames.push_back(std::move(Frame));
    }

    // Only a suffix can be retried. A delayed ACK for an earlier packet
    // can still prove which baseline was applied after its wire is withdrawn.
    void WithdrawRetries() noexcept
    {
        while (RetryCount)
        {
            std::vector<std::byte>{}.swap(Frames[Frames.size() - RetryCount].Wire);
            --RetryCount;
        }
    }

    const FFrame* FindBase(std::uint64_t Sequence) const noexcept
    {
        if (!Sequence) { return &Empty; }
        if (Confirmed.Header.Sequence == Sequence) { return &Confirmed; }
        for (const auto& Frame : Frames)
        {
            if (Frame.Header.Sequence == Sequence) { return &Frame; }
        }
        return nullptr;
    }

    // A partial projection from the ACK can omit a write that was already
    // delivered. Do not make a stable key compete for that same value again.
    static bool RepeatsTailValue(FRows Tail, const FDelta& FromAck) noexcept
    {
        for (const auto& Write : FromAck.Writes)
        {
            while (!Tail.empty() && Tail.front().Key < Write.Row.Key) { Tail = Tail.subspan(1); }
            if (Tail.empty()) { break; }
            if (Tail.front().Key == Write.Row.Key && Equal(Tail.front().Payload, Write.Row.Payload))
                return true;
        }
        return false;
    }

    // On entry Delta describes changes since the tail. Prefer an independent
    // delta from the last ACK, preserving tail progress if the ACK is too old
    // or the accumulated changes would not fit. Never defer a withdrawal.
    const FFrame* ChooseBase(FRows Visible, std::size_t Available, bool ForceFull, FDelta& Delta) const
    {
        if (ForceFull)
        {
            Delta.Compare({}, Visible);
            return &Empty;
        }
        if (Frames.empty()) { return &Confirmed; }

        const bool Expired = LastSequence - Confirmed.Header.Sequence >= Limits.MaxInFlight;
        const auto& Anchor = AwaitingRebuild || Expired ? Empty : Confirmed;
        const auto MaxOperations = Available / KReplicationOperationBytes;
        const bool MayChain = Delta.Removals.size() <= MaxOperations;
        const bool Withdraw = !Delta.Removals.empty();
        const auto Cost = [](const FDelta& D)
        {
            return std::uint64_t(D.WriteBytes) +
                std::uint64_t(KReplicationOperationBytes) * (D.Removals.size() + D.Writes.size());
        };
        const auto TailCost = Cost(Delta);
        // Avoid a full comparison when the additions alone exceed the budget.
        const bool TooManyAdds = Visible.size() > Anchor.Rows().size()
            && Visible.size() - Anchor.Rows().size() > MaxOperations;
        if (MayChain && (!Withdraw || TailCost <= Available) &&
            (TooManyAdds || (Withdraw && Expired && !AwaitingRebuild)))
        {
            return &Frames.back();
        }
        Delta.Compare(Anchor.Rows(), Visible);
        if (!MayChain || Delta.Fits(Available)) { return &Anchor; }
        // Withdrawing the tail's retry is costly if the predecessor gets
        // lost. Prefer the independently usable anchor on a tie.
        if (Withdraw && Delta.Removals.size() <= MaxOperations && Cost(Delta) <= TailCost &&
            !RepeatsTailValue(Frames.back().Rows(), Delta))
            return &Anchor;
        Delta.Compare(Frames.back().Rows(), Visible);
        return &Frames.back();
    }

    EResult Project(std::uint64_t Step, FRows Visible, std::size_t Budget, bool ForceFull,
        std::vector<FReplicationRow>& Storage)
    {
        if (Role == ERole::Receiver) { return EResult::Invalid; }
        const auto& Last = Frames.empty() ? Confirmed : Frames.back();
        if (Step < Last.Header.Step) { return EResult::Stale; }
        auto Result = Normalize(Visible, Limits, Storage);
        if (Result != EResult::Success) { return Result; }

        FDelta Delta;
        if (!ForceFull) { Delta.Compare(Last.Rows(), Visible); }
        if (!ForceFull && Last.Header.Complete && Step == Last.Header.Step
            && Delta.Removals.empty() && Delta.Writes.empty()) { return EResult::Unchanged; }

        // A withdrawal must bypass a full retry window.
        const bool Withdraw = !Delta.Removals.empty();
        bool Retire = ForceFull || Withdraw;
        if (!Retire && RetryCount == Limits.MaxInFlight) { return EResult::WindowFull; }
        if (LastSequence == (std::numeric_limits<std::uint64_t>::max)()) { return EResult::Capacity; }
        const auto Limit = (std::min)(Budget, Limits.MaxPacketBytes);
        if (Limit < KReplicationHeaderBytes) { return EResult::Budget; }
        const auto Available = Limit - KReplicationHeaderBytes;

        const FFrame* Base = ChooseBase(Visible, Available, ForceFull, Delta);
        if (Delta.Removals.size() > Available / KReplicationOperationBytes)
        {
            Retire = true;
            Base = &Empty;
            Delta.Compare({}, Visible);
        }

        FFrame Next;
        Next.Header = {LastSequence + 1, Step, Base->Header.Sequence, Base->Header.Tag};
        Next.Header.BaseRetired = Withdraw && !Frames.empty() && Base == &Last;
        auto NextOrder = ForceFull ? FWriteOrder{} : WriteOrder;
        std::vector<FOperation> Operations;
        std::size_t PacketBytes{};
        Result = Delta.Select(Limit, Limits.MaxStateBytes, NextOrder, Operations, PacketBytes, Next.Header.Complete);
        if (Result == EResult::Budget && (Withdraw || (ForceFull &&
            !std::includes(Visible.begin(), Visible.end(), Last.Rows().begin(), Last.Rows().end(),
                [](const auto& A, const auto& B) { return A.Key < B.Key; }))))
        {
            // Even an allowance of just the header must be able to revoke
            // access. This reset contains no writes and reports incomplete.
            Retire = true;
            Base = &Empty;
            Next.Header = {LastSequence + 1, Step};
            PacketBytes = KReplicationHeaderBytes;
        }
        else if (Result != EResult::Success) { return Result; }
        Result = Materialize(*Base, Operations, Limits, Spare, Next);
        if (Result != EResult::Success) { return Result; }
        Next.Wire.resize(PacketBytes);
        WritePacket(Next.Wire, Scope, Next.Header, Operations);

        // Commit only after validation, materialization and encoding succeeded.
        // Explicit reconstruction fences off the previous receiver history.
        // An ordinary empty-base packet does not imply that history was lost.
        if (ForceFull)
        {
            if (!Frames.empty()) { Recycle(Frames.front()); }
            Frames.clear();
            RetryCount = 0;
            AwaitingRebuild = true;
        }
        else if (Retire) { WithdrawRetries(); }
        Remember(std::move(Next));
        ++RetryCount;
        ++LastSequence;
        WriteOrder = std::move(NextOrder);
        Role = ERole::Sender;
        return EResult::Success;
    }

    const FReplicationScope Scope;
    const FReplicationLimits Limits;
    const bool& Stopping;
    const std::thread::id Driver = std::this_thread::get_id();
    enum class ERole { Unset, Sender, Receiver };
    ERole Role = ERole::Unset;
    FFrame Empty;
    FFrame Confirmed;
    std::shared_ptr<FImage> Spare;
    std::vector<FFrame> Frames;
    std::size_t RetryCount = 0;
    FFrame Candidate;
    FAck AckBytes{};
    std::uint64_t LastSequence = 0;
    FWriteOrder WriteOrder;
    bool AwaitingRebuild = false;
};

class FReplicationModule final : public IModule, public IReplicationService
{
public:
    bool Startup(FModuleContext& Context) override
    {
        Driver = std::this_thread::get_id();
        return Context.Services.Register<IReplicationService>(this);
    }

    void RequestStop(FModuleContext&) noexcept override { Stopping = true; }

    void Shutdown(FModuleContext& Context) noexcept override
    {
        Streams.clear();
        try { (void)Context.Services.Unregister<IReplicationService>(this); }
        catch (...) {}
    }

    IReplicationStream* CreateStream(FReplicationScope Scope, FReplicationLimits Limits) noexcept override
    {
        if (Driver != std::this_thread::get_id() || Stopping
            || !Scope.World || !Scope.Epoch || !Scope.Observer || !Scope.Schema
            || !Limits.MaxRecords || Limits.MaxRecords > KRemove / 2 || !Limits.MaxInFlight
            || Limits.MaxPacketBytes < KReplicationHeaderBytes || Limits.MaxPacketBytes > KRemove)
        {
            return nullptr;
        }
        try { return Streams.emplace_back(std::make_unique<FStream>(Scope, Limits, Stopping)).get(); }
        catch (...) { return nullptr; }
    }

    void DestroyStream(IReplicationStream* Stream) noexcept override
    {
        if (Driver != std::this_thread::get_id()) { return; }
        std::erase_if(Streams, [Stream](const auto& Entry) { return Entry.get() == Stream; });
    }

private:
    std::thread::id Driver;
    bool Stopping = false;
    std::vector<std::unique_ptr<FStream>> Streams;
};
} // namespace

MAHO_IMPLEMENT_MODULE(FReplicationModule, "Replication", nullptr)
