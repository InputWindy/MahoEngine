// Copyright (c) 2026 Maho Engine contributors.
#include <Replication/Commands.h>
#include <algorithm>
#include <limits>

namespace Maho::Gameplay
{
namespace
{
using FBytes = std::span<const std::byte>;
using FBuffer = std::span<std::byte>;
constexpr std::uint32_t Command = 0x4D434D31; // MCM1
constexpr std::uint32_t ReceiptTag = 0x4D435231; // MCR1
constexpr std::uint32_t EventTag = 0x4D455631; // MEV1
constexpr std::uint32_t EventAck = 0x4D454131; // MEA1
constexpr auto Last = (std::numeric_limits<std::uint64_t>::max)();

bool Valid(FReplicationScope S, FCommandLimits L)
{
    return S.World && S.Observer && S.Epoch && S.Schema && L.MaxPending && L.MaxPending <= 64 &&
        L.MaxPayloadBytes <= UINT32_MAX - KCommandHeaderBytes && L.MaxBufferedBytes >= KCommandHeaderBytes;
}

// Fixed widths, network byte order. All offsets are local constants and
// every reader first checks the complete header.
template<class T>
void Put(FBuffer B, std::size_t Offset, T V)
{
    for (std::size_t I = sizeof(T); I; --I)
    {
        B[Offset + I - 1] = std::byte(V & 255);
        V >>= 8;
    }
}

template<class T = std::uint64_t>
T Read(FBytes B, std::size_t Offset)
{
    T V = 0;
    for (std::size_t I = 0; I < sizeof(T); ++I)
        V = (V << 8) | std::to_integer<unsigned>(B[Offset + I]);
    return V;
}

void Header(FBuffer B, std::uint32_t Tag, FReplicationScope S, std::uint64_t Seq)
{
    Put(B, 0, Tag);
    Put(B, 4, static_cast<std::uint32_t>(B.size()));
    Put(B, 8, S.World);
    Put(B, 16, S.Epoch);
    Put(B, 24, S.Observer);
    Put(B, 32, S.Schema);
    Put(B, 36, Seq);
}

ECommandResult Verify(FBytes B, std::uint32_t Tag, FReplicationScope S)
{
    if (Read<std::uint32_t>(B, 0) != Tag || Read<std::uint32_t>(B, 4) != B.size() || !Read(B, 36))
        return ECommandResult::Invalid;
    const FReplicationScope Wire{Read(B, 8), Read(B, 16), Read(B, 24), Read<std::uint32_t>(B, 32)};
    return Wire == S ? ECommandResult::Success : ECommandResult::WrongScope;
}

FCommandView Decode(FBytes B)
{
    return {Read(B, 36), Read(B, 44), {Read(B, 52), Read<std::uint32_t>(B, 60),
        Read<std::uint32_t>(B, 64)}, Read(B, 68), B.subspan(KCommandHeaderBytes)};
}
} // namespace

FCommandOutbox::FCommandOutbox(FReplicationScope S, FCommandLimits L, ECommandLane Kind) : Session(S), Budget(L), Lane(Kind) {}

ECommandResult FCommandOutbox::Submit(std::uint64_t Step, FReplicationKey Target,
    std::uint64_t Grant, FBytes Payload) noexcept
{
    if (!Valid(Session, Budget) || !Target.Object || !Target.Generation || !Target.Domain || !Grant)
        return ECommandResult::Invalid;
    if (Queue.size() >= Budget.MaxPending) return ECommandResult::WindowFull;
    if (Last - Through <= Queue.size() || Payload.size() > Budget.MaxPayloadBytes ||
        Payload.size() + KCommandHeaderBytes > Budget.MaxBufferedBytes - Bytes) return ECommandResult::Capacity;
    try
    {
        std::vector<std::byte> B(KCommandHeaderBytes + Payload.size());
        Header(B, Lane == ECommandLane::Event ? EventTag : Command, Session, Through + Queue.size() + 1);
        Put(B, 44, Step);
        Put(B, 52, Target.Object);
        Put(B, 60, Target.Generation);
        Put(B, 64, Target.Domain);
        Put(B, 68, Grant);
        Put(B, 76, static_cast<std::uint32_t>(Payload.size()));
        std::copy(Payload.begin(), Payload.end(), B.begin() + KCommandHeaderBytes);
        Queue.push_back(std::move(B));
        Bytes += Queue.back().size();
        return ECommandResult::Success;
    }
    catch (...) { return ECommandResult::Capacity; }
}

void FCommandOutbox::UndoEvent() noexcept
{
    Bytes -= Queue.back().size();
    Queue.pop_back();
}

FCommandView FCommandOutbox::PeekEvent(std::size_t Index) const noexcept
{
    return Index < Queue.size() ? Decode(Queue[Index]) : FCommandView{};
}

void FCommandOutbox::CancelEvent(std::size_t Index)
{
    // Keep the sequence gap-free on reconnect but never retransmit a
    // withdrawn payload, object identity or grant. Empty data is reserved.
    auto& Held = Queue[Index];
    if (Held.size() == KCommandHeaderBytes) return;
    // Release the old allocation along with its byte credit. Resizing in
    // place would keep a full-sized allocation for each pending cancellation.
    std::vector<std::byte> B(Held.begin(), Held.begin() + KCommandHeaderBytes);
    Put(B, 4, static_cast<std::uint32_t>(B.size()));
    Put(B, 44, std::uint64_t{0});
    Put(B, 52, Last);
    Put(B, 60, static_cast<std::uint32_t>(UINT32_MAX));
    Put(B, 64, static_cast<std::uint32_t>(UINT32_MAX));
    Put(B, 68, std::uint64_t{1});
    Put(B, 76, std::uint32_t{0});
    Bytes -= Held.size() - B.size();
    Held.swap(B);
}

FBytes FCommandOutbox::Packet(std::size_t Index) const noexcept
{
    return Index < Queue.size() ? FBytes(Queue[Index]) : FBytes{};
}

ECommandResult FCommandOutbox::Confirm(FBytes B, FCommandDecisions& Out) noexcept
{
    Out = {};
    if (B.size() != KCommandReceiptBytes || !Valid(Session, Budget)) return ECommandResult::Invalid;
    const auto Status = Verify(B, Lane == ECommandLane::Event ? EventAck : ReceiptTag, Session);
    if (Status != ECommandResult::Success) return Status;
    const auto Seq = Read(B, 36);
    const auto Mask = Read(B, 44);
    if (Seq < 64 && (Mask >> Seq)) return ECommandResult::Invalid;
    if (Seq < Through) return ECommandResult::Stale;
    if (Seq - Through > Queue.size()) return ECommandResult::Invalid;
    const auto Count = Seq - Through;
    if (Count < 64 && (Mask ^ (Decisions << Count)) >> Count) return ECommandResult::Conflict;
    if (!Count) return ECommandResult::Duplicate;
    Decisions = Mask;
    Out = {Through + 1, Seq, Mask};
    while (Through < Seq)
    {
        Bytes -= Queue.front().size();
        Queue.pop_front();
        ++Through;
    }
    return ECommandResult::Success;
}

FCommandInbox::FCommandInbox(FReplicationScope S, FCommandLimits L, ECommandLane Kind) : Session(S), Budget(L), Lane(Kind) {}

ECommandResult FCommandInbox::Receive(FBytes B) noexcept
{
    if (B.size() < KCommandHeaderBytes || !Valid(Session, Budget) ||
        Read<std::uint32_t>(B, 76) != B.size() - KCommandHeaderBytes) return ECommandResult::Invalid;
    const auto Status = Verify(B, Lane == ECommandLane::Event ? EventTag : Command, Session);
    if (Status != ECommandResult::Success) return Status;
    const auto V = Decode(B);
    if (!V.Target.Object || !V.Target.Generation || !V.Target.Domain || !V.AuthorityEpoch)
        return ECommandResult::Invalid;
    if (V.Sequence <= Through) return ECommandResult::Stale;
    if (V.Sequence - Through > Budget.MaxPending) return ECommandResult::WindowFull;
    if (const auto It = Packets.find(V.Sequence); It != Packets.end())
    {
        auto& Held = It->second;
        if (std::ranges::equal(Held, B)) return ECommandResult::Duplicate;
        // A reconnect can revoke an event that was queued but not dispatched.
        // Revocation wins over delayed data, never over an existing decision.
        if (Lane != ECommandLane::Event || !V.Payload.empty() || V.Step || V.AuthorityEpoch != 1 ||
            V.Target != FReplicationKey{Last, UINT32_MAX, UINT32_MAX}) return ECommandResult::Conflict;
        try
        {
            std::vector<std::byte> Cancellation(B.begin(), B.end());
            Bytes -= Held.size() - Cancellation.size();
            Held.swap(Cancellation);
        }
        catch (...) { return ECommandResult::Capacity; }
        return ECommandResult::Success;
    }
    if (V.Payload.size() > Budget.MaxPayloadBytes || B.size() > Budget.MaxBufferedBytes - Bytes)
        return ECommandResult::Capacity;
    // A contiguous prefix can drain. The suffix behind its first hole must
    // still leave room for a maximum-sized head after that prefix drains.
    const auto MaxHead = KCommandHeaderBytes + Budget.MaxPayloadBytes;
    const auto Total = Bytes + B.size();
    if (Budget.MaxBufferedBytes - Total < MaxHead && V.Sequence > Through + 1)
    {
        auto Next = Through;
        auto Blocked = Total;
        for (const auto& [Number, Buffer] : Packets)
        {
            if (Number != Next + 1) break;
            Next = Number;
            Blocked -= Buffer.size();
        }
        if (V.Sequence != Next + 1 && Budget.MaxBufferedBytes - Blocked < MaxHead)
            return ECommandResult::Capacity;
    }
    try { Packets.try_emplace(V.Sequence, B.begin(), B.end()); }
    catch (...) { return ECommandResult::Capacity; }
    Bytes += B.size();
    return ECommandResult::Success;
}

FCommandView FCommandInbox::Next() const noexcept
{
    if (Packets.empty() || Packets.begin()->first != Through + 1) return {};
    return Decode(Packets.begin()->second);
}

bool FCommandInbox::Decide(std::uint64_t Sequence, bool Accepted) noexcept
{
    if (!Sequence || Sequence != Next().Sequence) return false;
    Through = Sequence;
    Decisions = (Decisions << 1) | (Accepted ? 1u : 0u);
    Header(Result, Lane == ECommandLane::Event ? EventAck : ReceiptTag, Session, Through);
    Put(Result, 44, Decisions);
    Bytes -= Packets.begin()->second.size();
    Packets.erase(Packets.begin());
    return true;
}

FBytes FCommandInbox::Receipt() const noexcept
{
    return Through ? FBytes(Result) : FBytes{};
}
} // namespace Maho::Gameplay
